// The match's text field (chat, team chat, console): keys, characters and IME text go to the core as facts (CR_TEXT_INPUT, core_records.h), its answers go to the page and the clipboard.
// Which character belongs to which key, typing repeat and what Tab and Esc do is the core's (render-core/text/text_input.hpp). Every core call is on the render thread; the host window's thread only queues.
#include "nc_hud.h"
#include "nc_input.h"
#include "nc_coreload.h"
#include "nc_coretable.h"
#include "nc_gpuexec.h"
#include "nc_platform.h"
#include "command_context.h"
#include "image_strength.h"
#include "text_api.h"
#include "core_records.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstring>
#include <functional>
#include <mutex>
#include <vector>

namespace nc {
namespace tf {
static std::atomic<uint32_t> g_state{0}; static void (*g_js)(const char*) = nullptr;
static std::mutex g_caretMu; static float g_caret[4] = {};
void setJsOut(void (*f)(const char*)) { g_js = f; }
static const char* modeName(uint32_t m) { return m == TF_CHAT ? "chat" : m == TF_TEAM ? "team" : m == TF_CONSOLE ? "console" : ""; }
static std::string jsString(const std::string& t) {   // a JS / JSON string literal
  std::string r = "\""; char b[8];
  for (const unsigned char c : t) { if (c == '"' || c == 92) { r += (char)92; r += (char)c; } else if (c < 0x20) { snprintf(b, sizeof b, "%cu%04x", 92, c); r += b; } else r += (char)c; }
  return r + "\"";
}
static void emit(const std::string& js) { if (g_js) g_js(js.c_str()); }
void pageClick(int element, int index) { emit("window.qrazyNativeClick&&window.qrazyNativeClick({element:" + std::to_string(element) + ",index:" + std::to_string(index) + "})"); }
void pageClick(int element, int index, double value) {
  char js[192]; snprintf(js, sizeof js, "window.qrazyNativeClick&&window.qrazyNativeClick({element:%d,index:%d,x:%.17g})", element, index, value); emit(js);
}
void setCaret(float x, float y, float w, float h) { std::lock_guard<std::mutex> lk(g_caretMu); g_caret[0] = x; g_caret[1] = y; g_caret[2] = w; g_caret[3] = h; }
void caretRect(float out[4]) { std::lock_guard<std::mutex> lk(g_caretMu); for (int i = 0; i < 4; ++i) out[i] = g_caret[i]; }
uint32_t state() { return g_state.load(); }
bool composing() { return (g_state.load() & TF_STATE_COMPOSING) != 0; }
// What the field did: the page learns it, the clipboard works. paste(text) puts the clipboard into the field.
static void onEvent(uint32_t type, uint32_t a, uint32_t b, const char* bytes, uint32_t len, const std::function<void(const std::string&)>& paste) {
    switch (type) {
      case TF_EV_OPENED: logf("text field: opened (%s)", modeName(a)); emit(std::string("window.qrazyNativeTextState&&window.qrazyNativeTextState({open:true,mode:\"") + modeName(a) + "\",reason:0})"); break;
      case TF_EV_CLOSED: logf("text field: closed (%s, reason %u)", modeName(a), b); emit(std::string("window.qrazyNativeTextState&&window.qrazyNativeTextState({open:false,mode:\"") + modeName(a) + "\",reason:" + std::to_string(b) + "})"); break;
      case TF_EV_SUBMIT: { const std::string t(bytes, len); emit(std::string("window.qrazyNativeTextSubmit&&window.qrazyNativeTextSubmit({mode:\"") + modeName(a) + "\",text:" + jsString(t) + "})"); break; }
      case TF_EV_LINK: { const std::string t(bytes, len); if (t.rfind("http://", 0) == 0 || t.rfind("https://", 0) == 0) { openUrl(t); break; } emit(std::string("window.qrazyNativeChatLink&&window.qrazyNativeChatLink({text:") + jsString(t) + "})"); break; }   // a click on a LV_F_LINKS chat line: the page resolves the map and votes
      case TF_EV_CLIPBOARD_SET: setClipboardText(std::string(bytes, len)); break;
      case TF_EV_PASTE_REQUEST: { const std::string c = getClipboardText(); paste(c); break; }
      case TF_EV_ESCAPE_RELEASED: emit("window.qrazyNativeTextEscapeReleased&&window.qrazyNativeTextEscapeReleased()"); break;
      default: break;   // TF_EV_FONT_WANTED: the console's monospace face is loaded with the other fonts at start
    }
}
// The library starts with CTX_DESKTOP (2) and only this changes it. The flags are the page's (qrazyNativeCommandContext), passed unchanged; until it sends them: 2, plus CTX_AO (32) when the page has the AO bridge.
// Sent on change, and again when another core library is current (each has its own text state).
static void syncCommandContext() {
  static uint32_t sent = 2u; static const void* sentTo = nullptr;
  const int64_t page = qrazyCommandContext.load();
  const uint32_t flags = page >= 0 ? static_cast<uint32_t>(page) : 2u | (qrazyOcclusionAvailable.load() ? 32u : 0u);
  const void* core = currentCoreDispatch().module;
  if (flags == sent && core == sentTo) return;
  const std::string s = std::to_string(flags); text_cmd_call(TEXT_CMD_CONTEXT, (const uint8_t*)s.data(), (uint32_t)s.size()); sent = flags; sentTo = core;
}
// ---- the records ----
struct Typed { uint8_t op; std::string text; uint32_t at4[4]; double at; };
static std::mutex g_typedMu; static std::vector<Typed> g_typed;   // from the host window's thread
static std::atomic<bool> g_keysUp{false};
static bool g_waiting = false;
static double now() { return double(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) / 1000.0; }
struct Op {
  static std::vector<uint8_t>& buf() { static std::vector<uint8_t> b; return b; }   // render thread only; keeps its size
  explicit Op(uint8_t op) { buf().assign(CORE_RECORD_HEADER, 0); u8(op); }
  void raw(const void* p, size_t n) { const auto* q = static_cast<const uint8_t*>(p); buf().insert(buf().end(), q, q + n); }
  Op& u8(uint8_t v) { raw(&v, 1); return *this; }
  Op& u32(uint32_t v) { raw(&v, 4); return *this; }
  Op& f32(float v) { raw(&v, 4); return *this; }
  Op& f64(double v) { raw(&v, 8); return *this; }
  Op& str(std::string_view s) { u32((uint32_t)s.size()); raw(s.data(), s.size()); return *this; }
  uint32_t send();   // CR_TEXT_A_* bits
};
uint32_t Op::send() {
  static uint8_t out[32 * 1024];
  std::vector<uint8_t>& b = buf(); const uint16_t type = CR_TEXT_INPUT, version = 1; const uint32_t size = uint32_t(b.size() - CORE_RECORD_HEADER);
  memcpy(&b[0], &type, 2); memcpy(&b[2], &version, 2); memcpy(&b[4], &size, 4);
  uint32_t len = 0, flags = 0; if (!coreFrameExchange(b.data(), (uint32_t)b.size(), out, sizeof out, len)) return 0;
  bool paste = false; CoreRecordReader r = {out, len, 0}; CoreRecord c;
  while (core_record_next(&r, &c)) {
    if (c.type == CR_TEXT_STATE && c.version == 1 && c.size >= sizeof(CrTextAnswer)) { CrTextAnswer a; memcpy(&a, c.payload, sizeof a); g_state = a.state; g_waiting = (a.flags & CR_TEXT_A_WAITING) != 0; flags = a.flags; }
    else if (c.type == CR_TEXT_EVENT && c.version == 1 && c.size >= 12) {
      uint32_t v[3]; memcpy(v, c.payload, sizeof v); onEvent(v[0], v[1], v[2], (const char*)c.payload + 12, c.size - 12, [&paste](const std::string&) { paste = true; });
    }
  }
  if (paste) Op(CR_TEXT_OP_PASTE).str(getClipboardText()).send();
  return flags;
}
static void keysUpNow() { if (g_keysUp.exchange(false)) Op(CR_TEXT_OP_KEYS_UP).send(); }
void keysUp() { g_keysUp = true; }
uint32_t key(const Key& k) {
  keysUpNow();
  if (k.down && !strcmp(k.code, "Tab")) syncCommandContext();
  return Op(CR_TEXT_OP_KEY).u8(k.down).u8(k.repeat).u8(k.use).u8(k.held).u32(k.plain).u32(k.shifted).u32(k.delayMs).f32(k.rate).f64(now()).str(k.code).send();
}
void afterPointer() { Op(CR_TEXT_OP_TICK).f64(now()).f64(0).send(); }
static void queue(uint8_t op, const std::string& text, uint32_t a, uint32_t b, uint32_t c, uint32_t d) { std::lock_guard<std::mutex> lk(g_typedMu); if (g_typed.size() < 1024) g_typed.push_back({op, text, {a, b, c, d}, now()}); }
void queueChar(uint32_t cp) {
  if (cp < 0x20 || cp == 0x7F || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) return;
  std::string s;
  if (cp < 0x80) s += (char)cp;
  else if (cp < 0x800) { s += (char)(0xC0 | cp >> 6); s += (char)(0x80 | (cp & 63)); }
  else if (cp < 0x10000) { s += (char)(0xE0 | cp >> 12); s += (char)(0x80 | (cp >> 6 & 63)); s += (char)(0x80 | (cp & 63)); }
  else { s += (char)(0xF0 | cp >> 18); s += (char)(0x80 | (cp >> 12 & 63)); s += (char)(0x80 | (cp >> 6 & 63)); s += (char)(0x80 | (cp & 63)); }
  queue(CR_TEXT_OP_TEXT, s, 0, 0, 0, 0);
}
void queueCommit(const std::string& u) { queue(CR_TEXT_OP_TEXT, u, 0, 0, 0, 0); }
void queuePreedit(const std::string& u, uint32_t a, uint32_t b, uint32_t c, uint32_t d) { queue(CR_TEXT_OP_PREEDIT, u, a, b, c, d); }
bool open(uint32_t mode, uint32_t hostId) {
  keysUpNow(); Op(CR_TEXT_OP_OPEN).u32(mode).f64(now()).str(hostId ? keyCodeName(int(hostId) - 1) : "").send();
  return (g_state.load() & (TF_STATE_CHAT | TF_STATE_TEAM | TF_STATE_CONSOLE)) != 0;
}
void close(uint32_t reason) { Op(CR_TEXT_OP_CLOSE).u32(reason).u8(0).f64(now()).send(); }
void hideView() { Op(CR_TEXT_OP_CLOSE).u32(6).u8(1).f64(now()).send(); }
void restoreConsole() { Op(CR_TEXT_OP_RESTORE).f64(now()).send(); }
void reset() {   // a match or replay begins
  { std::lock_guard<std::mutex> lk(g_typedMu); g_typed.clear(); }
  g_keysUp = false; g_waiting = false;
  const bool ready = (Op(CR_TEXT_OP_RESET).f64(now()).send() & CR_TEXT_A_READY) != 0;
  logCoreState("text input", ready, "CR_TEXT_INPUT", "the core did not answer it: no chat or console");
}
void frame(double dtMs) {   // nothing typed and no box: no call into the core
  keysUpNow();
  static std::vector<Typed> in; in.clear(); { std::lock_guard<std::mutex> lk(g_typedMu); in.swap(g_typed); }
  for (const Typed& t : in) { Op op(t.op); op.f64(t.at); if (t.op == CR_TEXT_OP_PREEDIT) for (uint32_t v : t.at4) op.u32(v); op.str(t.text).send(); }
  if (g_state.load() || g_waiting) Op(CR_TEXT_OP_TICK).f64(now()).f64(dtMs).send();
}
}  // namespace tf
}  // namespace nc
