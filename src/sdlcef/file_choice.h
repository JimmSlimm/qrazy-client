#pragma once
// The answer of a file window the page asked for (file.pick, file.save), handed from the window's callback to the main loop.
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <SDL3/SDL.h>
#include "file_access.h"
struct DialogResult {
  int id; unsigned epoch; bool save, error=false; std::string path;
  std::string types;    // picked: the types asked for, "ext;ext"; saved: the type's ending, ".cfg"
  std::string base64;   // saved: the file
  int max_bytes=0;      // picked: the largest file taken
  SDL_DialogFileFilter filter{};   // what the system's window is given; its texts live here
  std::chrono::steady_clock::time_point expires=std::chrono::steady_clock::now()+std::chrono::minutes(5);
};
inline std::mutex dialog_mutex;
inline std::deque<DialogResult> dialog_results;
inline std::atomic<bool> dialog_active{false};
inline void SDLCALL FileChosen(void* userdata,const char* const* files,int) {
  std::unique_ptr<DialogResult> result(static_cast<DialogResult*>(userdata));
  result->error=!files;result->path.clear();
  if(files&&files[0]){result->path=files[0];if(result->save&&!FileAccess::HasType(result->path,result->types.substr(1)))result->path+=result->types;}
  std::lock_guard<std::mutex> lock(dialog_mutex);dialog_results.push_back(std::move(*result));dialog_active=false;
}
