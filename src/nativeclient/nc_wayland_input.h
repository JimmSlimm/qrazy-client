// Linux INPUT thread: keyboard and mouse read straight from Wayland, on a queue of its own on the host's display connection, so that neither CEF
// on the main thread nor rendering can delay them. Events are handed on as the SDL events the client would have got, with the same values.
#pragma once
#include "nc_platform.h"
#if !defined(NC_WINDOWS)
#include <SDL3/SDL.h>
#include <atomic>
#include <functional>
#include <thread>

struct wl_display;
struct wl_surface;

namespace nc {

class WaylandInput {
 public:
  struct Sink {
    std::function<void(const SDL_Event&)> event;   // on the input thread; timestamps are on the SDL_GetTicksNS clock
    std::function<void()> service;                 // on the input thread, after every wake
    std::function<bool()> busy;                    // true: wake again within 1 ms
  };
  ~WaylandInput() { stop(); }
  bool start(wl_display* display, wl_surface* surface, Sink sink);   // only this surface's focus, buttons and wheel count   // false: a required protocol is missing; the caller keeps the SDL path
  void stop();
  void wake();
  bool running() const { return running_.load(); }
  bool focused() const { return focused_.load(); }   // the surface has the keyboard
  struct State;

 private:
  void run();
  State* s_ = nullptr;
  std::thread thread_;
  std::atomic<bool> stop_{false}, running_{false}, focused_{false};
};

}  // namespace nc
#endif
