#pragma once
// What the page may do with files, decided once for Windows and Linux (the ops file.pick, file.save, files.list, files.remove). The page's scripts can call the ops directly, so every limit is here or in the worker, never in JavaScript.
// The page never names a path: the player picks a file to read, and a saved file goes where the player's save window (Linux) or the Downloads folder (Windows) says.
#include <algorithm>
#include <cctype>
#include <string>
namespace FileAccess {
constexpr int MaxBytes = 8 * 1024 * 1024;   // one file picked or saved
constexpr size_t MaxBase64 = (static_cast<size_t>(MaxBytes) + 2) / 3 * 4;
constexpr const char* SaveTypes[] = {".qdemo", ".cfg", ".json", ".txt", ".png"};   // data only: nothing here runs when it is opened
inline std::string Lower(std::string text) { for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return text; }
// The ending of a name the page may save under ("" when it may not): plain letters, so no folder, no second stream ("a:b.cfg"), no device name.
inline std::string SaveType(const std::string& name) {
  if (name.empty() || name.size() > 128 || name[0] == '.' || name[0] == ' ' ||
      name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.- ") != std::string::npos) return {};
  const auto dot = name.rfind('.');
  if (dot == std::string::npos) return {};
  const std::string type = name.substr(dot);
  if (std::none_of(std::begin(SaveTypes), std::end(SaveTypes), [&](const char* known) { return type == known; })) return {};
  const std::string device = Lower(name.substr(0, name.find_first_of(". ")));   // Windows opens these instead of a file, with any ending
  if (device == "con" || device == "prn" || device == "aux" || device == "nul" || device == "conin$" || device == "conout$" ||
      (device.size() == 4 && (device.compare(0, 3, "com") == 0 || device.compare(0, 3, "lpt") == 0) && std::isdigit(static_cast<unsigned char>(device[3])))) return {};
  return type;
}
inline bool Base64(const std::string& text) {
  if (text.size() > MaxBase64 || text.size() % 4) return false;
  const size_t end = text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");
  return end == std::string::npos || (end + 2 >= text.size() && text.find_first_not_of('=', end) == std::string::npos);
}
// Whether a file the player chose is of a type ("ext;ext") the page asked for.
inline bool HasType(const std::string& path, const std::string& types) {
  const auto dot = path.find_last_of("./\\");
  return dot != std::string::npos && path[dot] == '.' && dot + 1 < path.size() && path.find(';', dot) == std::string::npos && (";" + types + ";").find(";" + Lower(path.substr(dot + 1)) + ";") != std::string::npos;
}
}
