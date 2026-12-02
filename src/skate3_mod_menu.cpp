// S3Native mod menu, ported from the PS3/RPCS3 tool into skate3recomp.
// See skate3_mod_menu.h for how it is shown, skate3_mod_menu_map.h for the PS3 -> 360 addresses.
//
// The menu logic follows Program.cs / Menu.cs closely so behaviour matches the PS3 menu: same
// pages, rows, ranges and value formulas. Differences:
//  * the C# tool ran blocking loops on its own threads (Thread.Sleep, "while key held"); here
//    everything runs once per game frame from the XInputGetState thunk, on the game thread,
//    with rising-edge input and small timed tasks instead of sleeps;
//  * memory goes through Mem (RPCS3 addresses translated per access);
//  * the menu text is returned by the localizer hook instead of overwriting the dialog string.

#include "skate3_mod_menu.h"

#include "generated/skate3_init.h"
#include "skate3_demo_path.h"
#include "skate3_fov.h"
#include "skate3_mod_menu_map.h"
#include "skate3_native_scene.h"

#include <rex/cvar.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <iterator>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

#include "skate3_mod_menu_host.h"

namespace skate3 {
const std::filesystem::path& GameDataRoot();  // skate3_app_common.cpp
}

REXCVAR_DECLARE(bool, skate3_native_render_scene_freecam);

REXCVAR_DEFINE_BOOL(skate3_mod_menu, false, "Mods",
                    "S3Native mod menu: DPad Left + R3 in game opens it in the controller "
                    "dialog");
REXCVAR_DEFINE_BOOL(skate3_mod_menu_anim_all_slots, false, "Mods",
                    "Animation Replacer: also write the new clip into the record's alternate slots "
                    "that held the same clip (off = S3Native/PS3 behaviour, slot 0 only)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(skate3_mod_menu_memdump, false, "Mods",
                    "Mod menu porting aid: F10 in game writes every committed guest region "
                    "(0x40000000+) to <user data>/mod_menu/memdump_<n>.bin");

namespace skate3::mod_menu {
namespace {

using Clock = std::chrono::steady_clock;

// ============================================================================================
// Guest memory, addressed like the C# tool (RPCS3 addresses), translated per access.
// ============================================================================================

uint8_t* g_base = nullptr;

struct Mem {
  static uint8_t* At(uint64_t a, uint32_t n) {
    if (g_base == nullptr) return nullptr;
    const uint32_t ea = Translate(g_base, a, n);
    return ea == 0 ? nullptr : g_base + ea;
  }
  static void WriteBytes(uint64_t a, const std::vector<uint8_t>& b) {
    uint8_t* p = At(a, uint32_t(b.size()));
    if (p == nullptr) return;
    if (b.size() >= 16 && IsTrickRecord(a) && REXCVAR_GET(skate3_mod_menu_anim_all_slots)) {
      // Clip records are StateGraph PlayAnimation behaviours: four 24-byte name slots (+0, +0x18,
      // +0x30, +0x48); PlayAnimation::Begin (0x82BB5188) plays slot 0 unless flag bits at +0x78
      // pick slot 1-3 under a game condition. S3Native rewrote slot 0 only (the default, PS3-exact).
      // Optionally carry the new name into every slot that held the same clip as slot 0.
      constexpr size_t kSlot = 0x18;
      uint8_t old[4 * kSlot];
      std::memcpy(old, p, sizeof(old));
      std::memcpy(p, b.data(), b.size());
      for (size_t k = 1; k < 4; ++k) {
        if (std::memcmp(old + k * kSlot, old, kSlot) == 0) std::memcpy(p + k * kSlot, p, kSlot);
      }
      return;
    }
    std::memcpy(p, b.data(), b.size());
  }
  static void WriteByte(uint64_t a, uint8_t v) {
    if (uint8_t* p = At(a, 1)) *p = v;
  }
  static void WriteInt32(uint64_t a, int32_t v) {
    if (uint8_t* p = At(a, 4)) {
      const uint32_t be = __builtin_bswap32(uint32_t(v));
      std::memcpy(p, &be, 4);
    }
  }
  static void WriteFloat(uint64_t a, float v) {
    uint32_t u;
    std::memcpy(&u, &v, 4);
    WriteInt32(a, int32_t(u));
  }
  static void WriteString(uint64_t a, const std::string& s) {  // ASCII + NUL, like the C# tool
    std::vector<uint8_t> b(s.begin(), s.end());
    b.push_back(0);
    WriteBytes(a, b);
  }
  static void WriteBytesStr(uint64_t a, const char* hex);
  static uint8_t ReadByte(uint64_t a) {
    const uint8_t* p = At(a, 1);
    return p ? *p : 0;
  }
  static float ReadFloat(uint64_t a) {
    const uint8_t* p = At(a, 4);
    if (!p) return 0.0f;
    uint32_t u;
    std::memcpy(&u, p, 4);
    u = __builtin_bswap32(u);
    float f;
    std::memcpy(&f, &u, 4);
    return f;
  }
  static std::string ReadString(uint64_t a) {
    const uint8_t* p = At(a, 1);
    std::string s;
    if (!p) return s;
    for (uint32_t i = 0; i < 256; ++i) {
      const uint8_t* q = At(a + i, 1);
      if (!q || *q == 0) break;
      s.push_back(char(*q));
    }
    return s;
  }
};

std::vector<uint8_t> ParseHex(const char* hex) {
  std::vector<uint8_t> out;
  int hi = -1;
  for (const char* c = hex; *c; ++c) {
    int v = -1;
    if (*c >= '0' && *c <= '9') v = *c - '0';
    else if (*c >= 'A' && *c <= 'F') v = *c - 'A' + 10;
    else if (*c >= 'a' && *c <= 'f') v = *c - 'a' + 10;
    if (v < 0) continue;
    if (hi < 0) {
      hi = v;
    } else {
      out.push_back(uint8_t(hi * 16 + v));
      hi = -1;
    }
  }
  return out;
}

void Mem::WriteBytesStr(uint64_t a, const char* hex) { WriteBytes(a, ParseHex(hex)); }

// Online Speed. PS3 poked the low half of ExecutionMan's period in us (16666 -> 16154, ~61.9 Hz).
// 360: XBox2ExecutionMan timer period, u64 in 100 ns units at [[0x83083BCC]+16]+24
// (lane_e_leftovers; skate3recomp's precise sim timer reads the same field).
constexpr uint64_t kTimerPeriod60Hz = 166666, kTimerPeriodOnline = 161540;
void SetTimerPeriod(uint64_t period) {
  if (g_base == nullptr) return;
  auto be32 = [](uint32_t a) {
    uint32_t v;
    std::memcpy(&v, g_base + a, 4);
    return __builtin_bswap32(v);
  };
  const uint32_t g = be32(0x83083BCC);
  if (g == 0) return;
  const uint32_t man = be32(g + 16);
  if (man == 0) return;
  const uint64_t v = __builtin_bswap64(period);
  std::memcpy(g_base + man + 24, &v, 8);
}

void SetPatch(Skate3ModMenuCodePatch p, bool on) { g_skate3_mod_menu_patch[p] = on ? 1 : 0; }
void SetValue(Skate3ModMenuValue v, double value) { g_skate3_mod_menu_value[v] = value; }

// ============================================================================================
// Controller (PS3 key names kept; PS3 cross = A, circle = B, square = X, triangle = Y).
// ============================================================================================

enum Key : uint16_t {
  DPADUP = rex::input::X_INPUT_GAMEPAD_DPAD_UP,
  DPADDOWN = rex::input::X_INPUT_GAMEPAD_DPAD_DOWN,
  DPADLEFT = rex::input::X_INPUT_GAMEPAD_DPAD_LEFT,
  DPADRIGHT = rex::input::X_INPUT_GAMEPAD_DPAD_RIGHT,
  START = rex::input::X_INPUT_GAMEPAD_START,
  SELECT = rex::input::X_INPUT_GAMEPAD_BACK,
  L3 = rex::input::X_INPUT_GAMEPAD_LEFT_THUMB,
  R3 = rex::input::X_INPUT_GAMEPAD_RIGHT_THUMB,
  L1 = rex::input::X_INPUT_GAMEPAD_LEFT_SHOULDER,
  R1 = rex::input::X_INPUT_GAMEPAD_RIGHT_SHOULDER,
  CROSS = rex::input::X_INPUT_GAMEPAD_A,
  CIRCLE = rex::input::X_INPUT_GAMEPAD_B,
  SQUARE = rex::input::X_INPUT_GAMEPAD_X,
  TRIANGLE = rex::input::X_INPUT_GAMEPAD_Y,
};

uint16_t g_held = 0;
uint16_t g_pressed = 0;  // rising edges this tick

bool Held(Key k) { return (g_held & k) != 0; }
bool Pressed(Key k) { return (g_pressed & k) != 0; }

void PollPad() {
  uint16_t now = 0;
  if (rex::input::InputSystem* in = skate3::demo_path::GetUiInputSystem()) {
    rex::input::X_INPUT_GAMEPAD pad{};
    if (in->GetUiGamepadState(&pad)) now = uint16_t(pad.buttons);
  }
  g_pressed = now & ~g_held;
  g_held = now;
}

// ============================================================================================
// Tables (Values.cs)
// ============================================================================================

enum class Kind : uint8_t { kInt, kBool, kText };

struct Value {
  std::string key;
  Kind kind;
  int i = 0;
  bool b = false;
  std::string s;
};

using Dict = std::vector<Value>;

Value* Find(Dict& d, const std::string& key) {
  for (Value& v : d) {
    if (v.key == key) return &v;
  }
  return nullptr;
}

Dict MakeInts(std::initializer_list<const char*> keys) {
  Dict d;
  for (const char* k : keys) d.push_back({k, Kind::kInt});
  return d;
}

Dict g_adjustables = MakeInts({"Ollie Height", "Jump Height", "Plant Height", "Plant Speed",
                               "Hippy Height", "Torpedo Spin", "Glide Speed",
                               "Ragdoll Stiffness", "Run Speed", "Flip Speed", "Glide Turn Speed"});

Dict MakeBools(std::initializer_list<const char*> keys) {
  Dict d;
  for (const char* k : keys) d.push_back({k, Kind::kBool});
  return d;
}

Dict g_toggleables = MakeBools(
    {"Better Party Play", "Force Easy Difficulty", "No Fall Damage", "Footplant Forever",
     "No Footplant Damage", "No Air Timer", "No Peds & Traffic", "Walk in Air",
     "Walk/Skate Out Of Bounds", "Easy Quad Tricks", "Tallys No Fall", "No HoM Timer", "Fly Mode",
     "Online Speed", "No Speed Caps", "Realistic Ragdoll",
     "Enable Kush Pops", "Big Black Physics",
     "Instant Marker Teleport", "Force Normal Mode", "Invert HUD"});

Dict MakeVisuals() {
  struct V {
    const char* k;
    bool is_bool;
  };
  static const V kV[] = {
      {"No Dynamic Shadows", true}, {"Clean Replays", true},
      {"Brightness", false},        {"World Color", false},        {"Transparency", false},
      {"Score Multiplier", false},  {"Skybox Brightness", false},  {"High FPS Mode", true},
      {"No Black Screen Border", true},
      {"Field of View", false},     {"Pulsing Skater", true},      {"Skater Color", false},
      {"NPC Color", false},         {"Fog Color", false},          {"Further Replay Zoom", true},
      {"Scuffed Sky Color", false}, {"No HoM Slowdown", true},     {"Sword Board", false},
      {"Skater Brightness", false}, {"Disable Replay Blur", true},
      {"Disable Park Blur", true}};
  Dict d;
  for (const V& v : kV) d.push_back({v.k, v.is_bool ? Kind::kBool : Kind::kInt});
  return d;
}
Dict g_visuals = MakeVisuals();

Dict g_party_names = [] {
  Dict d;
  for (const char* k : {"Player 1 Name", "Player 2 Name", "Player 3 Name", "Player 4 Name"}) {
    d.push_back({k, Kind::kText, 0, false, "Default"});
  }
  return d;
}();

int& I(Dict& d, const char* k) { return Find(d, k)->i; }
bool& B(Dict& d, const char* k) { return Find(d, k)->b; }

struct Anim {
  const char* name;
  uint64_t address;         // speed float; the replaceable record is at address - 0x60
  uint64_t trick_name_addr;
  const char* tag;
  const char* bytes;        // default 16-byte record
  int speed = 0;
  int selected = 0;
};

std::vector<Anim> g_anims = {
    {"Default", 0x0, 0x0, "Flip Trick", ""},
    {"360 Flip", 0x33037CA30, 0, "Flip Trick", "3D 49 1C E2 6A 59 D3 B6 00 00 00 00 00 00 00 00"},
    {"360 Hardflip", 0x33037CD30, 0, "Flip Trick", "3D 49 1C E4 37 7A 50 47 7F 6D 46 D8 00 00 00 00"},
    {"Laser Flip", 0x33037CBB0, 0, "Flip Trick", "3D 58 49 C9 86 4C D6 3D 33 F3 5C 20 00 00 00 00"},
    {"360 Inward Heelflip", 0x33037CEB0, 0, "Flip Trick", "3D 49 1C E5 75 7C 91 EE 48 C7 86 B7 7F 6D 46 D8"},
    {"Hardflip", 0x33037C730, 0, "Flip Trick", "3D 54 F0 42 4E 5C FE 19 00 00 00 00 00 00 00 00"},
    {"Inward Heelflip", 0x33037C7F0, 0, "Flip Trick", "3D 56 10 A9 86 09 C2 7C 4E 5C FE 19 00 00 00 00"},
    {"360 Pop Shuvit", 0x33037C8B0, 0, "Flip Trick", "3D 49 1C EC 79 65 BF 3A 5D 95 57 C4 00 00 00 00"},
    {"FS 360 Pop Shuvit", 0x33037C970, 0, "Flip Trick", "3D 53 A5 83 08 09 C9 A0 96 72 BC E9 00 00 00 00"},
    {"Kickflip", 0x330385330, 0, "Flip Trick", "3D 57 9E 37 4E 5C FE 21 75 FB 36 18 00 00 00 00"},
    {"Heelflip", 0x330385630, 0, "Flip Trick", "3D 55 04 EC 4E 5C FE 21 75 FB 36 18 00 00 00 00"},
    {"Varial Kickflip", 0x33037C5B0, 0, "Flip Trick", "3D 60 A9 17 36 C1 55 E7 4E 5C FE 19 00 00 00 00"},
    {"Varial Heelflip", 0x33037C670, 0, "Flip Trick", "3D 60 A9 17 36 BE BC 9C 4E 5C FE 19 00 00 00 00"},
    {"Pop Shuvit", 0x33037C2B0, 0, "Flip Trick", "3D 5B F1 BD 58 F8 22 75 33 F3 5C 20 00 00 00 00"},
    {"FS Pop Shuvit", 0x33037C430, 0, "Flip Trick", "3D 53 A8 D9 7E 75 4E 6F 92 51 68 58 00 00 00 00"},
    {"Nollie 360 Flip", 0x33037EA70, 0, "Flip Trick", "3D 5A 85 63 06 C8 F4 1D 33 F3 5C 20 00 00 00 00"},
    {"Nollie 360 Hardflip", 0x33037ED70, 0, "Flip Trick", "3D 5A 85 63 06 FF 91 5C 6A 59 D3 B6 00 00 00 00"},
    {"Nollie Laser Flip", 0x33037EBF0, 0, "Flip Trick", "3D 5A 88 13 8A EB 02 07 7F 6D 46 D8 00 00 00 00"},
    {"Nollie 360 Inward Heel", 0x33037EEF0, 0, "Flip Trick", "3D 5A 85 63 07 2A 60 B2 44 68 0F 78 6A 59 D3 B6"},
    {"Nollie Hardflip", 0x33037E770, 0, "Flip Trick", "3D 5A 87 7B 86 08 3D E4 B0 1C 31 90 00 00 00 00"},
    {"Nollie Inward Heelflip", 0x33037E830, 0, "Flip Trick", "3D 5A 87 AE 9D 4F D3 63 49 A1 59 84 B0 1C 31 90"},
    {"Nollie 360 Pop Shuvit", 0x33037E8F0, 0, "Flip Trick", "3D 5A 85 63 08 09 C9 A0 96 72 BC E9 00 00 00 00"},
    {"Nollie FS 360 Pop Shuvit", 0x33037E9B0, 0, "Flip Trick", "3D 5A 87 41 13 C4 45 C0 8B 4D 52 18 B0 1C 31 90"},
    {"Nollie Kickflip", 0x330389430, 0, "Flip Trick", "3D 5A 87 F5 40 0F 77 B4 B1 2F A4 A6 00 00 00 00"},
    {"Nollie Heelflip", 0x330389730, 0, "Flip Trick", "3D 5A 87 7F 49 A1 59 84 B1 2F A4 A6 00 00 00 00"},
    {"Nollie Varial Kickflip", 0x33037E5F0, 0, "Flip Trick", "3D 5A 89 8F 86 A3 23 C1 40 0F 77 B4 B0 1C 31 90"},
    {"Nollie Varial Heelflip", 0x33037E6B0, 0, "Flip Trick", "3D 5A 89 8F 86 A3 23 4B 49 A1 59 84 B0 1C 31 90"},
    {"Nollie Pop Shuvit", 0x33037E2F0, 0, "Flip Trick", "3D 5A 88 B9 7E 75 4E 6F 92 51 68 58 00 00 00 00"},
    {"Nollie FS Pop Shuvit", 0x33037E470, 0, "Flip Trick", "3D 5A 87 41 7D FC AF 9F 99 97 80 D6 00 00 00 00"},
    {"Late Kickflip", 0x330345C30, 0x3406623A0, "Flip Trick", "3D 58 49 EF B1 6A 91 3A 6A 59 01 60 00 00 00 00"},
    {"Late Heelflip", 0x330345CF0, 0x34066234E, "Flip Trick", "3D 58 49 EF B1 07 D0 18 6A 59 01 60 00 00 00 00"},
    {"Late Backfoot Kickflip", 0x330345DB0, 0x340666929, "Flip Trick", "3D 58 49 EF B0 45 84 EF 5B 6B 2F BF 7A CA D9 C0"},
    {"Late Backfoot Heelflip", 0x330345E70, 0x3406668BE, "Flip Trick", "3D 58 49 EF B0 45 84 EC 48 C7 86 B7 7A CA D9 C0"},
    {"Late Shuvit", 0x330345F30, 0x3406623E4, "Flip Trick", "3D 58 49 EF B0 55 1F AC 96 62 25 A0 00 00 00 00"},
    {"Late FS Shuvit", 0x330345FF0, 0x3406622F8, "Flip Trick", "3D 58 49 EF B0 D4 63 EC 96 62 25 A0 00 00 00 00"},
    {"Dark Late Kickflip", 0x3303827B0, 0, "Flip Trick", "3D 51 96 E9 90 DD 3F 24 92 5A 34 F7 4E 5C F8 90"},
    {"Dark Late Heelflip", 0x330382930, 0, "Flip Trick", "3D 51 96 E9 90 DD 3F 24 92 57 9B AC 4E 5C F8 90"},
    {"Dark Late Shuvit", 0x330382AB0, 0, "Flip Trick", "3D 51 96 E9 90 DD 3F 24 92 52 E6 A4 96 72 B7 60"},
    {"Dark Late FS Shuvit", 0x330382C30, 0, "Flip Trick", "3D 51 96 E9 90 DD 3F 24 92 56 40 04 96 72 B7 60"},
};

Anim* FindAnim(const std::string& name) {
  for (Anim& a : g_anims) {
    if (name == a.name) return &a;
  }
  return nullptr;
}

struct Named {
  const char* name;
  const char* bytes;
};

const Named kGrabTricks[] = {
    {"Default", "00"},
    {"Superdude", "53 E3 BA 35 75 32 EB E0 4A 71 A6 EE AE FD 50 3B 00 00 00 00 00 00 00 00 53 E3 BA 35 75 32 EB E0"},
    {"Tailwalk", "10 42 1A D9 88 E4 FD 46 B1 D9 75 05 6C 81 99 86 90 CA 65 D0 00 00 00 00 10 42 1A D9 88 E4 FD 46"},
    {"Airwalk", "10 42 1A D9 88 E4 FD 46 B1 D9 55 4B 4B 72 5E 0D 3D 65 6C E0 00 00 00 00 10 42 1A D9 88 E4 FD 46"},
    {"Dog Piss", "0B 89 12 79 88 E4 FD 46 B1 D9 55 4B 49 B2 7A E7 A6 E9 C2 F0 00 00 00 00 0B 89 12 79 88 E4 FD 46"},
    {"Judo Nose Grab", "0B 89 12 79 88 E4 FD 46 B1 D9 55 4B 4A 71 61 47 A6 E9 C2 F0 00 00 00 00 0B 89 12 79 88 E4 FD 46"},
    {"Rocket Air", "8D 9E 09 8E 79 B9 73 6F 3D 5D 9C 77 4A 9B A2 C1 75 F3 AA 46 90 CA 65 D0 8D 9E 09 8E 79 B9 73 6F"},
    {"Benihanna", "0B 89 12 79 88 E4 FD 46 B1 D9 75 05 6A C1 B5 8D 75 28 37 78 00 00 00 00 0B 89 12 79 88 E4 FD 46"},
    {"Christ Air", "8D 9E 09 84 8B E6 82 53 58 8E 05 35 3C 66 19 37 A6 E9 C2 F0 00 00 00 00 8D 9E 09 84 8B E6 82 53"},
    {"No Foot Air", "53 E3 BA 35 75 32 CE BE 79 47 2D 71 AE FD 70 82 76 11 D1 60 00 00 00 00 53 E3 BA 35 75 32 CE BE"},
    {"One Foot Tail Grab", "0B 89 12 79 88 E4 FD 46 B1 D9 75 05 6B 80 9B E7 A6 E9 C2 F0 00 00 00 00 0B 89 12 79 88 E4 FD 46"},
    {"Coffin", "3D 51 0D BC 5C B7 38 A0 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 3D 51 0D BC 5C B7 38 A0"},
    {"Stale", "3B 75 74 A1 8C BA 26 FF 91 D5 BE A2 00 00 00 00 00 00 00 00 00 00 00 00 3B 75 74 A1 8C BA 26 FF"},
    {"Mute", "3B 75 74 A1 70 93 8A 18 9D C1 00 8C 00 00 00 00 00 00 00 00 00 00 00 00 3B 75 74 A1 70 93 8A 18"},
    {"Front Foot", "0B 89 12 79 88 EB 8F D7 4B 85 A0 60 79 27 5A 2F 41 C9 E4 88 00 00 00 00 0B 89 12 79 88 EB 8F D7"},
    {"Back Foot", "0B 89 12 79 88 EB 8F D7 4B 85 9F B7 40 20 99 17 A6 E9 C2 F0 00 00 00 00 0B 89 12 79 88 EB 8F D7"},
};

const Named kDarkCatches[] = {
    {"Default", "00"},
    {"360 Flip Darkcatch", "3D 49 1C E2 6A 59 D4 33 86 E4 35 D5 55 02 96 C0 00 00 00 00 00 00 00 00 3D 51 FD C8 37 BB 3E 97"},
    {"Laser Flip Darkcatch", "3D 58 49 C9 86 4C D6 3D 43 94 5A FD 8F 5B AB 40 00 00 00 00 00 00 00 00 3D 51 FD C8 37 BB 3E 97"},
    {"360 Hardflip Darkcatch", "3D 49 1C E4 37 7A 50 47 7F 70 0C 29 3E DC D2 E0 00 00 00 00 00 00 00 00 3D 51 FD C8 37 BB 3E 97"},
    {"360 Inward Darkcatch", "3D 49 1C E5 75 7C 91 EE 48 C7 86 B7 7F 70 0C 29 3E DC D2 E0 00 00 00 00 3D 49 1C E5 75 7C 91 EE"},
    {"Nollie 360 Flip Darkcatch", "3D 5A 85 63 06 C8 F4 1D 43 94 5A FD 8F 5B AB 40 00 00 00 00 00 00 00 00 3D 51 FD C8 37 BB 3E 97"},
    {"Nollie Laser Flip Darkcatch", "3D 5A 88 13 8A EB 02 07 7F 70 0C 29 3E DC D2 E0 00 00 00 00 00 00 00 00 3D 51 FD C8 37 BB 3E 97"},
    {"Nollie 360 Hardflip Darkcatch", "3D 5A 85 63 06 FF 91 5C 6A 59 D4 33 86 E4 35 D5 00 00 00 00 00 00 00 00 3D 51 FD C8 37 BB 3E 97"},
    {"Nollie 360 Inward Heel Darkcatch", "3D 5A 85 63 07 2A 60 B2 44 68 0F 78 6A 59 D4 33 86 E4 35 D5 55 02 96 C0 3D 5A 85 63 07 2A 60 B2"},
};

// Replacer rows that take a grab/bail animation: {menu label, button key, sites, defaults}.
struct GrabSlot {
  const char* label;
  const char* key;
  int value;
  std::vector<std::pair<uint64_t, const char*>> sites;  // address, default 32 bytes
};

std::vector<GrabSlot> g_grab_slots = {
    {"Bail Animation", "BailAnimation", 0,
     {{0x3303416D0, "3D 61 AC 3F 7A 06 13 38 35 9E 5C 61 8C CB 07 AF 00 00 00 00 00 00 00 00 3D 61 AC 3F 7A 06 13 38"},
      {0x330341790, "3D 61 AC 3F 7A 06 13 CA 36 63 1F 29 8C CB 07 AF 00 00 00 00 00 00 00 00 3D 61 AC 3F 7A 06 13 CA"}}},
    {"Jump (Board in Hand)", "JumpAnimation", 0,
     {{0x330342390, "8C AF E4 65 62 62 D2 9B 8F 21 63 A7 B1 2F 7F 3E 00 00 00 00 00 00 00 00 8C AF E4 65 62 62 D2 9B"},
      {0x330342510, "8C AF E4 65 62 62 D2 9A 95 83 06 B2 76 11 D1 60 00 00 00 00 00 00 00 00 8C AF E4 65 62 62 D2 9A"},
      {0x3303634D0, "72 F6 0E 4A 46 C2 26 87 53 D8 D8 D7 B1 2F 7F 63 8C BA 31 FC 00 00 00 00 72 F6 0E 4A 46 C2 26 87"}}},
    {"Manual", "ManualAnimation", 0,
     {{0x3303A5750, "3D 5E FB 14 B1 A3 C0 1D 6C 92 ED 0A 00 00 00 00 00 00 00 00 00 00 00 00 3D 5E FB 14 B1 A3 C0 1D"},
      {0x3303A5810, "71 43 A3 B7 4B 85 9E 2F 41 C9 E4 88 00 00 00 00 00 00 00 00 00 00 00 00 71 43 A3 B7 4B 85 9E 2F"},
      {0x3303A5690, "3D 5E FB 14 B1 A3 C0 1D 67 E6 B8 40 00 00 00 00 00 00 00 00 00 00 00 00 3D 5E FB 14 B1 A3 C0 1D"}}},
    {"Nose Manual", "NoseManualAnimation", 0,
     {{0x3303A5B10, "3D 5A 45 71 B1 A3 C0 1D 6C 90 64 05 00 00 00 00 00 00 00 00 00 00 00 00 3D 5A 45 71 B1 A3 C0 1D"},
      {0x3303A6650, "3D 5A 45 71 B1 A3 C0 1D 67 E6 B8 40 00 00 00 00 00 00 00 00 00 00 00 00 3D 5A 45 71 B1 A3 C0 1D"},
      {0x3303A6710, "3D 5A 45 71 B1 A3 C0 1D 6C 92 ED 0A 00 00 00 00 00 00 00 00 00 00 00 00 3D 5A 45 71 B1 A3 C0 1D"},
      {0x3303A67D0, "8D A3 40 75 8A DD DE 97 4B 85 9E 2F 41 C9 E4 88 00 00 00 00 00 00 00 00 8D A3 40 75 8A DD DE 97"}}},
    {"Running Animation", "RunningAnimation", 0,
     {{0x33039A690, "3C 46 E4 84 5C D1 2A 25 46 C3 56 62 00 00 00 00 00 00 00 00 00 00 00 00 3C 46 E4 84 5C D1 2A 25"},
      {0x33039A750, "72 F6 38 04 5C D1 2A 25 46 C3 56 62 00 00 00 00 00 00 00 00 00 00 00 00 72 F6 38 04 5C D1 2A 25"}}},
    {"Lipslide", "Lipslide", 0,
     {{0x3303449D0, "3D 50 51 1F 6A 4F 4D 33 7A CA D9 C0 00 00 00 00 00 00 00 00 00 00 00 00 3D 50 51 1F 6A 4F 4D 33"},
      {0x330344AF0, "3D 53 AA 7F 6A 4F 4D 33 7A CA D9 C0 00 00 00 00 00 00 00 00 00 00 00 00 3D 53 AA 7F 6A 4F 4D 33"}}},
    {"Boardslide", "Boardslide", 0,
     {{0x330344910, "3D 53 AA 7F 6A 4F 4B BD 37 79 F2 B0 00 00 00 00 00 00 00 00 00 00 00 00 3D 53 AA 7F 6A 4F 4B BD"},
      {0x330344850, "3D 50 51 1F 6A 4F 4B BD 37 79 F2 B0 00 00 00 00 00 00 00 00 00 00 00 00 3D 50 51 1F 6A 4F 4B BD"}}},
    {"50-50", "50-50", 0,
     {{0x330343650, "3D 54 78 82 42 DE 53 F6 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 3D 54 78 82 42 DE 53 F6"},
      {0x3303437D0, "3D 54 78 82 42 DE 53 F6 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 3D 54 78 82 42 DE 53 F6"}}},
    {"Nosegrind", "Nosegrind", 0,
     {{0x3303440D0, "3D 54 78 82 45 2F A3 26 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 3D 54 78 82 45 2F A3 26"},
      {0x330343F50, "3D 54 78 82 45 2F A3 26 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 3D 54 78 82 45 2F A3 26"}}},
    {"5-0", "5-0", 0,
     {{0x330343350, "3D 54 78 82 42 FC E3 5C 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 3D 54 78 82 42 FC E3 5C"},
      {0x3303434D0, "3D 54 78 82 42 FC E3 5C 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 3D 54 78 82 42 FC E3 5C"}}},
    {"Bluntslide", "Bluntslide", 0,
     {{0x33036D090, "3D 50 51 1F 6A 4F 4B BA 95 7C BB 70 00 00 00 00 00 00 00 00 00 00 00 00 3D 50 51 1F 6A 4F 4B BA"},
      {0x33036D150, "3D 53 AA 7F 6A 4F 4E 5B 5C 77 96 80 00 00 00 00 00 00 00 00 00 00 00 00 3D 53 AA 7F 6A 4F 4E 5B"},
      {0x33036D2D0, "3D 50 51 1F 6A 4F 4E 5B 5C 77 96 80 00 00 00 00 00 00 00 00 00 00 00 00 3D 50 51 1F 6A 4F 4E 5B"}}},
    {"Tailslide", "Tailslide", 0,
     {{0x3303446D0, "3D 53 AA 7F 6A 4F 4E 5B 5C 77 96 80 00 00 00 00 00 00 00 00 00 00 00 00 3D 53 AA 7F 6A 4F 4E 5B"},
      {0x330344790, "3D 50 51 1F 6A 4F 4E 5B 5C 77 96 80 00 00 00 00 00 00 00 00 00 00 00 00 3D 50 51 1F 6A 4F 4E 5B"}}},
};

// Replacer rows that take a flip trick record (16 bytes from g_anims).
struct FlipSlot {
  const char* label;
  const char* key;
  int value;
  uint64_t address;
  const char* default_bytes;
  const char* extra_bytes;  // written at address + 0x10 when replaced (Nollie FS underflip)
};

std::vector<FlipSlot> g_flip_slots = {
    {"No Comply Trick", "NoComplyTrick", 0, 0x33037FE50, "3D 5A 43 1B 6F EE 32 D0 B0 1C 31 90 00 00 00 00", nullptr},
    {"Pop Shuvit Underflip", "PopShuvitUnderflip", 0, 0x33037C310, "3D 5B F1 BD 58 F8 22 75 95 6F AE C4 6A 59 01 60", nullptr},
    {"FS Pop Shuvit Underflip", "FSPopShuvitUnderflip", 0, 0x33037C490, "3D 53 A8 D9 7E 75 4E 6F 92 62 B0 BB 86 4C D6 18", nullptr},
    {"Nollie Pop Shuvit Underflip", "NolliePopShuvitUnderflip", 0, 0x33037E350, "3D 5A 88 B9 7E 75 4E 6F 92 62 B0 BB 86 4C D6 18", nullptr},
    {"Nollie FS Pop Shuv Underflip", "NollieFSPopShuvitUnderflip", 0, 0x33037E4D0,
     "3D 5A 87 41 7D FC AF 9F 99 97 83 E6 44 13 84 67 00 00 00 00 00 00 00 00 3D 49 1C E2 6A 59 D4 9A",
     "00 00 00 00 00 00 00 00 3D 49 1C E2 6A 59 D3 B6"},
};
int g_late_flip_darkcatch = 0;

struct Spot {
  const char* name;
  float x, y, z;
};
const Spot kLandmarks[] = {{"Lower Rez", 684.89f, 33.67f, -343.94f}, {"Foundation", 78.64f, -24.91f, 211.42f},
                           {"Waterfront", 786.17f, -59.43f, 882.4f}, {"Old Town", 1335.67f, 31.19f, 278.97f},
                           {"The Stacks", 1287.55f, 69.82f, -66.42f}, {"Top of Urban Rez", 1323.48f, 134.31f, -803.0f},
                           {"Sunset Heights", 1181.78f, 107.78f, -677.42f}, {"Cougar Mountain", 982.12f, 261.64f, -1455.52f},
                           {"SV Peak", 1076.42f, 292.49f, -1750.42f}, {"SV Dam", 701.2f, 229.86f, -1352.8f}};
const Spot kPools[] = {{"G.E.D. High Pool", 1442.97f, 85.62f, -312.21f}, {"Think Pink Pool", 812.03f, 48.1f, -390.66f},
                       {"Community Pool", 1275.81f, 108.5f, -634.44f}, {"Do Drop-Inn Pool", 1496.0f, 106.0f, -560.1f},
                       {"Poop Deck Pool", 900.2f, -52.89f, 1325.22f}, {"Old Pool", 893.91f, 48.3f, -398.0f},
                       {"Party Pool", 1277.96f, 91.2f, -463.47f}};
const Spot kPlazas[] = {{"Library", 105.72f, -35.81f, 720.0f}, {"Matrix Plaza", 456.81f, -49.2f, 639.5f},
                        {"Plaza Du Mongo", 261.88f, -44.49f, 689.5f}, {"City Hall", 1364.9f, 32.0f, 232.68f},
                        {"Cathedral", 1173.98f, -0.8f, 555.0f}, {"G.E.D. High School", 1369.28f, 78.16f, -168.3f}};
const Spot kSkateparks[] = {{"The Boneyard", 870.05f, 41.6f, -181.92f}, {"Lighthouse Park", 1003.6f, -46.36f, 845.85f},
                            {"Monster Clubhouse", 471.04f, -39.65f, 1004.41f}, {"SV Stadium", -37.48f, 43.92f, -1972.1f},
                            {"GvR", 538.23f, -55.43f, 1152.74f}, {"Training Facility", 5.08f, 0.97f, 3001.57f},
                            {"Dueling Snakes", 992.3f, 39.89f, -81.85f}, {"Slappy's", 1682.47f, 104.88f, -535.0f},
                            {"Mega Compound", 1132.4f, 206.49f, -1165.54f}, {"Sewerside Skatepark", 953.62f, -52.15f, 615.54f}};
const Spot kSpawnPoints[] = {{"Lindley Tower", 640.85f, -18.84f, 1137.6f}, {"Big Spill", 960.01f, 95.64f, -678.78f},
                             {"Lighthouse Perch", 1003.67f, -48.44f, 882.24f}, {"End of the Spillway", 1023.23f, -44.4f, 640.79f},
                             {"Murderhorn", 738.51f, 234.7f, -1327.5f}, {"Top of the E", 971.16f, 184.91f, -894.02f},
                             {"Do the Drop Inn", 1512.46f, 115.86f, -616.3f}, {"Waterfront Walkway", 766.44f, -52.11f, 1177.52f}};
const Spot kProperties[] = {{"Monster Clubhouse", 601.79f, -54.43f, 959.95f}, {"Fun Track", 1212.48f, 207.5f, -1198.1f}};

struct SpotList {
  const char* name;
  const Spot* spots;
  size_t count;
};
const SpotList kTeleports[] = {{"Landmarks", kLandmarks, std::size(kLandmarks)},
                               {"Pools", kPools, std::size(kPools)},
                               {"Plazas", kPlazas, std::size(kPlazas)},
                               {"Skateparks", kSkateparks, std::size(kSkateparks)},
                               {"Spawn Points", kSpawnPoints, std::size(kSpawnPoints)},
                               {"Properties", kProperties, std::size(kProperties)}};

const std::pair<const char*, uint64_t> kInvisibleAssets[] = {
    {"Shoes", 0x3018E4370}, {"Hair", 0x3018E4340}, {"Pants", 0x3018E4410},
    {"Deck", 0x3018E43D0},  {"Trucks", 0x3018E43E0}, {"Wheels", 0x3018E43F0}};
const char* const kOriginalAssetBytes[] = {
    "EA 5F 1F 90 6C F3 FA 3F 2C 7F 38 17 00 02 05 AB", "ED F0 A1 56 8B B2 09 88 00 00 0C 4C 03 E3 88 17",
    "D9 2B 14 A0 37 B7 89 85 2C 7F 38 17 00 17 19 CD", "A8 41 A6 5D 5C 4D D5 93 00 00 44 E3 03 E3 88 17",
    "C6 F0 1C 93 09 7B 7F B5 00 00 48 E6 03 E3 88 17", "87 D0 FA 0E A0 36 6B 23 00 00 4A CB 03 E3 88 17"};

const char* const kRgbNames[] = {"Default", "Red", "Green", "Blue", "Pink", "Cyan", "Yellow", "White", "Black"};
const float kRgbTable[][3] = {{0, 0, 0},          {999, -999, -999}, {-999, 999, -999},
                              {-999, -999, 999},  {999, -999, 999},  {-999, 999, 999},
                              {999, 999, -999},   {999, 999, 999},   {-999, -999, -999}};

std::array<float, 3> RgbIndexToValues(std::array<float, 3> def, int i) {
  if (i >= 1 && i < 9) return {kRgbTable[i][0], kRgbTable[i][1], kRgbTable[i][2]};
  return def;
}
std::string RgbToString(int i) { return (i >= 0 && i < 9) ? kRgbNames[i] : "Default"; }

// Misc state (Values.cs statics)
int g_invisible_part = 0;
bool g_debug_camera = false, g_anim_speed_hotkey = false;

// ============================================================================================
// Files (configs etc.)
// ============================================================================================

std::filesystem::path g_dir;

std::filesystem::path Dir() { return g_dir; }

// Minimal flat JSON for S3Native configs: {"key": int|bool|"str"|{"Item1":n,"Item2":n}, ...}.
// The C# tool concatenated several objects ("}{" -> ","), so this is one flat object.
struct JsonVal {
  enum T { kNum, kBool, kStr, kPair } t = kNum;
  double n = 0;
  bool b = false;
  std::string s;
  int p1 = 0, p2 = 0;
};

bool ParseJsonFlat(const std::string& text, std::map<std::string, JsonVal>& out) {
  size_t i = 0;
  auto ws = [&] {
    while (i < text.size() && std::isspace(uint8_t(text[i]))) ++i;
  };
  auto str = [&](std::string& s) -> bool {
    if (i >= text.size() || text[i] != '"') return false;
    ++i;
    s.clear();
    while (i < text.size() && text[i] != '"') {
      if (text[i] == '\\' && i + 1 < text.size()) ++i;
      s.push_back(text[i++]);
    }
    ++i;
    return true;
  };
  auto num = [&](double& d) -> bool {
    size_t j = i;
    while (j < text.size() && (std::isdigit(uint8_t(text[j])) || text[j] == '-' || text[j] == '.' ||
                               text[j] == 'e' || text[j] == 'E' || text[j] == '+'))
      ++j;
    if (j == i) return false;
    d = std::stod(text.substr(i, j - i));
    i = j;
    return true;
  };
  ws();
  if (i >= text.size() || text[i] != '{') return false;
  ++i;
  while (true) {
    ws();
    if (i < text.size() && text[i] == '}') return true;
    std::string key;
    if (!str(key)) return false;
    ws();
    if (i >= text.size() || text[i] != ':') return false;
    ++i;
    ws();
    JsonVal v;
    if (i < text.size() && text[i] == '"') {
      v.t = JsonVal::kStr;
      str(v.s);
    } else if (text.compare(i, 4, "true") == 0) {
      v.t = JsonVal::kBool, v.b = true, i += 4;
    } else if (text.compare(i, 5, "false") == 0) {
      v.t = JsonVal::kBool, v.b = false, i += 5;
    } else if (i < text.size() && text[i] == '{') {
      v.t = JsonVal::kPair;
      ++i;
      while (true) {
        ws();
        if (i < text.size() && text[i] == '}') {
          ++i;
          break;
        }
        std::string k;
        double d = 0;
        if (!str(k)) return false;
        ws();
        ++i;  // ':'
        ws();
        if (!num(d)) return false;
        (k == "Item1" ? v.p1 : v.p2) = int(d);
        ws();
        if (i < text.size() && text[i] == ',') ++i;
      }
    } else if (!num(v.n)) {
      return false;
    }
    out[key] = v;
    ws();
    if (i < text.size() && text[i] == ',') ++i;
  }
}

std::string JsonEscape(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') o.push_back('\\');
    o.push_back(c);
  }
  return o;
}

std::string ReadFile(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

void WriteFile(const std::filesystem::path& p, const std::string& s) {
  std::error_code ec;
  std::filesystem::create_directories(p.parent_path(), ec);
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f << s;
}

std::string DefaultConfigName() {
  std::map<std::string, JsonVal> m;
  if (ParseJsonFlat(ReadFile(Dir() / "config.json"), m) && m.count("DefaultConfig")) {
    return m["DefaultConfig"].s;
  }
  return "";
}

void SetDefaultConfigName(const std::string& name) {
  WriteFile(Dir() / "config.json", "{\"DefaultConfig\":\"" + JsonEscape(name) + "\"}");
}

std::vector<std::string> ListConfigs() {
  std::vector<std::string> out;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(Dir() / "configs", ec)) {
    if (e.path().extension() == ".json") out.push_back(e.path().stem().string());
  }
  std::sort(out.begin(), out.end());
  return out;
}

// ============================================================================================
// Menu engine (Menu.cs)
// ============================================================================================

constexpr const char* kTitle = "Skate 3 Native Menu";

struct MenuEngine {
  std::string text;
  std::string selected_symbol = "<B:A> ";
  int button_index = 0;
  int menu_rows = 6;
  int scroll_offset = 0;
  std::string selected_key;
  int buttons_in_page = 0;
  std::string page_name;
  int menu_page = 0;
  int submenu = 0;
  std::string submenu_name;
  int last_scroll[32][32] = {};
  int last_index[32][32] = {};
  bool open = false;

  void Clear() {
    text = std::string(kTitle) + "^";
    buttons_in_page = 0;
  }
  void Write(const std::string& t) { text += t; }
  void WriteLine(const std::string& t) { text += "^" + t; }
  void AddButton(const std::string& label, std::string key = "") {
    if (key.empty()) key = label;
    if (buttons_in_page >= scroll_offset && buttons_in_page < menu_rows + scroll_offset) {
      text += '^';
      if (buttons_in_page == button_index) {
        text += selected_symbol;
        selected_key = key;
      }
      text += label;
    }
    ++buttons_in_page;
  }
  void ScrollDown() {
    if (button_index < buttons_in_page - 1) {
      ++button_index;
      if (button_index == menu_rows + scroll_offset) ++scroll_offset;
    } else {
      scroll_offset = 0;
      button_index = 0;
    }
  }
  void ScrollUp() {
    if (button_index != 0) {
      --button_index;
      if (button_index == scroll_offset - 1) --scroll_offset;
    } else {
      button_index = buttons_in_page - 1;
      if (buttons_in_page > menu_rows) scroll_offset = buttons_in_page - menu_rows;
    }
  }
  void ChangeMenuPage() {
    last_index[menu_page][submenu] = button_index;
    last_scroll[menu_page][submenu] = scroll_offset;
    if (menu_page == 0) {
      page_name = selected_key;
      menu_page = std::min(button_index + 1, 31);
    } else if (submenu == 0) {
      submenu_name = selected_key;
      submenu = std::min(button_index + 1, 31);
    }
    button_index = last_index[menu_page][submenu];
    scroll_offset = last_scroll[menu_page][submenu];
  }
  void ReturnToLastPage() {
    last_index[menu_page][submenu] = button_index;
    last_scroll[menu_page][submenu] = scroll_offset;
    if (submenu == 0) {
      page_name.clear();
      menu_page = 0;
    } else {
      submenu_name.clear();
      submenu = 0;
    }
    button_index = last_index[menu_page][0];
    scroll_offset = last_scroll[menu_page][0];
  }
};

MenuEngine g_menu;
std::atomic<bool> g_show{false};  // dialog forced + text replaced

// ---- Guest text buffer returned by the localizer hook ----
constexpr uint32_t kTextBufSize = 0x800;
std::atomic<uint32_t> g_text_buf{0};

void Present() {
  if (g_base == nullptr) return;
  uint32_t buf = g_text_buf.load();
  if (buf == 0) {
    if (auto* mem = REX_KERNEL_STATE()->memory()) {
      buf = mem->SystemHeapAlloc(kTextBufSize, 0x10);
      g_text_buf.store(buf);
    }
    if (buf == 0) return;
  }
  // Packed localizer strings keep 7-bit ASCII as-is; anything else would be decoded through the
  // histogram, so keep the text ASCII.
  const size_t n = std::min<size_t>(g_menu.text.size(), kTextBufSize - 1);
  uint8_t* p = g_base + buf;
  for (size_t i = 0; i < n; ++i) {
    const uint8_t c = uint8_t(g_menu.text[i]);
    p[i] = (c >= 0x20 && c < 0x80) ? c : uint8_t('?');
  }
  p[n] = 0;
}

void SetMenuOpen(bool open) {
  g_menu.open = open;
  if (open) Present();
  g_show.store(open);
}

// ============================================================================================
// Modal input (Yes/No dialogs, keyboard text input) - the C# versions blocked; these are states.
// ============================================================================================

struct Modal {
  enum Type { kNone, kDialog, kText } type = kNone;
  std::string title;
  std::vector<std::string> options;
  int saved_index = 0, saved_scroll = 0;
  std::string saved_symbol;
  std::string input;
  size_t max_len = 30;
  bool symbols = false;
  bool cursor = true;
  Clock::time_point blink;
  std::function<void(const std::string&)> done;
};
Modal g_modal;

void RenderDialog() {
  g_menu.Clear();
  g_menu.text += "^" + g_modal.title + "^";
  for (const std::string& o : g_modal.options) g_menu.AddButton(o, o);
  Present();
}

void RenderTextInput() {
  g_menu.Clear();
  g_menu.AddButton(g_modal.title + "^" + g_modal.input + (g_modal.cursor ? "_" : " "));
  Present();
}

void OpenDialog(const std::string& title, std::vector<std::string> options,
                std::function<void(const std::string&)> done) {
  g_modal = {};
  g_modal.type = Modal::kDialog;
  g_modal.title = title;
  g_modal.options = std::move(options);
  g_modal.saved_index = g_menu.button_index;
  g_modal.saved_scroll = g_menu.scroll_offset;
  g_modal.done = std::move(done);
  g_menu.button_index = 0;
  g_menu.scroll_offset = 0;
  RenderDialog();
}

void GetUserInput(const std::string& title, size_t max_len, bool symbols,
                  std::function<void(const std::string&)> done) {
  g_modal = {};
  g_modal.type = Modal::kText;
  g_modal.title = title;
  g_modal.max_len = max_len;
  g_modal.symbols = symbols;
  g_modal.saved_scroll = g_menu.scroll_offset;
  g_modal.saved_symbol = g_menu.selected_symbol;
  g_modal.done = std::move(done);
  g_modal.blink = Clock::now();
  g_menu.scroll_offset = 0;
  g_menu.selected_symbol = "";
  SetMenuOpen(true);
  RenderTextInput();
}

bool GameWindowFocused() {
#if defined(_WIN32)
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid == GetCurrentProcessId();
#else
  return true;  // host::KeyDown only sees the game window's own key events
#endif
}

// ---- Chat (T key) ---------------------------------------------------------------------------
// S3Native: GET http://<server>/sendchat?token=<Blaze token>&msg=<text>. The custom server
// (Skate3BlazeServer SendChatEndpoint) checks that the token's Blaze connection comes from the
// same IP and shows the text to everyone in the game as player-joined notices.
std::string ChatServerHost() {
  // The host the Server Address setting points downloads.skate.online.ea.com at.
  std::string spec = rex::cvar::Query<std::string>("net_host_overrides");
  for (char& c : spec) if (c == ',') c = ';';
  std::stringstream ss(spec);
  std::string pair;
  while (std::getline(ss, pair, ';')) {
    const size_t eq = pair.find('=');
    if (eq == std::string::npos) continue;
    auto trim = [](std::string t) {
      const size_t a = t.find_first_not_of(" \t"), b = t.find_last_not_of(" \t");
      return a == std::string::npos ? std::string() : t.substr(a, b - a + 1);
    };
    if (host::CaseCompare(trim(pair.substr(0, eq)).c_str(), "downloads.skate.online.ea.com") == 0) {
      return trim(pair.substr(eq + 1));
    }
  }
  return {};
}

std::string UrlEncode(const std::string& s) {
  std::string out;
  static const char kHex[] = "0123456789ABCDEF";
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(char(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 15]);
    }
  }
  return out;
}

void SendChatAsync(const std::string& token, const std::string& msg) {
  const std::string host = ChatServerHost();
  if (host.empty()) {
    REXLOG_WARN("mod-menu: chat: no server address (net_host_overrides has no downloads.skate.online.ea.com)");
    return;
  }
  std::thread([host, token, msg] {
    const std::string path = "/sendchat?token=" + UrlEncode(token) + "&msg=" + UrlEncode(msg);
    const int status = host::HttpGet(host, 80, path);
    REXLOG_INFO("mod-menu: chat sent to {} ({})", host, status >= 0 ? std::to_string(status) : "failed");
  }).detach();
}

void TickChat(uint8_t* base) {
  // T opens the chat input (on release, so the T itself is not typed into the message).
  static bool t_was = false;
  const bool t = host::KeyDown('T');
  const bool released = t_was && !t;
  t_was = t;
  if (!released || g_modal.type != Modal::kNone || g_menu.open) return;
  const std::string token = FindBlazeToken(base);
  if (token.empty()) {
    REXLOG_INFO("mod-menu: chat: no Blaze session (not in an online game)");
    return;
  }
  GetUserInput("Enter chat message:", 80, true, [token](const std::string& msg) {
    if (!msg.empty()) SendChatAsync(token, msg);
    SetMenuOpen(false);
  });
}

void FinishModal(const std::string& result) {
  auto done = std::move(g_modal.done);
  const Modal::Type t = g_modal.type;
  if (t == Modal::kDialog) {
    g_menu.button_index = g_modal.saved_index;
    g_menu.scroll_offset = g_modal.saved_scroll;
  } else if (t == Modal::kText) {
    g_menu.scroll_offset = g_modal.saved_scroll;
    g_menu.selected_symbol = g_modal.saved_symbol;
  }
  g_modal.type = Modal::kNone;
  if (done) done(result);
}

void TickModal() {
  if (g_modal.type == Modal::kDialog) {
    if (Pressed(DPADUP) || Pressed(DPADDOWN)) {
      Pressed(DPADUP) ? g_menu.ScrollUp() : g_menu.ScrollDown();
      RenderDialog();
    }
    if (Pressed(CROSS)) FinishModal(g_menu.selected_key);
    return;
  }
  // Text input
  if (Pressed(CIRCLE)) {
    FinishModal("");
    return;
  }
  bool changed = false;
#if defined(_WIN32)
  static std::array<bool, 256> prev{};
  std::array<bool, 256> now{};
  if (GameWindowFocused()) {
    for (int vk = 0; vk < 256; ++vk) now[vk] = (GetAsyncKeyState(vk) & 0x8000) != 0;
  }
  auto just = [&](int vk) { return now[vk] && !prev[vk]; };
  if (now[VK_ESCAPE]) {
    prev = now;
    FinishModal("");
    return;
  }
  if (just(VK_RETURN)) {
    prev = now;
    std::string s = g_modal.input;
    const bool blank = s.find_first_not_of(' ') == std::string::npos;
    FinishModal(blank ? "" : s);
    return;
  }
  if (just(VK_BACK) && !g_modal.input.empty()) {
    g_modal.input.pop_back();
    changed = true;
  }
  if (g_modal.input.size() < g_modal.max_len) {
    BYTE ks[256] = {};
    for (int vk = 0; vk < 256; ++vk) ks[vk] = now[vk] ? 0x80 : 0;
    if (GetKeyState(VK_CAPITAL) & 1) ks[VK_CAPITAL] |= 1;
    static const char kSymbols[] = "!-_.,'()?/\\\":;";
    for (int vk = 0x20; vk < 0xE3; ++vk) {
      const bool typable = vk == 0x20 || (vk >= 0x30 && vk <= 0x39) || (vk >= 0x41 && vk <= 0x5A) ||
                           (vk >= 0xBA && vk <= 0xC0) || (vk >= 0xDB && vk <= 0xDF) || vk == 0xE2;
      if (!typable || !just(vk)) continue;
      WCHAR buf[4] = {};
      const int r = ToUnicode(UINT(vk), MapVirtualKeyW(UINT(vk), 0), ks, buf, 4, 0);
      if (r < 1) continue;
      const wchar_t c = buf[r - 1];
      if (c >= 128) continue;
      const bool ok = std::isalnum(int(c)) || c == L' ' ||
                      (g_modal.symbols && std::strchr(kSymbols, int(c)) != nullptr);
      if (ok && g_modal.input.size() < g_modal.max_len) {
        g_modal.input.push_back(char(c));
        changed = true;
      }
    }
  }
  prev = now;
#else
  // The game window's key events (host::KeyDown), mapped with a US layout.
  static std::array<bool, 256> prev{};
  std::array<bool, 256> now{};
  for (int vk = 0; vk < 256; ++vk) now[vk] = host::KeyDown(vk);
  auto just = [&](int vk) { return now[vk] && !prev[vk]; };
  if (now[0x1B]) {  // Escape
    prev = now;
    FinishModal("");
    return;
  }
  if (just(0x0D)) {  // Enter
    prev = now;
    std::string s = g_modal.input;
    const bool blank = s.find_first_not_of(' ') == std::string::npos;
    FinishModal(blank ? "" : s);
    return;
  }
  if (Pressed(CROSS)) {  // A also accepts (no keyboard at hand: an automatic name)
    prev = now;
    FinishModal(g_modal.input.empty() ? "Config" : g_modal.input);
    return;
  }
  if (just(0x08) && !g_modal.input.empty()) {  // Backspace
    g_modal.input.pop_back();
    changed = true;
  }
  const bool shift = now[0x10] || now[0xA0] || now[0xA1];
  static const char kSymbols[] = "!-_.,'()?/\\\":;";
  // US layout: letters, digits and the punctuation keys, plain / shifted.
  auto us_char = [shift](int vk) -> char {
    if (vk == 0x20) return ' ';
    if (vk >= 0x41 && vk <= 0x5A) return char((shift != host::CapsLock()) ? vk : vk + 32);
    if (vk >= 0x30 && vk <= 0x39) return shift ? ")!@#$%^&*("[vk - 0x30] : char(vk);
    switch (vk) {
      case 0xBA: return shift ? ':' : ';';
      case 0xBB: return shift ? '+' : '=';
      case 0xBC: return shift ? '<' : ',';
      case 0xBD: return shift ? '_' : '-';
      case 0xBE: return shift ? '>' : '.';
      case 0xBF: return shift ? '?' : '/';
      case 0xC0: return shift ? '~' : '`';
      case 0xDB: return shift ? '{' : '[';
      case 0xDC: return shift ? '|' : '\\';
      case 0xDD: return shift ? '}' : ']';
      case 0xDE: return shift ? '"' : '\'';
      default: return 0;
    }
  };
  for (int vk = 0x20; vk < 0xE3 && g_modal.input.size() < g_modal.max_len; ++vk) {
    if (!just(vk)) continue;
    const char ch = us_char(vk);
    if (ch == 0) continue;
    const bool ok = std::isalnum(static_cast<unsigned char>(ch)) || ch == ' ' ||
                    (g_modal.symbols && std::strchr(kSymbols, ch) != nullptr);
    if (ok) {
      g_modal.input.push_back(ch);
      changed = true;
    }
  }
  prev = now;
#endif
  if (Clock::now() - g_modal.blink >= std::chrono::milliseconds(500)) {
    g_modal.cursor = !g_modal.cursor;
    g_modal.blink = Clock::now();
    changed = true;
  }
  if (changed) RenderTextInput();
}

// ============================================================================================
// Timed tasks (replace the C# sleeps/busy loops)
// ============================================================================================

struct Task {
  Clock::time_point not_before;
  Clock::time_point deadline;
  std::function<bool()> step;  // true = finished
};
std::vector<Task> g_tasks;

void After(int ms, std::function<bool()> step, int timeout_ms = 30000) {
  const auto now = Clock::now();
  g_tasks.push_back({now + std::chrono::milliseconds(ms),
                     now + std::chrono::milliseconds(ms + timeout_ms), std::move(step)});
}

void RunTasks() {
  const auto now = Clock::now();
  for (size_t i = 0; i < g_tasks.size();) {
    Task& t = g_tasks[i];
    if (now < t.not_before) {
      ++i;
      continue;
    }
    if (t.step() || now > t.deadline) {
      g_tasks.erase(g_tasks.begin() + i);
    } else {
      ++i;
    }
  }
}

// PS3 spawned the skater through the debug camera (enable it, write its position, set the
// spawn-in byte, fake Circle). The 360 port calls the game's own teleport instead
// (cTeleportManager::TeleportLocalPlayer, skate3_mod_menu_heap.cpp).
void TeleportPlayer(float x, float y, float z) {
  SetMenuOpen(false);
  if (!TeleportLocalPlayer(g_base, x, y, z)) REXLOG_INFO("mod-menu: teleport unavailable (no local player)");
}

// ============================================================================================
// Features (Program.cs Logic(), DPAD left/right branch)
// ============================================================================================

int ChangeFeature(int v, int lo, int hi, int dir) {
  if (dir > 0) v = v != hi ? v + 1 : lo;
  if (dir < 0) v = v != lo ? v - 1 : hi;
  return v;
}

void WriteRagdollStiffness() {
  const int v = I(g_adjustables, "Ragdoll Stiffness");
  const float f = v >= 0 ? 1.0f + v / 3.0f : 1.0f + v * 0.1f;
  Mem::WriteFloat(0x340DCFD04, f);
  Mem::WriteFloat(0x340DCFD08, f);
}

void WriteAnimSpeed(const Anim& a) {
  Mem::WriteFloat(a.address, 1.0f + float(a.speed) / 10.0f);
}

// Applies the current value of `key` (the C# code toggled/adjusted and wrote in one step; here
// Adjust() changes the value and Apply() writes, so configs reuse Apply()).
void Apply(const std::string& key) {
  auto& A = g_adjustables;
  auto& T = g_toggleables;
  auto& V = g_visuals;
  if (key == "Better Party Play") {
    SetPatch(kS3nBetterPartyPlay, B(T, "Better Party Play"));
  } else if (key == "Jump Height") {
    const int v = I(A, key.c_str());
    SetValue(kS3vJumpHeight, v == 0 ? NAN : (v >= 0 ? 19.6f + v * 60.0f : 19.6f + v * 1.5f));
  } else if (key == "Ollie Height") {
    const int v = I(A, key.c_str());
    SetValue(kS3vOllieHeight, v == 0 ? NAN : (v >= 0 ? -2 - v * 3.4f : -2 + (-v / 5.0f)));
  } else if (key == "Plant Height") {
    const int v = I(A, key.c_str());
    Mem::WriteFloat(0x340E5DEB0, v >= 0 ? 3.0f + v / 4.0f : 3.0f + v / 2.0f);
  } else if (key == "Plant Speed") {
    const int v = I(A, "Plant Speed");
    SetValue(kS3vPlantSpeed, v == 0 ? NAN : 1.91f + v * 1.7f);
  } else if (key == "Hippy Height") {
    const int v = I(A, key.c_str());
    SetValue(kS3vHippyHeight, v == 0 ? NAN : (v >= 0 ? 19.6f + v * 1.7f : 19.6f + v * 1.5f));
  } else if (key == "Torpedo Spin") {
    Mem::WriteFloat(0x340E5F618, -4.0f - (I(A, "Torpedo Spin") / 1.6f));
  } else if (key == "Glide Speed") {
    const int v = I(A, key.c_str());
    Mem::WriteFloat(0x340E5F564, 9.0f + v * 2.0f);
    Mem::WriteFloat(0x340E5F568, 4.0f + v);
  } else if (key == "Ragdoll Stiffness") {
    if (!B(T, "Realistic Ragdoll")) WriteRagdollStiffness();
  } else if (key == "Run Speed") {
    float run = 1023.5f;
    if (I(A, "Run Speed") > 0) run += 900.0f + I(A, "Run Speed") * 18.0f;
    Mem::WriteFloat(0x30184718C, run);
  } else if (key == "Flip Speed") {
    const int v = I(A, key.c_str());
    Mem::WriteByte(0x340E5CA58, v > 0 ? 0x00 : 0x01);
    Mem::WriteFloat(0x330961448, v > 0 ? -v * 2.0f : 5.0f);
  } else if (key == "Glide Turn Speed") {
    Mem::WriteFloat(0x340E5F56C, 4.0f + I(A, "Glide Turn Speed") / 1.5f);
  } else if (key == "No Fall Damage") {
    Mem::WriteFloat(0x340E5F37C, B(T, key.c_str()) ? 9999999.0f : 11.19999981f);
  } else if (key == "Footplant Forever") {
    Mem::WriteFloat(0x340E5BA7C, B(T, key.c_str()) ? 2.4f : 2.0f);
  } else if (key == "No Footplant Damage") {
    Mem::WriteFloat(0x340E5BA74, B(T, key.c_str()) ? 9999999.0f : 10.0f);
  } else if (key == "No Air Timer") {
    SetPatch(kS3nNoAirTimer, B(T, key.c_str()));
  } else if (key == "No Peds & Traffic") {
    // PS3 wrote the high word of a double 1.0; on 360 the density value is patched at its load.
    SetValue(kS3vPedDensity, B(T, key.c_str()) ? 0.0 : NAN);
  } else if (key == "Walk in Air") {
    SetPatch(kS3nWalkInAir, B(T, key.c_str()));
  } else if (key == "Walk/Skate Out Of Bounds") {
    SetPatch(kS3nWalkSkateOob, B(T, key.c_str()));
  } else if (key == "Easy Quad Tricks") {
    SetPatch(kS3nEasyQuadTricks, B(T, key.c_str()));
  } else if (key == "Tallys No Fall") {
    SetPatch(kS3nTallysNoFall, B(T, key.c_str()));
  } else if (key == "No HoM Timer") {
    Mem::WriteFloat(0x340E5F3A4, B(T, key.c_str()) ? 999999.0f : 20.0f);
  } else if (key == "Online Speed") {
    if (!B(T, key.c_str())) SetTimerPeriod(kTimerPeriod60Hz);
  } else if (key == "No Speed Caps") {
    SetPatch(kS3nNoSpeedCaps, B(T, key.c_str()));
  } else if (key == "Realistic Ragdoll") {
    if (B(T, key.c_str())) {
      Mem::WriteFloat(0x340DCFD04, 0.0f);
      Mem::WriteFloat(0x340DCFD08, 0.05f);
    } else {
      WriteRagdollStiffness();
    }
  } else if (key == "Enable Kush Pops") {
    SetPatch(kS3nKushPops, B(T, key.c_str()));
  } else if (key == "Big Black Physics") {
    const float f = B(T, key.c_str()) ? INFINITY : 0.0f;
    Mem::WriteFloat(0x340E5D418, f);
    Mem::WriteFloat(0x340E5D414, f);
    Mem::WriteByte(0x340E5F3E4, 1);
  } else if (key == "Instant Marker Teleport") {
    SetValue(kS3vMarkerDelay, B(T, key.c_str()) ? 0.0 : NAN);
  } else if (key == "Invert HUD") {
    const bool on = B(T, key.c_str());
    Mem::WriteBytesStr(0x3499958C0, on ? "BA CC CC CD" : "3A CC CC CD");
    Mem::WriteBytesStr(0x3499958F0, on ? "3F 80 00 00" : "BF 80 00 00");
    // 360: SetOrthoMatrix also keeps derived copies (view is identity): VP at proj+0x40 (row-major),
    // projT at proj+0xC0 and VPT at proj+0x100 (column-major: tx at [3]).
    if (const uint32_t proj = Translate(g_base, 0x3499958C0, 4)) {
      const float sx = on ? -0.0015625f : 0.0015625f, tx = on ? 1.0f : -1.0f;
      auto put = [](uint32_t a, float f) {
        uint32_t u;
        std::memcpy(&u, &f, 4);
        u = __builtin_bswap32(u);
        std::memcpy(g_base + a, &u, 4);
      };
      put(proj + 0x40, sx);
      put(proj + 0x40 + 0x30, tx);
      put(proj + 0xC0, sx);
      put(proj + 0xC0 + 0x0C, tx);
      put(proj + 0x100, sx);
      put(proj + 0x100 + 0x0C, tx);
    }
  } else if (key == "No Dynamic Shadows") {
    Mem::WriteFloat(0x340E62F9C, B(V, key.c_str()) ? 0.0f : 12.0f);
  } else if (key == "Clean Replays") {
    const bool on = B(V, key.c_str());
    Mem::WriteFloat(0x3018FE520, on ? 0.0f : 1.0f);
    Mem::WriteFloat(0x3018FE530, on ? 0.0f : 1.0f);
    Mem::WriteFloat(0x330935548, on ? 0.0f : 0.7200000286f);
    Mem::WriteFloat(0x330935568, on ? 0.0f : 1.0f);
    Mem::WriteByte(0x34065549B, on ? 0 : 0x53);
  } else if (key == "Brightness") {
    const int v = I(V, key.c_str());
    Mem::WriteFloat(0x340E63070, v >= 0 ? 2.5f + v : 2.5f + v * 0.25f);
  } else if (key == "World Color") {
    const auto c = RgbIndexToValues({0.05000000075f, 0.09000000358f, 0.1299999952f}, I(V, key.c_str()));
    Mem::WriteFloat(0x340E54780, c[0]);
    Mem::WriteFloat(0x340E54784, c[1]);
    Mem::WriteFloat(0x340E54788, c[2]);
  } else if (key == "Transparency") {
    const int v = I(V, key.c_str());
    SetValue(kS3vSkaterAlpha, v == 0 ? NAN : 255.0f - v * 12.75f);
  } else if (key == "Score Multiplier") {
    const int v = I(V, key.c_str());
    Mem::WriteFloat(0x340E68240, 1.0f + v);
    Mem::WriteFloat(0x340E68244, 0.5f + v / 2);  // integer division, as in the C# tool
    Mem::WriteFloat(0x340E68248, 0.25f + v / 4);
  } else if (key == "Skybox Brightness") {
    const int v = I(V, key.c_str());
    Mem::WriteFloat(0x340E55CE4, v >= 0 ? 0.35f + v / 2.0f : 0.35f - (0.35f / 10 * -v));
  } else if (key == "High FPS Mode") {
    const bool on = B(V, key.c_str());
    Mem::WriteFloat(0x340E629A4, on ? 100.0f : 7700.0f);
    Mem::WriteFloat(0x33090AEF8, on ? 0.0f : 28.79999924f);
    Mem::WriteFloat(0x33090AEC8, on ? 0.0f : 28.79999924f);
    Mem::WriteFloat(0x330935AE4, on ? 0.0f : -2.230739558E10f);
    Mem::WriteFloat(0x330935AE0, on ? 0.0f : -4.702061278E-27f);
  } else if (key == "No Black Screen Border") {
    SetPatch(kS3nBlackScreenBorder, B(V, key.c_str()));
  } else if (key == "Field of View") {
    // PS3 wrote 60 + 3v degrees to the camera; skate3recomp has its own projection FOV override.
    const int v = I(V, key.c_str());
    Skate3UpdateFieldOfViewOverride(v == 0 ? rex::cvar::Query<double>("skate3_field_of_view")
                                           : 60.0 + v * 3.0);
  } else if (key == "Pulsing Skater") {
    if (!B(V, key.c_str())) Apply("Transparency");
  } else if (key == "Skater Color") {
    const auto c = RgbIndexToValues({1, 1, 1}, I(V, key.c_str()));
    Mem::WriteFloat(0x3019A0160, c[0]);
    Mem::WriteFloat(0x3019A0164, c[1]);
    Mem::WriteFloat(0x3019A0168, c[2]);
  } else if (key == "NPC Color") {
    const auto c = RgbIndexToValues({1.5f, 1.399999976f, 1.200000048f}, I(V, key.c_str()));
    Mem::WriteFloat(0x340E53F70, c[0]);
    Mem::WriteFloat(0x340E53F74, c[1]);
    Mem::WriteFloat(0x340E53F78, c[2]);
  } else if (key == "Fog Color") {
    const auto c = RgbIndexToValues({0.0431372188f, 0.1372548938f, 0.2666667104f}, I(V, key.c_str()));
    Mem::WriteFloat(0x340E55210, c[0]);
    Mem::WriteFloat(0x340E55214, c[1]);
    Mem::WriteFloat(0x340E55218, c[2]);
  } else if (key == "Further Replay Zoom") {
    const bool on = B(V, key.c_str());
    SetValue(kS3vReplayZoomMax, on ? 999.0 : NAN);
    SetValue(kS3vReplayZoomMin, on ? -999.0 : NAN);
  } else if (key == "Scuffed Sky Color") {
    if (!B(V, "High FPS Mode")) {
      static const float kSky[8][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1},
                                       {1, 0, 1}, {0, 1, 1}, {1, 1, 0}, {2, 2, 2}};
      const int v = std::clamp(I(V, key.c_str()), 0, 7);
      Mem::WriteFloat(0x340E629A4, v == 0 ? 7700.0f : 1000.0f);
      Mem::WriteFloat(0x340E629C4, kSky[v][0]);
      Mem::WriteFloat(0x340E629C8, kSky[v][1]);
      Mem::WriteFloat(0x340E629CC, kSky[v][2]);
    }
  } else if (key == "No HoM Slowdown") {
    SetPatch(kS3nNoHomSlowdown, B(V, key.c_str()));
  } else if (key == "Sword Board") {
    const int v = I(V, key.c_str());
    if (v > 0) {
      Mem::WriteFloat(0x3482965D0, 0.5f);
      Mem::WriteFloat(0x348296610, -0.5f);
      Mem::WriteFloat(0x348296564, 2.8f);
      Mem::WriteFloat(0x348296548, float(v));
      Mem::WriteFloat(0x348296538, 3.0f + v * 3.9f);
    } else {
      Mem::WriteFloat(0x3482965D0, 0.09749686718f);
      Mem::WriteFloat(0x348296610, -0.09749691933f);
      Mem::WriteFloat(0x348296564, -1.0f);
      Mem::WriteFloat(0x348296548, 1.0f);
      Mem::WriteFloat(0x348296538, 0.0f);
    }
  } else if (key == "Skater Brightness") {
    const int v = I(V, key.c_str());
    float b = 1.2f;
    if (v > 0) b += v * 1.3f;
    else b -= (1.2f / 10) * -v;
    for (uint64_t a : {0x340E53BA4ULL, 0x340E54524ULL, 0x340E53EA4ULL, 0x340E54184ULL}) Mem::WriteFloat(a, b);
  } else if (key == "Disable Replay Blur") {
    SetPatch(kS3nNoReplayBlur, B(V, key.c_str()));
  } else if (key == "Disable Park Blur") {
    SetPatch(kS3nNoParkBlur, B(V, key.c_str()));
  }
}

const Value* FindAny(const std::string& key) {
  for (Dict* d : {&g_adjustables, &g_toggleables, &g_visuals}) {
    if (Value* v = Find(*d, key)) return v;
  }
  return nullptr;
}

// Ranges from Program.cs.
struct Range {
  const char* key;
  int lo, hi;
};
const Range kRanges[] = {
    {"Jump Height", -10, 30}, {"Ollie Height", -10, 30}, {"Plant Height", -5, 30}, {"Plant Speed", 0, 30},
    {"Hippy Height", -10, 30}, {"Torpedo Spin", 0, 30}, {"Glide Speed", 0, 30},
    {"Ragdoll Stiffness", -10, 10}, {"Run Speed", 0, 30}, {"Flip Speed", 0, 30}, {"Glide Turn Speed", 0, 30},
    {"Brightness", -10, 10}, {"World Color", 0, 8},
    {"Transparency", 0, 20}, {"Score Multiplier", 0, 30}, {"Skybox Brightness", -10, 10},
    {"Field of View", -10, 20}, {"Skater Color", 0, 8}, {"NPC Color", 0, 8},
    {"Fog Color", 0, 8}, {"Scuffed Sky Color", 0, 7}, {"Sword Board", 0, 10}, {"Skater Brightness", -10, 10}};

// DPad left/right on a row (and the per-key one-shot options).
void Adjust(const std::string& key, int dir) {
  if (Value* v = const_cast<Value*>(FindAny(key))) {
    if (v->kind == Kind::kBool) {
      v->b = !v->b;
    } else {
      for (const Range& r : kRanges) {
        if (key == r.key) v->i = ChangeFeature(v->i, r.lo, r.hi, dir);
      }
    }
    Apply(key);
    return;
  }
  if (key == "SpeedModifierHotkey") {
    g_anim_speed_hotkey = !g_anim_speed_hotkey;
    for (size_t i = 1; i < g_anims.size(); ++i) {
      if (g_anim_speed_hotkey) Mem::WriteFloat(g_anims[i].address, 1.0f);
      else WriteAnimSpeed(g_anims[i]);
    }
  } else if (key == "InvisibleParts") {
    g_invisible_part = ChangeFeature(g_invisible_part, 0, 5, dir);
  } else if (key == "DebugCamera") {
    g_debug_camera = !g_debug_camera;
  }
}

// Animation Mods > Replacer: changes the selection of `key` by dir (0 = re-apply).
void ApplyAnimReplacer(const std::string& key, int dir) {
  if (Anim* a = FindAnim(key); a != nullptr && a->address != 0) {
    a->selected = ChangeFeature(a->selected, 0, 28, dir);
    const Anim& src = a->selected == 0 ? *a : g_anims[size_t(a->selected)];
    Mem::WriteBytesStr(a->address - 0x60, src.bytes);
    if (a->trick_name_addr != 0) {
      std::string name = g_anims[size_t(a->selected)].name;
      if (key.find("Late") != std::string::npos) {
        const size_t p = name.find("Nollie");
        if (p != std::string::npos) name.replace(p, 6, "Backfoot");
        name = "Late " + name;
      }
      Mem::WriteString(a->trick_name_addr, name);
    }
    return;
  }
  if (key == "LateFlipDarkcatch") {
    g_late_flip_darkcatch = ChangeFeature(g_late_flip_darkcatch, 0, 8, dir);
    Mem::WriteBytesStr(0x330345B10, g_late_flip_darkcatch != 0
                                        ? kDarkCatches[g_late_flip_darkcatch].bytes
                                        : "3D 51 FD C8 37 BB 3E 97 49 A1 59 84 00 00 00 00 00 00 00 00 00 00 00 00 3D 51 FD C8 37 BB 3E 97");
    return;
  }
  for (FlipSlot& s : g_flip_slots) {
    if (key != s.key) continue;
    s.value = ChangeFeature(s.value, 0, 28, dir);
    if (s.value != 0) {
      Mem::WriteBytesStr(s.address, g_anims[size_t(s.value)].bytes);
      if (s.extra_bytes) Mem::WriteBytesStr(s.address + 0x10, s.extra_bytes);
    } else {
      Mem::WriteBytesStr(s.address, s.default_bytes);
    }
    return;
  }
  for (GrabSlot& s : g_grab_slots) {
    if (key != s.key) continue;
    s.value = ChangeFeature(s.value, 0, 15, dir);
    for (const auto& [addr, def] : s.sites) {
      Mem::WriteBytesStr(addr, s.value != 0 ? kGrabTricks[s.value].bytes : def);
    }
    return;
  }
}

void ApplyAnimSpeed(const std::string& key, int dir) {
  if (Anim* a = FindAnim(key); a != nullptr && a->address != 0) {
    a->speed = ChangeFeature(a->speed, -9, 10, dir);
    if (!g_anim_speed_hotkey) WriteAnimSpeed(*a);
  }
}

// ============================================================================================
// Configs (SaveConfig / LoadConfig / ResetMenuDictionary)
// ============================================================================================

void SaveConfig(const std::string& name) {
  if (name.empty()) return;
  std::string j = "{";
  bool first = true;
  auto add = [&](const std::string& k, const std::string& v) {
    if (!first) j += ",";
    first = false;
    j += "\"" + JsonEscape(k) + "\":" + v;
  };
  for (Dict* d : {&g_adjustables, &g_toggleables, &g_visuals, &g_party_names}) {
    for (const Value& v : *d) {
      if (v.kind == Kind::kInt) add(v.key, std::to_string(v.i));
      else if (v.kind == Kind::kBool) add(v.key, v.b ? "true" : "false");
      else add(v.key, "\"" + JsonEscape(v.s) + "\"");
    }
  }
  for (size_t i = 1; i < g_anims.size(); ++i) {
    add(g_anims[i].name, "{\"Item1\":" + std::to_string(g_anims[i].speed) +
                             ",\"Item2\":" + std::to_string(g_anims[i].selected) + "}");
  }
  j += "}";
  WriteFile(Dir() / "configs" / (name + ".json"), j);
}

void LoadConfig(const std::string& name) {
  std::map<std::string, JsonVal> m;
  if (!ParseJsonFlat(ReadFile(Dir() / "configs" / (name + ".json")), m)) {
    REXLOG_WARN("mod-menu: could not read config '{}'", name);
    return;
  }
  for (Dict* d : {&g_adjustables, &g_toggleables, &g_visuals, &g_party_names}) {
    for (Value& v : *d) {
      auto it = m.find(v.key);
      if (it == m.end()) continue;
      if (v.kind == Kind::kBool && it->second.t == JsonVal::kBool && v.b != it->second.b) {
        v.b = it->second.b;
        Apply(v.key);
      } else if (v.kind == Kind::kInt && it->second.t == JsonVal::kNum && v.i != int(it->second.n)) {
        v.i = int(it->second.n);
        Apply(v.key);
      } else if (v.kind == Kind::kText && it->second.t == JsonVal::kStr) {
        v.s = it->second.s;
      }
    }
  }
  for (size_t i = 1; i < g_anims.size(); ++i) {
    auto it = m.find(g_anims[i].name);
    if (it == m.end() || it->second.t != JsonVal::kPair) continue;
    Anim& a = g_anims[i];
    if (a.speed != it->second.p1 || a.selected != it->second.p2) {
      a.speed = it->second.p1;
      a.selected = it->second.p2;
      ApplyAnimReplacer(a.name, 0);
      ApplyAnimSpeed(a.name, 0);
    }
  }
}

void ResetDict(Dict& d) {
  for (Value& v : d) {
    if (v.kind == Kind::kBool) v.b = false;
    else if (v.kind == Kind::kInt) v.i = 0;
    Apply(v.key);
  }
}

// ============================================================================================
// Page rendering (Program.cs Render())
// ============================================================================================

std::string Toggle(bool b) { return b ? "On" : "Off"; }

void Render() {
  MenuEngine& m = g_menu;
  m.Clear();
  const std::string& page = m.page_name;
  const std::string& sub = m.submenu_name;
  if (page == "Adjustables") {
    for (const Value& v : g_adjustables) m.AddButton(v.key + ": " + std::to_string(v.i), v.key);
  } else if (page == "Toggleables") {
    for (const Value& v : g_toggleables) m.AddButton(v.key + ": " + Toggle(v.b), v.key);
  } else if (page == "Visual Mods") {
    for (const Value& v : g_visuals) {
      if (v.key.find("Color") != std::string::npos) m.AddButton(v.key + ": " + RgbToString(v.i), v.key);
      else if (v.kind == Kind::kBool) m.AddButton(v.key + ": " + Toggle(v.b), v.key);
      else m.AddButton(v.key + ": " + std::to_string(v.i), v.key);
    }
  } else if (page == "Animation Mods") {
    if (sub == "Replacer") {
      for (size_t i = 1; i < g_anims.size(); ++i) {
        m.AddButton(std::string(g_anims[i].name) + ": " + g_anims[size_t(g_anims[i].selected)].name,
                    g_anims[i].name);
      }
      m.AddButton(std::string("Lateflip Darkcatch: ") + kDarkCatches[g_late_flip_darkcatch].name,
                  "LateFlipDarkcatch");
      for (const FlipSlot& s : g_flip_slots) {
        m.AddButton(std::string(s.label) + ": " + g_anims[size_t(s.value)].name, s.key);
      }
      for (const GrabSlot& s : g_grab_slots) {
        m.AddButton(std::string(s.label) + ": " + kGrabTricks[s.value].name, s.key);
      }
    } else if (sub == "Speed Modifiers") {
      for (size_t i = 1; i < g_anims.size(); ++i) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%.1f", 1.0f + g_anims[i].speed / 10.0f);
        m.AddButton(std::string(g_anims[i].name) + ": " + buf, g_anims[i].name);
      }
    } else if (sub == "Settings") {
      m.AddButton("Activate Speed Modifiers With Left Stick: " + Toggle(g_anim_speed_hotkey),
                  "SpeedModifierHotkey");
    } else {
      m.AddButton("Replacer");
      m.AddButton("Speed Modifiers");
      m.AddButton("Settings");
    }
  } else if (page == "San Van Teleports") {
    bool listed = false;
    for (const SpotList& l : kTeleports) {
      if (sub == l.name) {
        for (size_t i = 0; i < l.count; ++i) m.AddButton(l.spots[i].name);
        listed = true;
      }
    }
    if (!listed) {
      for (const SpotList& l : kTeleports) m.AddButton(l.name);
    }
  } else if (page == "Save Mods") {
    m.AddButton("Get Motorized Difficulty", "MotorizedDifficulty");
    m.AddButton("Get Max Boardsales", "MaxBoardsales");
    m.AddButton(std::string("Invisible Parts: ") + kInvisibleAssets[g_invisible_part].first, "InvisibleParts");
    m.AddButton("Unlock All", "UnlockAll");
  } else if (page == "Hotkeys") {
    m.AddButton("Debug Camera (DPAD Right + Right Stick): " + Toggle(g_debug_camera), "DebugCamera");
  } else if (page == "Configs") {
    if (sub == "Config Loader") {
      const std::string def = DefaultConfigName();
      for (const std::string& c : ListConfigs()) m.AddButton(c == def ? c + " (Default)" : c);
      m.WriteLine("^<B:X> = Set As Default, <B:Y> = Delete");
    } else {
      m.AddButton("Save Config");
      m.AddButton("Config Loader");
      m.AddButton("Reset Config");
    }
  } else if (page == "Credits") {
    m.AddButton("Wispp - Coding, Mods");
    m.AddButton("The Mad Man - Mods");
    m.AddButton("Tally Mark - Mods");
    m.AddButton("tuukkas - Mods");
    m.AddButton("LAVA - Mods");
    m.AddButton("Wanted - Testing");
    m.AddButton("Join EA Skate Modding Discord Server", "JoinServer");
  } else if (page == "Party Play Names") {
    for (const Value& v : g_party_names) m.AddButton(v.key + ": " + v.s, v.key);
    m.WriteLine("^<B:X> = Reset Name To Default");
  } else {
    m.AddButton("Adjustables");
    m.AddButton("Toggleables");
    m.AddButton("Visual Mods");
    m.AddButton("Animation Mods");
    if (Mem::ReadString(0x340DB75D0) == "DIST_NewSanVan") m.AddButton("San Van Teleports");
    m.AddButton("Save Mods");
    m.AddButton("Hotkeys");
    m.AddButton("Party Play Names");
    m.AddButton("Configs");
    m.AddButton("Credits");
  }
  Present();
}

// ============================================================================================
// One-shot actions (cross on a row)
// ============================================================================================

void OnCross() {
  MenuEngine& m = g_menu;
  const int page_index = m.menu_page;
  const std::string key = m.selected_key;
  if (m.page_name == "Party Play Names") {
    GetUserInput("Enter a name:", 30, false, [key](const std::string& name) {
      if (!name.empty()) {
        if (Value* v = Find(g_party_names, key)) v->s = name;
      }
      Render();
    });
    return;
  }
  if (key == "Reset Config") {
    OpenDialog("Are you sure you want to reset all menu values to default?", {"Yes", "No"},
               [](const std::string& r) {
                 if (r == "Yes") {
                   ResetDict(g_adjustables);
                   ResetDict(g_toggleables);
                   ResetDict(g_visuals);
                 }
                 Render();
               });
    return;
  } else if (key == "MotorizedDifficulty") {
    Mem::WriteByte(0x3300746DF, 3);
    Mem::WriteByte(0x330085447, 3);
  } else if (key == "MaxBoardsales") {
    Mem::WriteInt32(0x330108764, 2146899999);
  } else if (key == "InvisibleParts") {
    const uint64_t addr = kInvisibleAssets[g_invisible_part].second;
    static const uint8_t kInvisible[8] = {0x01, 0x67, 0x8C, 0x48, 0x62, 0x13, 0x90, 0x59};
    const uint8_t* cur = Mem::At(addr, 16);
    // S3Native restored fixed default gear; keep the part the player actually had instead.
    static std::array<std::array<uint8_t, 16>, std::size(kInvisibleAssets)> saved{};
    static std::array<bool, std::size(kInvisibleAssets)> have_saved{};
    if (cur != nullptr && std::memcmp(cur, kInvisible, 8) == 0) {
      if (have_saved[g_invisible_part]) {
        Mem::WriteBytes(addr, std::vector<uint8_t>(saved[g_invisible_part].begin(), saved[g_invisible_part].end()));
      } else {
        Mem::WriteBytesStr(addr, kOriginalAssetBytes[g_invisible_part]);
      }
    } else if (cur != nullptr) {
      std::memcpy(saved[g_invisible_part].data(), cur, 16);
      have_saved[g_invisible_part] = true;
      Mem::WriteBytesStr(addr, "01 67 8C 48 62 13 90 59 01 67 8C 48 62 13 90 59");
    }
  } else if (key == "UnlockAll") {
    Mem::WriteByte(0x3427E3288, 1);
  } else if (key == "JoinServer") {
#if defined(_WIN32)
    host::OpenUrl("https://discord.gg/b46F5PQysY");
#endif
  } else if (key == "Save Config") {
    GetUserInput("Enter a descriptive name:", 30, false, [](const std::string& name) {
      SaveConfig(name);
      Render();
    });
    return;
  }

  if (m.page_name == "San Van Teleports") {
    for (const SpotList& l : kTeleports) {
      if (m.submenu_name == l.name && size_t(m.button_index) < l.count) {
        const Spot& s = l.spots[m.button_index];
        TeleportPlayer(s.x, s.y, s.z);
      }
    }
  }
  if (m.page_name == "Configs" && m.submenu_name == "Config Loader") {
    std::string name = key;
    const size_t p = name.find(" (Default)");
    if (p != std::string::npos) name.erase(p);
    LoadConfig(name);
  }

  // Page switching
  const bool submenu_page = m.page_name == "Animation Mods" || m.page_name == "San Van Teleports";
  if (page_index == 0 || submenu_page || key == "Config Loader") m.ChangeMenuPage();
  m.selected_symbol = "<B:A> ";
  if (m.page_name != "Animation Mods" && m.page_name != "Configs") {
    m.selected_symbol = "<B:B> ";
  }
  if (m.open) Render();
}

// ============================================================================================
// Background behaviours (FlyMode / PulsingSkater / PartyPlay / PartyPlayNames threads)
// ============================================================================================

Clock::time_point g_next_fly, g_next_party, g_next_names, g_pulse_t0;
int g_names_i = 0;

// Bytes readable from guest `addr` up to `end` in host memory. Guest "committed" is not enough:
// the 0x70000000 stack heap has committed guard / no-access pages (reading them crashed the F10
// dump), so ask the host too.
uint32_t HostReadable(uint32_t addr, uint32_t end) {
  uint32_t a = addr;
  while (a < end) {
    const host::Region reg = host::Query(g_base + a);
    if (!reg.valid || !reg.readable) break;
    const uint64_t region_end = reg.end - uint64_t(reinterpret_cast<uintptr_t>(g_base));
    a = uint32_t(std::min<uint64_t>(region_end, end));
  }
  return a - addr;
}

bool GuestReadable(const rex::memory::HeapAllocationInfo& info) {
  return (info.state & rex::memory::kMemoryAllocationCommit) &&
         (info.protect & rex::memory::kMemoryProtectRead);
}

// Porting aid: "S3NDUMP1" + {u32 LE base, u32 LE size, bytes} per committed guest region.
void DumpGuestMemory() {
  auto* mem = REX_KERNEL_STATE()->memory();
  if (mem == nullptr || g_base == nullptr) return;
  std::error_code ec;
  std::filesystem::create_directories(Dir(), ec);
  std::filesystem::path path;
  for (int n = 0; n < 1000; ++n) {
    path = Dir() / ("memdump_" + std::to_string(n) + ".bin");
    if (!std::filesystem::exists(path, ec)) break;
  }
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  f.write("S3NDUMP1", 8);
  uint64_t total = 0;
  for (uint64_t addr = 0x40000000; addr < 0x100000000ULL;) {
    auto* heap = mem->LookupHeap(uint32_t(addr));
    rex::memory::HeapAllocationInfo info{};
    if (heap == nullptr || !heap->QueryRegionInfo(uint32_t(addr), &info) || info.region_size == 0) {
      addr += 0x10000;
      continue;
    }
    const uint64_t end = std::min<uint64_t>(uint64_t(info.base_address) + info.region_size, 0x100000000ULL);
    if (GuestReadable(info) && end > addr) {
      const uint32_t base = uint32_t(addr), size = HostReadable(base, uint32_t(std::min<uint64_t>(end, 0xFFFFF000u)));
      if (size == 0) {
        addr = std::max<uint64_t>(end, addr + 0x1000);
        continue;
      }
      f.write(reinterpret_cast<const char*>(&base), 4);
      f.write(reinterpret_cast<const char*>(&size), 4);
      f.write(reinterpret_cast<const char*>(g_base + base), size);
      total += size;
    }
    addr = std::max<uint64_t>(end, addr + 0x1000);
  }
  // XEX image (.rdata/.data/.bss incl. the Attrib database global): the guest heap query does not
  // report it, so take whatever the host has readable in 0x82000000..0x84000000.
  for (uint32_t addr = 0x82000000; addr < 0x84000000;) {
    const uint32_t size = HostReadable(addr, 0x84000000);
    if (size == 0) {
      addr += 0x1000;
      continue;
    }
    f.write(reinterpret_cast<const char*>(&addr), 4);
    f.write(reinterpret_cast<const char*>(&size), 4);
    f.write(reinterpret_cast<const char*>(g_base + addr), size);
    total += size;
    addr += size;
  }
  REXLOG_INFO("mod-menu: wrote {} MB of guest memory to {}", total >> 20, path.string());
}

void TickBackground() {
  const auto now = Clock::now();

  // Sword Board: the game rebuilds the skater's inverse-bind poses on board/outfit change and map
  // load, so keep re-applying while it is on (360; PS3 wrote it once).
  static Clock::time_point next_sword;
  if (now >= next_sword) {
    next_sword = now + std::chrono::seconds(1);
    if (I(g_visuals, "Sword Board") > 0) Apply("Sword Board");
  }

  // FlyMode thread (200 ms)
  static bool fly_was = false;
  const bool fly = B(g_toggleables, "Fly Mode");
  if (fly && now >= g_next_fly) {
    Mem::WriteFloat(0x347A8B294, Held(L3) ? -11.0f : Held(R3) ? 11.0f : -1.0f);
    g_next_fly = now + std::chrono::milliseconds(200);
  }
  if (fly_was && !fly) Mem::WriteFloat(0x347A8B294, -9.8f);
  fly_was = fly;

  // PulsingSkater thread: 255 -> 80 -> 255 at ~3 ms per step with 250 ms holds (~1.55 s cycle).
  static bool pulse_was = false;
  const bool pulse = B(g_visuals, "Pulsing Skater");
  if (pulse) {
    if (!pulse_was) g_pulse_t0 = now;
    const double t = std::fmod(std::chrono::duration<double>(now - g_pulse_t0).count(), 1.55);
    double v;
    if (t < 0.525) v = 255.0 - t / 0.525 * 175.0;
    else if (t < 0.775) v = 80.0;
    else if (t < 1.3) v = 80.0 + (t - 0.775) / 0.525 * 175.0;
    else v = 255.0;
    SetValue(kS3vSkaterAlpha, v);
  }
  pulse_was = pulse;

  // PartyPlayNames thread
  if (Mem::ReadByte(0x3018DE55B) == 2 && now >= g_next_names) {
    if (B(g_toggleables, "Force Easy Difficulty")) {
      for (uint64_t a : {0x330085447ULL, 0x3300854EFULL, 0x330085597ULL, 0x33008563FULL}) Mem::WriteByte(a, 0);
    }
    std::string name = g_party_names[size_t(g_names_i)].s;
    if (name == "Default") name = "Player " + std::to_string(g_names_i + 1);
    Mem::WriteString(0x3300853B8 + 0xA8 * uint64_t(g_names_i), name);
    g_names_i = (g_names_i + 1) % 4;
    g_next_names = now + std::chrono::milliseconds(250);
  }

  // PartyPlay thread (250 ms)
  if (now >= g_next_party) {
    g_next_party = now + std::chrono::milliseconds(250);
    if (B(g_toggleables, "Online Speed")) SetTimerPeriod(kTimerPeriodOnline);
    if (B(g_toggleables, "Force Normal Mode")) {
      Mem::WriteByte(0x330085447, 1);
      Mem::WriteByte(0x3300854EF, 1);
    }
  }
}

// ============================================================================================
// Tick (Logic())
// ============================================================================================

bool g_loaded_default = false;

void TickMenu() {
  MenuEngine& m = g_menu;

  // Open/close: DPad Left + R3
  if (Held(DPADLEFT) && Held(R3) && (Pressed(DPADLEFT) || Pressed(R3))) {
    Render();
    SetMenuOpen(!m.open);
    if (m.open) {
      // "Remove X button bug in party play"
      Mem::WriteByte(0x3300FBE63, 0);
    }
    return;
  }
  if (!m.open) {
    // Debug camera hotkey: the game's own manual (debug) camera, as on PS3 (enable + spawn-in
    // state 2). B leaves it and spawns the skater at the camera (the game's handling); the chord
    // again leaves without moving the skater.
    static bool dbg_chord_was = false;
    const bool dbg_chord = g_debug_camera && Held(R3) && Held(DPADRIGHT);
    if (dbg_chord && !dbg_chord_was) {
      SetManualCamState(g_base, ManualCamState(g_base) == 2 ? 0u : 2u);
    }
    dbg_chord_was = dbg_chord;
    // Animation speed modifiers held on L3
    static bool l3_speed = false;
    if (g_anim_speed_hotkey && Held(L3) && !l3_speed) {
      for (size_t i = 1; i < g_anims.size(); ++i) WriteAnimSpeed(g_anims[i]);
      l3_speed = true;
    } else if (l3_speed && !Held(L3)) {
      for (size_t i = 1; i < g_anims.size(); ++i) Mem::WriteFloat(g_anims[i].address, 1.0f);
      l3_speed = false;
    }
    return;
  }

  if (g_modal.type != Modal::kNone) {
    TickModal();
    return;
  }

  if (Pressed(DPADUP) || Pressed(DPADDOWN)) {
    Pressed(DPADUP) ? m.ScrollUp() : m.ScrollDown();
    Render();
  }

  if (Pressed(CROSS)) {
    OnCross();
    return;
  }

  if (m.page_name == "Configs" && m.submenu_name == "Config Loader") {
    std::string name = m.selected_key;
    const size_t p = name.find(" (Default)");
    const bool is_default = p != std::string::npos;
    if (is_default) name.erase(p);
    if (Pressed(TRIANGLE) && !name.empty()) {
      OpenDialog("Are you sure you want to delete this config?", {"Yes", "No"}, [name](const std::string& r) {
        if (r == "Yes") {
          std::error_code ec;
          std::filesystem::remove(Dir() / "configs" / (name + ".json"), ec);
        }
        Render();
      });
      return;
    }
    if (Pressed(SQUARE) && !name.empty()) {
      SetDefaultConfigName(is_default ? "" : name);
      Render();
    }
  } else if (m.page_name == "Party Play Names" && Pressed(SQUARE)) {
    if (Value* v = Find(g_party_names, m.selected_key)) v->s = "Default";
    Render();
  }

  if (Pressed(CIRCLE)) {
    if (m.menu_page != 0) m.ReturnToLastPage();
    else SetMenuOpen(false);
    m.selected_symbol = "<B:A> ";
    Render();
    return;
  }

  const int dir = Pressed(DPADRIGHT) ? 1 : Pressed(DPADLEFT) ? -1 : 0;
  if (dir != 0) {
    Adjust(m.selected_key, dir);
    if (m.page_name == "Animation Mods") {
      if (m.submenu_name == "Replacer") ApplyAnimReplacer(m.selected_key, dir);
      else if (m.submenu_name == "Speed Modifiers") ApplyAnimSpeed(m.selected_key, dir);
    }
    Render();
  }
}

std::mutex g_tick_mutex;
Clock::time_point g_last_tick;

void Tick(uint8_t* base) {
  if (!REXCVAR_GET(skate3_mod_menu)) {
    if (g_show.load()) SetMenuOpen(false);
    return;
  }
  std::unique_lock<std::mutex> lock(g_tick_mutex, std::try_to_lock);
  if (!lock.owns_lock()) return;
  const auto now = Clock::now();
  if (now - g_last_tick < std::chrono::milliseconds(8)) return;  // several pads polled per frame
  g_last_tick = now;
  g_base = base;
  if (!g_loaded_default) {
    g_loaded_default = true;
    std::error_code ec;
    std::filesystem::create_directories(Dir() / "configs", ec);
    const std::string def = DefaultConfigName();
    if (!def.empty()) {
      REXLOG_INFO("mod-menu: loading default config '{}'", def);
      LoadConfig(def);
    }
  }
  PollPad();
  if (REXCVAR_GET(skate3_mod_menu_memdump)) {
    static bool f10_was = false;
    const bool f10 = host::KeyDown(0x79);  // F10
    if (f10 && !f10_was) DumpGuestMemory();
    f10_was = f10;
    // Scripted runs: create <user data>/mod_menu/dump.request to take a dump without F10.
    static Clock::time_point next_req_check;
    if (now >= next_req_check) {
      next_req_check = now + std::chrono::seconds(1);
      std::error_code ec;
      if (std::filesystem::remove(Dir() / "selftest.request", ec)) HeapSelfTest(base);
      if (std::filesystem::exists(Dir() / "token.request", ec)) {
        std::filesystem::remove(Dir() / "token.request", ec);
        const std::string tok = FindBlazeToken(base);
        REXLOG_INFO("mod-menu: token probe: {}", tok.empty() ? "none" : tok.substr(0, 4) + "..." + " (" + std::to_string(tok.size()) + " chars)");
      }
      if (std::filesystem::remove(Dir() / "dump.request", ec)) {
        HeapSelfTest(base);
        DumpGuestMemory();
      }
    }
  }
  TickChat(base);
  TickMenu();
  RunTasks();
  TickBackground();
}

}  // namespace

void SetUserDataRoot(const std::filesystem::path& root) { g_dir = root / "mod_menu"; }

bool Enabled() { return REXCVAR_GET(skate3_mod_menu); }

}  // namespace skate3::mod_menu

// ============================================================================================
// Guest hooks
// ============================================================================================

namespace {
constexpr uint32_t kErrorDeviceNotConnected = 0x48F;
constexpr uint32_t kLabelControllerDisconnected = 0x1C7EA14D;  // "An Xbox 360 controller has been disconnected..."
constexpr uint32_t kLabelControllerDisconnected2 = 0xB667C3B4;  // "The Controller has been disconnected..."
}  // namespace

// XInputGetState(user, state): drive the menu once per frame; while it is open the game sees
// every pad disconnected, which brings up its controller dialog (like the PS3 flag did).
extern "C" REX_FUNC(rex_XInputGetState_82EE22C0) {
  skate3::mod_menu::SetGuestContext(&ctx);
  skate3::mod_menu::Tick(base);
  skate3::mod_menu::SetGuestContext(nullptr);
  if (skate3::mod_menu::g_show.load(std::memory_order_relaxed)) {
    ctx.r3.u64 = kErrorDeviceNotConnected;
    return;
  }
  __imp__rex_XInputGetState_82EE22C0(ctx, base);
}

// XInputGetCapabilities(user, flags, caps)
extern "C" REX_FUNC(sub_82EE22B8) {
  if (skate3::mod_menu::g_show.load(std::memory_order_relaxed)) {
    ctx.r3.u64 = kErrorDeviceNotConnected;
    return;
  }
  __imp__sub_82EE22B8(ctx, base);
}

// LocalizerManager::GetPackedString(hash, int*): the controller dialog's text becomes the menu.
extern "C" REX_FUNC(rex_EA_Localizer_LocalizerManager_GetPackedString_SAPADIAAH_N_Z_8290C1C0) {
  const uint32_t hash = ctx.r3.u32;
  __imp__rex_EA_Localizer_LocalizerManager_GetPackedString_SAPADIAAH_N_Z_8290C1C0(ctx, base);
  // Language strings S3Native edited in place (trick labels, replay "Show").
  if (const uint32_t o = skate3::mod_menu::LangOverride(base, ctx.r3.u32)) ctx.r3.u64 = o;
  if (!skate3::mod_menu::g_show.load(std::memory_order_relaxed)) return;
  bool dialog = hash == kLabelControllerDisconnected || hash == kLabelControllerDisconnected2;
  if (!dialog && ctx.r3.u32 != 0) {
    // Also recognise the text itself (packed strings keep ASCII as-is), in case the label differs.
    const char* s = reinterpret_cast<const char*>(base + ctx.r3.u32);
    dialog = std::strncmp(s, "An Xbox 360 controller has been disconnected", 44) == 0 ||
             std::strncmp(s, "The Controller has been disconnected", 36) == 0;
  }
  if (!dialog) return;
  static std::atomic<uint32_t> logged{0};
  if (logged.exchange(hash) != hash) REXLOG_INFO("mod-menu: controller dialog text label 0x{:08X}", hash);
  if (const uint32_t buf = skate3::mod_menu::g_text_buf.load()) ctx.r3.u64 = buf;
}
