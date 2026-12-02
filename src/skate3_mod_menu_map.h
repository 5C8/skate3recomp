// S3Native mod menu port: PS3 (RPCS3) address -> Xbox 360 guest address translation.
//
// The menu logic is a near line-for-line port of S3Native, which pokes RPCS3 memory
// at hard-coded PS3 addresses (RPCS3 host address = 0x300000000 + PS3 EA) and NOPs instructions
// in RPCS3's JIT output. Here every access goes through Translate(): a table of PS3 ranges and
// how to find the same thing on 360 (fixed address, or a base resolved at runtime). Unmapped
// addresses are skipped and logged once, so features light up as the mapping table grows
// (research notes: tools/s3native_port/).
//
// The JIT byte patches become CodePatch flags; the codegen patches in
// cmake/ApplySkate3CodegenPatches.cmake test them at the 360 instruction.
#pragma once

#include <cstdint>
#include <string>

struct PPCContext;

namespace skate3::mod_menu {

// Translate an RPCS3 address (0x3xxxxxxxx) to a 360 guest EA. 0 when unmapped (or not resolved
// yet, e.g. a heap object that does not exist in the current game state).
uint32_t Translate(uint8_t* base, uint64_t rpcs3_addr, uint32_t size);

// True when `rpcs3_addr` has a mapping entry at all (even if not resolvable right now).
bool IsMapped(uint64_t rpcs3_addr);

// Drops cached runtime bases (call on map/district change).
void InvalidateResolvedBases();

// ---- skate3_mod_menu_heap.cpp ----
// Guest context of the thread running the menu (set around Tick in the XInputGetState hook);
// needed to call the game's Attrib lookups. nullptr outside.
void SetGuestContext(PPCContext* ctx);
// Vault / language rows. Returns false when no heap row covers the address; *out = 0 when one
// does but it cannot be resolved right now.
bool TranslateHeap(uint8_t* base, uint64_t rpcs3_addr, uint32_t size, uint32_t* out);
// GetPackedString hook: guest address of a modified language string replacing `text_ea`, or 0.
uint32_t LangOverride(uint8_t* base, uint32_t text_ea);
// Local player: game teleport (guest thread only) and the position vec4 address (0 if none).
bool TeleportLocalPlayer(uint8_t* base, float x, float y, float z);
// The game's manual (debug) camera: state at Presentation+116 (-1 = no Presentation);
// SetManualCamState(2) = fly with the world paused, B spawns the skater there.
int ManualCamState(uint8_t* base);
bool SetManualCamState(uint8_t* base, uint32_t state);
uint32_t PlayerPositionAddress(uint8_t* base);
// True when `rpcs3_addr` is the start of an OnBoard.abin clip record (the trick-record table).
bool IsTrickRecord(uint64_t rpcs3_addr);
// The custom server's Blaze session token held by the game ("" when not signed in online).
std::string FindBlazeToken(uint8_t* base);
// --skate3_mod_menu_selftest: resolve and log every vault row once.
void HeapSelfTest(uint8_t* base);

}  // namespace skate3::mod_menu

// Code patches (PS3 JIT NOPs / constant changes). One byte per patch, read by generated code.
enum Skate3ModMenuCodePatch : int {
  kS3nWalkSkateOob = 0,     // WalkSkateOOBAddress1/2: skip the out-of-bounds flag stores
  kS3nBlackScreenBorder,    // BlackScreenBorderAddress: skip the border flag store
  kS3nEasyQuadTricks,       // EasyQuadTricksAddress
  kS3nTallysNoFall,         // NoFallAddress1..4
  kS3nNoAirTimer,           // NoAirTimerAddress
  kS3nNoSpeedCaps,          // NoSpeedCapsAddress
  kS3nNoHomSlowdown,        // HoMSlowdownAddress
  kS3nKushPops,             // KushPopAddress1/2
  kS3nNoReplayBlur,         // ReplayBlurAddress (0x113E -> 0x15)
  kS3nNoParkBlur,           // ParkBlurAddress (0x11E -> 0x15)
  kS3nBetterPartyPlay,      // HasCustomSkater (store 1 instead of 0)
  kS3nWalkInAir,            // WalkInAirAddress
  kS3nCodePatchCount
};

extern "C" volatile uint8_t g_skate3_mod_menu_patch[kS3nCodePatchCount];

// Value patches (tools/s3native_port/lane_a_static): PS3 constants that are image-wide shared
// constants on 360, so the menu value replaces the register right after the 360 load instead of
// poking memory. NaN = keep the game's value.
enum Skate3ModMenuValue : int {
  kS3vJumpHeight = 0,  // 19.6 (sub_82D7BA78)
  kS3vHippyHeight,     // 19.6 (sub_82D79F00)
  kS3vOllieHeight,     // -2.0 (CalcGroundJump, sub_82D8BF58)
  kS3vPlantSpeed,      // 1.92 (sub_82D4CC18)
  kS3vPedDensity,      // 1.0  (sub_826B7010)
  kS3vSkaterAlpha,     // 255  (SkaterPresentation::WriteData)
  kS3vReplayZoomMax,   // 75
  kS3vReplayZoomMin,   // 24
  kS3vMarkerDelay,     // 0 when Instant Marker Teleport is on
  kS3vValueCount
};

extern "C" volatile double g_skate3_mod_menu_value[kS3vValueCount];
