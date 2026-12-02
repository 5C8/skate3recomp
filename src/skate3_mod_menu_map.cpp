// S3Native mod menu port: PS3 -> 360 address table. See skate3_mod_menu_map.h.
//
// Entries come from the research in tools/s3native_port/ (lane_a_static: EBOOT data,
// lane_b_code: JIT patches, lane_c_heap: heap objects). Each entry needs evidence there.

#include "skate3_mod_menu_map.h"

#include "skate3_deck_shadow.h"

#include <rex/logging.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

extern "C" volatile uint8_t g_skate3_mod_menu_patch[kS3nCodePatchCount] = {};
extern "C" volatile double g_skate3_mod_menu_value[kS3vValueCount] = {
    NAN, NAN, NAN, NAN, NAN, NAN, NAN, NAN, NAN};
static_assert(kS3vValueCount == 9, "update the NaN initialiser");

namespace skate3::mod_menu {
namespace {

// How the 360 address of a PS3 range is found.
enum class Via : uint8_t {
  kFixed,  // static .data/.rdata: 360 = x360 + (ps3 - ps3_lo)
  kBase,   // runtime base: 360 = Resolve(base) + x360 + (ps3 - ps3_lo)
};

// Runtime bases (heap objects / loaded data found after load).
enum class Base : uint8_t {
  kNone = 0,
  kHudCamera,  // HUD ortho ViewCamera: [0x83083C60] + 0x3070 (lane_d_live/render_hud_audio.md)
  kWorldInfo,  // [0x830CEB7C]: world info object, current world name at +0x26C (camera_position.md)
  kPlayerPos,  // local player position vec4
  kPartyPlayers,     // [0x83067068]: party player records (lane_d_live/game_state.md)
  kUserSettings,     // [0x8306707C]: user settings (physics mode u32 at +0xB4)
  kUnlockables,      // [0x83067074]: UnlockablesBackEnd (unlock-all byte at +0x24)
  kBoardSales,       // [[[0x830CFD94]+0xE0]+0x48]: board sales counters (+4..+0x10)
  kGravity,          // main physics stasis: gravity vec at +0x90 (lane_d_live/skater_physics.md)
  kSkaterIbp,        // local skater's inverse-bind-pose buffer [SkaterPresEntity+832]
  kCount
};

struct Range {
  uint64_t ps3_lo;  // RPCS3 address, inclusive
  uint64_t ps3_hi;  // exclusive
  Via via;
  Base base;
  uint32_t x360;    // fixed address, or offset from the resolved base
  const char* what;
};

// ---- The table ------------------------------------------------------------
// Ranges may cover a single value or a whole block with the same layout on both platforms.
constexpr Range kRanges[] = {
    // lane_a_static (EBOOT data -> 360 .rdata/.data/.bss)
    {0x30184718C, 0x301847190, Via::kFixed, Base::kNone, 0x82174EDC,
     "Run Speed: AnimCommandSystem::Fetch scale 1023.5 (only user)"},
    {0x3018FE520, 0x3018FE524, Via::kFixed, Base::kNone, 0x830B8580, "Clean Replays matrix +0x10"},
    {0x3018FE530, 0x3018FE534, Via::kFixed, Base::kNone, 0x830B8590, "Clean Replays matrix +0x20"},
    {0x3018DE558, 0x3018DE5B8, Via::kFixed, Base::kNone, 0x830B7AE8,
     "game/session global: mode u32 at +0 (2 = party play), load-location record at +0x18"},
    // HUD projection (row-major Mat44, PS3 0x499958C0 = sx) = ViewCamera proj at cam+0x60.
    {0x3499958C0, 0x349995900, Via::kBase, Base::kHudCamera, 0x60,
     "HUD ortho ViewCamera projection (SetOrthoMatrix 0x82803620)"},
    {0x3019A0160, 0x3019A016C, Via::kFixed, Base::kNone, 0x830D14C0,
     "skater glow RGB: local static (1,1,1,1) of sub_82C282C8 (PS3 func_00AEB6B0), lane_e_leftovers"},
    {0x3427F140C, 0x3427F150C, Via::kBase, Base::kWorldInfo, 0x26C,
     "current world name (DIST_*), 256-byte buffer, zeroed by sub_826DD1B8"},
    {0x3302057E0, 0x3302057EC, Via::kBase, Base::kPlayerPos, 0,
     "local player position xyz (Actor::GetPosition 0x8258E838 chain)"},
    // Party play: 4 records of 0xA8 (name char[32] at +0, physics mode low byte at +0x8F).
    {0x3300853B8, 0x330085658, Via::kBase, Base::kPartyPlayers, 0x20, "party player records"},
    {0x3300746DF, 0x3300746E0, Via::kBase, Base::kUserSettings, 0xB7, "physics mode (3 = motorized), low byte"},
    {0x3427E3288, 0x3427E3289, Via::kBase, Base::kUnlockables, 0x24, "unlock-all flag"},
    {0x330108764, 0x330108768, Via::kBase, Base::kBoardSales, 4, "board sales counter"},
    {0x347A8B294, 0x347A8B298, Via::kBase, Base::kGravity, 0x94, "gravity y (-9.8), Fly Mode"},
    // Sword Board: PS3 0x48296538/548/564/5D0/610 = ibp +0x658/668/684/6F0/730 (bones 25-28).
    {0x348295EE0, 0x348296740, Via::kBase, Base::kSkaterIbp, 0, "local skater inverse-bind poses"},
    {0x3018E4340, 0x3018E4420, Via::kFixed, Base::kNone, 0x830A0340,
     "equipped-asset records (16 B each: hair +0, shoes +0x30, deck +0x90, trucks +0xA0, wheels +0xB0, "
     "pants +0xD0); empty slot = 01678C4862139059 x2 (360 dump: same layout, hair/wheels/pants bytes equal)"},
};

using Resolver = uint32_t (*)(uint8_t* base);
uint32_t Be32(uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, base + a, 4);
  return __builtin_bswap32(v);
}

uint32_t ResolveWorldInfo(uint8_t* base) { return Be32(base, 0x830CEB7C); }
uint32_t ResolvePartyPlayers(uint8_t* base) { return Be32(base, 0x83067068); }
uint32_t ResolveUserSettings(uint8_t* base) { return Be32(base, 0x8306707C); }
uint32_t ResolveUnlockables(uint8_t* base) { return Be32(base, 0x83067074); }
// w = [[0x830CFD94]+0xBC] (Sk8::Physics::World, vtable 0x823104E8); stasis = [[w+0x24]];
// gravity (0,-9.8,0) at stasis+0x90, timestep 1/60 at +0xA0 as a sanity check.
uint32_t ResolveGravity(uint8_t* base) {
  const uint32_t sim = Be32(base, 0x830CFD94);
  const uint32_t w = sim ? Be32(base, sim + 0xBC) : 0;
  if (w == 0 || Be32(base, w) != 0x823104E8) return 0;
  const uint32_t sm = Be32(base, w + 0x24);
  const uint32_t stasis = sm ? Be32(base, sm) : 0;
  if (stasis == 0) return 0;
  const uint32_t dt = Be32(base, stasis + 0xA0);
  float f;
  std::memcpy(&f, &dt, 4);
  return (f > 0.016f && f < 0.0170f) ? stasis : 0;
}

uint32_t ResolveSkaterIbp(uint8_t* base) {
  skate3::deck_shadow::PlayerPose pose;
  if (!skate3::deck_shadow::GetPlayerPose(base, pose) || pose.entity == 0) return 0;
  return Be32(base, pose.entity + 832);
}

uint32_t ResolveBoardSales(uint8_t* base) {
  const uint32_t sim = Be32(base, 0x830CFD94);
  const uint32_t a = sim ? Be32(base, sim + 0xE0) : 0;
  return a ? Be32(base, a + 0x48) : 0;
}

uint32_t ResolveHudCamera(uint8_t* base) {
  const uint32_t g = Be32(base, 0x83083C60);
  return g == 0 ? 0 : g + 0x3070;
}

constexpr std::array<Resolver, size_t(Base::kCount)> kResolvers = {{
    nullptr,           // kNone
    ResolveHudCamera,  // kHudCamera
    ResolveWorldInfo,  // kWorldInfo
    PlayerPositionAddress,  // kPlayerPos
    ResolvePartyPlayers,    // kPartyPlayers
    ResolveUserSettings,    // kUserSettings
    ResolveUnlockables,     // kUnlockables
    ResolveBoardSales,      // kBoardSales
    ResolveGravity,         // kGravity
    ResolveSkaterIbp,       // kSkaterIbp
}};

std::array<std::atomic<uint32_t>, size_t(Base::kCount)> g_bases{};

const Range* Find(uint64_t a) {
  for (const Range& r : kRanges) {
    if (r.what != nullptr && a >= r.ps3_lo && a < r.ps3_hi) return &r;
  }
  return nullptr;
}

}  // namespace

bool IsMapped(uint64_t rpcs3_addr) { return Find(rpcs3_addr) != nullptr; }

void InvalidateResolvedBases() {
  for (auto& b : g_bases) b.store(0, std::memory_order_relaxed);
}

uint32_t Translate(uint8_t* base, uint64_t rpcs3_addr, uint32_t size) {
  const Range* r = Find(rpcs3_addr);
  if (r == nullptr || rpcs3_addr + size > r->ps3_hi) {
    uint32_t heap = 0;
    if (TranslateHeap(base, rpcs3_addr, size, &heap)) return heap;
    // Log each unmapped address once (the menu keeps working; the feature just does nothing).
    static std::mutex m;
    static std::array<uint64_t, 512> seen{};
    static size_t n = 0;
    std::lock_guard<std::mutex> lock(m);
    for (size_t i = 0; i < n; ++i) {
      if (seen[i] == rpcs3_addr) return 0;
    }
    if (n < seen.size()) seen[n++] = rpcs3_addr;
    REXLOG_INFO("mod-menu: PS3 address 0x{:X} has no 360 mapping yet", rpcs3_addr);
    return 0;
  }
  const uint32_t delta = uint32_t(rpcs3_addr - r->ps3_lo);
  if (r->via == Via::kFixed) return r->x360 + delta;
  const size_t bi = size_t(r->base);
  // Resolved on every access: each resolver is a few loads, and objects come and go.
  const uint32_t b = kResolvers[bi] != nullptr ? kResolvers[bi](base) : 0;
  return b == 0 ? 0 : b + r->x360 + delta;
}

}  // namespace skate3::mod_menu
