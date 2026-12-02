// Host-side services the S3Native mod menu needs, on every platform (Windows, Linux, macOS).
#pragma once

#include <cstdint>
#include <string>

namespace rex::ui {
class Window;
}

namespace skate3::mod_menu::host {

// The host memory region holding `p`: [p, end) has the same state. readable = committed and
// readable (no guard / no-access / execute-only page). valid = false: nothing known (stop a scan).
struct Region {
  uint64_t end = 0;
  bool readable = false;
  bool valid = false;
};
Region Query(const void* p);

// Keyboard key held right now (Windows virtual-key codes: 'T', 0x79 = F10, ...), only while the
// game window has focus. Windows asks the OS; elsewhere the game window's key events are tracked
// (AttachKeyboard).
bool KeyDown(int vk);
// Caps Lock is on (text entry).
bool CapsLock();
void AttachKeyboard(rex::ui::Window* window);

// Case-insensitive ASCII compare (0 = equal).
int CaseCompare(const char* a, const char* b);

// Plain HTTP GET http://host:port/path (path already URL-encoded). Returns the status code, or -1.
int HttpGet(const std::string& host, uint16_t port, const std::string& path);

// Opens a URL in the user's browser.
void OpenUrl(const char* url);

}  // namespace skate3::mod_menu::host
