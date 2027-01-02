#pragma once
// Every operation the page may ask the host for. The page is told this list (window.qrazyHost.ops) and the host refuses anything else.
// The page's scripts can call each of these directly: the checks belong in the host's handler, not in JavaScript.
#include <algorithm>
#include <iterator>
#include <string>
#include "include/cef_v8.h"
#include "file_access.h"
namespace HostOps {
constexpr size_t MaxPayload = 1500000;   // characters of JSON in one call
inline size_t PayloadLimit(const std::string& op) { return op == "file.save" ? FileAccess::MaxBase64 + 1000 : MaxPayload; }
constexpr const char* Names[] = {
  "assets", "status", "clipboard-write", "files.list", "files.remove", "file.pick", "file.save",
  "capture", "release", "clock", "quit", "retry", "restart-game", "refresh-game",
  "fullscreen-state", "fullscreen-toggle", "vsync-get", "vsync-set", "max-fps-get", "max-fps-set",
  "background-max-fps-get", "background-max-fps-set", "core-state", "diagnostics", "changelog",
  "update-notice", "update-state", "update-check", "update-install", "steam-start", "steam-cancel",
#ifdef _WIN32
  "file-list", "pointer-lock-state", "pointer-lock-activate", "refresh-hz-get",
#else
  "open-folder", "menu-entry-get", "menu-entry-set",
#endif
};
inline bool Allowed(const std::string& op) { return std::find(std::begin(Names), std::end(Names), op) != std::end(Names); }
// Needs an entered V8 context.
inline CefRefPtr<CefV8Value> List() {
  auto list = CefV8Value::CreateArray(static_cast<int>(std::size(Names)));
  for (int i = 0; i < static_cast<int>(std::size(Names)); ++i) list->SetValue(i, CefV8Value::CreateString(Names[i]));
  return list;
}
}
