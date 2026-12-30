#pragma once
#include <cctype>
#include <cstddef>
#include <string>
#include "include/cef_parser.h"
#include <SDL3/SDL.h>

/* A .qdemo dropped on the client's window or double-clicked (demo_open.h): the script that hands its bytes to the page, which opens it
   like a picked file. Empty for anything else, an unreadable file or one over the size cap. */
namespace DemoDrop {
inline std::string Script(const char* path) {
  if (!path) return {};
  const std::string full = path;
  std::string name = full.substr(full.find_last_of("/\\") + 1);
  if (name.size() < 6) return {};
  std::string extension = name.substr(name.size() - 6);
  for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (extension != ".qdemo") return {};
  for (char& c : name) if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '.' && c != '-') c = '_';
  SDL_PathInfo info;
  if (!SDL_GetPathInfo(path, &info) || info.type != SDL_PATHTYPE_FILE || info.size > 64u * 1024 * 1024) return {};
  std::size_t size = 0;
  void* data = SDL_LoadFile(path, &size);
  if (!data) return {};
  const std::string base64 = CefBase64Encode(data, size).ToString();
  SDL_free(data);
  // The page defines the function late in its own start-up, so a file that arrives early waits up to a minute.
  return "(function open(tries){if(window.qrazyOpenDemoFile)window.qrazyOpenDemoFile(\"" + name + "\",\"" + base64 +
      "\");else if(tries)setTimeout(open,250,tries-1)})(240)";
}
}
