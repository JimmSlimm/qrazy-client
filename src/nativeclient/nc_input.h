// Platform input and host text routing. The core owns gameplay input state.
#pragma once
#include "nc_latency.h"
#include "nc_split.h"
#include "qrazy_core_api.h"
#include <cstdint>
#include <atomic>
#include <array>
#include <deque>
#include <functional>
#include <vector>
#if defined(NC_WINDOWS)
#include "nc_vk.h"
#include <thread>
#else
union SDL_Event; struct SDL_Window;
#endif

namespace nc {

double inputSeconds(int64_t at);
const char* keyCodeName(int scan);   // the DOM KeyboardEvent.code of a platform key id (Windows: set-1 scan code, +0x100 for E0 keys; Linux: SDL scancode); "" = none
// A second of 8 kHz motion plus room for buttons, keys and scheduling jitter.
constexpr unsigned inputQueueCapacity = 16384;

// Two halves. The INPUT thread (Windows: the raw input thread; Linux: whoever pumps SDL) captures and calls qc_in_*; the render thread (VIEW)
// drains what it needs (text field, Esc, Tab, press actions) from a lock-free queue with consume(). The flags between them are atomics.
class Input : public SplitInput {
 public:
#if defined(NC_WINDOWS)
  void attachRaw(HWND host, std::function<bool()> gate, bool embedded);
  void detachRaw();
  void ensureRaw();
  bool handle(UINT msg);                       // standalone window lifecycle
  void routeRaw(const RAWINPUT& packet, int64_t at, long messageTime);
#else
  // Linux: SDL delivers the events. Standalone, the client pumps SDL itself; embedded, the host forwards every event to onSdlEvent (SDL events can only be pumped on the main thread).
  // `window` is the SDL window the mouse is captured in (relative mouse mode); `gate` says when events count (the native view is showing and the window has the focus).
  // mainThread: setCapture may call SDL itself (standalone). Embedded, SDL video calls belong to the host's main thread: setCapture only records the wish and the host applies it (captureWanted()).
  void attachSdl(SDL_Window* window, std::function<bool()> gate, bool mainThread);
  bool captureWanted() const { return wantCapture_.load(); }
  bool onSdlEvent(const SDL_Event& e);         // true = consumed
#endif
  // While a replay shows: the console key and, with the text field open, every key. Goes to the text field only, never to the game.
  void replayTextKey(int scan, bool down, bool repeat);
  void replayNoteKey(int scan, bool down, bool repeat);   // a replay key that went to the page: modifiers and the opener's character stay known
  const char* domName(int code) const { return code > 0 && code < int(codes_.size()) ? codes_[code].dom : ""; }
  void setCapture(bool on);                    // hide and confine the cursor (gameplay), or release it
  bool captured() const { return captured_; }
  void cacheCodes();
  void pollFocus();
  bool focused() const { return focused_; }
  void consume(std::vector<QcAction>& actions);   // VIEW, every frame
#if !defined(NC_WINDOWS)
  // With the Wayland input thread: text-field keys reach VIEW from the host's SDL events (in order with the typed text), not from INPUT.
  void hostKey(const SDL_Event& e);             // VIEW
  std::atomic<bool> viewKeysFromHost{false};
  std::function<void()> wakeInput;              // set before the split begins
#endif
  void testHold(uint32_t code) { testHold_ = code; wake(); }   // capture runs: hold a key
  void service();                              // INPUT: requests from VIEW / OWNER and events waiting for ring space
  const char* domCode(uint32_t id, int* scan = nullptr) const;
  bool takeOverflow() { return overflow_.exchange(false); }
  std::atomic<bool> recordMotion{false};
  MotionReceipt takeMotionReceipt();
  double yaw = 0, pitch = 0;
  bool quitRequested = false;
  std::atomic<bool> typing{false};   // a text box (the core's text field) is open: every key goes to it
  std::atomic<bool> cursor{false};   // the page wants a free mouse (chat / console open, or a clickable element on screen): no capture, no look, no clicks into the game. Keyboard routing stays `typing`.
  std::atomic<bool> followingPov{false};
  std::atomic<bool> textHint{false};         // INPUT saw a chat bind: keys already belong to the box VIEW is about to open
  std::atomic<bool> textKeys{false};         // there is a text field: the console key goes to it
  bool uiWantsMouse() const { return typing.load() || cursor.load(); }
  bool mouseFree() const { return uiWantsMouse() || followingPov.load(); }
  // The core text field (chat / team chat / console): while its state is non-zero (or for the console key, always) every key goes to `textFact` on the render thread instead of the game or the page:
  // The app keeps `textState` (TF_STATE_* bits) current after each call; `typing` is the app's "the state is non-zero".
  std::function<uint32_t(int scan, bool down, bool repeat, uint8_t use)> textFact;   // the same key as a fact for the core (tf::Key): CR_TEXT_A_* bits
  uint32_t keyFact(int scan, bool down, bool repeat, uint8_t use) const;
  std::atomic<uint32_t> textState{0};
  bool worldReportEdge = false;               // F10 went down: the standalone program writes world-report.txt after the next drawn frame
  int tabEdge = 0;                            // Tab went down (1), up (2) or down and up between two looks (3) since the app last looked: the host asks the page for the information board
  bool menuRequested = false;                 // Esc: the host owns it (show the menu); standalone ends the program
  void releaseAllKeys();                       // VIEW asks, INPUT releases: no key stays stuck
  // SplitInput (OWNER and VIEW call these; lock-free)
  void requestSuspendRelease() override;
  bool suspendReleaseDone() override;
  bool ringFull() override { return full_.load(); }
  void splitBegan() override;
  bool heldResent() override;
  void splitEnding() override;
 private:
  struct Code { const char* dom = ""; uint32_t id = 0; };
  std::array<Code, 1102> codes_{};
  struct ViewEvent { uint16_t scan; uint8_t kind, down, repeat, ui; uint32_t action, code; };   // kind 0 key, 1 press action
  struct InEvent { double dx, dy; int64_t at; uint32_t code; int kind; bool motion; };
  // one producer (INPUT), one consumer (VIEW)
  static constexpr uint32_t viewCapacity = 4096;
  std::array<ViewEvent, viewCapacity> view_{};
  std::atomic<uint32_t> viewHead_{0}, viewTail_{0};
  // INPUT only
  std::array<bool, 1102> down_{};
  std::deque<InEvent> backlog_;
  double wheelRemainder_ = 0;
  uint32_t seenRelease_ = 0, seenResend_ = 0, seenSuspend_ = 0;
  bool focused_ = true;
  // shared
  std::atomic<bool> captured_{false}, overflow_{false}, full_{false}, accept_{false};
  std::atomic<int> inside_{0};
  std::atomic<uint32_t> releaseAsked_{0}, resendAsked_{0}, resendDone_{0}, suspendAsked_{0}, suspendDone_{0};
  std::atomic<uint32_t> testHold_{0};
  std::atomic<int64_t> motionOld_{0}, motionNew_{0};
  std::atomic<long> messageOld_{0}, messageNew_{0};
  std::function<bool()> gate_;
  void motion(double dx, double dy, int64_t at, long messageTime = 0);
  void sendKey(int scan, int kind, int64_t at);
  void push(const InEvent& event);
  bool send(const InEvent& event);
  void flush();
  void tell(const ViewEvent& event);
  void releaseDown(int64_t at);
  void wake();
  bool stillHeld(int scan) const;
  void mouseButton(int dom, bool down, int64_t at);
  void wheel(double notches, int64_t at);
  bool keyScan(int scan, bool down, bool repeat, int64_t at);
  void viewKey(const ViewEvent& event);
#if defined(NC_WINDOWS)
  static LRESULT CALLBACK rawProc(HWND, UINT, WPARAM, LPARAM);
  void captureRaw(HRAWINPUT input);
  HWND hwnd_ = nullptr, capWnd_ = nullptr;
  HANDLE rawStop_ = nullptr, rawWake_ = nullptr;
  std::thread rawThread_;
  bool rawHadFocus_ = false, embedded_ = false;
  int64_t rawLastCheck_ = 0;
#else
  SDL_Window* window_ = nullptr; bool mainThread_ = true; std::atomic<bool> wantCapture_{false};
#endif
};

}  // namespace nc
