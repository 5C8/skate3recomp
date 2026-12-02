// S3Native mod menu port: PS3 heap addresses that have a structural 360 equivalent.
//
//  - Vault (Attrib) values, strings and node keys: S3Native poked PS3's raw skatercollections.bin.
//    Here the same attribute is found through the game's own Attrib runtime
//    (Attrib::FindCollection 0x82B69B08 + Collection::GetNode 0x82B722C0, called on the guest
//    thread that runs the menu) and VCollection::GetPointer's rules (0x82B6D740).
//  - English language strings: written into a guest buffer per string and served by the
//    LocalizerManager::GetPackedString hook when the game asks for the original text.
//  - Trick clip records (OnBoard.abin runtime copies): see TrickRow below.
//
// Tables: skate3_mod_menu_heap.inc (tools/s3native_port/gen_heap_tables.py).

#include "skate3_mod_menu_map.h"

#include "generated/skate3_init.h"

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include <algorithm>
#include <array>
#include <tuple>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>

#include "skate3_mod_menu_host.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

REXCVAR_DEFINE_BOOL(skate3_mod_menu_selftest, false, "Mods",
                    "Mod menu: resolve every vault/language address once in gameplay and log the "
                    "360 address and value next to the PS3 default (porting check)");

namespace skate3::mod_menu {
namespace {

struct VaultRow {
  uint64_t lo, hi;
  uint64_t cls, coll, field;
  int32_t delta;
  uint32_t def;      // big-endian default (first 4 bytes), 0 when unknown
  uint8_t def_len;   // 0 = no default to compare
  uint8_t kind;      // 0 = attribute data + delta, 1 = node + delta, 2 = Text (*data + delta)
  const char* what;
};
struct LangRow {
  uint64_t lo, hi;
  const char* text;
};
struct TrickRow {
  uint64_t record;
  uint8_t name_len;
  uint8_t name[16];
  const char* name_str;
};

#include "skate3_mod_menu_heap.inc"

constexpr size_t kVaultCount = std::size(kVaultRows);
constexpr size_t kLangCount = std::size(kLangRows);

thread_local PPCContext* t_ctx = nullptr;

std::array<std::atomic<uint32_t>, kVaultCount> g_vault{};       // resolved 360 address
std::array<std::atomic<uint8_t>, kVaultCount> g_vault_logged{};
std::array<std::atomic<uint32_t>, kLangCount> g_lang_buf{};     // guest buffer per string
std::atomic<bool> g_lang_dirty{false};
uint32_t g_scratch = 0;  // guest scratch for GetNode's out parameter
constexpr uint32_t kLangBufSize = 128;

uint32_t Load32(uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, base + a, 4);
  return __builtin_bswap32(v);
}

void Store32(uint8_t* base, uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(base + a, &v, 4);
}

// Pick the row with the greatest lo that still covers [a, a+size) (string rows overlap).
template <typename Row>
int FindRow(const Row* rows, size_t n, uint64_t a, uint32_t size) {
  int best = -1;
  for (size_t i = 0; i < n; ++i) {
    if (a >= rows[i].lo && a + size <= rows[i].hi && (best < 0 || rows[i].lo > rows[best].lo)) {
      best = int(i);
    }
  }
  return best;
}

uint32_t GuestAlloc(uint8_t* base, uint32_t size) {
  auto* mem = REX_KERNEL_STATE()->memory();
  if (mem == nullptr) return 0;
  const uint32_t a = mem->SystemHeapAlloc(size, 0x10);
  if (a != 0) std::memset(base + a, 0, size);
  return a;
}

// Attrib lookups on the guest thread (only valid inside the XInputGetState hook).
uint32_t FindCollection(uint8_t* base, uint64_t cls, uint64_t coll) {
  PPCContext& ctx = *t_ctx;
  const PPCContext saved = ctx;
  ctx.r3.u64 = cls;
  ctx.r4.u64 = coll;
  rex_Attrib_FindCollection_YAPBVCollection_1_K0_Z_82B69B08(ctx, base);
  const uint32_t r = ctx.r3.u32;
  ctx = saved;
  return r;
}

uint32_t GetNode(uint8_t* base, uint32_t coll, uint64_t key, uint32_t* owner) {
  if (g_scratch == 0) g_scratch = GuestAlloc(base, 16);
  if (g_scratch == 0) return 0;
  PPCContext& ctx = *t_ctx;
  const PPCContext saved = ctx;
  ctx.r3.u64 = coll;
  ctx.r4.u64 = key;
  ctx.r5.u64 = g_scratch;
  rex_Attrib_Collection_GetNode_QBAPAVNode_2_KAAPBV12_Z_82B722C0(ctx, base);
  const uint32_t node = ctx.r3.u32;
  ctx = saved;
  *owner = Load32(base, g_scratch);
  return node;
}

uint32_t ResolveVault(uint8_t* base, const VaultRow& r) {
  if (t_ctx == nullptr) return 0;
  const uint32_t coll = FindCollection(base, r.cls, r.coll);
  if (coll == 0) return 0;
  uint32_t owner = 0;
  const uint32_t node = GetNode(base, coll, r.field, &owner);
  if (node == 0) return 0;
  if (r.kind == 1) return node + uint32_t(r.delta);
  // VCollection::GetPointer (0x82B6D740) / Attribute::GetInternalPointer (0x824ADCA0).
  const uint8_t flags = base[node + 15];
  const uint32_t data = Load32(base, node + 8);
  uint32_t p;
  if (flags & 0x40) {
    p = node + 8;  // inline value
  } else if (flags & 0x10) {
    const uint32_t layout = Load32(base, coll + 36);
    if (layout == 0) return 0;
    p = layout + data;
  } else if (flags & 0x20) {
    if (owner == 0) return 0;
    p = Load32(base, Load32(base, Load32(base, owner + 32) + 8) + 56) + data;
  } else {
    p = data;
  }
  if (p != 0 && r.kind == 2) p = Load32(base, p);  // Text: slot -> char*
  return p == 0 ? 0 : p + uint32_t(r.delta);
}

uint32_t VaultAddress(uint8_t* base, size_t i) {
  uint32_t a = g_vault[i].load(std::memory_order_relaxed);
  if (a != 0) return a;
  a = ResolveVault(base, kVaultRows[i]);
  if (a == 0) return 0;
  g_vault[i].store(a, std::memory_order_relaxed);
  if (!g_vault_logged[i].exchange(1)) {
    const VaultRow& r = kVaultRows[i];
    if (r.def_len >= 4) {
      const uint32_t now = Load32(base, a);
      REXLOG_INFO("mod-menu: vault {} -> {:08X} now {:08X} PS3 default {:08X} {}", r.what, a, now,
                  r.def, now == r.def ? "ok" : "DIFFERS");
    } else {
      REXLOG_INFO("mod-menu: vault {} -> {:08X} '{}'", r.what, a,
                  reinterpret_cast<const char*>(base + a));
    }
  }
  return a;
}

uint32_t LangAddress(uint8_t* base, size_t i) {
  uint32_t b = g_lang_buf[i].load();
  if (b != 0) return b;
  b = GuestAlloc(base, kLangBufSize);
  if (b == 0) return 0;
  std::memcpy(base + b, kLangRows[i].text, std::min<size_t>(std::strlen(kLangRows[i].text), kLangBufSize - 1));
  uint32_t expected = 0;
  if (!g_lang_buf[i].compare_exchange_strong(expected, b)) return expected;  // lost a race: leak 128 B
  g_lang_dirty.store(true);
  return b;
}

// ---- Trick clip records ------------------------------------------------------------------
// S3Native wrote PS3 records (name at +0, f32 speed at +0x60, 0xC0 bytes). The 360 has the same
// records (OnBoard.abin runtime copies) at other addresses, and duplicate clip names. Resolution
// (checked on a 360 dump, all 77 distinct): candidates = 4-aligned 16-byte name matches with
// f32 1.0 at +0x60 in 0x40000000..0x50000000; each record takes the candidate whose PS3->360
// offset most neighbours within 0x800 (then 0x10000) agree on; records without a candidate take
// the nearest resolved neighbour's offset if that spot has 1.0 at +0x60.
constexpr size_t kTrickCount = std::size(kTrickRows);
constexpr uint32_t kTrickSpan = 0xC0;
std::mutex g_trick_mutex;
std::array<uint32_t, kTrickCount> g_trick{};
bool g_trick_done = false;
std::chrono::steady_clock::time_point g_trick_retry{};

bool IsOneBE(const uint8_t* p) { return p[0] == 0x3F && p[1] == 0x80 && p[2] == 0 && p[3] == 0; }

void ScanTrickCandidates(uint8_t* base, std::vector<std::vector<uint32_t>>& cand) {
  bool first_byte[256] = {};
  for (const TrickRow& t : kTrickRows) first_byte[t.name[0]] = true;
  constexpr uint32_t kLo = 0x40000000, kHi = 0x50000000;
  uint32_t a = kLo;
  while (a < kHi) {
    const host::Region reg = host::Query(base + a);
    if (!reg.valid) break;
    const uint64_t rend = reg.end - uint64_t(reinterpret_cast<uintptr_t>(base));
    const uint32_t end = uint32_t(std::min<uint64_t>(rend, kHi));
    const bool readable = reg.readable;
    if (readable && end > a + 0x64) {
      for (uint32_t o = (a + 3) & ~3u; o + 0x64 <= end; o += 4) {
        const uint8_t* p = base + o;
        if (!first_byte[p[0]]) continue;
        for (size_t i = 0; i < kTrickCount; ++i) {
          const TrickRow& t = kTrickRows[i];
          if (p[0] == t.name[0] && std::memcmp(p, t.name, t.name_len) == 0 && IsOneBE(p + 0x60)) {
            cand[i].push_back(o);
          }
        }
      }
    }
    if (end <= a) break;
    a = end;
  }
}

int TrickScore(const std::vector<std::vector<uint32_t>>& cand, size_t i, int64_t d, int64_t window) {
  int n = 0;
  const int64_t r = int64_t(kTrickRows[i].record);
  for (size_t j = 0; j < kTrickCount; ++j) {
    const int64_t r2 = int64_t(kTrickRows[j].record);
    if (r2 - r > window || r - r2 > window) continue;
    const int64_t want = r2 - d;
    for (uint32_t c : cand[j]) n += int64_t(c) == want;
  }
  return n;
}

bool ResolveTricks(uint8_t* base) {
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<std::vector<uint32_t>> cand(kTrickCount);
  ScanTrickCandidates(base, cand);
  std::array<uint32_t, kTrickCount> res{};
  size_t n = 0;
  for (size_t i = 0; i < kTrickCount; ++i) {
    const int64_t r = int64_t(kTrickRows[i].record);
    std::tuple<int, int, int64_t> best{-1, -1, 0};
    for (uint32_t c : cand[i]) {
      const int64_t d = r - int64_t(c);
      const std::tuple<int, int, int64_t> key{TrickScore(cand, i, d, 0x800), TrickScore(cand, i, d, 0x10000),
                                              -int64_t(c)};
      if (key > best) {
        best = key;
        res[i] = c;
      }
    }
    n += res[i] != 0;
  }
  for (size_t i = 0; i < kTrickCount; ++i) {
    if (res[i] != 0) continue;
    const int64_t r = int64_t(kTrickRows[i].record);
    int64_t best_dist = INT64_MAX;
    size_t nearest = kTrickCount;
    for (size_t j = 0; j < kTrickCount; ++j) {
      const int64_t dist = std::llabs(int64_t(kTrickRows[j].record) - r);
      if (res[j] != 0 && dist < best_dist && cand[j].size() > 0) {
        best_dist = dist;
        nearest = j;
      }
    }
    if (nearest == kTrickCount) continue;
    const int64_t ga = r - (int64_t(kTrickRows[nearest].record) - int64_t(res[nearest]));
    if (ga > 0 && ga < 0x50000000 && IsOneBE(base + uint32_t(ga) + 0x60)) {
      res[i] = uint32_t(ga);
      ++n;
    }
  }
  const auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  REXLOG_INFO("mod-menu: trick records resolved {}/{} ({} ms scan)", n, kTrickCount, ms);
  if (n * 2 < kTrickCount) return false;  // OnBoard.abin not loaded yet
  g_trick = res;
  return true;
}

uint32_t TrickAddress(uint8_t* base, size_t i) {
  std::lock_guard<std::mutex> lock(g_trick_mutex);
  if (!g_trick_done) {
    const auto now = std::chrono::steady_clock::now();
    if (now < g_trick_retry) return 0;
    g_trick_retry = now + std::chrono::seconds(5);
    g_trick_done = ResolveTricks(base);
    if (!g_trick_done) return 0;
  }
  return g_trick[i];
}

int FindTrick(uint64_t a, uint32_t size) {
  int best = -1;
  for (size_t i = 0; i < kTrickCount; ++i) {
    const uint64_t lo = kTrickRows[i].record;
    if (a >= lo && a + size <= lo + kTrickSpan && (best < 0 || lo > kTrickRows[best].record)) best = int(i);
  }
  return best;
}

}  // namespace

void SetGuestContext(PPCContext* ctx) { t_ctx = ctx; }

bool IsTrickRecord(uint64_t rpcs3_addr) {
  for (const TrickRow& t : kTrickRows) {
    if (t.record == rpcs3_addr) return true;
  }
  return false;
}

// ---- Blaze session token (chat) --------------------------------------------------------------
// The custom server's tokens are "<8 hex>_<32 hex>" (AuthUtils.GenerateToken); the game keeps the
// string it got at login. PS3 read it at a fixed heap address; here the guest heap is scanned.
namespace {
bool IsHexLower(uint8_t c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }
constexpr uint32_t kTokenLen = 8 + 1 + 32;

bool TokenAt(const uint8_t* p) {
  for (uint32_t i = 0; i < kTokenLen; ++i) {
    if (i == 8 ? p[i] != '_' : !IsHexLower(p[i])) return false;
  }
  return p[kTokenLen] == 0;
}

uint32_t ScanToken(uint8_t* base, uint32_t lo, uint32_t hi) {
  uint32_t a = lo;
  while (a < hi) {
    const host::Region reg = host::Query(base + a);
    if (!reg.valid) break;
    const uint64_t rend = reg.end - uint64_t(reinterpret_cast<uintptr_t>(base));
    const uint32_t end = uint32_t(std::min<uint64_t>(rend, hi));
    const bool readable = reg.readable;
    if (readable && end > a + 64) {
      const uint8_t* p = base + a + 8;
      const uint8_t* stop = base + end - (kTokenLen - 8) - 1;
      while (p < stop) {
        p = static_cast<const uint8_t*>(std::memchr(p, '_', size_t(stop - p)));
        if (p == nullptr) break;
        const uint8_t* s = p - 8;
        if ((s == base + a || !IsHexLower(s[-1])) && TokenAt(s)) return uint32_t(s - base);
        ++p;
      }
    }
    if (end <= a) break;
    a = end;
  }
  return 0;
}
}  // namespace

std::string FindBlazeToken(uint8_t* base) {
  static uint32_t cached = 0;
  if (cached != 0 && TokenAt(base + cached)) {
    return std::string(reinterpret_cast<const char*>(base + cached), kTokenLen);
  }
  cached = ScanToken(base, 0x40000000, 0x50000000);
  if (cached == 0) cached = ScanToken(base, 0xA0000000, 0xC0000000);
  if (cached == 0) return {};
  return std::string(reinterpret_cast<const char*>(base + cached), kTokenLen);
}

// ---- Local player (lane_d_live/camera_position.md) ------------------------------------------
// Simulation* = [0x830CFD94]; cTeleportManager* = [sim+0x108] (vtable 0x82315370);
// SkaterManager = [tm+4], eastl::vector<Actor*> [SM+0x54]..[SM+0x58]; [A+0x6E8] = player index.
constexpr uint32_t kSimulationGlobal = 0x830CFD94, kTeleportManagerVtable = 0x82315370;

uint32_t TeleportManager(uint8_t* base) {
  const uint32_t sim = Load32(base, kSimulationGlobal);
  if (sim == 0) return 0;
  const uint32_t tm = Load32(base, sim + 0x108);
  return tm != 0 && Load32(base, tm) == kTeleportManagerVtable ? tm : 0;
}

uint32_t LocalActor(uint8_t* base) {
  const uint32_t tm = TeleportManager(base);
  if (tm == 0) return 0;
  const uint32_t sm = Load32(base, tm + 4);
  if (sm == 0) return 0;
  const uint32_t b = Load32(base, sm + 0x54), e = Load32(base, sm + 0x58);
  if (b == 0 || e < b || e - b > 64 * 4) return 0;
  for (uint32_t p = b; p < e; p += 4) {
    const uint32_t a = Load32(base, p);
    if (a != 0 && Load32(base, a + 0x6E8) == 0) return a;
  }
  return 0;
}

// Actor::GetPosition (0x8258E838): PhysOut = [[A+0x710]+0x708]; transform rows at
// [PhysOut+0x14]+0x170..+0x1A0 (row 3 = position).
uint32_t LocalPlayerTransform(uint8_t* base) {
  const uint32_t a = LocalActor(base);
  if (a == 0) return 0;
  const uint32_t x = Load32(base, a + 0x710);
  if (x == 0) return 0;
  const uint32_t phys = Load32(base, x + 0x708);
  if (phys == 0) return 0;
  const uint32_t t = Load32(base, phys + 0x14);
  return t == 0 ? 0 : t + 0x170;
}

// cTeleportManager vslot 10, TeleportLocalPlayer(const Matrix44Affine*, bool, bool) (sub_82864918):
// keeps the current orientation, moves to (x,y,z); far destinations get the game's load screen.
bool TeleportLocalPlayer(uint8_t* base, float x, float y, float z) {
  if (t_ctx == nullptr) return false;
  const uint32_t tm = TeleportManager(base), xf = LocalPlayerTransform(base);
  if (tm == 0 || xf == 0) return false;
  static uint32_t mat = 0;
  if (mat == 0) mat = GuestAlloc(base, 64);
  if (mat == 0) return false;
  std::memcpy(base + mat, base + xf, 64);
  const float pos[4] = {x, y, z, 1.0f};
  for (int i = 0; i < 4; ++i) {
    uint32_t u;
    std::memcpy(&u, &pos[i], 4);
    u = __builtin_bswap32(u);
    std::memcpy(base + mat + 48 + i * 4, &u, 4);
  }
  PPCContext& ctx = *t_ctx;
  const PPCContext saved = ctx;
  ctx.r3.u64 = tm;
  ctx.r4.u64 = mat;
  ctx.r5.u64 = 0;
  ctx.r6.u64 = 0;
  sub_82864918(ctx, base);
  ctx = saved;
  REXLOG_INFO("mod-menu: teleport to ({:.1f}, {:.1f}, {:.1f})", x, y, z);
  return true;
}

// The game's own debug camera = Presentation's MANUAL CAM (what S3Native's PS3 "Debug Camera"
// turned on: its enable byte is CameraPresentation+3920 and its "spawn-in" byte the low byte of
// the state at Presentation+116). Driven the way sk83's GameDebugMenu does it: entering state 2
// pushes PauseMan state 7 (sk83: 6) and posts cMsgSetManualCamState{state} to the Presentation
// port; Presentation::ReceiveManualCamStateMsg (0x8279E9D0) then enables the camera and swaps in
// the camera streamer. Leaving with B is the game's: PlayerUI::ReceiveTeleportMsg (0x82899560)
// spawns the skater at the camera, pulls pause 7 and posts state 0.
namespace {
constexpr uint32_t kPresentationGlobal = 0x83083C38;
constexpr uint32_t kPauseManGlobal = 0x830CFE24;
constexpr uint32_t kMsgSetManualCamState = 0xBBE60F48;
}  // namespace

int ManualCamState(uint8_t* base) {
  const uint32_t pres = Load32(base, kPresentationGlobal);
  if (pres < 0x40000000u || pres >= 0xA0000000u) return -1;
  return int(Load32(base, pres + 116));
}

bool SetManualCamState(uint8_t* base, uint32_t state) {
  if (t_ctx == nullptr) return false;
  const uint32_t pres = Load32(base, kPresentationGlobal);
  const uint32_t pm = Load32(base, kPauseManGlobal);
  if (pres < 0x40000000u || pres >= 0xA0000000u || pm == 0) return false;
  const uint32_t cur = Load32(base, pres + 116);
  if (cur == state) return true;
  static uint32_t buf = 0;  // msg (20 B) + port slot (4 B)
  if (buf == 0) buf = GuestAlloc(base, 32);
  if (buf == 0) return false;
  const uint32_t msg[5] = {kMsgSetManualCamState, 0, 20, 0, state};
  for (int i = 0; i < 5; ++i) Store32(base, buf + i * 4, msg[i]);
  Store32(base, buf + 20, Load32(base, pres + 12));
  PPCContext& ctx = *t_ctx;
  const PPCContext saved = ctx;
  if (cur == 2) {
    ctx.r3.u64 = pm;
    ctx.r4.u64 = 7;
    rex_Sk8_PauseMan_Pull_QAAXW4ePauseState_2_Z_826DB530(ctx, base);
  }
  if (state == 2) {
    ctx.r3.u64 = pm;
    ctx.r4.u64 = 7;
    rex_Sk8_PauseMan_Push_QAAXW4ePauseState_2_Z_826DB498(ctx, base);
  }
  const uint32_t cs = pres + 8 + 16;
  ctx.r3.u64 = cs;
  __imp__RtlEnterCriticalSection(ctx, base);
  ctx.r3.u64 = buf;
  ctx.r4.u64 = buf + 20;
  ctx.r5.u64 = 4;
  rex_Hermes_Message_Send_QAAXUHash32_EventSys_Z_82B938D8(ctx, base);
  ctx.r3.u64 = cs;
  __imp__RtlLeaveCriticalSection(ctx, base);
  ctx = saved;
  REXLOG_INFO("mod-menu: manual (debug) camera state {} -> {}", cur, state);
  return true;
}

uint32_t PlayerPositionAddress(uint8_t* base) {
  const uint32_t t = LocalPlayerTransform(base);
  return t == 0 ? 0 : t + 0x30;
}

bool TranslateHeap(uint8_t* base, uint64_t a, uint32_t size, uint32_t* out) {
  const int v = FindRow(kVaultRows, kVaultCount, a, size);
  if (v >= 0) {
    const uint32_t x = VaultAddress(base, size_t(v));
    *out = x == 0 ? 0 : x + uint32_t(a - kVaultRows[v].lo);
    return true;
  }
  const int l = FindRow(kLangRows, kLangCount, a, size);
  if (l >= 0) {
    const uint32_t b = LangAddress(base, size_t(l));
    *out = b == 0 ? 0 : b + uint32_t(a - kLangRows[l].lo);
    return true;
  }
  const int t = FindTrick(a, size);
  if (t >= 0) {
    const uint32_t r = TrickAddress(base, size_t(t));
    *out = r == 0 ? 0 : r + uint32_t(a - kTrickRows[t].record);
    return true;
  }
  return false;
}

uint32_t LangOverride(uint8_t* base, uint32_t text_ea) {
  if (!g_lang_dirty.load(std::memory_order_relaxed) || text_ea == 0) return 0;
  const char* s = reinterpret_cast<const char*>(base + text_ea);
  for (size_t i = 0; i < kLangCount; ++i) {
    const uint32_t b = g_lang_buf[i].load(std::memory_order_relaxed);
    if (b == 0) continue;
    const char* buf = reinterpret_cast<const char*>(base + b);
    if (std::strcmp(buf, kLangRows[i].text) == 0) continue;  // unchanged
    if (std::strcmp(s, kLangRows[i].text) == 0) return b;
  }
  return 0;
}

void HeapSelfTest(uint8_t* base) {
  if (!REXCVAR_GET(skate3_mod_menu_selftest) || t_ctx == nullptr) return;
  {
    // Live objects, every run (lane_d_live / lane_e_leftovers).
    auto f32 = [&](uint32_t a) {
      const uint32_t u = Load32(base, a);
      float f;
      std::memcpy(&f, &u, 4);
      return f;
    };
    const uint32_t wi = Load32(base, 0x830CEB7C);
    REXLOG_INFO("mod-menu: selftest world '{}'", wi ? reinterpret_cast<const char*>(base + wi + 0x26C) : "?");
    const uint32_t pos = PlayerPositionAddress(base);
    if (pos) REXLOG_INFO("mod-menu: selftest player pos ({:.2f}, {:.2f}, {:.2f})", f32(pos), f32(pos + 4), f32(pos + 8));
    else REXLOG_WARN("mod-menu: selftest player pos unresolved");
    const uint32_t hud = Load32(base, 0x83083C60);
    if (hud) REXLOG_INFO("mod-menu: selftest HUD proj sx {} tx {} (expect 0.0015625 / -1)", f32(hud + 0x3070 + 0x60),
                         f32(hud + 0x3070 + 0x90));
    const uint32_t g = Load32(base, 0x83083BCC), man = g ? Load32(base, g + 16) : 0;
    if (man) {
      uint64_t p;
      std::memcpy(&p, base + man + 24, 8);
      REXLOG_INFO("mod-menu: selftest timer period {} (expect 166666)", __builtin_bswap64(p));
    }
    REXLOG_INFO("mod-menu: selftest glow ({}, {}, {}) guard {:02X}", f32(0x830D14C0), f32(0x830D14C4),
                f32(0x830D14C8), base[0x830D14D0 + 3]);
    struct Probe {
      const char* what;
      uint64_t ps3;
      char kind;  // f = f32, b = byte, i = s32, s = string
    };
    static const Probe kProbes[] = {
        {"gravity y (-9.8)", 0x347A8B294, 'f'},          {"sword ibp +0x658 (0)", 0x348296538, 'f'},
        {"sword ibp +0x668 (1)", 0x348296548, 'f'},      {"sword ibp +0x684 (-1)", 0x348296564, 'f'},
        {"sword ibp +0x6F0 (0.0975)", 0x3482965D0, 'f'}, {"sword ibp +0x730 (-0.0975)", 0x348296610, 'f'},
        {"party name 0", 0x3300853B8, 's'},             {"party mode 0", 0x330085447, 'b'},
        {"physics mode", 0x3300746DF, 'b'},              {"unlock all (0)", 0x3427E3288, 'b'},
        {"board sales", 0x330108764, 'i'},               {"world name", 0x3427F140C, 's'},
        {"glow r (1)", 0x3019A0160, 'f'},                {"flip max speed (5)", 0x330961448, 'f'},
        {"1-up time (20)", 0x33098B858, 'f'},            {"hud sx", 0x3499958C0, 'f'},
        {"fisheye distort (0.72)", 0x330935548, 'f'},    {"csm 28.8", 0x33090AEC8, 'f'},
        {"invisible hair", 0x3018E4340, 'i'},
    };
    for (const Probe& p : kProbes) {
      const uint32_t a = Translate(base, p.ps3, p.kind == 's' ? 16 : p.kind == 'b' ? 1 : 4);
      if (a == 0) {
        REXLOG_WARN("mod-menu: probe {} -> unresolved", p.what);
      } else if (p.kind == 'f') {
        REXLOG_INFO("mod-menu: probe {} -> {:08X} = {}", p.what, a, f32(a));
      } else if (p.kind == 'b') {
        REXLOG_INFO("mod-menu: probe {} -> {:08X} = {}", p.what, a, base[a]);
      } else if (p.kind == 'i') {
        REXLOG_INFO("mod-menu: probe {} -> {:08X} = {:08X}", p.what, a, Load32(base, a));
      } else {
        REXLOG_INFO("mod-menu: probe {} -> {:08X} = '{}'", p.what, a, reinterpret_cast<const char*>(base + a));
      }
    }
    static bool teleported = false;
    if (!teleported && pos) {
      teleported = true;
      TeleportLocalPlayer(base, f32(pos) + 3.0f, f32(pos + 4) + 0.5f, f32(pos + 8));
    }
  }
  static bool done = false;
  if (done) return;
  done = true;
  size_t ok = 0;
  for (size_t i = 0; i < kVaultCount; ++i) {
    if (VaultAddress(base, i) != 0) ++ok;
    else REXLOG_WARN("mod-menu: vault {} did not resolve", kVaultRows[i].what);
  }
  REXLOG_INFO("mod-menu: selftest resolved {}/{} vault rows", ok, kVaultCount);
  for (size_t i = 0; i < kTrickCount; ++i) {
    REXLOG_INFO("mod-menu: trick {} {:X} -> {:08X}", kTrickRows[i].name_str, kTrickRows[i].record,
                TrickAddress(base, i));
  }
}

}  // namespace skate3::mod_menu
