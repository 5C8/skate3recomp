// S3Native mod menu, ported from the PS3/RPCS3 tool into skate3recomp.
//
// DPad Left + R3 opens it in game. Like on PS3 it uses the game's own "controller disconnected"
// dialog: while open, the game is told pad input is disconnected (XInputGetState /
// XInputGetCapabilities thunks), and the dialog's localized text (LocalizerManager::GetPackedString,
// labels 0x1C7EA14D / 0xB667C3B4) is replaced with the menu. Navigation reads the real pad on the
// host. cvar skate3_mod_menu (settings > Mods) turns the whole thing on/off.
#pragma once

#include <filesystem>

namespace skate3::mod_menu {

// Where configs/, config.json and custom_challenges/ live (<user data>/mod_menu).
void SetUserDataRoot(const std::filesystem::path& root);

bool Enabled();

}  // namespace skate3::mod_menu
