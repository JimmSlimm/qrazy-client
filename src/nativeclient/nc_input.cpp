#include "nc_splitstats.h"
#include "nc_capture.h"
#define _USE_MATH_DEFINES
#include "nc_input.h"
#include "nc_hud.h"
#include <algorithm>
#include <thread>
#include <cmath>
#include <cstring>
#include <vector>
#include "text_api.h"
#if defined(NC_WINDOWS)
#include <future>
#else
#include <SDL3/SDL.h>
#endif

namespace nc {

double inputSeconds(int64_t at) {
  return double(at) / qpcFrequency();
}

// ---- INPUT thread

void Input::motion(double dx, double dy, int64_t at, long messageTime) {
  if (recordMotion.load(std::memory_order_relaxed)) {
    int64_t none = 0;
    if (motionOld_.compare_exchange_strong(none, at)) messageOld_ = messageTime;
    motionNew_ = at;
    messageNew_ = messageTime;
  }
  push({dx, dy, at, 0, 0, true});
}

MotionReceipt Input::takeMotionReceipt() {
  MotionReceipt r;
  r.oldQpc = motionOld_.exchange(0);
  r.newQpc = motionNew_.load();
  r.oldMessage = messageOld_.load();
  r.newMessage = messageNew_.load();
  return r;
}

// One event into the core, in order: while the ring is full it waits here and nothing overtakes it. Nothing is sent while there is no split.
void Input::push(const InEvent& event) {
  inside_.fetch_add(1);
  if (accept_.load()) {
    if (!backlog_.empty() || !send(event)) {
      if (backlog_.size() < 4 * inputQueueCapacity) backlog_.push_back(event);
      else overflow_ = true;
      flush();
    }
  } else backlog_.clear(), full_ = false;
  inside_.fetch_sub(1);
}

bool Input::send(const InEvent& event) {
  const int64_t at = qpcToNs(event.at);
  int result;
  QcAction actions[QC_IN_ACTIONS];
  if (event.motion) result = qc_in_motion(event.dx, event.dy, at);
  else result = qc_in_key(event.code, event.kind, at, actions, QC_IN_ACTIONS);
  if (result == QC_E_FULL) { full_ = true; return false; }
  full_ = false;
  if (result < 0) return true;   // refused for good: nothing was accepted
  statInput(at, clockNs(), event.motion);
  if (!event.motion) for (int i = 0; i < result; ++i) {
    const std::string_view name = qc_ses_action_name(int(actions[i].action));
    if (textKeys.load() && (name == "chat" || name == "teamChat")) textHint = true;
    tell({0, 1, 1, 0, 0, actions[i].action, actions[i].code});
  }
  return true;
}

void Input::flush() {
  while (!backlog_.empty() && send(backlog_.front())) backlog_.pop_front();
}

void Input::tell(const ViewEvent& event) {
  const uint32_t head = viewHead_.load(std::memory_order_relaxed);
  if (head - viewTail_.load(std::memory_order_acquire) >= viewCapacity) { overflow_ = true; return; }
  view_[head % viewCapacity] = event;
  viewHead_.store(head + 1, std::memory_order_release);
}

void Input::releaseDown(int64_t at) {
  for (size_t scan = 0; scan < down_.size(); ++scan) {
    if (!down_[scan]) continue;
    down_[scan] = false;
    push({0, 0, at, codes_[scan].id, QC_KEY_UP, false});
  }
  wheelRemainder_ = 0;
}

bool Input::stillHeld(int scan) const {
#if defined(NC_WINDOWS)
  if (scan >= 1000) {
    static constexpr int buttons[] = {VK_LBUTTON, VK_MBUTTON, VK_RBUTTON, VK_XBUTTON1, VK_XBUTTON2};
    if (scan - 1000 >= 5) return false;
    int vk = buttons[scan - 1000];
    if (GetSystemMetrics(SM_SWAPBUTTON)) vk = vk == VK_LBUTTON ? VK_RBUTTON : vk == VK_RBUTTON ? VK_LBUTTON : vk;
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
  }
  const UINT vk = MapVirtualKeyW(UINT(scan & 0xFF) | (scan & 0x100 ? 0xE000u : 0u), MAPVK_VSC_TO_VK_EX);
  return vk && (GetAsyncKeyState(int(vk)) & 0x8000) != 0;
#else
  (void)scan;
  return false;   // Wayland cannot be asked which keys are down: all are released, the player presses again
#endif
}

void Input::service() {
  if (const uint32_t n = releaseAsked_.load(); n != seenRelease_) { seenRelease_ = n; releaseDown(qpcNow()); }
  if (const uint32_t n = resendAsked_.load(); n != seenResend_) {
    seenResend_ = n;
    // HELD, not DOWN: no press action fires twice.
    for (size_t scan = 0; scan < down_.size(); ++scan)
      if (down_[scan]) push({0, 0, qpcNow(), codes_[scan].id, QC_KEY_HELD, false});
  }
  if (const uint32_t n = suspendAsked_.load(); n != seenSuspend_) {
    seenSuspend_ = n;
    for (size_t scan = 0; scan < down_.size(); ++scan) {
      if (!down_[scan] || stillHeld(int(scan))) continue;
      down_[scan] = false;
      push({0, 0, qpcNow(), codes_[scan].id, QC_KEY_UP, false});
    }
  }
  if (const uint32_t code = testHold_.exchange(0)) push({0, 0, qpcNow(), code, QC_KEY_DOWN, false});
  inside_.fetch_add(1);
  if (accept_.load()) flush();
  inside_.fetch_sub(1);
  if (backlog_.empty()) {
    suspendDone_ = seenSuspend_;
    resendDone_ = seenResend_;
  }
}

void Input::wake() {
#if defined(NC_WINDOWS)
  if (rawWake_) SetEvent(rawWake_);
#else
  if (wakeInput) wakeInput();
#endif
}
void Input::releaseAllKeys() {
  modBits_ = 0;
  typeDown_.clear();
  typeRepeatScan_ = -1;
  releaseAsked_.fetch_add(1);
  wake();
}
void Input::requestSuspendRelease() { suspendAsked_.fetch_add(1); wake(); }
bool Input::suspendReleaseDone() { return suspendDone_.load() == suspendAsked_.load(); }
void Input::splitBegan() {
  accept_ = true;
  resendAsked_.fetch_add(1);
  wake();
}
bool Input::heldResent() { return resendDone_.load() == resendAsked_.load(); }
void Input::splitEnding() {
  accept_ = false;
  while (inside_.load()) std::this_thread::yield();
}

// ---- VIEW thread

void Input::consume(std::vector<QcAction>& actions) {
  uint32_t tail = viewTail_.load(std::memory_order_relaxed);
  while (tail != viewHead_.load(std::memory_order_acquire)) {
    const ViewEvent event = view_[tail % viewCapacity];
    viewTail_.store(++tail, std::memory_order_release);
    if (event.kind == 1) actions.push_back({event.action, event.code});
    else viewKey(event);
  }
}

void Input::pollFocus() {
  const bool focused = !gate_ || gate_();
  if (focused_ && !focused) {
    tabEdge = 2;
    releaseAllKeys();
    setCapture(false);
  }
  focused_ = focused;
}

void Input::typingRepeat(int64_t nowUs) {
#if defined(NC_WINDOWS)
  if (!typing.load() || typeRepeatScan_ < 0 || !textKey || nowUs < typeNextUs_) return;
  DWORD speed = 31; SystemParametersInfoW(SPI_GETKEYBOARDSPEED, 0, &speed, 0); const double cps = 2.5 + (double)speed * (30.0 - 2.5) / 31.0;
  viewKey({uint16_t(typeRepeatScan_), 0, 1, 1, 1, 0, 0}); typeNextUs_ = nowUs + (int64_t)(1e6 / cps);
#else
  (void)nowUs;
#endif
}

// Platform key id -> the text field's key and the modifier bits it tracks (Windows: set-1 scan codes, +0x100 for E0 keys; Linux: SDL scancodes).
static uint32_t tfKeyOf(int scan) {
#if defined(NC_WINDOWS)
  switch (scan) { case 0x1C: return TF_KEY_ENTER; case 0x11C: return TF_KEY_KP_ENTER; case 0x0F: return TF_KEY_TAB; case 0x01: return TF_KEY_ESCAPE; case 0x0E: return TF_KEY_BACKSPACE; case 0x153: return TF_KEY_DELETE;
    case 0x14B: return TF_KEY_LEFT; case 0x14D: return TF_KEY_RIGHT; case 0x148: return TF_KEY_UP; case 0x150: return TF_KEY_DOWN; case 0x147: return TF_KEY_HOME; case 0x14F: return TF_KEY_END; case 0x149: return TF_KEY_PAGE_UP; case 0x151: return TF_KEY_PAGE_DOWN;
    case 0x1E: return TF_KEY_A; case 0x2E: return TF_KEY_C; case 0x2F: return TF_KEY_V; case 0x2D: return TF_KEY_X; case 0x152: return TF_KEY_INSERT; case 0x29: return TF_KEY_BACKQUOTE; case 0x57: return TF_KEY_F11; default: return TF_KEY_OTHER; }
#else
  switch (scan) { case SDL_SCANCODE_RETURN: return TF_KEY_ENTER; case SDL_SCANCODE_KP_ENTER: return TF_KEY_KP_ENTER; case SDL_SCANCODE_TAB: return TF_KEY_TAB; case SDL_SCANCODE_ESCAPE: return TF_KEY_ESCAPE; case SDL_SCANCODE_BACKSPACE: return TF_KEY_BACKSPACE; case SDL_SCANCODE_DELETE: return TF_KEY_DELETE;
    case SDL_SCANCODE_LEFT: return TF_KEY_LEFT; case SDL_SCANCODE_RIGHT: return TF_KEY_RIGHT; case SDL_SCANCODE_UP: return TF_KEY_UP; case SDL_SCANCODE_DOWN: return TF_KEY_DOWN; case SDL_SCANCODE_HOME: return TF_KEY_HOME; case SDL_SCANCODE_END: return TF_KEY_END; case SDL_SCANCODE_PAGEUP: return TF_KEY_PAGE_UP; case SDL_SCANCODE_PAGEDOWN: return TF_KEY_PAGE_DOWN;
    case SDL_SCANCODE_A: return TF_KEY_A; case SDL_SCANCODE_C: return TF_KEY_C; case SDL_SCANCODE_V: return TF_KEY_V; case SDL_SCANCODE_X: return TF_KEY_X; case SDL_SCANCODE_INSERT: return TF_KEY_INSERT; case SDL_SCANCODE_GRAVE: return TF_KEY_BACKQUOTE; case SDL_SCANCODE_F11: return TF_KEY_F11; default: return TF_KEY_OTHER; }
#endif
}
static uint32_t modBitOf(int scan) {   // 1 shift, 2 ctrl, 4 alt, 8 meta, each one bit per side (<< 4 for the right one)
#if defined(NC_WINDOWS)
  switch (scan) { case 0x2A: return 1; case 0x36: return 1 << 4; case 0x1D: return 2; case 0x11D: return 2 << 4; case 0x38: return 4; case 0x138: return 4 << 4; case 0x15B: return 8; case 0x15C: return 8 << 4; default: return 0; }
#else
  switch (scan) { case SDL_SCANCODE_LSHIFT: return 1; case SDL_SCANCODE_RSHIFT: return 1 << 4; case SDL_SCANCODE_LCTRL: return 2; case SDL_SCANCODE_RCTRL: return 2 << 4; case SDL_SCANCODE_LALT: return 4; case SDL_SCANCODE_RALT: return 4 << 4; case SDL_SCANCODE_LGUI: return 8; case SDL_SCANCODE_RGUI: return 8 << 4; default: return 0; }
#endif
}
static uint32_t charOfKey(int scan, uint32_t modBits) {   // the character this key makes with the current shift / caps (0 = none: Enter, F-keys, arrows, or Ctrl / Alt held)
  if (modBits & (0x22 | 0x44 | 0x88)) return 0;
#if defined(NC_WINDOWS)
  HKL layout = GetKeyboardLayout(0); const UINT sc = (UINT)(scan & 0xFF) | ((scan & 0x100) ? 0xE000u : 0u);
  const UINT vk = MapVirtualKeyExW(sc, MAPVK_VSC_TO_VK_EX, layout); if (!vk) return 0;
  BYTE st[256] = {}; if (modBits & 0x11) st[VK_SHIFT] = 0x80; if (GetKeyState(VK_CAPITAL) & 1) st[VK_CAPITAL] = 1;
  WCHAR out[4] = {}; const int n = ToUnicodeEx(vk, sc & 0xFF, st, out, 4, 4, layout);   // flag 4: leaves the dead-key state alone
  return n == 1 && out[0] >= 0x20 && out[0] != 0x7F ? (uint32_t)out[0] : 0;
#else
  const SDL_Keycode k = SDL_GetKeyFromScancode((SDL_Scancode)scan, (modBits & 0x11) ? SDL_KMOD_SHIFT : SDL_KMOD_NONE, false);
  return k >= 0x20 && k < 0x7F ? (uint32_t)k : 0;
#endif
}
uint32_t Input::mods(bool repeat) const { return ((modBits_ & 0x11) ? TF_MOD_SHIFT : 0u) | ((modBits_ & 0x22) ? TF_MOD_CTRL : 0u) | ((modBits_ & 0x44) ? TF_MOD_ALT : 0u) | ((modBits_ & 0x88) ? TF_MOD_META : 0u) | (repeat ? TF_MOD_REPEAT : 0u); }

void Input::replayNoteKey(int scan, bool down, bool repeat) {
  { const uint32_t bit = modBitOf(scan); if (bit) modBits_ = down ? (modBits_ | bit) : (modBits_ & ~bit); }
  if (down && !repeat && !modBitOf(scan)) tf::noteKeyDown(scan, charOfKey(scan, modBits_));
}

void Input::replayTextKey(int scan, bool down, bool repeat) {
#if defined(NC_WINDOWS)
  const int backquote = 0x29;
#else
  const int backquote = SDL_SCANCODE_GRAVE;
#endif
  { const uint32_t bit = modBitOf(scan); if (bit) modBits_ = down ? (modBits_ | bit) : (modBits_ & ~bit); }
  if (down && !repeat && !modBitOf(scan)) tf::noteKeyDown(scan, charOfKey(scan, modBits_));
  if (down && scan == backquote) tf::noteConsoleKey(charOfKey(scan, 0), charOfKey(scan, 0x11));
  tf::key(tfKeyOf(scan), mods(repeat), down, (uint32_t)scan + 1u);
}

// INPUT: the choice between the game and the text field is made here, at capture time.
bool Input::keyScan(int scan, bool down, bool repeat, int64_t at) {
#if defined(NC_WINDOWS)
  const int ESC = 0x01, BACKQUOTE = 0x29;
#else
  const int ESC = SDL_SCANCODE_ESCAPE, BACKQUOTE = SDL_SCANCODE_GRAVE;
#endif
  service();
  if (scan <= 0 || scan >= int(codes_.size())) return false;
  const bool ui = textState.load() != 0 || textHint.load() || (scan == BACKQUOTE && textKeys.load());
#if !defined(NC_WINDOWS)
  if (!viewKeysFromHost.load())
#endif
  tell({uint16_t(scan), 0, uint8_t(down), uint8_t(repeat), uint8_t(ui), 0, 0});
  if (!codes_[scan].id) return ui || scan == ESC;
  if (ui) {
    if (down && !down_[scan] && !repeat) { down_[scan] = true; push({0, 0, at ? at : qpcNow(), codes_[scan].id, QC_KEY_UI, false}); }
    else if (!down && down_[scan]) { down_[scan] = false; sendKey(scan, QC_KEY_UP, at); }
    return true;
  }
  if (scan == ESC) return true;
  const bool wasDown = down_[scan];
  if (down && repeat && !wasDown) return true;   // auto-repeat of a key that was released for us (focus, suspend) is not a new press
  down_[scan] = down;
  sendKey(scan, down ? (repeat || wasDown ? QC_KEY_HELD : QC_KEY_DOWN) : QC_KEY_UP, at);
  return true;
}

void Input::sendKey(int scan, int kind, int64_t at) {
  if (const uint32_t id = codes_[scan].id) push({0, 0, at ? at : qpcNow(), id, kind, false});
}

void Input::mouseButton(int dom, bool down, int64_t at) {
  down_[1000 + dom] = down;   // held across a restart and re-sent after a split begin, as a key is
  sendKey(1000 + dom, down ? QC_KEY_DOWN : QC_KEY_UP, at);
}

void Input::wheel(double notches, int64_t at) {
  wheelRemainder_ += notches;
  while (std::abs(wheelRemainder_) >= 1) {
    const bool up = wheelRemainder_ > 0;
    sendKey(up ? 1100 : 1101, QC_KEY_PULSE, at);
    wheelRemainder_ += up ? -1 : 1;
  }
}

#if !defined(NC_WINDOWS)
void Input::hostKey(const SDL_Event& e) {
  const int scan = int(e.key.scancode);
  if (scan <= 0 || scan >= int(codes_.size())) return;
  // not textHint: it is set by the opener's own action, and the opener is not a text key
  const bool ui = textState.load() != 0 || (scan == SDL_SCANCODE_GRAVE && textKeys.load());
  viewKey({uint16_t(scan), 0, uint8_t(e.type == SDL_EVENT_KEY_DOWN), uint8_t(e.key.repeat), uint8_t(ui), 0, 0});
}
#endif

// VIEW: what the key does outside the game (the text field, the scoreboard, Esc).
void Input::viewKey(const ViewEvent& event) {
#if defined(NC_WINDOWS)
  const int ESC = 0x01, BACKQUOTE = 0x29, F10 = 0x44;
#else
  const int ESC = SDL_SCANCODE_ESCAPE, BACKQUOTE = SDL_SCANCODE_GRAVE, F10 = SDL_SCANCODE_F10;
#endif
  const int scan = event.scan;
  const bool down = event.down != 0, repeat = event.repeat != 0;
  if (down && !repeat && scan == F10) worldReportEdge = true;   // dev action: the standalone program writes world-report.txt after the next frame
  { const uint32_t bit = modBitOf(scan); if (bit) modBits_ = down ? (modBits_ | bit) : (modBits_ & ~bit); }
  if (down && !repeat && !modBitOf(scan)) tf::noteKeyDown(scan, charOfKey(scan, modBits_));
  if (down && scan == BACKQUOTE) tf::noteConsoleKey(charOfKey(scan, 0), charOfKey(scan, 0x11));
  if (!down && tfKeyOf(scan) == TF_KEY_TAB) tabEdge = 2;   // a Tab held while chat / console opened must still close the scoreboard
  const bool boxOpen = textState.load() != 0;
  if (textKey && (event.ui || boxOpen)) {
    const bool isDown = std::find(typeDown_.begin(), typeDown_.end(), scan) != typeDown_.end();
    if (boxOpen && down && isDown && !repeat) return;   // the same press twice (two raw-input routes)
    if (down && !isDown) typeDown_.push_back(scan);
    if (!down) typeDown_.erase(std::remove(typeDown_.begin(), typeDown_.end(), scan), typeDown_.end());
    uint32_t textMods = mods(repeat);
#if defined(NC_WINDOWS)
    if (scan == BACKQUOTE && down) {
      // A system shortcut can consume modifier releases during a window move.
      textMods &= ~(TF_MOD_CTRL | TF_MOD_ALT | TF_MOD_META);
      if (GetAsyncKeyState(VK_CONTROL) & 0x8000) textMods |= TF_MOD_CTRL;
      if (GetAsyncKeyState(VK_MENU) & 0x8000) textMods |= TF_MOD_ALT;
      if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) textMods |= TF_MOD_META;
    }
#endif
    textKey(tfKeyOf(scan), textMods, down, (uint32_t)scan + 1u);
#if defined(NC_WINDOWS)
    const bool modifier = modBitOf(scan) != 0 || scan == 0x3A;
    if (boxOpen && down && !isDown && !modifier) { DWORD delay = 1, speed = 31; SystemParametersInfoW(SPI_GETKEYBOARDDELAY, 0, &delay, 0); SystemParametersInfoW(SPI_GETKEYBOARDSPEED, 0, &speed, 0); typeRepeatScan_ = scan; typeNextUs_ = qpcNow() * 1000000 / qpcFrequency() + (int64_t)(250 + 250 * (int)delay) * 1000; }
    else if (!down && scan == typeRepeatScan_) typeRepeatScan_ = -1;
#endif
    return;
  }
  if (!typeDown_.empty()) typeDown_.clear();
  typeRepeatScan_ = -1;
  if (tfKeyOf(scan) == TF_KEY_TAB && !repeat) tabEdge = down ? 1 : (tabEdge == 1 ? 3 : 2);
  if (scan == ESC && down) { quitRequested = true; menuRequested = true; }
}

const char* Input::domCode(uint32_t id, int* scan) const {
  for (size_t i = 0; i < codes_.size(); ++i) {
    if (id && codes_[i].id == id) {
      if (scan) *scan = int(i);
      return codes_[i].dom;
    }
  }
  return "";
}

void Input::cacheCodes() {
  struct KeyCode { int scan; const char* name; };
#if defined(NC_WINDOWS)
  static constexpr KeyCode keys[] = {
    {0x10,"KeyQ"},{0x11,"KeyW"},{0x12,"KeyE"},{0x13,"KeyR"},{0x14,"KeyT"},{0x15,"KeyY"},{0x16,"KeyU"},{0x17,"KeyI"},{0x18,"KeyO"},{0x19,"KeyP"},{0x1E,"KeyA"},{0x1F,"KeyS"},{0x20,"KeyD"},{0x21,"KeyF"},{0x22,"KeyG"},{0x23,"KeyH"},{0x24,"KeyJ"},{0x25,"KeyK"},{0x26,"KeyL"},
    {0x2C,"KeyZ"},{0x2D,"KeyX"},{0x2E,"KeyC"},{0x2F,"KeyV"},{0x30,"KeyB"},{0x31,"KeyN"},{0x32,"KeyM"},{0x02,"Digit1"},{0x03,"Digit2"},{0x04,"Digit3"},{0x05,"Digit4"},{0x06,"Digit5"},{0x07,"Digit6"},{0x08,"Digit7"},{0x09,"Digit8"},{0x0A,"Digit9"},{0x0B,"Digit0"},
    {0x39,"Space"},{0x0F,"Tab"},{0x2A,"ShiftLeft"},{0x36,"ShiftRight"},{0x1D,"ControlLeft"},{0x11D,"ControlRight"},{0x38,"AltLeft"},{0x138,"AltRight"},{0x29,"Backquote"},{0x1C,"Enter"},{0x3A,"CapsLock"},
    {0x148,"ArrowUp"},{0x150,"ArrowDown"},{0x14B,"ArrowLeft"},{0x14D,"ArrowRight"},{0x33,"Comma"},{0x34,"Period"},{0x35,"Slash"},{0x27,"Semicolon"},{0x28,"Quote"},{0x1A,"BracketLeft"},{0x1B,"BracketRight"},{0x2B,"Backslash"},{0x0C,"Minus"},{0x0D,"Equal"},
    {0x3B,"F1"},{0x3C,"F2"},{0x3D,"F3"},{0x3E,"F4"},{0x3F,"F5"},{0x40,"F6"},{0x41,"F7"},{0x42,"F8"},{0x43,"F9"},{0x44,"F10"},{0x57,"F11"},{0x58,"F12"},
    {0x47,"Numpad7"},{0x48,"Numpad8"},{0x49,"Numpad9"},{0x4A,"NumpadSubtract"},{0x4B,"Numpad4"},{0x4C,"Numpad5"},{0x4D,"Numpad6"},{0x4E,"NumpadAdd"},{0x4F,"Numpad1"},{0x50,"Numpad2"},{0x51,"Numpad3"},{0x52,"Numpad0"},{0x53,"NumpadDecimal"},{0x37,"NumpadMultiply"},{0x11C,"NumpadEnter"},{0x135,"NumpadDivide"},
    {0x147,"Home"},{0x149,"PageUp"},{0x14F,"End"},{0x151,"PageDown"},{0x152,"Insert"},{0x153,"Delete"},{0x45,"NumLock"},{0x46,"ScrollLock"},{0x245,"Pause"},{0x0E,"Backspace"},{0x56,"IntlBackslash"},{0x137,"PrintScreen"},{0x15B,"MetaLeft"},{0x15C,"MetaRight"},{0x15D,"ContextMenu"},{0x64,"F13"},{0x65,"F14"},{0x66,"F15"}};   // 0x245: the Pause key (raw input sends it as an E1 sequence; the handler below gives it this id)
#else
  static constexpr KeyCode keys[] = {
    {SDL_SCANCODE_Q,"KeyQ"},{SDL_SCANCODE_W,"KeyW"},{SDL_SCANCODE_E,"KeyE"},{SDL_SCANCODE_R,"KeyR"},{SDL_SCANCODE_T,"KeyT"},{SDL_SCANCODE_Y,"KeyY"},{SDL_SCANCODE_U,"KeyU"},{SDL_SCANCODE_I,"KeyI"},{SDL_SCANCODE_O,"KeyO"},{SDL_SCANCODE_P,"KeyP"},{SDL_SCANCODE_A,"KeyA"},{SDL_SCANCODE_S,"KeyS"},{SDL_SCANCODE_D,"KeyD"},{SDL_SCANCODE_F,"KeyF"},{SDL_SCANCODE_G,"KeyG"},{SDL_SCANCODE_H,"KeyH"},{SDL_SCANCODE_J,"KeyJ"},{SDL_SCANCODE_K,"KeyK"},{SDL_SCANCODE_L,"KeyL"},
    {SDL_SCANCODE_Z,"KeyZ"},{SDL_SCANCODE_X,"KeyX"},{SDL_SCANCODE_C,"KeyC"},{SDL_SCANCODE_V,"KeyV"},{SDL_SCANCODE_B,"KeyB"},{SDL_SCANCODE_N,"KeyN"},{SDL_SCANCODE_M,"KeyM"},{SDL_SCANCODE_1,"Digit1"},{SDL_SCANCODE_2,"Digit2"},{SDL_SCANCODE_3,"Digit3"},{SDL_SCANCODE_4,"Digit4"},{SDL_SCANCODE_5,"Digit5"},{SDL_SCANCODE_6,"Digit6"},{SDL_SCANCODE_7,"Digit7"},{SDL_SCANCODE_8,"Digit8"},{SDL_SCANCODE_9,"Digit9"},{SDL_SCANCODE_0,"Digit0"},
    {SDL_SCANCODE_SPACE,"Space"},{SDL_SCANCODE_TAB,"Tab"},{SDL_SCANCODE_LSHIFT,"ShiftLeft"},{SDL_SCANCODE_RSHIFT,"ShiftRight"},{SDL_SCANCODE_LCTRL,"ControlLeft"},{SDL_SCANCODE_RCTRL,"ControlRight"},{SDL_SCANCODE_LALT,"AltLeft"},{SDL_SCANCODE_RALT,"AltRight"},{SDL_SCANCODE_GRAVE,"Backquote"},{SDL_SCANCODE_RETURN,"Enter"},{SDL_SCANCODE_CAPSLOCK,"CapsLock"},
    {SDL_SCANCODE_UP,"ArrowUp"},{SDL_SCANCODE_DOWN,"ArrowDown"},{SDL_SCANCODE_LEFT,"ArrowLeft"},{SDL_SCANCODE_RIGHT,"ArrowRight"},{SDL_SCANCODE_COMMA,"Comma"},{SDL_SCANCODE_PERIOD,"Period"},{SDL_SCANCODE_SLASH,"Slash"},{SDL_SCANCODE_SEMICOLON,"Semicolon"},{SDL_SCANCODE_APOSTROPHE,"Quote"},{SDL_SCANCODE_LEFTBRACKET,"BracketLeft"},{SDL_SCANCODE_RIGHTBRACKET,"BracketRight"},{SDL_SCANCODE_BACKSLASH,"Backslash"},{SDL_SCANCODE_MINUS,"Minus"},{SDL_SCANCODE_EQUALS,"Equal"},
    {SDL_SCANCODE_F1,"F1"},{SDL_SCANCODE_F2,"F2"},{SDL_SCANCODE_F3,"F3"},{SDL_SCANCODE_F4,"F4"},{SDL_SCANCODE_F5,"F5"},{SDL_SCANCODE_F6,"F6"},{SDL_SCANCODE_F7,"F7"},{SDL_SCANCODE_F8,"F8"},{SDL_SCANCODE_F9,"F9"},{SDL_SCANCODE_F10,"F10"},{SDL_SCANCODE_F11,"F11"},{SDL_SCANCODE_F12,"F12"},
    {SDL_SCANCODE_KP_7,"Numpad7"},{SDL_SCANCODE_KP_8,"Numpad8"},{SDL_SCANCODE_KP_9,"Numpad9"},{SDL_SCANCODE_KP_MINUS,"NumpadSubtract"},{SDL_SCANCODE_KP_4,"Numpad4"},{SDL_SCANCODE_KP_5,"Numpad5"},{SDL_SCANCODE_KP_6,"Numpad6"},{SDL_SCANCODE_KP_PLUS,"NumpadAdd"},{SDL_SCANCODE_KP_1,"Numpad1"},{SDL_SCANCODE_KP_2,"Numpad2"},{SDL_SCANCODE_KP_3,"Numpad3"},{SDL_SCANCODE_KP_0,"Numpad0"},{SDL_SCANCODE_KP_PERIOD,"NumpadDecimal"},{SDL_SCANCODE_KP_MULTIPLY,"NumpadMultiply"},{SDL_SCANCODE_KP_ENTER,"NumpadEnter"},{SDL_SCANCODE_KP_DIVIDE,"NumpadDivide"},
    {SDL_SCANCODE_HOME,"Home"},{SDL_SCANCODE_PAGEUP,"PageUp"},{SDL_SCANCODE_END,"End"},{SDL_SCANCODE_PAGEDOWN,"PageDown"},{SDL_SCANCODE_INSERT,"Insert"},{SDL_SCANCODE_DELETE,"Delete"},{SDL_SCANCODE_NUMLOCKCLEAR,"NumLock"},{SDL_SCANCODE_SCROLLLOCK,"ScrollLock"},{SDL_SCANCODE_PAUSE,"Pause"},{SDL_SCANCODE_BACKSPACE,"Backspace"},{SDL_SCANCODE_NONUSBACKSLASH,"IntlBackslash"},{SDL_SCANCODE_PRINTSCREEN,"PrintScreen"},{SDL_SCANCODE_LGUI,"MetaLeft"},{SDL_SCANCODE_RGUI,"MetaRight"},{SDL_SCANCODE_APPLICATION,"ContextMenu"},{SDL_SCANCODE_F13,"F13"},{SDL_SCANCODE_F14,"F14"},{SDL_SCANCODE_F15,"F15"}};   // 0x245: the Pause key (raw input sends it as an E1 sequence; the handler below gives it this id)
#endif
  const auto cache = [&](int scan, const char* dom) {
    codes_[scan] = {dom, qc_ses_code(dom, int(strlen(dom)))};
  };
  for (const KeyCode& key : keys) cache(key.scan, key.name);
  static constexpr const char* buttons[] = {"Mouse0", "Mouse1", "Mouse2", "Mouse3", "Mouse4"};
  for (int i = 0; i < 5; ++i) cache(1000 + i, buttons[i]);
  cache(1100, "WheelUp");
  cache(1101, "WheelDown");
}

#if defined(NC_WINDOWS)
// ---- Windows: raw input and window messages
LRESULT CALLBACK Input::rawProc(HWND window, UINT msg, WPARAM w, LPARAM l) {
  if (msg == WM_NCCREATE) {
    auto* create = reinterpret_cast<const CREATESTRUCTW*>(l);
    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
  } else if (msg == WM_INPUT) {
    auto* input = reinterpret_cast<Input*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (input) input->captureRaw(reinterpret_cast<HRAWINPUT>(l));
  }
  return DefWindowProcW(window, msg, w, l);
}

void Input::attachRaw(HWND host, std::function<bool()> gate, bool embedded) {
  capWnd_ = host;
  gate_ = std::move(gate);
  embedded_ = embedded;
  rawLastCheck_ = 0;
  rawStop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  rawWake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!rawStop_ || !rawWake_) fatal("could not create the raw input events");
  std::promise<HWND> ready;
  auto window = ready.get_future();
  rawThread_ = std::thread([this, ready = std::move(ready)]() mutable {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    const auto instance = GetModuleHandleW(nullptr);
    WNDCLASSW cls{};
    cls.hInstance = instance;
    cls.lpszClassName = L"QrazyNativeRawCapture";
    cls.lpfnWndProc = rawProc;
    RegisterClassW(&cls);
    const HWND target = CreateWindowExW(0, cls.lpszClassName, L"", 0, 0, 0, 0, 0,
                                       HWND_MESSAGE, nullptr, instance, this);
    ready.set_value(target);
    if (!target) return;
    const HANDLE events[2] = {rawStop_, rawWake_};
    for (;;) {
      // A full ring is retried every millisecond.
      const DWORD got = MsgWaitForMultipleObjectsEx(2, events, full_.load() ? 1 : INFINITE, QS_RAWINPUT, MWMO_INPUTAVAILABLE);
      if (got == WAIT_OBJECT_0 || got == WAIT_FAILED) break;
      service();
      MSG message;
      while (PeekMessageW(&message, target, WM_INPUT, WM_INPUT, PM_REMOVE)) {
        DispatchMessageW(&message);
        if (WaitForSingleObject(rawStop_, 0) == WAIT_OBJECT_0) break;
      }
    }
    DestroyWindow(target);
  });
  hwnd_ = window.get();
  if (!hwnd_) fatal("could not create the raw input capture window");
  ensureRaw();
}

void Input::detachRaw() {
  if (!rawStop_) return;
  SetEvent(rawStop_);
  if (rawThread_.joinable()) rawThread_.join();
  CloseHandle(rawStop_);
  CloseHandle(rawWake_);
  rawStop_ = rawWake_ = nullptr;
  hwnd_ = nullptr;
  rawHadFocus_ = false;
  gate_ = {};
}

void Input::captureRaw(HRAWINPUT input) {
  RAWINPUT packet{};
  UINT size = sizeof packet;
  if (GetRawInputData(input, RID_INPUT, &packet, &size, sizeof(RAWINPUTHEADER)) == UINT(-1)) return;
  if (!gate_()) {
    if (rawHadFocus_) releaseDown(qpcNow());
    rawHadFocus_ = false;
    return;
  }
  rawHadFocus_ = true;
  if (packet.header.dwType == RIM_TYPEMOUSE && !embedded_ && !captured_ && !followingPov.load()) return;
  routeRaw(packet, qpcNow(), GetMessageTime());
}

void Input::ensureRaw() {
  if (!hwnd_) return;
  const int64_t now = qpcNow();
  if (rawLastCheck_ && (now - rawLastCheck_) * 4 < qpcFrequency()) return;
  rawLastCheck_ = now;
  UINT count = 0; GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE));
  std::vector<RAWINPUTDEVICE> have(count ? count : 1); bool mouse = false, keys = false;
  if (count && GetRegisteredRawInputDevices(have.data(), &count, sizeof(RAWINPUTDEVICE)) != (UINT)-1)
    for (UINT i = 0; i < count; ++i) { if (have[i].hwndTarget != hwnd_) continue; if (have[i].usUsagePage == 1 && have[i].usUsage == 2) mouse = true; if (have[i].usUsagePage == 1 && have[i].usUsage == 6) keys = true; }
  if (mouse && keys) return;
  RAWINPUTDEVICE rid[2] = {{0x01, 0x02, RIDEV_INPUTSINK, hwnd_}, {0x01, 0x06, RIDEV_INPUTSINK, hwnd_}};
  logf("raw input registration was lost (mouse %d, keys %d): registering again -> %d", (int)mouse, (int)keys, (int)RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE)));
}

void Input::setCapture(bool on) {
  struct Platform {
    HWND window; bool raw;
    void confine() {
      RECT r{}, clip{}; POINT a{}, b{};
      if (window && GetClientRect(window, &r)) {
        a = {r.left, r.top}; b = {r.right, r.bottom};
        if (ClientToScreen(window, &a) && ClientToScreen(window, &b) && b.x > a.x && b.y > a.y) {
          RECT bounds = {a.x, a.y, b.x, b.y};
          if (!GetClipCursor(&clip) || !EqualRect(&clip, &bounds)) ClipCursor(&bounds);
        }
      }
    }
    void release() { ClipCursor(nullptr); }
    void hide() { if (!raw) while (ShowCursor(FALSE) >= 0) {} }
    void show() { if (!raw) while (ShowCursor(TRUE) < 0) {} }
  } platform{capWnd_, embedded_};
  bool captured = captured_.load();
  reconcileCapture(on, (!gate_ || gate_()) && !mouseFree(), captured, platform);
  captured_ = captured;
}

void Input::routeRaw(const RAWINPUT& packet, int64_t at, long messageTime) {
  if (packet.header.dwType == RIM_TYPEKEYBOARD) {
    const auto& key = packet.data.keyboard;
    if (key.MakeCode != KEYBOARD_OVERRUN_MAKE_CODE && key.VKey != 0xff)
      keyScan(key.VKey == VK_PAUSE ? 0x245 : (key.MakeCode | ((key.Flags & RI_KEY_E0) ? 0x100 : 0)),
              !(key.Flags & RI_KEY_BREAK), false, at);
    return;
  }
  if (packet.header.dwType != RIM_TYPEMOUSE || (packet.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) return;
  const auto& mouse = packet.data.mouse;
  const bool uiMouse = uiWantsMouse();
  const bool look = !uiMouse && !followingPov.load();
  if (look) motion(mouse.lLastX, mouse.lLastY, at, messageTime);
  const USHORT flags = mouse.usButtonFlags;
  static constexpr struct { USHORT down, up; int dom; } buttons[] = {
    {RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP, 0},
    {RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, 1},
    {RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP, 2},
    {RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP, 3},
    {RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP, 4}
  };
  // POV keeps the cursor free while still accepting the spectator's button binds.
  for (const auto& button : buttons) {
    if ((flags & button.down) && !uiMouse) mouseButton(button.dom, true, at);
    if (flags & button.up) mouseButton(button.dom, false, at);
  }
  if ((flags & RI_MOUSE_WHEEL) && look)
    wheel(double(static_cast<short>(mouse.usButtonData)) / WHEEL_DELTA, at);
}

bool Input::handle(UINT msg) {
  if (msg == WM_KILLFOCUS) {
    tabEdge = 2;
    releaseAllKeys();
    setCapture(false);
  }
  return msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP;  // attack comes from raw input
}

#else
// ---- Linux: SDL events. Relative mouse mode gives unaccelerated motion (the host sets SDL_HINT_MOUSE_RELATIVE_SYSTEM_SCALE 0), key events carry their own nanosecond timestamps.
void Input::attachSdl(SDL_Window* window, std::function<bool()> gate, bool mainThread) { window_ = window; gate_ = std::move(gate); mainThread_ = mainThread; }

void Input::setCapture(bool on) {
  if (on && ((gate_ && !gate_()) || mouseFree())) on = false;
  captured_ = on;
  wantCapture_ = on;
  if (window_ && mainThread_ && SDL_GetWindowRelativeMouseMode(window_) != on)
    SDL_SetWindowRelativeMouseMode(window_, on);
}

bool Input::onSdlEvent(const SDL_Event& e) {   // INPUT thread: VIEW sees the loss of focus itself (pollFocus) and releases the mouse there
  service();
  if (gate_ && !gate_()) { if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) releaseDown(qpcNow()); return false; }
  switch (e.type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: return keyScan((int)e.key.scancode, e.type == SDL_EVENT_KEY_DOWN, e.key.repeat, (int64_t)e.key.timestamp);
    case SDL_EVENT_MOUSE_MOTION: if (!captured_ || mouseFree()) return false; motion(e.motion.xrel, e.motion.yrel, (int64_t)e.motion.timestamp); return true;   // relative mode: the raw device motion
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: { const int dom = e.button.button == SDL_BUTTON_LEFT ? 0 : e.button.button == SDL_BUTTON_MIDDLE ? 1 : e.button.button == SDL_BUTTON_RIGHT ? 2 : e.button.button == SDL_BUTTON_X1 ? 3 : e.button.button == SDL_BUTTON_X2 ? 4 : -1;
      if (dom < 0) return false; const bool down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN; const bool gameMouse = (captured_ || followingPov.load()) && !uiWantsMouse(); if (!down || gameMouse) mouseButton(dom, down, (int64_t)e.button.timestamp); return gameMouse; }
    case SDL_EVENT_MOUSE_WHEEL: if (!captured_ || mouseFree()) return false; wheel(e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y, (int64_t)e.wheel.timestamp); return true;
    case SDL_EVENT_WINDOW_FOCUS_LOST: releaseDown(qpcNow()); return false;
  }
  return false;
}
#endif

}  // namespace nc
