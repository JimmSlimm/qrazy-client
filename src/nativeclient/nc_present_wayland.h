// Bench mode, Linux: when each frame actually reached the screen, as the Wayland compositor reports it (presentation-time).
#pragma once
#include <SDL3/SDL.h>
#include <cstdint>
#include <cstring>
#include <wayland-client.h>
#include "nc_presentation_protocol.h"

namespace nc {

struct ScreenTiming {
  wl_display* display = nullptr; wl_event_queue* queue = nullptr; wl_surface* surface = nullptr; wp_presentation* presentation = nullptr;
  uint64_t last = 0;                        // the previous frame's on-screen time, ns
  int shown = 0, dropped = 0, direct = 0;   // since the last summary
  int droppedSinceShown = 0;
  double worst = 0;                         // longest on-screen gap since the last summary, ms
  void (*late)(double ms, int dropped) = nullptr;

  static ScreenTiming& get() { static ScreenTiming one; return one; }   // lives as long as the window

  // Called on the render thread right before each present: the feedback belongs to that present's surface commit.
  void request(SDL_Window* window) {
    if (!queue && !open(window)) return;
    if (!presentation) return;
    static const wp_presentation_feedback_listener listener = {syncOutput, presented, discarded};
    wp_presentation_feedback_add_listener(wp_presentation_feedback(presentation, surface), &listener, this);
  }
  void poll() { if (queue) wl_display_dispatch_queue_pending(display, queue); }

 private:
  bool tried = false;
  bool open(SDL_Window* window) {
    if (tried) return false;
    tried = true;
    const SDL_PropertiesID props = SDL_GetWindowProperties(window);
    display = static_cast<wl_display*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
    surface = static_cast<wl_surface*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
    if (!display || !surface) return false;
    queue = wl_display_create_queue(display);
    wl_display* wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue);
    wl_registry* registry = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    static const wl_registry_listener listener = {global, removed};
    wl_registry_add_listener(registry, &listener, this);
    wl_display_roundtrip_queue(display, queue);
    wl_registry_destroy(registry);
    return true;
  }
  static void global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t) {
    if (std::strcmp(interface, wp_presentation_interface.name) == 0)
      static_cast<ScreenTiming*>(data)->presentation = static_cast<wp_presentation*>(wl_registry_bind(registry, name, &wp_presentation_interface, 1));
  }
  static void removed(void*, wl_registry*, uint32_t) {}
  static void syncOutput(void*, struct wp_presentation_feedback*, wl_output*) {}
  static void presented(void* data, struct wp_presentation_feedback* feedback, uint32_t secHi, uint32_t secLo, uint32_t nsec,
                        uint32_t refresh, uint32_t, uint32_t, uint32_t flags) {
    ScreenTiming& s = *static_cast<ScreenTiming*>(data);
    const uint64_t at = ((uint64_t(secHi) << 32) | secLo) * 1000000000ull + nsec;
    ++s.shown;
    if (flags & WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY) ++s.direct;
    if (s.last && at > s.last) {
      const double gap = (at - s.last) / 1e6;
      if (gap < 500) {   // longer: the window was not being shown
        if (gap > s.worst) s.worst = gap;
        if (refresh && gap > 1.5 * refresh / 1e6 && s.late) s.late(gap, s.droppedSinceShown);
      }
    }
    s.last = at;
    s.droppedSinceShown = 0;
    wp_presentation_feedback_destroy(feedback);
  }
  static void discarded(void* data, struct wp_presentation_feedback* feedback) {
    ScreenTiming& s = *static_cast<ScreenTiming*>(data);
    ++s.dropped;
    ++s.droppedSinceShown;
    wp_presentation_feedback_destroy(feedback);
  }
};

}  // namespace nc
