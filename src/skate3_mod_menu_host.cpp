// Host-side services for the S3Native mod menu (see skate3_mod_menu_host.h).
#include "skate3_mod_menu_host.h"

#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#else
#include <netdb.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace skate3::mod_menu::host {

// ---- Memory regions ----------------------------------------------------------------------------
#if defined(_WIN32)
Region Query(const void* p) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0) return {};
  Region r;
  r.valid = true;
  r.end = uint64_t(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize;
  const DWORD prot = mbi.Protect & 0xFF;
  r.readable = mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD) && prot != PAGE_NOACCESS &&
               prot != PAGE_EXECUTE;
  return r;
}
#else
namespace {
struct Mapping {
  uint64_t lo, hi;
  bool readable;
};
std::mutex g_maps_mutex;
std::vector<Mapping> g_maps;
std::chrono::steady_clock::time_point g_maps_time{};

// /proc/self/maps snapshot (sorted by address), refreshed at most every 250 ms: a scan asks once
// per region, and the guest's committed / protected pages change only slowly.
void RefreshMaps() {
  const auto now = std::chrono::steady_clock::now();
  if (!g_maps.empty() && now - g_maps_time < std::chrono::milliseconds(250)) return;
  g_maps_time = now;
  g_maps.clear();
  FILE* f = std::fopen("/proc/self/maps", "r");
  if (f == nullptr) return;
  char line[512];
  while (std::fgets(line, sizeof(line), f) != nullptr) {
    unsigned long long lo = 0, hi = 0;
    char perms[8] = {};
    if (std::sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
    g_maps.push_back({lo, hi, perms[0] == 'r'});
  }
  std::fclose(f);
}
}  // namespace

Region Query(const void* p) {
  const uint64_t a = uint64_t(reinterpret_cast<uintptr_t>(p));
  std::lock_guard<std::mutex> lock(g_maps_mutex);
  RefreshMaps();
  if (g_maps.empty()) return {};
  auto it = std::upper_bound(g_maps.begin(), g_maps.end(), a,
                             [](uint64_t v, const Mapping& m) { return v < m.lo; });
  // it = first mapping starting above a; the one before it may contain a.
  if (it != g_maps.begin()) {
    const Mapping& m = *(it - 1);
    if (a < m.hi) return {m.hi, m.readable, true};
  }
  // Unmapped gap up to the next mapping (or the end of the address space).
  return {it != g_maps.end() ? it->lo : ~0ULL, false, true};
}
#endif

// ---- Keyboard ----------------------------------------------------------------------------------
#if defined(_WIN32)
namespace {
bool GameWindowFocused() {
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid == GetCurrentProcessId();
}
}  // namespace

bool KeyDown(int vk) {
  return vk > 0 && vk < 256 && GameWindowFocused() && (GetAsyncKeyState(vk) & 0x8000) != 0;
}
bool CapsLock() { return (GetKeyState(VK_CAPITAL) & 1) != 0; }
void AttachKeyboard(rex::ui::Window*) {}
#else
namespace {
std::array<std::atomic<bool>, 256> g_keys{};
std::atomic<bool> g_caps{false};

// Key events of the game window (UI thread). Never marks them handled: the game and the other
// listeners still see every key.
class KeyTracker : public rex::ui::WindowInputListener, public rex::ui::WindowListener {
 public:
  void OnKeyDown(rex::ui::KeyEvent& e) override {
    const int vk = int(e.virtual_key());
    if (vk == 0x14 && !e.prev_state()) g_caps.store(!g_caps.load());  // VK_CAPITAL
    Set(vk, true);
  }
  void OnKeyUp(rex::ui::KeyEvent& e) override { Set(int(e.virtual_key()), false); }
  void OnLostFocus(rex::ui::UISetupEvent&) override {
    for (auto& k : g_keys) k.store(false, std::memory_order_relaxed);
  }

 private:
  static void Set(int vk, bool down) {
    if (vk > 0 && vk < 256) g_keys[size_t(vk)].store(down, std::memory_order_relaxed);
  }
};
KeyTracker g_tracker;
rex::ui::Window* g_window = nullptr;
}  // namespace

bool KeyDown(int vk) {
  return vk > 0 && vk < 256 && g_keys[size_t(vk)].load(std::memory_order_relaxed);
}
bool CapsLock() { return g_caps.load(std::memory_order_relaxed); }
void AttachKeyboard(rex::ui::Window* window) {
  if (window == nullptr || window == g_window) return;
  g_window = window;
  window->AddListener(&g_tracker);
  window->AddInputListener(&g_tracker, 0);
}
#endif

// ---- Misc --------------------------------------------------------------------------------------
int CaseCompare(const char* a, const char* b) {
#if defined(_WIN32)
  return _stricmp(a, b);
#else
  return strcasecmp(a, b);
#endif
}

#if defined(_WIN32)
int HttpGet(const std::string& host, uint16_t port, const std::string& path) {
  const std::wstring whost(host.begin(), host.end());
  const std::wstring wpath(path.begin(), path.end());
  HINTERNET s = WinHttpOpen(L"skate3recomp", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
  HINTERNET c = s ? WinHttpConnect(s, whost.c_str(), port, 0) : nullptr;
  HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", wpath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, 0)
                  : nullptr;
  DWORD status = 0, len = sizeof(status);
  const bool ok = r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                  WinHttpReceiveResponse(r, nullptr) &&
                  WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                      WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);
  if (r) WinHttpCloseHandle(r);
  if (c) WinHttpCloseHandle(c);
  if (s) WinHttpCloseHandle(s);
  return ok ? int(status) : -1;
}

void OpenUrl(const char* url) { ShellExecuteA(nullptr, "open", url, nullptr, nullptr, SW_SHOWNORMAL); }
#else
int HttpGet(const std::string& host, uint16_t port, const std::string& path) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || res == nullptr) {
    return -1;
  }
  int fd = -1;
  for (addrinfo* ai = res; ai != nullptr && fd < 0; ai = ai->ai_next) {
    fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    timeval tv{10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
      close(fd);
      fd = -1;
    }
  }
  freeaddrinfo(res);
  if (fd < 0) return -1;
  const std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host +
                          "\r\nUser-Agent: skate3recomp\r\nConnection: close\r\n\r\n";
  size_t sent = 0;
  while (sent < req.size()) {
    const ssize_t n = send(fd, req.data() + sent, req.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) {
      close(fd);
      return -1;
    }
    sent += size_t(n);
  }
  // Status line: "HTTP/1.x NNN ..."
  std::string head;
  char buf[256];
  while (head.find("\r\n") == std::string::npos && head.size() < 4096) {
    const ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    head.append(buf, size_t(n));
  }
  close(fd);
  int status = -1;
  if (head.compare(0, 5, "HTTP/") == 0) {
    const size_t sp = head.find(' ');
    if (sp != std::string::npos) status = std::atoi(head.c_str() + sp + 1);
  }
  return status;
}

void OpenUrl(const char* url) {
#if defined(__APPLE__)
  const std::string cmd = std::string("open '") + url + "' >/dev/null 2>&1 &";
#else
  const std::string cmd = std::string("xdg-open '") + url + "' >/dev/null 2>&1 &";
#endif
  [[maybe_unused]] const int rc = std::system(cmd.c_str());
}
#endif

}  // namespace skate3::mod_menu::host
