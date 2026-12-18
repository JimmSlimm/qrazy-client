#include "nc_wayland_input.h"
#if !defined(NC_WINDOWS)
#include "nc_splitstats.h"
#include <wayland-client.h>
#include <linux/input-event-codes.h>
#include <sys/eventfd.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#include <cstring>

namespace nc {
void logf(const char* fmt, ...);

// ---- the two protocols, by hand (relative-pointer-unstable-v1, input-timestamps-unstable-v1): no scanner step in the build
namespace {
extern const wl_interface relativePointerInterface, timestampsInterface;
const wl_interface* noTypes[6] = {};
const wl_interface* relativeGetTypes[2] = {&relativePointerInterface, &wl_pointer_interface};
const wl_message relativeManagerRequests[] = {{"destroy", "", noTypes}, {"get_relative_pointer", "no", relativeGetTypes}};
const wl_interface relativeManagerInterface = {"zwp_relative_pointer_manager_v1", 1, 2, relativeManagerRequests, 0, nullptr};
const wl_message destroyRequest[] = {{"destroy", "", noTypes}};
const wl_message relativeEvents[] = {{"relative_motion", "uuffff", noTypes}};
const wl_interface relativePointerInterface = {"zwp_relative_pointer_v1", 1, 1, destroyRequest, 1, relativeEvents};
const wl_interface* keyboardStampTypes[2] = {&timestampsInterface, &wl_keyboard_interface};
const wl_interface* pointerStampTypes[2] = {&timestampsInterface, &wl_pointer_interface};
const wl_interface* touchStampTypes[2] = {&timestampsInterface, &wl_touch_interface};
const wl_message timestampsManagerRequests[] = {{"destroy", "", noTypes}, {"get_keyboard_timestamps", "no", keyboardStampTypes},
                                                {"get_pointer_timestamps", "no", pointerStampTypes}, {"get_touch_timestamps", "no", touchStampTypes}};
const wl_interface timestampsManagerInterface = {"zwp_input_timestamps_manager_v1", 1, 4, timestampsManagerRequests, 0, nullptr};
const wl_message timestampEvents[] = {{"timestamp", "uuu", noTypes}};
const wl_interface timestampsInterface = {"zwp_input_timestamps_v1", 1, 1, destroyRequest, 1, timestampEvents};

// evdev key code -> SDL scancode, the keys a bind can name
SDL_Scancode scancodeOf(uint32_t key) {
#define K(a, b) case KEY_##a: return SDL_SCANCODE_##b;
  switch (key) {
    K(Q,Q) K(W,W) K(E,E) K(R,R) K(T,T) K(Y,Y) K(U,U) K(I,I) K(O,O) K(P,P) K(A,A) K(S,S) K(D,D) K(F,F) K(G,G) K(H,H) K(J,J) K(K,K) K(L,L)
    K(Z,Z) K(X,X) K(C,C) K(V,V) K(B,B) K(N,N) K(M,M) K(1,1) K(2,2) K(3,3) K(4,4) K(5,5) K(6,6) K(7,7) K(8,8) K(9,9) K(0,0)
    K(SPACE,SPACE) K(TAB,TAB) K(LEFTSHIFT,LSHIFT) K(RIGHTSHIFT,RSHIFT) K(LEFTCTRL,LCTRL) K(RIGHTCTRL,RCTRL) K(LEFTALT,LALT) K(RIGHTALT,RALT)
    K(GRAVE,GRAVE) K(ENTER,RETURN) K(CAPSLOCK,CAPSLOCK) K(ESC,ESCAPE) K(UP,UP) K(DOWN,DOWN) K(LEFT,LEFT) K(RIGHT,RIGHT)
    K(COMMA,COMMA) K(DOT,PERIOD) K(SLASH,SLASH) K(SEMICOLON,SEMICOLON) K(APOSTROPHE,APOSTROPHE) K(LEFTBRACE,LEFTBRACKET) K(RIGHTBRACE,RIGHTBRACKET)
    K(BACKSLASH,BACKSLASH) K(MINUS,MINUS) K(EQUAL,EQUALS)
    K(F1,F1) K(F2,F2) K(F3,F3) K(F4,F4) K(F5,F5) K(F6,F6) K(F7,F7) K(F8,F8) K(F9,F9) K(F10,F10) K(F11,F11) K(F12,F12) K(F13,F13) K(F14,F14) K(F15,F15)
    K(KP7,KP_7) K(KP8,KP_8) K(KP9,KP_9) K(KPMINUS,KP_MINUS) K(KP4,KP_4) K(KP5,KP_5) K(KP6,KP_6) K(KPPLUS,KP_PLUS) K(KP1,KP_1) K(KP2,KP_2)
    K(KP3,KP_3) K(KP0,KP_0) K(KPDOT,KP_PERIOD) K(KPASTERISK,KP_MULTIPLY) K(KPENTER,KP_ENTER) K(KPSLASH,KP_DIVIDE)
    K(HOME,HOME) K(PAGEUP,PAGEUP) K(END,END) K(PAGEDOWN,PAGEDOWN) K(INSERT,INSERT) K(DELETE,DELETE) K(NUMLOCK,NUMLOCKCLEAR)
    K(SCROLLLOCK,SCROLLLOCK) K(PAUSE,PAUSE) K(BACKSPACE,BACKSPACE) K(102ND,NONUSBACKSLASH) K(SYSRQ,PRINTSCREEN) K(LEFTMETA,LGUI)
    K(RIGHTMETA,RGUI) K(COMPOSE,APPLICATION)
    default: return SDL_SCANCODE_UNKNOWN;
  }
#undef K
}

uint64_t monotonicNs() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return uint64_t(t.tv_sec) * 1000000000u + uint64_t(t.tv_nsec); }
}  // namespace

struct WaylandInput::State {
  wl_display* display = nullptr;
  wl_display* wrapper = nullptr;
  wl_event_queue* queue = nullptr;
  wl_registry* registry = nullptr;
  uint32_t seatName = 0, seatVersion = 0;
  bool capabilitiesReceived = false;
  wl_seat* seat = nullptr;
  wl_keyboard* keyboard = nullptr;
  wl_pointer* pointer = nullptr;
  wl_proxy *relativeManager = nullptr, *relative = nullptr, *stampManager = nullptr, *keyboardStamps = nullptr, *pointerStamps = nullptr;
  int wakeFd = -1;
  Sink sink;
  uint64_t keyboardStamp = 0, pointerStamp = 0;   // the high resolution time of the next event, when offered
  wl_surface* surface = nullptr;
  std::atomic<bool>* focused = nullptr;
  bool over = false;   // the pointer is on the window's own surface, not a decoration
  double x = 0, y = 0;
  // one wl_pointer frame of scrolling; SDL's conversion
  double wheel = 0; int wheelKind = 0; bool flipped = false; uint64_t wheelAt = 0;

  // A compositor time (CLOCK_MONOTONIC) on the SDL_GetTicksNS clock (CLOCK_MONOTONIC_RAW based): now, less the event's age.
  static uint64_t ticksAt(uint64_t eventNs) {
    const uint64_t now = SDL_GetTicksNS(), mono = monotonicNs();
    const int64_t age = int64_t(mono - eventNs);
    return age >= 0 && age < 1000000000 && uint64_t(age) < now ? now - uint64_t(age) : now;
  }
  uint64_t stamp(uint64_t& precise, uint32_t ms) {
    if (precise) { const uint64_t at = precise; precise = 0; return ticksAt(at); }
    const uint64_t mono = monotonicNs();
    const uint32_t age = uint32_t(mono / 1000000) - ms;   // wraps every 49 days, like the protocol's field
    return ticksAt(age < 1000 ? (mono / 1000000 - age) * 1000000 : mono);   // the protocol's millisecond, nothing of the receipt time in it
  }
  void send(SDL_Event& e, uint32_t type, uint64_t at) { e.type = type; e.common.timestamp = at; sink.event(e); }
  void scroll(int kind, double value) { if (kind > wheelKind) { wheelKind = kind; wheel = 0; } if (kind == wheelKind) wheel += value; }
};

namespace {
using State = WaylandInput::State;
State* of(void* data) { return static_cast<State*>(data); }

void keymap(void*, wl_keyboard*, uint32_t, int32_t fd, uint32_t) { close(fd); }
void keyboardEnter(void* d, wl_keyboard*, uint32_t, wl_surface* surface, wl_array* keys) {
  State* s = of(d);
  s->focused->store(surface == s->surface);
  if (surface != s->surface) return;
  // Keys already held at focus-in are pressed again, as SDL does.
  const uint32_t* code = static_cast<const uint32_t*>(keys->data);
  for (size_t i = 0; i < keys->size / sizeof *code; ++i) {
    SDL_Event e{};
    e.key.scancode = scancodeOf(code[i]);
    e.key.down = true;
    if (e.key.scancode) s->send(e, SDL_EVENT_KEY_DOWN, SDL_GetTicksNS());
  }
}
void keyboardLeave(void* d, wl_keyboard*, uint32_t, wl_surface*) {
  of(d)->focused->store(false);
  SDL_Event e{};
  of(d)->send(e, SDL_EVENT_WINDOW_FOCUS_LOST, SDL_GetTicksNS());
}
void key(void* d, wl_keyboard*, uint32_t, uint32_t time, uint32_t code, uint32_t state) {
  State* s = of(d);
  const uint64_t at = s->stamp(s->keyboardStamp, time);
  const SDL_Scancode scan = scancodeOf(code);
  if (!scan || state > WL_KEYBOARD_KEY_STATE_PRESSED) return;
  SDL_Event e{};
  e.key.scancode = scan;
  e.key.down = state == WL_KEYBOARD_KEY_STATE_PRESSED;
  s->send(e, e.key.down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP, at);
}
void modifiers(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
void repeatInfo(void*, wl_keyboard*, int32_t, int32_t) {}
const wl_keyboard_listener keyboardListener = {keymap, keyboardEnter, keyboardLeave, key, modifiers, repeatInfo};

void pointerEnter(void* d, wl_pointer*, uint32_t, wl_surface* surface, wl_fixed_t x, wl_fixed_t y) { of(d)->over = surface == of(d)->surface; of(d)->x = wl_fixed_to_double(x); of(d)->y = wl_fixed_to_double(y); }
void pointerLeave(void*, wl_pointer*, uint32_t, wl_surface*) {}
void pointerMotion(void* d, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) { of(d)->pointerStamp = 0; of(d)->x = wl_fixed_to_double(x); of(d)->y = wl_fixed_to_double(y); }
void button(void* d, wl_pointer*, uint32_t, uint32_t time, uint32_t code, uint32_t state) {
  State* s = of(d);
  const uint64_t at = s->stamp(s->pointerStamp, time);
  if (!s->over && state == WL_POINTER_BUTTON_STATE_PRESSED) return;
  SDL_Event e{};
  e.button.button = Uint8(code == BTN_LEFT ? SDL_BUTTON_LEFT : code == BTN_MIDDLE ? SDL_BUTTON_MIDDLE : code == BTN_RIGHT ? SDL_BUTTON_RIGHT : SDL_BUTTON_X1 + (code - BTN_SIDE));
  e.button.down = state == WL_POINTER_BUTTON_STATE_PRESSED;
  e.button.x = float(s->x);
  e.button.y = float(s->y);
  s->send(e, e.button.down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP, at);
}
void axis(void* d, wl_pointer*, uint32_t time, uint32_t which, wl_fixed_t value) {
  State* s = of(d);
  const uint64_t at = s->stamp(s->pointerStamp, time);
  if (which != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
  s->wheelAt = at;
  s->scroll(1, -wl_fixed_to_double(value) / 10.0);
}
void frame(void* d, wl_pointer*) {
  State* s = of(d);
  if (s->over && s->wheelKind && s->wheel != 0) {
    SDL_Event e{};
    e.wheel.y = float(s->wheel);
    e.wheel.direction = s->flipped ? SDL_MOUSEWHEEL_FLIPPED : SDL_MOUSEWHEEL_NORMAL;
    s->send(e, SDL_EVENT_MOUSE_WHEEL, s->wheelAt);
  }
  s->wheel = 0;
  s->wheelKind = 0;
  s->flipped = false;
}
void axisSource(void*, wl_pointer*, uint32_t) {}
void axisStop(void* d, wl_pointer*, uint32_t, uint32_t) { of(d)->pointerStamp = 0; }
void axisDiscrete(void* d, wl_pointer*, uint32_t which, int32_t steps) { if (which == WL_POINTER_AXIS_VERTICAL_SCROLL) of(d)->scroll(2, -steps); }
void axisValue120(void* d, wl_pointer*, uint32_t which, int32_t value) { if (which == WL_POINTER_AXIS_VERTICAL_SCROLL) of(d)->scroll(3, -value / 120.0); }
void axisDirection(void* d, wl_pointer*, uint32_t which, uint32_t direction) { if (which == WL_POINTER_AXIS_VERTICAL_SCROLL) of(d)->flipped = direction == 1 /* inverted */; }
// The release build's Wayland headers end before axis_relative_direction, the player's library sends it: its slot follows theirs.
#ifdef WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION
const wl_pointer_listener pointerListener = {pointerEnter, pointerLeave, pointerMotion, button, axis, frame, axisSource, axisStop, axisDiscrete, axisValue120, axisDirection};
#else
const struct { wl_pointer_listener base; void (*direction)(void*, wl_pointer*, uint32_t, uint32_t); } extendedPointerListener = {
  {pointerEnter, pointerLeave, pointerMotion, button, axis, frame, axisSource, axisStop, axisDiscrete, axisValue120}, axisDirection};
const wl_pointer_listener& pointerListener = extendedPointerListener.base;
#endif

void relativeMotion(void* d, wl_proxy*, uint32_t hi, uint32_t lo, wl_fixed_t, wl_fixed_t, wl_fixed_t dx, wl_fixed_t dy) {
  SDL_Event e{};
  e.motion.xrel = float(wl_fixed_to_double(dx));   // unaccelerated, unscaled: what SDL delivers with the client's hints
  e.motion.yrel = float(wl_fixed_to_double(dy));
  of(d)->send(e, SDL_EVENT_MOUSE_MOTION, State::ticksAt(((uint64_t(hi) << 32) | lo) * 1000));
}
struct RelativeListener { void (*motion)(void*, wl_proxy*, uint32_t, uint32_t, wl_fixed_t, wl_fixed_t, wl_fixed_t, wl_fixed_t); };
const RelativeListener relativeListener = {relativeMotion};
struct StampListener { void (*timestamp)(void*, wl_proxy*, uint32_t, uint32_t, uint32_t); };
void keyboardTime(void* d, wl_proxy*, uint32_t hi, uint32_t lo, uint32_t ns) { of(d)->keyboardStamp = ((uint64_t(hi) << 32) | lo) * 1000000000u + ns; }
void pointerTime(void* d, wl_proxy*, uint32_t hi, uint32_t lo, uint32_t ns) { of(d)->pointerStamp = ((uint64_t(hi) << 32) | lo) * 1000000000u + ns; }
const StampListener keyboardTimeListener = {keyboardTime}, pointerTimeListener = {pointerTime};

wl_proxy* create(wl_proxy* manager, uint32_t opcode, const wl_interface* interface, void* argument) {
  return wl_proxy_marshal_flags(manager, opcode, interface, 1, 0, nullptr, argument);
}

void destroyProxy(wl_proxy*& p) { if (p) { wl_proxy_marshal_flags(p, 0, nullptr, 1, WL_MARSHAL_FLAG_DESTROY); p = nullptr; } }
void destroyKeyboard(State* s) {
  destroyProxy(s->keyboardStamps);
  if (!s->keyboard) return;
  if (wl_keyboard_get_version(s->keyboard) >= 3) wl_keyboard_release(s->keyboard); else wl_keyboard_destroy(s->keyboard);
  s->keyboard = nullptr;
}
void destroyPointer(State* s) {
  destroyProxy(s->pointerStamps);
  destroyProxy(s->relative);
  if (!s->pointer) return;
  if (wl_pointer_get_version(s->pointer) >= 3) wl_pointer_release(s->pointer); else wl_pointer_destroy(s->pointer);
  s->pointer = nullptr;
}
// A keyboard or pointer may only be asked for while the seat has one (a compositor may crash otherwise), and comes back after a replug.
void capabilities(void* d, wl_seat* seat, uint32_t have) {
  State* s = of(d);
  s->capabilitiesReceived = true;
  if ((have & WL_SEAT_CAPABILITY_KEYBOARD) && !s->keyboard) {
    s->keyboard = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(s->keyboard, &keyboardListener, s);
    if (s->stampManager) {
      s->keyboardStamps = create(s->stampManager, 1, &timestampsInterface, s->keyboard);
      wl_proxy_add_listener(s->keyboardStamps, reinterpret_cast<void (**)()>(const_cast<StampListener*>(&keyboardTimeListener)), s);
    }
  } else if (!(have & WL_SEAT_CAPABILITY_KEYBOARD) && s->keyboard) {
    destroyKeyboard(s);
    keyboardLeave(s, nullptr, 0, nullptr);
  }
  if ((have & WL_SEAT_CAPABILITY_POINTER) && !s->pointer && s->relativeManager) {
    s->pointer = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(s->pointer, &pointerListener, s);
    s->relative = create(s->relativeManager, 1, &relativePointerInterface, s->pointer);
    wl_proxy_add_listener(s->relative, reinterpret_cast<void (**)()>(const_cast<RelativeListener*>(&relativeListener)), s);
    if (s->stampManager) {
      s->pointerStamps = create(s->stampManager, 2, &timestampsInterface, s->pointer);
      wl_proxy_add_listener(s->pointerStamps, reinterpret_cast<void (**)()>(const_cast<StampListener*>(&pointerTimeListener)), s);
    }
  } else if (!(have & WL_SEAT_CAPABILITY_POINTER)) {
    destroyPointer(s);
  }
}
void seatName(void*, wl_seat*, const char*) {}
const wl_seat_listener seatListener = {capabilities, seatName};

void global(void* d, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
  State* s = of(d);
  if (!std::strcmp(interface, wl_seat_interface.name) && !s->seatVersion) {
    s->seatName = name;
    s->seatVersion = version < 9 ? version : 9;
  } else if (!std::strcmp(interface, relativeManagerInterface.name))
    s->relativeManager = static_cast<wl_proxy*>(wl_registry_bind(registry, name, &relativeManagerInterface, 1));
  else if (!std::strcmp(interface, timestampsManagerInterface.name))
    s->stampManager = static_cast<wl_proxy*>(wl_registry_bind(registry, name, &timestampsManagerInterface, 1));
}
void globalRemove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener registryListener = {global, globalRemove};

void release(State* s) {
  destroyKeyboard(s);
  destroyPointer(s);
  destroyProxy(s->stampManager);
  destroyProxy(s->relativeManager);
  if (s->seat) { if (wl_seat_get_version(s->seat) >= 5) wl_seat_release(s->seat); else wl_seat_destroy(s->seat); }
  if (s->registry) wl_registry_destroy(s->registry);
  if (s->wrapper) wl_proxy_wrapper_destroy(s->wrapper);
  if (s->display) wl_display_flush(s->display);
  if (s->queue) wl_event_queue_destroy(s->queue);
  if (s->wakeFd >= 0) close(s->wakeFd);
  delete s;
}
}  // namespace

bool WaylandInput::start(wl_display* display, wl_surface* surface, Sink sink) {
  if (!display || !surface || s_) return false;
  State* s = new State;
  s->surface = surface;
  s->focused = &focused_;
  s->sink = std::move(sink);
  s->display = display;
  s->queue = wl_display_create_queue(display);
  s->wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display));
  s->wakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (!s->queue || !s->wrapper || s->wakeFd < 0) { release(s); return false; }
  wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(s->wrapper), s->queue);
  s->registry = wl_display_get_registry(s->wrapper);
  wl_registry_add_listener(s->registry, &registryListener, s);
  if (wl_display_roundtrip_queue(display, s->queue) < 0 || !s->seatVersion || !s->relativeManager) {
    logf("input thread: Wayland seat or relative pointer missing");
    release(s);
    return false;
  }
  // Another display reader can queue capabilities during registry dispatch.
  // Bind only now, with all managers known, and listen before dispatching again.
  focused_ = false;
  s->seat = static_cast<wl_seat*>(wl_registry_bind(s->registry, s->seatName, &wl_seat_interface, s->seatVersion));
  if (!s->seat || wl_seat_add_listener(s->seat, &seatListener, s) < 0 ||
      wl_display_roundtrip_queue(display, s->queue) < 0 || !s->capabilitiesReceived) {
    logf("input thread: missing initial Wayland seat capabilities");
    release(s);
    return false;
  }
  s_ = s;
  stop_ = false;
  running_ = true;
  thread_ = std::thread([this] { run(); });
  logf("input thread: Wayland, high resolution timestamps %s", s->stampManager ? "yes" : "no");
  return true;
}

void WaylandInput::wake() {
  if (!running_.load()) return;
  const uint64_t one = 1;
  if (write(s_->wakeFd, &one, sizeof one) < 0) {}
}

void WaylandInput::stop() {
  if (!s_) return;
  stop_ = true;
  wake();
  thread_.join();
  running_ = false;
  release(s_);
  s_ = nullptr;
}

void WaylandInput::run() {
  State* s = s_;
  pthread_setname_np(pthread_self(), "qrazy-input");
  sched_param param{};
  param.sched_priority = 1;
  pthread_setschedparam(pthread_self(), SCHED_RR | SCHED_RESET_ON_FORK, &param);   // refused without the privilege: stays a normal thread
  while (!stop_.load()) {
    // libwayland's reader protocol: the host thread and the Vulkan queue read the same socket, whoever reads fills every queue.
    while (wl_display_prepare_read_queue(s->display, s->queue) != 0) wl_display_dispatch_queue_pending(s->display, s->queue);
    wl_display_flush(s->display);
    pollfd fds[2] = {{wl_display_get_fd(s->display), POLLIN, 0}, {s->wakeFd, POLLIN, 0}};
    const int got = poll(fds, 2, s->sink.busy() ? 1 : -1);
    if (got > 0 && (fds[0].revents & POLLIN)) {
      const uint64_t before = monotonicNs();   // waits for every other thread that prepared a read: the one way they could hold this one up
      wl_display_read_events(s->display);
      statAdd(Stat::ReadWait, int64_t(monotonicNs() - before));
    }
    else wl_display_cancel_read(s->display);
    if (fds[1].revents & POLLIN) { uint64_t n; if (read(s->wakeFd, &n, sizeof n) < 0) {} }
    if (wl_display_dispatch_queue_pending(s->display, s->queue) < 0 || (fds[0].revents & (POLLERR | POLLHUP))) break;
    s->sink.service();
  }
}

}  // namespace nc
#endif
