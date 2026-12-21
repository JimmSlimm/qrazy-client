#include "nc_splitstats.h"
#include "../sdlcef/background_frame_cap.h"
#include "image_strength.h"
#include <array>
#include <bitset>
#include <chrono>
#include <ctime>
#include <cstddef>
#include <iomanip>
#include <sstream>
#include <string_view>
#define _USE_MATH_DEFINES
// The client application: standalone (main) or embedded in the CEF host window (nc_embed.cpp). Window, Vulkan swapchain, the map drawn from the render core's frame plan, and (with --sim) the game simulation ticked in fixed 8 ms steps from raw input.
// Files:  --pk3 FILE (repeat; the first one named has the highest priority: the map's own pk3, then oa-base and the shared libraries) and/or --root DIR (loose files, searched last)
// Shader archive roles: --oa-pk3 FILE, --pooled-pk3 FILE. The archive supplying the BSP is tier 3.
// World:  --bsp maps/NAME.bsp  [--scripts FILE --files FILE: only to override the script text and file list the archives give] [--fixes map-fixes.json] [--pos x,y,z] [--yaw DEG] [--orbit]
// Play:   --sim (the sim drives the camera: WASD, Space, Ctrl, mouse, 1-9; Esc quits)  --sens N (mouse sensitivity; the core's default without it)  --pql (PQL physics instead of VQL)
// Window: --windowed  --pm immediate|mailbox|fifo  --size WxH  --frames N (exit after N frames)  --cap FPS (0 = uncapped)
#include "nc_vk.h"
#include "nc_shader.h"
#include "nc_world.h"
#include "nc_sim.h"
#include "nc_input.h"
#include "nc_split.h"
#include "nc_wayland_input.h"
#include "nc_hud.h"
#include "nc_audio.h"
#include "nc_sound.h"
#include "nc_hub.h"
#include "nc_match.h"
#include "nc_match_hud.h"
#include "nc_coreload.h"
#include "render_core.h"
#include "frame_packet.hpp"
#include "nc_json.h"
#if defined(__linux__)
#include "nc_present_wayland.h"
#endif
#include <algorithm>
#include <cmath>
#include <functional>
#include <new>
#include <cstring>
#include <cstdlib>
#include <string>
#include "nc_app.h"
#include "nc_replay_view.h"
#include "nc_apply.h"
#if defined(NC_WINDOWS)
#define NC_WIN 1
#else
#define NC_WIN 0
#endif
#include <atomic>
#include <future>
#include <stdexcept>
#include <map>
#include <set>
#include <mutex>
#include "text_api.h"
#if defined(NC_WINDOWS)
#include <timeapi.h>
#else
#include <SDL3/SDL.h>
#endif

// The allocation counter is armed only on the recorded render thread.
void* operator new(std::size_t size) {
  if (nc::frameAllocations) ++*nc::frameAllocations;
  while (true) {
    if (void* p = std::malloc(size ? size : 1)) return p;
    if (auto handler = std::get_new_handler()) handler();
    else throw std::bad_alloc();
  }
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

static std::string optFonts = "E:/#programming/qlrace2/assets/fonts", optHudAssets = "E:/#programming/qlrace2/render-core/hud-assets";   // dev defaults: the game project's files, until the client carries its own copies
static std::vector<std::pair<std::string, int>> optPk3;
static std::vector<std::string> optFiles2;   // optFiles2: --file virtual/path=file@offset+size
static std::string g_assetsDir;
void appSetAssetsDir(const std::string& dir) { g_assetsDir = dir; }
static std::string g_programDir;
void appSetProgramDir(const std::string& dir) { g_programDir = dir; }
 static std::string optRoot, optBsp, optScripts, optFiles, optFixes; static double optYaw = 0, optPos[3]; static bool optHasYaw = false, optHasPos = false, optOrbit = false, optSim = false, optPql = false; static bool optWeaponS = false, optHook = false; static std::string optHub, optName = "native", optMapName;   // the account token comes from the environment (QRAZY_TOKEN), never the command line
static std::string optVoice; static std::string optSound; static double optVolume = -1, optSens = 0; static bool optNoHud = false, optNoSound = false;   // --voice / --volume / --sens / --fov: only what was given goes into the settings (capture runs)
struct FakePeer { double x = 0, y = 0, z = 0, yawDeg = 0; int weapon = 0; std::string name, color; };
static std::vector<FakePeer> optFakePeers;   // --fakepeer "x,y,z,yawDeg,weapon,name,#rrggbb": a stand-in for another player, fed to the core's peer table as hub messages (for captures)
static double optLookPitch = -1000;   // --lookpitch DEG: the sim view pitch at the start (for captures)
static bool optFxTest = false;   // --fxtest: spawn one of each weapon effect in front of the start (for captures)
static bool g_cgazOn = false; static double g_cgazY = -1;   // the page's CGaz state ("host.cgaz": {on, ypos})
struct MmCfg { bool have = false; uint32_t zoom = 0, flags = 0, boxPx = 0, trailColor = 0, ghostColor = 0; double range = 0, speedScale = 0; float x = -1, y = -1, scale = 1; };
static MmCfg g_mm; static std::mutex g_mmMu;   /* the page's "host.minimap" layout and options */
static bool optAttack = false;   // --attack: hold the attack key down (for captures)
static int optWeapon = 0;   // --weapon N: preferred starting weapon for standalone captures
static bool optRunway = false;   // --runway: the built-in runway (no BSP; the core builds its collision)
static std::string optOp;   // --op JSON: a sim op the page would send (respawn, mode ...), applied at frame 20 (for captures and checks)
static bool g_showTriggers = false, optShowTriggers = false;   // the page's host.showTriggers (!showtriggers); --show-triggers forces the overlay on (for captures)
static double optFov = 0; static std::vector<std::pair<std::string, std::vector<std::string>>> optBinds;
struct PageMessage { std::string json; int64_t receivedAt; };
static std::mutex g_opMu; static std::vector<PageMessage> g_ops; void appSimOp(const std::string& json) { std::lock_guard<std::mutex> g(g_opMu); if (g_ops.size() < 256) g_ops.push_back({json, nc::qpcNow()}); }   // the page's ops for the running sim (respawn, mode, cmd ...), any thread; applied before the next tick
// One timestamped log line per stall the player may have felt, at most 5 a second.
static void hitchLog(const char* what, double ms) {
  static time_t second = 0; static int lines = 0;
  const time_t wall = time(nullptr);
  if (wall != second) { second = wall; lines = 0; }
  if (++lines > 5) return;
  char at[16] = ""; if (const tm* local = localtime(&wall)) strftime(at, sizeof at, "%H:%M:%S", local);
  nc::logf("hitch %s %s %.1f ms", at, what, ms);
}
static bool traceHitches = false;
static bool optBench = false;   // --bench: percentiles of the frame interval, CPU and GPU time at exit
static std::string optShot; static int optShotFrame = 30;
static void (*g_menuRequest)() = nullptr;
static void (*g_menuFrame)(const uint8_t*, int, int) = nullptr;
void appSetMenuFrame(void (*callback)(const uint8_t*, int, int)) { g_menuFrame = callback; }
// One sim event as the state push lists it, appended to a comma-separated list.
static void appendEventJson(std::string& js, const nc::Sim::Event& e) {
  char b[420]; snprintf(b, sizeof b, "%s{\"type\":%d,\"weapon\":%d,\"id\":%d,\"surface\":%d,\"radius\":%.3f,\"pos\":[%.3f,%.3f,%.3f],\"dir\":[%.6f,%.6f,%.6f],\"to\":[%.3f,%.3f,%.3f],\"vel\":[%.3f,%.3f,%.3f]}", js.empty() ? "" : ",", e.type, e.weapon, e.id, e.surface, e.radius, e.pos[0], e.pos[1], e.pos[2], e.dir[0], e.dir[1], e.dir[2], e.to[0], e.to[1], e.to[2], e.vel[0], e.vel[1], e.vel[2]); js += b;
}
// window.qrazyNativeCommand(...): the core's answer to a page command, as it came.
static std::string commandScript(int cmd, const nc::Sim::CommandReply& r) {
  auto text = [](const std::string& s) { std::string o = "\""; for (unsigned char c : s) { if (c == '"' || c == '\\') { o += '\\'; o += (char)c; } else if (c < 32) { char u[8]; snprintf(u, sizeof u, "\\u%04x", c); o += u; } else o += (char)c; } return o + "\""; };
  std::string js = "window.qrazyNativeCommand&&window.qrazyNativeCommand({cmd:" + std::to_string(cmd) + ",bits:" + std::to_string(r.bits) + ",state:[";
  for (int i = 0; i < 31; ++i) { const double v = r.state ? r.state[i] : 0; char b[40]; if (std::isnan(v)) snprintf(b, sizeof b, "NaN"); else if (std::isinf(v)) snprintf(b, sizeof b, v < 0 ? "-Infinity" : "Infinity"); else snprintf(b, sizeof b, "%.17g", v); if (i) js += ','; js += b; }
  return js + "],reply:" + text(r.reply) + ",source:" + text(r.source) + "})";
}
static void (*g_simOut)(const char*) = nullptr; void appSetSimOut(void (*f)(const char*)) { g_simOut = f; }
static void (*g_tabCb)(bool) = nullptr; void appSetTabCallback(void (*f)(bool)) { g_tabCb = f; }
static std::mutex g_boardMu; static std::string g_boardJson; static std::atomic<bool> g_boardDirty{false};
void appSetBoard(const std::string& json) { { std::lock_guard<std::mutex> g(g_boardMu); g_boardJson = json; } g_boardDirty = true; }
static std::mutex g_pageMu; static std::string g_settingsJson; static std::vector<PageMessage> g_hudQueue; static std::atomic<bool> g_settingsDirty{false}, g_hudDirty{false};   // HUD messages are processed in arrival order for log and element deltas
static std::mutex g_poseMu; static double g_pose[14]; static bool g_poseValid = false; static std::vector<uint8_t> g_poseMovers;   // g_poseMovers: the sim's 64-byte pose records of the same frame as g_pose
static std::atomic<bool> g_poseNow{false}; bool appTakePoseRequest() { return g_poseNow.exchange(false); }
bool appGetPose(double out[14]) { std::lock_guard<std::mutex> g(g_poseMu); if (!g_poseValid) return false; for (int k = 0; k < 14; ++k) out[k] = g_pose[k]; return true; }
bool appPoseScript(std::string& js) {
  std::lock_guard<std::mutex> g(g_poseMu); if (!g_poseValid) return false;
  const double* p = g_pose; char buf[512];
  snprintf(buf, sizeof buf, "window.qrazyNativePose&&window.qrazyNativePose({x:%.3f,y:%.3f,z:%.3f,vx:%.3f,vy:%.3f,vz:%.3f,yaw:%.6f,pitch:%.6f,ex:%.3f,ey:%.3f,ez:%.3f,ground:%s,crouched:%s,weapon:%d,movers:[",
           p[5], p[6], p[7], p[8], p[9], p[10], p[3], p[4], p[0], p[1], p[2], p[11] != 0 ? "true" : "false", p[12] != 0 ? "true" : "false", static_cast<int>(p[13]));
  js.assign(buf); bool first = true;
  for (size_t i = 0; i < g_poseMovers.size() / sizeof(rc::fp::Pose); ++i) {
    rc::fp::Pose m; memcpy(&m, g_poseMovers.data() + i * sizeof m, sizeof m); if (!m.reserved) continue;
    snprintf(buf, sizeof buf, "%s[%zu,%.3f,%.3f,%.3f,%.6f]", first ? "" : ",", i, m.pos[0], m.pos[1], m.pos[2], m.euler[0] + m.euler[1] + m.euler[2]);
    js += buf; first = false;
  }
  js += "]})"; return true;
}
void appSetSettings(const std::string& json) { { std::lock_guard<std::mutex> g(g_pageMu); g_settingsJson = json; } g_settingsDirty = true; }
void appSetPageHud(const std::string& json) { const int64_t receivedAt = nc::qpcNow(); { std::lock_guard<std::mutex> g(g_pageMu); if (g_hudQueue.size() < 512) g_hudQueue.push_back({json, receivedAt}); } g_hudDirty = true; }
void appSetMenuRequest(void (*f)()) { g_menuRequest = f; }
void appClearOps() {
  { std::lock_guard<std::mutex> g(g_opMu); g_ops.clear(); }
  { std::lock_guard<std::mutex> g(g_pageMu); g_hudQueue.clear(); }
}
static std::atomic<bool> g_started{false}; bool appTakeStarted() { return g_started.exchange(false); }
#if !defined(NC_WINDOWS)
static std::atomic<bool> g_surfaceHeld{false}; bool appSurfaceHeld() { return g_surfaceHeld.load(); }
#endif
static std::atomic<uint32_t> g_presents{0}; uint32_t appPresentCount() { return g_presents.load(); }   // frames handed to the window: the host keeps the other window up until one arrives
static std::atomic<bool> g_hudFeed{false}, g_hudReady{false}, g_audioFeed{false};
bool appAudioFeed() { return g_audioFeed.load(); }
bool appHudFeed() { return g_hudFeed.load(); }
void appHudReady() { g_hudReady = true; }
static void (*g_pageJs)(const char*) = nullptr;
static bool g_deferTextJs = false;
static size_t g_deferredTextCount = 0;
static std::array<std::string, 256> g_deferredTextJs;
// Run records wait for the page across matches.
static nc::RunSender g_runs; static bool g_watchPaused = false;
// The settings live in the core (qc_ses_settings): the page's settings message goes to it whole; the client reads what it draws and plays from g_set. Both outlive a match.
static const QcSettings* g_set = nullptr; static bool g_settingsOk = false;
static double g_ownShadow[2] = {0, 0}, g_speedoMax = 1200;   // page-only values (host.ownShadow: the accessory scale x, z of the own shadow, 0 0 = none; host.hud.speedBarMax)
static bool coreSettings(const std::string& json) {   // render thread, on a change only; n = 0: all defaults and the default binds
  const int applied = json.size() > 0x7fffffff ? -1 : qc_ses_settings(json.empty() ? nullptr : json.data(), (int)json.size());
  if (applied == QC_E_FULL) { g_settingsDirty = true; return false; }   // the split core's command ring is full: the next frame tries again
  if (applied < 0) { nc::logf("settings rejected by the core (%zu bytes)", json.size()); return false; }
  return g_settingsOk = true;
}
// qc_peer_set_options overwrites the core's options: the settings' part is copied every time
static void peerOptions(int followed) {
  QcPeerOptions o{}; o.playerSize = g_set->playerSize; o.transparency = g_set->playerTransparency; o.drawPlayers = g_set->drawPlayers != 0; o.plateMode = (int)g_set->playerNames; o.followedNumber = followed > 0 ? followed : 0; qc_peer_set_options(&o);
}
static bool optHidden = false, optFacePickup = false;   // --hidden (Windows): the window is never shown or focused, for captures
static void resetMatchOptions() {   // appRun runs once per match in the same process: every option of the previous match must go (a stale --runway made every later map the runway)
  optPk3.clear(); optFiles2.clear(); optRoot.clear(); optBsp.clear(); optScripts.clear(); optFiles.clear(); optFixes.clear(); optYaw = 0; optPos[0] = optPos[1] = optPos[2] = 0; optHasYaw = optHasPos = optOrbit = optSim = optPql = optWeaponS = optHook = false;
  optHub.clear(); optName = "native"; optMapName.clear(); optVoice.clear(); optSound.clear(); optVolume = -1; optSens = 0; optNoHud = optNoSound = false; optFakePeers.clear(); optLookPitch = -1000; optFxTest = false;
  optAttack = false; optWeapon = 0; optRunway = false; optShowTriggers = false; optOp.clear(); optFov = 0; optBinds.clear(); optHidden = optFacePickup = false; optBench = false; optShot.clear(); optShotFrame = 30;
}
// After any call into the core's text field: the input side follows its state (typing = the state is non-zero: the mouse is free, every key goes to the field); the game keys held when a box opens do not stay down.
static void textSync(uint32_t before);
static bool g_quit = false; static int g_w = 0, g_h = 0; static bool g_resized = false; static nc::Input g_input;
static void textSync(uint32_t before) {
  const uint32_t now = nc::tf::state(), box = TF_STATE_CHAT | TF_STATE_TEAM | TF_STATE_CONSOLE; g_input.textState = now; g_input.typing = now != 0;
  if (!(before & box) && (now & box)) g_input.releaseAllKeys();
  g_input.textHint = false;
}
void appSetJsOut(void (*f)(const char*)) {
  g_pageJs = f;
  nc::tf::setJsOut([](const char* js) {
    if (g_deferTextJs) {
      if (g_deferredTextCount < g_deferredTextJs.size()) g_deferredTextJs[g_deferredTextCount++] = js;
    } else if (g_pageJs) g_pageJs(js);
  });
}
void appTextUnit(unsigned unit) {   // a WM_CHAR UTF-16 unit from the host window's thread; a surrogate pair is combined here
  static unsigned high = 0;
  if (unit >= 0xD800 && unit < 0xDC00) { high = unit; return; }
  if (unit >= 0xDC00 && unit < 0xE000) { if (high) { nc::tf::queueChar(0x10000u + ((high - 0xD800u) << 10) + (unit - 0xDC00u)); high = 0; } return; }
  high = 0; nc::tf::queueChar(unit);
}
void appTextCommit(const char* utf8) { if (utf8 && *utf8) nc::tf::queueCommit(utf8); }
void appTextPreedit(const char* utf8, unsigned curFrom, unsigned curTo, unsigned ulFrom, unsigned ulTo) { nc::tf::queuePreedit(utf8 ? utf8 : "", curFrom, curTo, ulFrom, ulTo); }
bool appTextComposing() { return nc::tf::composing(); }
bool appCaretRect(float out[4]) { nc::tf::caretRect(out); return out[3] > 0; }
bool appTyping() { return g_input.typing.load(); }
bool appCursor() { return g_input.mouseFree(); }   // the mouse is free: arrow cursor, no capture (typing implies it)
static nc::Hud* g_hudPtr = nullptr;
int appClickElement(int px, int py, int* element, int* index, char* url, int cap) {   // a click on a clickable element (map info 16, race panel 22, race invite 23): 0 nothing, 1 forward to the page (element, index), 2 open url
  if (g_hudPtr && g_hudPtr->hitClippy(px, py)) { *element = 41; *index = 0; return 1; }   // Clippy (HUD_BOX_CLIPPY): the page may dismiss him (qrazyNativeClick element 41)
  nc::Hud::Click c; if (!g_hudPtr || !g_hudPtr->hitClickable(px, py, &c)) return 0;
  *element = c.element; *index = c.index; if (c.url.empty()) return 1; snprintf(url, (size_t)cap, "%s", c.url.c_str()); return 2;
}
void appLogMouse(int kind, int px, int py, bool shift) { if (g_hudPtr) g_hudPtr->logMouse(kind, px, py, shift); }   // the open chat box / console: down 0, move 1, up 2
void appLogWheel(double notches, int px, int py) { if (g_hudPtr) g_hudPtr->logWheel(notches, px, py); }   // px / py: where the pointer is (the log scrolls only under it)

// ---- the platform: window, event pump, size. Windows: Win32 window or the CEF host's HWND with a message-only window for raw input. Linux: an SDL3 (Wayland) window, or the host's SDL_Window with its events forwarded.
#if defined(NC_WINDOWS)
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (g_input.typing.load()) {   // the pointer on the open chat box / console (the log view): selection, wheel
    const int x = (short)LOWORD(l), y = (short)HIWORD(l); const bool shift = (w & MK_SHIFT) != 0;
    if (m == WM_LBUTTONDOWN) { SetCapture(h); appLogMouse(0, x, y, shift); return 0; }
    if (m == WM_MOUSEMOVE && GetCapture() == h) { appLogMouse(1, x, y, shift); return 0; }
    if (m == WM_LBUTTONUP && GetCapture() == h) { ReleaseCapture(); appLogMouse(2, x, y, shift); return 0; }
    if (m == WM_MOUSEWHEEL) { POINT at = {x, y}; ScreenToClient(h, &at); appLogWheel(GET_WHEEL_DELTA_WPARAM(w) / 120.0, at.x, at.y); return 0; }
  }
  if (m == WM_CHAR) { appTextUnit((unsigned)w); return 0; }   // standalone: the window's own text input (the embedded host's native view does the same, and the IME)
  if (g_input.handle(m)) return 0;
  switch (m) {
    case WM_SIZE: g_w = LOWORD(l); g_h = HIWORD(l); g_resized = true; return 0;
    case WM_SETFOCUS: if (optSim) (!optHidden && (g_input.setCapture(!g_input.mouseFree()), true)); return 0;
    case WM_CLOSE: case WM_DESTROY: g_quit = true; PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

struct Plat { NativeWindow win = nullptr; HINSTANCE instance = GetModuleHandleW(nullptr); };
static void platProcess() { SetProcessDPIAware(); timeBeginPeriod(1); }
static Plat platCreate(NativeWindow host, bool windowed, int w, int h) {
  Plat p; HINSTANCE hi = p.instance;
  WNDCLASSW wc = {}; wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.lpszClassName = L"QrazyNative"; wc.hCursor = LoadCursor(nullptr, IDC_ARROW); if (!host) RegisterClassW(&wc);
  if (host) p.win = host;
  else p.win = windowed ? CreateWindowW(L"QrazyNative", L"Qrazy native", WS_OVERLAPPEDWINDOW | (optHidden ? 0 : WS_VISIBLE), 100, 100, w, h, nullptr, nullptr, hi, nullptr)
                          : CreateWindowExW(0, L"QrazyNative", L"Qrazy native", WS_POPUP | WS_VISIBLE, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), nullptr, nullptr, hi, nullptr);
  return p;
}
static void platSize(NativeWindow win, int& w, int& h) { RECT r; GetClientRect(win, &r); w = r.right; h = r.bottom; }
static float platDensity(NativeWindow) { return 1.f; }   // Windows takes the system DPI in Hud::init
static bool platForeground(NativeWindow window) {
  const HWND foreground = GetAncestor(GetForegroundWindow(), GA_ROOT);
  return foreground && foreground == GetAncestor(window, GA_ROOT);
}
static void platAttachInput(const Plat& p, NativeWindow host, const std::atomic<bool>* hostVisible) {
  g_input.attachRaw(p.win, [window = p.win, hostVisible] {
    if (hostVisible && (!hostVisible->load() || appReplayActive())) return false;
    return platForeground(window);
  }, host != nullptr);
}
static void platPump(NativeWindow) { MSG msg; while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); } }
static void platShutdown(const Plat&) { g_input.detachRaw(); timeEndPeriod(1); }
#else
// Events the host forwards (embedded): queued here, processed on the render thread so Input is only ever touched by one thread.
static std::mutex g_evMu; static std::vector<SDL_Event> g_evQueue; static bool g_evOverflow = false;
static std::atomic<bool> g_hostInput{false};
static std::atomic<int> g_hostInside{0};
#if !defined(NC_WINDOWS)
static nc::WaylandInput g_wayland;   // embedded: the INPUT thread; absent only if the compositor lacks a protocol
static std::atomic<float> g_hostDensity{1.f};
static std::atomic<bool> g_overElement{false};   // the pointer is on a clickable HUD element: tested on the host thread, as before
// The INPUT thread: what the host's main thread would have kept from the game, kept here too.
static void waylandEvent(const SDL_Event& e) {
  static bool alt[2] = {false, false};
  if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) {
    const bool down = e.type == SDL_EVENT_KEY_DOWN;
    if (e.key.scancode == SDL_SCANCODE_LALT) alt[0] = down;
    if (e.key.scancode == SDL_SCANCODE_RALT) alt[1] = down;
    if (down && e.key.scancode == SDL_SCANCODE_RETURN && (alt[0] || alt[1])) return;   // fullscreen toggle
  }
  if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) alt[0] = alt[1] = false;
  if (!g_wayland.running()) return;   // still inside start(): the host thread forwards these
  if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT && !g_input.captured() && g_overElement.load()) return;   // a click on the element, not the game
  g_input.onSdlEvent(e);
}
#endif
// The host main loop, every pass: VIEW's and OWNER's requests to INPUT, and events waiting for ring space.
void appInputService() {
  g_hostInside.fetch_add(1);
#if !defined(NC_WINDOWS)
  if (g_wayland.running()) { g_hostInside.fetch_sub(1); return; }
#endif
  if (g_hostInput.load()) g_input.service();
  g_hostInside.fetch_sub(1);
}
void appOnSdlEvent(const SDL_Event& e) {
#if !defined(NC_WINDOWS)
  if (g_wayland.running() && e.type == SDL_EVENT_MOUSE_MOTION && !g_input.captured()) {
    const float density = g_hostDensity.load();
    int element = 0, index = 0; char url[1024] = {};
    g_overElement = appClickElement(int(e.motion.x * density), int(e.motion.y * density), &element, &index, url, sizeof url) != 0;
  }
#endif
  switch (e.type) {
    case SDL_EVENT_TEXT_INPUT: if (e.text.text) nc::tf::queueCommit(e.text.text); break;   // the toolkit's text input (needs SDL_StartTextInput while a box is open: appTextInputWanted)
    case SDL_EVENT_TEXT_EDITING: if (e.edit.text) { const std::string t = e.edit.text; uint32_t from = 0, to = 0; if (e.edit.start >= 0) { size_t i = 0; int32_t cp = 0; while (i < t.size() && cp < e.edit.start) { ++i; while (i < t.size() && ((unsigned char)t[i] & 0xC0) == 0x80) ++i; ++cp; } from = to = (uint32_t)i; } nc::tf::queuePreedit(t, from, to, 0, 0); } break;
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: case SDL_EVENT_MOUSE_WHEEL: case SDL_EVENT_WINDOW_FOCUS_LOST: {
      // The host's main thread is INPUT: capture goes to the core here, not on the render thread.
      g_hostInside.fetch_add(1);
#if !defined(NC_WINDOWS)
      if (!g_wayland.running())
#endif
      if (g_hostInput.load()) g_input.onSdlEvent(e);
      g_hostInside.fetch_sub(1);
      std::lock_guard<std::mutex> g(g_evMu); if (g_evQueue.size() < nc::inputQueueCapacity) g_evQueue.push_back(e); else g_evOverflow = true; break; }
    default: break;
  }
}
bool appCaptureWanted() { return g_input.captureWanted(); }
bool appTextInputWanted() { return nc::tf::state() != 0; }   // the host calls SDL_StartTextInput / SDL_StopTextInput on its main thread from this (and SDL_SetTextInputArea from appCaretRect)

struct Plat { NativeWindow win = nullptr; void* aux = nullptr; void* instance = nullptr; };
static void platProcess() {}
static NativeWindow g_platWin = nullptr;
static int mouseDx = 0, mouseDy = 0, mouseEvents = 0;   // since the last recorded frame
// A short hole in mouse motion while it was moving on both sides of it (a longer one is the hand stopping).
static void hitchMouse(const SDL_Event& e) {
  static uint64_t last = 0; static float lastSize = 0;
  if (e.type != SDL_EVENT_MOUSE_MOTION) return;
  mouseDx += int(e.motion.xrel); mouseDy += int(e.motion.yrel); ++mouseEvents;
  const float size = SDL_fabsf(e.motion.xrel) + SDL_fabsf(e.motion.yrel);
  const double gap = last && e.motion.timestamp > last ? (e.motion.timestamp - last) / 1e6 : 0;
  if (gap > 16 && gap < 60 && size >= 4 && lastSize >= 4) hitchLog("mouse gap", gap);
  last = e.motion.timestamp; lastSize = size;
}
// The last minute of frames, written to recording.csv when record.now appears in the client's root folder.
struct FrameRecord { int64_t wallMs; float frameMs, yaw, pitch, x, y, z; int dx, dy, events; };
static FrameRecord frameRing[32768];
static uint32_t frameCount = 0;
// F10 (standalone dev builds): the core's text report of the world as the frame just planned saw it, written next to the executable. Reads core state only.
static void writeWorldReport() {
  if (!std::exchange(g_input.worldReportEdge, false) || g_programDir.empty()) return;
  const int n = rc_world_report(); const char* text = n > 0 ? rc_world_report_ptr() : nullptr;
  const std::string path = g_programDir + "/world-report.txt";
  FILE* f = text ? fopen(path.c_str(), "wb") : nullptr;
  if (!f) { nc::logf("world report: rc_world_report returned %d, nothing written to %s", n, path.c_str()); return; }
  fputs("client native\n", f); fwrite(text, 1, (size_t)n, f); fclose(f);
  nc::logf("world report: %d bytes written to %s", n, path.c_str());
}

static void recordFrame(double frameMs, const double* eye, double yaw, double pitch) {
  FrameRecord& r = frameRing[frameCount++ % std::size(frameRing)];
  r = {std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(),
       float(frameMs), float(yaw), float(pitch), float(eye[0]), float(eye[1]), float(eye[2]), mouseDx, mouseDy, mouseEvents};
  mouseDx = mouseDy = mouseEvents = 0;
}
static void saveRecording() {
  const char* root = getenv("QRAZY_ROOT");
  if (!root) return;
  const std::string request = std::string(root) + "/record.now";
  if (std::remove(request.c_str()) != 0) return;   // not asked for
  const std::string path = std::string(root) + "/recording.csv";
  FILE* file = fopen(path.c_str(), "w");
  if (!file) return;
  fputs("wall_ms,frame_ms,yaw,pitch,x,y,z,mouse_dx,mouse_dy,mouse_events\n", file);
  const uint32_t size = uint32_t(std::size(frameRing));
  for (uint32_t i = frameCount > size ? frameCount - size : 0; i < frameCount; ++i) {
    const FrameRecord& r = frameRing[i % size];
    fprintf(file, "%lld,%.3f,%.5f,%.5f,%.2f,%.2f,%.2f,%d,%d,%d\n", (long long)r.wallMs, r.frameMs, r.yaw, r.pitch, r.x, r.y, r.z, r.dx, r.dy, r.events);
  }
  fclose(file);
  nc::logf("recording saved");
}
static void platPointer(const SDL_Event& e) {   // the pointer on the open chat box / console (the log view): selection, wheel
  if (!g_input.typing.load() || !g_platWin) return; const float d = SDL_GetWindowPixelDensity(g_platWin); const bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
  switch (e.type) {
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: if (e.button.button == SDL_BUTTON_LEFT) appLogMouse(e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? 0 : 2, (int)(e.button.x * d), (int)(e.button.y * d), shift); break;
    case SDL_EVENT_MOUSE_MOTION: if (e.motion.state & SDL_BUTTON_LMASK) appLogMouse(1, (int)(e.motion.x * d), (int)(e.motion.y * d), shift); break;
    case SDL_EVENT_MOUSE_WHEEL: appLogWheel(e.wheel.y, (int)(e.wheel.mouse_x * d), (int)(e.wheel.mouse_y * d)); break;
    default: break;
  }
}
static Plat platCreate(NativeWindow host, bool windowed, int w, int h) {
  Plat p; if (host) { p.win = g_platWin = host; return p; }
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland"); SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SYSTEM_SCALE, "0"); SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SPEED_SCALE, "1");   // native Wayland, raw relative motion (as the CEF host sets them)
  if (!SDL_Init(SDL_INIT_VIDEO)) nc::fatal("SDL video init failed: %s", SDL_GetError());
  if (optSim && !optNoSound && !SDL_InitSubSystem(SDL_INIT_AUDIO))
    nc::logf("audio: SDL audio init failed: %s", SDL_GetError());
  p.win = SDL_CreateWindow("Qrazy native", w, h, SDL_WINDOW_VULKAN | SDL_WINDOW_HIGH_PIXEL_DENSITY | (windowed ? SDL_WINDOW_RESIZABLE : SDL_WINDOW_FULLSCREEN));
  if (!p.win) nc::fatal("SDL_CreateWindow failed: %s", SDL_GetError());
  g_platWin = p.win; return p;
}
static void platSize(NativeWindow win, int& w, int& h) { SDL_GetWindowSizeInPixels(win, &w, &h); }
static float platDensity(NativeWindow win) { const float d = win ? SDL_GetWindowPixelDensity(win) : 0.f; return d > 0.f ? d : 1.f; }
static void platAttachInput(const Plat& p, NativeWindow host, const std::atomic<bool>* hostVisible) {
  if (host) g_input.attachSdl(p.win, [host, hostVisible] { return !appReplayActive() && hostVisible->load() && (g_wayland.running() ? g_wayland.focused() : (SDL_GetWindowFlags(host) & SDL_WINDOW_INPUT_FOCUS) != 0); }, false);
  else g_input.attachSdl(p.win, [window = p.win] { return (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) != 0; }, true);
}
static void platPump(NativeWindow host) {
  if (host) {
    static thread_local std::vector<SDL_Event> q;
    q.clear();
    bool overflow;
    {
      std::lock_guard<std::mutex> g(g_evMu);
      q.swap(g_evQueue);
      overflow = g_evOverflow;
      g_evOverflow = false;
    }
    // Text-field keys may have been lost. The game's keys come from the input thread and are not affected, without it they are.
    if (overflow) { nc::logf("host event queue overflow"); g_input.releaseAllKeys(); }
    for (const SDL_Event& e : q) {   // the render side only needs the pointer
      platPointer(e);
      if (g_wayland.running() && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP)) g_input.hostKey(e);
      if (traceHitches && g_input.captureWanted()) hitchMouse(e);
    }
    return;
  }
  SDL_Event e; while (SDL_PollEvent(&e)) {
    if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) g_quit = true;
    else if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED && optSim) (!optHidden && (g_input.setCapture(!g_input.mouseFree()), true));
    else { platPointer(e); g_input.onSdlEvent(e); }
  }
  g_input.service();   // standalone Linux: this thread is also INPUT
  if (g_input.quitRequested) g_quit = true;
}
static void platShutdown(const Plat& p) { if (p.win && !p.aux) { /* the standalone window dies with the process; the host owns its own */ } }
#endif

// ---- --shot FILE [--shotframe N]: the presented frame as a PNG (stored deflate) and its mean colour, to look at what the executor draws without a screenshot tool
static uint32_t crcTab[256]; static bool crcInit = false;
static uint32_t crc32(uint32_t c, const unsigned char* p, size_t n) { if (!crcInit) { for (uint32_t i = 0; i < 256; ++i) { uint32_t x = i; for (int k = 0; k < 8; ++k) x = x & 1 ? 0xEDB88320u ^ (x >> 1) : x >> 1; crcTab[i] = x; } crcInit = true; } c = ~c; while (n--) c = crcTab[(c ^ *p++) & 255] ^ (c >> 8); return ~c; }
static void be32(std::vector<unsigned char>& v, uint32_t x) { for (int i = 3; i >= 0; --i) v.push_back((unsigned char)(x >> (i * 8))); }
static void pngChunk(std::vector<unsigned char>& out, const char* type, const std::vector<unsigned char>& d) { be32(out, (uint32_t)d.size()); std::vector<unsigned char> t(type, type + 4); t.insert(t.end(), d.begin(), d.end()); out.insert(out.end(), t.begin(), t.end()); be32(out, crc32(0, t.data(), t.size())); }
static void writePngBgra(const std::string& path, const unsigned char* bgra, int w, int h) {
  std::vector<unsigned char> raw; raw.reserve((size_t)(w * 3 + 1) * h); double sum[3] = {0, 0, 0};
  for (int y = 0; y < h; ++y) { raw.push_back(0); for (int x = 0; x < w; ++x) { const unsigned char* p = bgra + ((size_t)y * w + x) * 4; raw.push_back(p[2]); raw.push_back(p[1]); raw.push_back(p[0]); sum[0] += p[2]; sum[1] += p[1]; sum[2] += p[0]; } }
  std::vector<unsigned char> z = {0x78, 0x01}; size_t pos = 0; uint32_t a = 1, b = 0; for (unsigned char c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
  while (pos < raw.size()) { size_t n = std::min<size_t>(65535, raw.size() - pos); const bool last = pos + n >= raw.size(); z.push_back(last ? 1 : 0); z.push_back(n & 255); z.push_back(n >> 8); z.push_back(~n & 255); z.push_back((~n >> 8) & 255); z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n); pos += n; }
  be32(z, (b << 16) | a);
  std::vector<unsigned char> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10}, ihdr; be32(ihdr, (uint32_t)w); be32(ihdr, (uint32_t)h); ihdr.push_back(8); ihdr.push_back(2); ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
  pngChunk(out, "IHDR", ihdr); pngChunk(out, "IDAT", z); pngChunk(out, "IEND", {});
  FILE* f = fopen(path.c_str(), "wb"); if (f) { fwrite(out.data(), 1, out.size(), f); fclose(f); }
  const double n = (double)w * h; nc::logf("shot %s: %dx%d, mean colour r %.1f g %.1f b %.1f (of 255)", path.c_str(), w, h, sum[0] / n, sum[1] / n, sum[2] / n);
}
static std::string readText(const std::string& path) {
  FILE* f = fopen(path.c_str(), "rb"); if (!f) return {}; fseek(f, 0, SEEK_END); std::string s((size_t)ftell(f), '\0'); fseek(f, 0, SEEK_SET); if (fread(&s[0], 1, s.size(), f) != s.size()) s.clear(); fclose(f); return s;
}

namespace {
struct ReplayMessage {
  enum class Kind { Open, Clock, Close, Pointer, Key, TextKey, Log, Settings, PageKey, Text } kind;
  int id;
  nc::ReplayOpen open;
  nc::ReplayClock clock;
  std::unique_ptr<nc::FileSource> files;
  int action = 0;
  double x = 0, y = 0;
  std::string log;
};
std::mutex replayMutex;
std::vector<ReplayMessage> replayMessages;
std::atomic<int> replayVisibleId{0};
std::atomic<bool> replayHand{false};
std::bitset<1102> replayPageHeld;   // keys whose press went to the page: their release does too (under replayMutex)
}
void appOpenReplay(nc::ReplayOpen run, nc::FileSource files) {
  std::lock_guard<std::mutex> lock(replayMutex);
  replayMessages.clear();
  replayPageHeld.reset();
  const int id = run.id;
  replayVisibleId = id;
  replayMessages.push_back({ReplayMessage::Kind::Open, id, std::move(run), {},
                            std::make_unique<nc::FileSource>(std::move(files))});
}
void appClockReplay(int id, nc::ReplayClock clock) {
  std::lock_guard<std::mutex> lock(replayMutex);
  if (!replayMessages.empty() && replayMessages.back().kind == ReplayMessage::Kind::Clock &&
      replayMessages.back().id == id) {
    replayMessages.back().clock = std::move(clock);
  } else replayMessages.push_back({ReplayMessage::Kind::Clock, id, {}, std::move(clock), {}});
}
void appCloseReplay(int id) {
  std::lock_guard<std::mutex> lock(replayMutex);
  if (!id) replayMessages.clear();
  if (!replayVisibleId.load()) return;
  replayMessages.push_back({ReplayMessage::Kind::Close, id, {}, {}, {}});
}

void appResetReplay() {
  std::lock_guard<std::mutex> lock(replayMutex);
  replayMessages.clear();
  replayVisibleId = 0;
  replayHand = false;
}
bool appReplayActive() { return replayVisibleId.load() != 0; }
bool appReplayHand() { return replayHand.load(); }
void appReplayPointer(int phase, double x, double y) {
  std::lock_guard<std::mutex> lock(replayMutex);
  const int id = replayVisibleId.load();
  if (!id) return;
  if (!phase && !replayMessages.empty() && replayMessages.back().kind == ReplayMessage::Kind::Pointer &&
      !replayMessages.back().action) {
    replayMessages.back().x = x;
    replayMessages.back().y = y;
  } else replayMessages.push_back({ReplayMessage::Kind::Pointer, id, {}, {}, {}, phase, x, y});
}
void appReplayKey(int action, double seekBy) {
  std::lock_guard<std::mutex> lock(replayMutex);
  const int id = replayVisibleId.load();
  if (id) replayMessages.push_back({ReplayMessage::Kind::Key, id, {}, {}, {}, action, seekBy});
}

void appReplayTextKey(int scan, bool down, bool repeat) {
  std::lock_guard<std::mutex> lock(replayMutex);
  const int id = replayVisibleId.load();
  if (id) replayMessages.push_back({ReplayMessage::Kind::TextKey, id, {}, {}, {}, (down ? 1 : 0) | (repeat ? 2 : 0), double(scan)});
}
bool appReplayPageKey(int code, bool down, bool repeat) {
  std::lock_guard<std::mutex> lock(replayMutex);
  const int id = replayVisibleId.load();
  if (!id || code <= 0 || code >= int(replayPageHeld.size())) return false;
  const bool typing = appTyping();
  if (down ? typing : !replayPageHeld[code]) return false;
  if (code < 1100) replayPageHeld[code] = down;   // the wheel (1100, 1101) has no release
  replayMessages.push_back({ReplayMessage::Kind::PageKey, id, {}, {}, {}, (down ? 1 : 0) | (repeat ? 2 : 0), double(code)});
  return !typing;
}
void appReplayReleasePageKeys() {
  std::lock_guard<std::mutex> lock(replayMutex);
  const int id = replayVisibleId.load();
  for (int code = 0; id && code < int(replayPageHeld.size()); ++code)
    if (replayPageHeld[code]) replayMessages.push_back({ReplayMessage::Kind::PageKey, id, {}, {}, {}, 0, double(code)});
  replayPageHeld.reset();
}
void appReplayText(int id, bool team) {
  std::lock_guard<std::mutex> lock(replayMutex);
  if (id && id == replayVisibleId.load()) replayMessages.push_back({ReplayMessage::Kind::Text, id, {}, {}, {}, team ? 1 : 0});
}
void appReplaySettings(int id, std::string json) {
  std::lock_guard<std::mutex> lock(replayMutex);
  if (replayVisibleId.load()) replayMessages.push_back({ReplayMessage::Kind::Settings, id, {}, {}, {}, 0, 0, 0, std::move(json)});
}
void appReplayLog(int id, std::string json) {
  std::lock_guard<std::mutex> lock(replayMutex);
  if (replayVisibleId.load()) replayMessages.push_back({ReplayMessage::Kind::Log, id, {}, {}, {}, 0, 0, 0, std::move(json)});
}

int appRun(int argc, char** argv, NativeWindow host, const std::atomic<bool>* hostVisible, const std::atomic<bool>* hostStop, std::atomic<int>* hostFrameCap, const std::atomic<int>* hostBackgroundCap) {
  resetMatchOptions(); g_started = false; g_hudFeed = false; g_hudReady = false; g_audioFeed = false;
  traceHitches = getenv("QRAZY_TRACE_HITCHES") != nullptr;
  optBench = getenv("QRAZY_NC_BENCH") != nullptr;   // also available to the embedded client
  traceHitches = traceHitches || optBench;
  g_deferTextJs = false; g_deferredTextCount = 0; g_watchPaused = false;
  bool pageHudFeed = false, pageAudioFeed = false;
  std::vector<std::pair<std::string, uint64_t>> funnyPacks;
  bool netFeed = false; std::string profileId;
  bool windowed = false; int w = 1280, h = 720, maxFrames = 0; double capFps = 0; nc::PresentMode pm = nc::PresentMode::Immediate;
  for (int i = 1; i < argc; ++i) {
    auto is = [&](const char* n) { return !strcmp(argv[i], n) && i + 1 < argc; };
    if (!strcmp(argv[i], "--windowed")) windowed = true;
    else if (!strcmp(argv[i], "--hud-feed")) pageHudFeed = true;
    else if (!strcmp(argv[i], "--net-feed")) netFeed = true;
    else if (is("--profile-id")) profileId = argv[++i];
    else if (!strcmp(argv[i], "--audio-feed")) pageAudioFeed = true;
    else if (is("--pm")) { std::string v = argv[++i]; pm = v == "mailbox" ? nc::PresentMode::Mailbox : v == "fifo" ? nc::PresentMode::Fifo : nc::PresentMode::Immediate; }
    else if (is("--size")) sscanf(argv[++i], "%dx%d", &w, &h);
    else if (is("--frames")) maxFrames = atoi(argv[++i]);
    else if (is("--cap")) capFps = atof(argv[++i]);
    else if (is("--sound")) optSound = argv[++i]; else if (is("--hub")) optHub = argv[++i]; else if (is("--name")) optName = argv[++i]; else if (is("--voice")) optVoice = argv[++i]; else if (is("--volume")) optVolume = atof(argv[++i]); else if (!strcmp(argv[i], "--nosound")) optNoSound = true;
    else if (is("--pk3") || is("--oa-pk3") || is("--pooled-pk3")) {
      const int tier = is("--oa-pk3") ? 1 : is("--pooled-pk3") ? 0 : 2;
      optPk3.emplace_back(argv[++i], tier);
    }
    else if (is("--funny-pk3")) {
      const std::string spec = argv[++i];
      const auto at = spec.rfind('@');
      if (at != std::string::npos) funnyPacks.emplace_back(spec.substr(0, at), strtoull(spec.c_str() + at + 1, nullptr, 10));
    }
    else if (is("--file")) optFiles2.push_back(argv[++i]);
    else if (is("--fov")) optFov = atof(argv[++i]); else if (!strcmp(argv[i], "--runway")) optRunway = true; else if (!strcmp(argv[i], "--show-triggers")) optShowTriggers = true; else if (is("--op")) optOp = argv[++i]; else if (is("--weapon")) optWeapon = atoi(argv[++i]); else if (!strcmp(argv[i], "--attack")) optAttack = true; else if (!strcmp(argv[i], "--fxtest")) optFxTest = true; else if (is("--lookpitch")) optLookPitch = atof(argv[++i]);
    else if (is("--fakepeer")) { FakePeer fp; char nm[64] = "", cl[16] = "#ffffff"; if (sscanf(argv[++i], "%lf,%lf,%lf,%lf,%d,%63[^,],%15s", &fp.x, &fp.y, &fp.z, &fp.yawDeg, &fp.weapon, nm, cl) >= 5) { fp.name = nm; fp.color = cl; optFakePeers.push_back(fp); } }
    else if (is("--bind")) { const std::string spec = argv[++i]; const size_t eq = spec.find('='); if (eq != std::string::npos) { std::vector<std::string> codes; size_t p = eq + 1; while (p <= spec.size()) { size_t e = spec.find(',', p); if (e == std::string::npos) e = spec.size(); if (e > p) codes.push_back(spec.substr(p, e - p)); p = e + 1; } optBinds.push_back({spec.substr(0, eq), codes}); } }   // --bind jump=Space,KeyV
    else if (is("--fonts")) optFonts = argv[++i]; else if (is("--hudassets")) optHudAssets = argv[++i]; else if (!strcmp(argv[i], "--nohud")) optNoHud = true;
    else if (is("--root")) optRoot = argv[++i]; else if (is("--bsp")) optBsp = argv[++i]; else if (is("--scripts")) optScripts = argv[++i]; else if (is("--files")) optFiles = argv[++i]; else if (is("--fixes")) optFixes = argv[++i];
    else if (is("--yaw")) { optYaw = atof(argv[++i]); optHasYaw = true; }
    else if (is("--pos")) optHasPos = sscanf(argv[++i], "%lf,%lf,%lf", &optPos[0], &optPos[1], &optPos[2]) == 3;
    else if (is("--sens")) optSens = atof(argv[++i]);
    else if ((!strcmp(argv[i], "--settings") || !strcmp(argv[i], "--pagehud")) && i + 1 < argc) { const bool isSettings = !strcmp(argv[i], "--settings"); FILE* bf = fopen(argv[++i], "rb"); if (bf) { std::string j; char bb[4096]; size_t bn; while ((bn = fread(bb, 1, sizeof bb, bf)) > 0) j.append(bb, bn); fclose(bf); if (isSettings) appSetSettings(j); else appSetPageHud(j); } }   // --settings FILE / --pagehud FILE: what the page would send (for captures)
    else if (!strcmp(argv[i], "--board") && i + 1 < argc) { FILE* bf = fopen(argv[++i], "rb"); if (bf) { std::string j; char bb[4096]; size_t bn; while ((bn = fread(bb, 1, sizeof bb, bf)) > 0) j.append(bb, bn); fclose(bf); appSetBoard(j); } }   // --board FILE: a board message to draw (for captures)
    else if (!strcmp(argv[i], "--hidden")) { optHidden = true; windowed = true; }   // never a fullscreen popup: a hidden run is a window that is created without WS_VISIBLE and never shown
    else if (!strcmp(argv[i], "--facepickup")) optFacePickup = true; else if (!strcmp(argv[i], "--bench")) optBench = true;
    else if (is("--shot")) optShot = argv[++i]; else if (is("--shotframe")) optShotFrame = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--orbit")) optOrbit = true; else if (!strcmp(argv[i], "--sim")) optSim = true; else if (!strcmp(argv[i], "--pql")) optPql = true; else if (!strcmp(argv[i], "--wmode") && i + 1 < argc) optWeaponS = argv[++i][0] == 's'; else if (!strcmp(argv[i], "--hook")) optHook = true;
  }
  const bool networkMatch = optSim && nc::coreNet() && (host ? netFeed : !optHub.empty());
  const bool sharedMatch = optSim && (pageHudFeed || (!host && networkMatch)) && nc::coreHasMatchHud();
  auto& hub = nc::appHub();
  struct EndNetworkMap {
    nc::Hub& hub;
    bool standalone;
    ~EndNetworkMap() { hub.mapLoading(); if (standalone) hub.shutdown(); }
  } endNetworkMap{hub, !host};
  struct StopMatch {
    bool managed;
    ~StopMatch() { if (managed) nc::matchOp(QC_MATCH_STOP); }
  };
  QcHudFrame sessionHud{};
  nc::MatchHudFeed matchFeed;
  nc::MatchChat matchChat;
  const auto setLoading = [](bool on, double fraction, std::string_view text = {}) {
    if (text.size() > 255) {
      size_t end = 255;
      while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
      text = text.substr(0, end);
    }
    nc::matchOp(QC_MATCH_LOADING, on, fraction, 0, text);
  };
  nc::shaderInit();
  { std::vector<uint32_t> sp; std::string lg;   // self-check: a Vulkan-dialect vertex shader in the core's style must compile in process
    const bool ok = nc::compileGlsl(nc::ShaderStage::Vertex, "#version 450\nlayout(location=0) in vec3 position;\nvoid main(){gl_Position=vec4(position,1.0);}\n", sp, lg);
    nc::logf("glslang self-check: %s (%zu words)", ok ? "ok" : lg.c_str(), sp.size()); if (!ok) return 1; }
  platProcess();
  const Plat plat = platCreate(host, windowed, w, h); NativeWindow hwnd = plat.win;
  struct ShutdownPlatform {
    const Plat& plat;
    ~ShutdownPlatform() { platShutdown(plat); }
  } shutdownPlatform{plat};
  platSize(hwnd, g_w, g_h);
  platAttachInput(plat, host, hostVisible);
#if !defined(NC_WINDOWS)
  struct HostInput { ~HostInput() { g_wayland.stop(); g_input.wakeInput = nullptr; g_input.viewKeysFromHost = false; g_hostInput = false; while (g_hostInside.load()) std::this_thread::yield(); } } hostInput;
  if (host) {
    g_hostInput = true;
    g_hostDensity = platDensity(host);
    const SDL_PropertiesID props = SDL_GetWindowProperties(host);
    nc::WaylandInput::Sink sink{waylandEvent, [] { g_input.service(); }, [] { return g_input.ringFull(); }};
    g_input.viewKeysFromHost = true;
    g_input.wakeInput = [] { g_wayland.wake(); };
    if (getenv("QRAZY_SDL_INPUT") || !g_wayland.start(static_cast<wl_display*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr)),
                                                      static_cast<wl_surface*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr)), std::move(sink))) {
      g_input.viewKeysFromHost = false;
      g_input.wakeInput = nullptr;
      nc::logf("input: SDL events on the host thread");
    }
  }
#endif
  g_input.cacheCodes();
  g_input.typing = false; g_input.cursor = false; g_input.followingPov = false; g_input.tabEdge = 0; g_input.releaseAllKeys(); g_input.menuRequested = false; g_input.quitRequested = false; { std::lock_guard<std::mutex> pg(g_poseMu); g_poseValid = false; g_poseMovers.clear(); }   // process-wide input state does not carry over from the previous match
  {   // before the sim loads (the spawn takes the start weapon): the page's latest settings message, else the defaults plus the command line's options (captures)
    std::string j; { std::lock_guard<std::mutex> g(g_pageMu); j = g_settingsJson; }
    if (!j.empty()) { g_settingsDirty = true; if (!coreSettings(j) && !g_settingsOk) coreSettings(std::string()); }   // dirty: the first frame applies the host part to this match's objects
    else {
      coreSettings(std::string());
      std::ostringstream o; const char* sep = "{";
      const auto key = [&](const char* k) -> std::ostringstream& { o << sep << '"' << k << "\":"; sep = ","; return o; };
      if (optSens > 0) key("sensitivity") << optSens;
      if (optFov > 0) key("fov") << optFov;
      if (optVolume >= 0) key("volume") << optVolume;
      if (!optVoice.empty()) key("voice") << std::quoted(optVoice);
      if (!host && optWeapon) key("startWeapons") << "{\"w\":" << optWeapon << ",\"s\":" << optWeapon << ",\"hook\":" << optWeapon << '}';
      if (!optBinds.empty()) {
        key("binds") << '{';
        for (size_t b = 0; b < optBinds.size(); ++b) { o << (b ? "," : "") << std::quoted(optBinds[b].first) << ":["; for (size_t i = 0; i < optBinds[b].second.size(); ++i) o << (i ? "," : "") << std::quoted(optBinds[b].second[i]); o << ']'; }
        o << '}';
      }
      if (!o.str().empty()) coreSettings(o.str() + "}");
    }
  }
  g_set = qc_ses_settings_values();   // after the first install: reading the values first would make the core count the defaults as already applied
  const auto syncCapture = [&] { g_input.setCapture(optSim && !optHidden && !g_input.mouseFree() && (!host || hostVisible->load())); };   // the one rule for grabbing the mouse: playing, shown, and no text box / clickable element wants it free
  if (!nc::loadLoader()) nc::fatal("the Vulkan loader was not found");
  nc::Context c; nc::Swapchain sc;
#if !defined(NC_WINDOWS)
  struct SurfaceFlag { ~SurfaceFlag() { g_surfaceHeld = false; } } surfaceFlag;
  g_surfaceHeld = host != nullptr;
#endif
  struct GpuGuard { nc::Context& c; nc::Swapchain& sc; bool done = false; ~GpuGuard() { if (!done) try { nc::destroyMatchGraphics(c, sc); } catch (...) {} } } gpuGuard{c, sc};   // also clean up a partially initialized context or swapchain
  if (!nc::createContext(c, hwnd, plat.instance)) nc::fatal("no GPU can present to this window");
  VkRenderPass rp = nc::makeScreenRenderPass(c, VK_FORMAT_B8G8R8A8_UNORM, nc::ScreenPass::Scene);
  const VkRenderPass postPass = nc::makeScreenRenderPass(c, VK_FORMAT_B8G8R8A8_UNORM, nc::ScreenPass::Post);
  nc::buildSwapchain(c, sc, g_w, g_h, pm, rp);
  StopMatch stopMatch{optSim};
  nc::Split split;   // declared after stopMatch: the split ends before the match stops
  // ---- anti-aliasing (the "antialias" setting): the scene is drawn multisampled and resolved into the image it would otherwise be drawn into; the HUD follows in a single-sample pass
  const VkSampleCountFlagBits aaSamples = nc::pickSceneSamples(c);
  VkRenderPass aaScenePass = VK_NULL_HANDLE, aaAoScenePass = VK_NULL_HANDLE, aaOverlayPass = VK_NULL_HANDLE;
  if (aaSamples != VK_SAMPLE_COUNT_1_BIT) { aaScenePass = nc::makeSceneRenderPass(c, VK_FORMAT_B8G8R8A8_UNORM, aaSamples); aaAoScenePass = nc::makeSceneRenderPass(c, VK_FORMAT_B8G8R8A8_UNORM, aaSamples, true); aaOverlayPass = nc::makeScreenRenderPass(c, VK_FORMAT_B8G8R8A8_UNORM, nc::ScreenPass::Overlay); }
  nc::SceneTargets aa; int aaLogged = -1;
  nc::logf("swapchain %dx%d, %zu images, present mode requested %d got %d", sc.w, sc.h, sc.images.size(), (int)sc.requested, (int)sc.actual);

  // ---- the map (optional: without --root the loop just clears)
  nc::PostPass regularPost, aoPost, aoMsPost; aoMsPost.msDepth = true; aoMsPost.resolvedDepth = c.depthResolve; uint32_t pathRevision = 0;
  struct SceneTarget { VkFramebuffer fb; int rw, rh; bool usePost, useAa; nc::PostPass* post; };
  // r_renderScale / r_gamma / r_contrast / antialias / image strength / ambient occlusion: where the scene is drawn (inPass: the HUD goes in the scene's own pass)
  const auto beginScene = [&](nc::World* scene, const QcSettings& s, uint32_t idx) {
    frameOcclusion=scene?qrazyOcclusion.load():0;
    const bool wantAa = s.antialias != 0;
    const bool msOcclusion = frameOcclusion && wantAa && aaSamples != VK_SAMPLE_COUNT_1_BIT;
    auto& post=msOcclusion?aoMsPost:frameOcclusion?aoPost:regularPost;
    post.highAo = frameOcclusion && scene->highGraphics();
    const bool usePost = scene && (frameOcclusion || qrazyImageStrength.load() != 0 || s.renderScale != 1 || s.gamma != 1 || s.contrast != 1);
    int rw = sc.w, rh = sc.h;
    if (usePost) {
      const double k = std::clamp(s.renderScale, 0.1, 2.0); const int cap = (int)c.props.limits.maxImageDimension2D;
      rw = std::clamp((int)lround(sc.w * k), 1, cap); rh = std::clamp((int)lround(sc.h * k), 1, cap);
      if (rw != post.w || rh != post.h) post.resize(c, rp, rw, rh);
    }
    const VkSampleCountFlagBits samples = scene && wantAa ? aaSamples : VK_SAMPLE_COUNT_1_BIT;
    const bool useAa = samples != VK_SAMPLE_COUNT_1_BIT;
    if (scene) {   // rebuilt only when the setting, the size or the image resolved into changes
      const VkRenderPass scenePass = msOcclusion ? aaAoScenePass : aaScenePass;
      aa.update(c, scenePass, samples, rw, rh, usePost ? &post.color.view : sc.views.data(), usePost ? 1 : sc.views.size(), usePost ? (uint64_t(msOcclusion ? 2 : 1) << 32) | post.generation : sc.generation, msOcclusion);
      if (msOcclusion) post.bindDepth(c, post.resolvedDepth ? aa.depthResolve : aa.depth, aa.generation);
      scene->setSceneSamples(scenePass, samples);
      if (aaLogged != (wantAa ? 1 : 0)) { aaLogged = wantAa ? 1 : 0; nc::logf("anti-aliasing: %s, %d sample(s)%s", wantAa ? "on" : "off", (int)samples, wantAa && !useAa ? " (this GPU has no multisampling)" : ""); }
    }
    return SceneTarget{useAa ? aa.fbs[usePost ? 0 : idx] : usePost ? post.fb : sc.fbs[idx], rw, rh, usePost, useAa, &post};
  };
  const bool traceMapLoad = std::getenv("QRAZY_TRACE_MAP_LOAD") != nullptr;
  const auto markLoad = [&](const char* stage) {
    if (traceMapLoad) nc::logf("map-load bsp=%s stage=%s qpc=%lld frequency=%lld", optBsp.c_str(), stage,
      (long long)nc::qpcNow(), (long long)nc::qpcFrequency());
  };
  if (traceMapLoad) {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    nc::logf("map-load clock epoch_us=%lld qpc=%lld frequency=%lld",
      (long long)std::chrono::duration_cast<std::chrono::microseconds>(now).count(),
      (long long)nc::qpcNow(), (long long)nc::qpcFrequency());
  }
  markLoad("archive-mount-start");
  nc::FileSource fs; fs.root = optRoot;
  std::vector<uint8_t> simBsp;
  int audioMapArchive = -1;
  nc::World world; bool haveWorld = false; double eye[3] = {0, 100, 0}, yaw0 = 0, pitch = 0, fov = g_set->fov;
  for (const auto& [pk, tier] : optPk3) { std::string p = pk; uint64_t off = 0; const size_t at = pk.rfind('@'); if (at != std::string::npos && at + 1 < pk.size() && pk.find_first_not_of("0123456789", at + 1) == std::string::npos) { p = pk.substr(0, at); off = strtoull(pk.c_str() + at + 1, nullptr, 10); }   // "file@offset": an archive inside a larger file
    std::string err; if (!fs.mountZip(p, &err, off, tier)) nc::fatal("%s", err.c_str()); nc::logf("mounted %s", p.c_str()); }
  for (const std::string& spec : optFiles2) {   // "assets/models/x.glb=C:/path/file@4096+12345"
    const size_t eq = spec.find('='), at = spec.rfind('@'), plus = spec.rfind('+'); if (eq == std::string::npos || at == std::string::npos || plus == std::string::npos || !(eq < at && at < plus)) { nc::logf("bad --file %s", spec.c_str()); continue; }
    fs.mountFile(spec.substr(0, eq), spec.substr(eq + 1, at - eq - 1), strtoull(spec.c_str() + at + 1, nullptr, 10), strtoull(spec.c_str() + plus + 1, nullptr, 10));
  }
  if (!g_assetsDir.empty()) { optFonts = g_assetsDir + "/fonts"; optHudAssets = g_assetsDir + "/hud"; }   // the client's own copies, next to the program
  markLoad("archives-mounted");
  nc::Hud hud; bool haveHud = false;
  if (optSim && !optNoHud) { haveHud = hud.init(c, rp, optFonts, optHudAssets, platDensity(plat.win)); if (haveHud) hud.clearAllElements(); }   // the core's element table outlives a match (one process, one core): a new match starts empty (the page's new recorder resends every live element, but never clears the stale ones, e.g. the vote line)
  if (haveHud) g_hudPtr = &hud;
  struct HudPtrReset { ~HudPtrReset() { g_hudPtr = nullptr; } } hudPtrReset;   // declared after hud: gone before it
  if (haveHud) { nc::tf::reset(); hud.tabClear(); } g_input.textState = 0; g_input.textHint = false; g_input.textKeys = haveHud;
  if (haveHud) g_input.textKey = [](uint32_t k, uint32_t mods, bool down, uint32_t id) {   // every key while the core's text field is open, and the console key always (Input::keyScan)
    const uint32_t before = nc::tf::state(); const uint32_t r = nc::tf::key(k, mods, down, id); textSync(before); return r; };
  VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; cai.commandPool = c.pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
  VkCommandBuffer cb; NC_CK(vkAllocateCommandBuffers(c.dev, &cai, &cb));
  VkQueryPool qpool = VK_NULL_HANDLE; if (optBench) { VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO}; qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 4; NC_CK(vkCreateQueryPool(c.dev, &qi, nullptr, &qpool)); }
  bool qValid = false, mmQueryValid = false;
  std::vector<double> benchInterval, benchCpu, benchGpu, benchMinimapCpu, benchMinimapGpu;
  uint64_t benchMinimapAllocs = 0;
  if (optBench) { benchMinimapCpu.reserve(262144); benchMinimapGpu.reserve(262144); }
  VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; fi.flags = VK_FENCE_CREATE_SIGNALED_BIT; VkFence fence; NC_CK(vkCreateFence(c.dev, &fi, nullptr, &fence));
  VkSemaphoreCreateInfo semi = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; VkSemaphore acq; NC_CK(vkCreateSemaphore(c.dev, &semi, nullptr, &acq));
  // ---- the loading screen: the core's loading element 21 (text + bar, what the page shows as #mp-loading), drawn between the load stages so the native view is on screen and alive while the map builds
  std::string loadName = optBsp.substr(optBsp.find_last_of('/') == std::string::npos ? 0 : optBsp.find_last_of('/') + 1); loadName = loadName.substr(0, loadName.find_last_of('.')); int64_t loadShownAt = 0;
  const auto showLoading = [&](const std::string& text, double fraction, bool force) {
    if (!haveHud) return; const int64_t now = nc::qpcNow(); if (!force && loadShownAt && (now - loadShownAt) * 1000 < 40 * nc::qpcFrequency()) return; loadShownAt = now;   // at most ~25 frames a second: each one waits for the GPU
    NC_CK(vkWaitForFences(c.dev, 1, &fence, VK_TRUE, UINT64_MAX));
    uint32_t idx; const VkResult ar = vkAcquireNextImageKHR(c.dev, sc.sc, UINT64_MAX, acq, VK_NULL_HANDLE, &idx); if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) return;
    NC_CK(vkResetFences(c.dev, 1, &fence));
    vkResetCommandBuffer(cb, 0); VkCommandBufferBeginInfo bi2 = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; vkBeginCommandBuffer(cb, &bi2);
    if (sharedMatch) {
      setLoading(true, fraction, text);
      nc::matchHud(sessionHud);
      hud.prepareLoading(cb, sc.w, sc.h, sessionHud.loadingText, sessionHud.loadFraction);
    } else hud.prepareLoading(cb, sc.w, sc.h, text, fraction);
    VkClearValue cv[2] = {}; cv[0].color = {{0.04f, 0.07f, 0.09f, 1}}; cv[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; rb.renderPass = rp; rb.framebuffer = sc.fbs[idx]; rb.renderArea = {{0, 0}, {(uint32_t)sc.w, (uint32_t)sc.h}}; rb.clearValueCount = 2; rb.pClearValues = cv;
    vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE); hud.record(cb, sc.w, sc.h); vkCmdEndRenderPass(cb);
    vkEndCommandBuffer(cb);
    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO}; sub.waitSemaphoreCount = 1; sub.pWaitSemaphores = &acq; sub.pWaitDstStageMask = &wait;
    sub.commandBufferCount = 1; sub.pCommandBuffers = &cb; sub.signalSemaphoreCount = 1; sub.pSignalSemaphores = &sc.done[idx]; NC_CK(vkQueueSubmit(c.queue, 1, &sub, fence));
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR}; pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &sc.done[idx]; pi.swapchainCount = 1; pi.pSwapchains = &sc.sc; pi.pImageIndices = &idx; vkQueuePresentKHR(c.queue, &pi); ++g_presents;
  };
  if (haveHud) {   // the page's pixel ratio is in its settings message that may already be waiting (the main loop applies it later): the loading text must have the right size
    std::string j; { std::lock_guard<std::mutex> g(g_pageMu); j = g_settingsJson; } nc::J r; if (!j.empty() && nc::parseJson(j, r) && r.t == nc::J::Obj) { const nc::J* ho = r.get("host"); const double dpr = ho ? ho->num("dpr", 0) : 0; if (dpr > 0) hud.setUiScale((float)dpr); } }
  std::string lastLoadStage;
  world.onProgress = [&](const char* stage, double f) {
    if (traceMapLoad && lastLoadStage != stage) { markLoad(stage); lastLoadStage = stage; }
    if (host) hub.service();
    showLoading("Loading " + loadName + ": " + stage, f, false);
  };
  if (!optRunway && !optRoot.empty()) showLoading("Loading " + loadName + "â¦", -1, true);
  if (optRunway) {   // the built-in runway: no map, the core builds its model (rc_model_build kind 16, the sim's own frame, identity placement)
    haveWorld = world.loadObjectsOnly(c, fs, rp); if (!haveWorld) nc::fatal("objects-only scene failed");
    { const double* fog = rc_runway_fog(); const float clearSrgb[3] = {(float)fog[0], (float)fog[1], (float)fog[2]}, fogLinear[3] = {(float)fog[3], (float)fog[4], (float)fog[5]}; world.setFog(1, fogLinear, (float)fog[6], clearSrgb); }   // the core's FogExp2 and clear colour
    const int runway = world.addCoreModel(16, 20000.0); if (runway < 0) nc::fatal("the runway model could not be built"); const double origin[3] = {0, 0, 0}; world.setObject(runway, origin, 0, true);
  } else if (!optRunway && (!optRoot.empty() || !optPk3.empty())) {
    { std::string j; { std::lock_guard<std::mutex> g(g_pageMu); j = g_settingsJson; } if (!j.empty()) coreSettings(j); }   // the message that arrived since the start: picmip and mapFx are read by the load
    world.setLoadOptions((int)g_set->picmip, g_set->mapFx != 0);
    world.setPhysics(!optPql);
    markLoad("world-load-start");
    haveWorld = world.load(c, fs, optBsp, optScripts, optFiles, rp, readText(optFixes), optSim ? &simBsp : nullptr, &audioMapArchive);
    markLoad("world-load-return");
    if (!haveWorld) nc::fatal("map load failed");
    if (!world.spawn(eye, yaw0)) nc::logf("no spawn entity; camera at (0,100,0)");
    if (optHasPos) memcpy(eye, optPos, sizeof eye); if (optHasYaw) yaw0 = optYaw;
  }
  // ---- the simulation
  struct Pickup { int handle, index; double pos[3]; bool visible; }; std::vector<Pickup> pickups;
  std::map<std::string, std::vector<int>> pickupHandles;
  static_assert(sizeof(QcCameraInput) == 272 && offsetof(QcCameraInput, weapon) == 264 &&offsetof(QcCameraInput, mode) == 184);
  static_assert(sizeof(QcCamera) == 168 && offsetof(QcCamera, gun) == 104 &&
                offsetof(QcCamera, zoomed) == 160 && offsetof(QcCamera, inputFlags) == 164);
  QcCamera camera{};
  bool haveCamera = false;
  bool inputHistory = false;
  struct { bool on = false, attached = false; double pos[3] = {0, 0, 0}, time = 0; } ownHook;   // the own cable as of the last tick that moved it
  nc::PeerFxView peerFx; nc::AvatarView avatars; nc::Ghost ghost; ghost.clear();   // other players, their shots and the leaderboard ghost: the core's records
  const double* bounds = world.mapBounds();
  const double mmCx = (bounds[0] + bounds[3]) / 2, mmCz = (bounds[2] + bounds[5]) / 2;
  const double mmSide = std::max(bounds[3] - bounds[0], bounds[5] - bounds[2]) * 1.08 + 100;
  const double mmMinY = bounds[1];
  bool awaitingGameplayPresent = traceMapLoad, awaitingMovement = traceMapLoad;
  int64_t previousGameplayPresent = 0;
  nc::RouteTrace routeTrace;
  struct ResetRouteTrace { ~ResetRouteTrace() { nc::activeRouteTrace = nullptr; } } resetRouteTrace;
  std::vector<double> routeIntervals;
  if (traceMapLoad) routeIntervals.reserve(32768);
  nc::FollowClock ghostClock; QcComposeOut compose{}; QcMinimapOut mmView{}; bool mmReset = true; static float mmGhost[QC_MINIMAP_TRACK_POINTS * 2];   // the world composition: the core decides, the client draws
  std::map<int, int> ownGun; struct CustomItem { int handle; double pos[3]; }; std::vector<CustomItem> customItems;   // /custommodel (ownGun: the built-in handle a custom one replaced), /custompickup
  int64_t followClockBoundary = 0, ghostClockReceived = 0;
  const bool traceFollowHud = std::getenv("QRAZY_TRACE_FOLLOW_HUD") != nullptr;
  int tracedCoreKeys = -2, tracedHudKeys = -1, tracedTemplate = -1;
  double followShotSeen = -1e9; int followShotKey = -1;   // spectator POV: the followed player's last shot already given to the gun animation (per player and weapon)
  bool followLostSent = false;   // the page was told (reason 'core') that the accepted follow is gone
  int followN = -1; QcPeerPose followPose; bool haveFollow = false;   // op follow: -1 playing, 0 free fly, > 0 the followed player's number
  std::string trailRun; double trailRunTime = 0, trailRunAt = 0; bool trailRunPaused = false;
  std::string watchedKeysSender;
  uint32_t watchedKeys = 0;
  unsigned watchedKeysGeneration = 0;
  double pageChatView = QC_HUD_CHAT_FEED;   // the page's chat view; holding Tab shows the history instead (shared match)
  bool tabHeld = false;        // Tab is physically down: the only time the information board is drawn in a match
  const bool coreProvidesHudKeys = nc::matchHudKeys(0) >= 0;
  double slickCheckAt = 0;
  bool slickBelow = false;
  std::map<int, int> gunHandle;
  std::map<std::string, RcPickupVisual> pickupVisuals;
  std::vector<nc::RaceFlag> raceFlags;
  std::vector<int> raceFlagHandles;
  bool emptyClicked = false;   /* one fire_empty per trigger pull */
  std::string simFixes, simName;   // what the sim was loaded from: a respawn loads it again (the core has no reset call)
  nc::Sim sim; nc::PlayerView cur; std::vector<uint8_t> poseBytes; int nPoses = 0; bool poseDirty = true; bool moversNew = false; bool poseNowWanted = false; bool spawnAfterMode = false;   /* a mode reload spawned at the map spawn; the page's spawn slot follows it */ std::string heldEvents;   /* restart / page command: run events (JSON objects) waiting for the next state push */
  double simPushAt = -1e9; int pushTainted = -1, pushRun = -1;
  const auto loadSim = [&]() {
    if (!sharedMatch) sim.setMode(optWeaponS, optHook);
    return optRunway ? sim.loadRunway(simFixes, !optPql, sharedMatch)
                     : sim.loadMap(simBsp, simFixes, simName, !optPql, sharedMatch);
  };
  nc::J modelManifest;
  const auto modelFile = [&](const char* key) -> std::string {
    const nc::J* models = modelManifest.get("models");
    if (!*key) return {};
    const std::string mounted = std::string("assets/models/by-name/") + key + ".glb";
    if (fs.exists(mounted)) return mounted;
    const nc::J* entry = models ? models->get(key) : nullptr;
    const std::string file = entry ? entry->str("file") : "";
    if (file.size() <= 4 || file.substr(file.size() - 4) != ".glb" ||
        file.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos) return {};
    return "assets/models/" + file;
  };
  // spectator POV: the floor items are the followed player's (their mode's spots, their taken list), not the local sim's
  int viewItems = -1; bool viewItemsDirty = false;   // -1 own items, else vql | strafe << 1 | hook << 2
  std::vector<double> watchedMovers; int watchedMoversFollow = 0; double watchedMoversAt = 0; bool viewingMovers = false; std::vector<uint8_t> viewPoseBytes;   // the followed player's door rows of their last "world" message, when it arrived
  std::vector<int32_t> watchedTaken; int watchedTakenFollow = 0;   // the entities of the last "world" message and whose it was
  const auto syncPickups = [&] {
    if (!haveWorld) return;
    for (const Pickup& pickup : pickups) world.setObject(pickup.handle, pickup.pos, 0, false);
    pickups.clear();
    std::map<std::string, size_t> used;
    struct Spot { int index; double pos[3]; std::string classname; bool visible; };
    std::vector<Spot> spots;
    if (viewItems < 0) {
      for (const auto& s : sim.items()) spots.push_back({s.index, {s.pos[0], s.pos[1], s.pos[2]}, s.classname, true});
    } else {
      const bool known = watchedTakenFollow == followN;
      const int vql = viewItems & 1, strafe = (viewItems >> 1) & 1, hook = (viewItems >> 2) & 1, taken = known ? int(watchedTaken.size()) : -1;
      const int count = qc_view_items(vql, strafe, hook, watchedTaken.data(), taken, nullptr, 0);
      std::vector<QcViewItem> rows(count > 0 ? count : 0);
      if (count > 0 && qc_view_items(vql, strafe, hook, watchedTaken.data(), taken, rows.data(), count) == count)
        for (const QcViewItem& r : rows) spots.push_back({-1, {r.pos[0], r.pos[1], r.pos[2]}, r.classname, r.visible != 0});
    }
    for (const auto& spot : spots) {
      const auto visual = pickupVisuals.find(spot.classname);
      if (visual == pickupVisuals.end()) continue;
      const auto& row = visual->second;
      auto& handles = pickupHandles[spot.classname];
      size_t& next = used[spot.classname];
      if (next == handles.size()) {
        static bool iconSheetTried = false;
        if (!iconSheetTried) { iconSheetTried = true; nc::FileSource hudFs; hudFs.root = optHudAssets; std::vector<uint8_t> sheet; int sw = 0, sh = 0; if (nc::loadImage(hudFs, "hud-icons.png", sheet, sw, sh)) world.setIconSheet(std::move(sheet), sw, sh); else nc::logf("hud-icons.png not found in %s: ammo box icons will be plain", optHudAssets.c_str()); }
        static const std::map<std::string, int> ammoCell = {{"ammo_bullets", 1}, {"ammo_shells", 2}, {"ammo_grenades", 3}, {"ammo_rockets", 4}, {"ammo_slugs", 5}, {"ammo_cells", 6}, {"ammo_bfg", 7}};   // the weapon's bar icon (hud-status.js BAR_WEAPONS order); the other ammo gets the crate mark
        const auto cell = ammoCell.find(spot.classname);
        const int handle = world.addPickup(row.weapon, modelFile(row.model), row.icons, row.size,
                                           row.marker, row.glow, row.radius, row.stretch, cell == ammoCell.end() ? -1 : cell->second);
        if (handle < 0) continue;
        handles.push_back(handle);
      }
      const int handle = handles[next++];
      const bool visible = spot.index < 0 ? spot.visible : sim.itemVisible(spot.index);
      pickups.push_back({handle, spot.index, {spot.pos[0], spot.pos[1], spot.pos[2]}, visible});
      world.setObject(handle, spot.pos, 0, visible);
    }
    nc::logf("pickups: %zu placed", pickups.size());
  };
  const auto buildViewWeapons = [&] {
    for (int i = 0; ; ++i) {
      RcViewWeaponVisual row{};
      if (!rc_view_weapon_visual(i, &row)) break;
      const std::string file = modelFile(row.model);
      int handle = file.empty() ? -1 : world.addViewWeaponFile(file, row.kind);
      const bool preferred = handle >= 0;
      if (!preferred) handle = world.addViewWeapon(row.kind);
      if (handle >= 0) gunHandle[row.weapon] = handle;
      nc::logf("view weapon %d: %s (kind %d)", row.weapon,
               preferred ? file.c_str() : handle >= 0 ? "built-in" : "unavailable", row.kind);
    }
  };
  // the page's own models, kept so a rebuilt world gets them again
  struct CustomGun { std::vector<uint8_t> glb; double scale; }; std::map<int, CustomGun> customGuns;
  struct CustomGlb { std::vector<uint8_t> glb; double size; uint32_t glow; }; std::vector<CustomGlb> customGlbs;   // as customItems
  const bool sessionAudio = optSim && nc::soundEvent(QC_SOUND_RESET) == 0;
  if (optSim) {
    if (sharedMatch) nc::matchOp(QC_MATCH_MODE, !optPql, optWeaponS, optHook);
    simFixes = readText(optFixes);
    if (optRunway) { optMapName = "runway"; if (!loadSim()) nc::fatal("sim: %s", sim.error().c_str()); }
    else {
    if (!haveWorld || simBsp.empty()) nc::fatal("--sim needs --root and --bsp");
    std::string name = optBsp.substr(optBsp.find_last_of('/') == std::string::npos ? 0 : optBsp.find_last_of('/') + 1); name = name.substr(0, name.find_last_of('.')); optMapName = name;
    simName = name; if (!loadSim()) nc::fatal("sim: %s", sim.error().c_str());
    }
    cur = sim.player(); g_input.yaw = optHasYaw ? optYaw * M_PI / 180.0 : sim.spawnYaw(); g_input.pitch = sim.spawnPitch(); if (optLookPitch > -999) g_input.pitch = optLookPitch * M_PI / 180.0;   // the map start looks where the map says (--yaw DEG overrides)
    nc::logf("sim ready: %d movers, start (%.1f %.1f %.1f)", sim.moverCount(), cur.pos[0], cur.pos[1], cur.pos[2]);
    markLoad("sim-ready");
    if (haveWorld) {
      const char* manifestPath = "assets/models/manifest.json";
      std::vector<uint8_t> bytes;
      std::string manifestText;
      if (fs.read(manifestPath, bytes)) manifestText.assign(bytes.begin(), bytes.end());
      else if (!g_assetsDir.empty()) manifestText = readText(g_assetsDir + "/" + manifestPath);
      if (!nc::parseJson(manifestText, modelManifest)) modelManifest = {};
      buildViewWeapons();
      markLoad("view-weapons-ready");
      for (int i = 0; ; ++i) {
        RcPickupVisual row{};
        if (!rc_pickup_visual(i, &row)) break;
        pickupVisuals.emplace(row.classname, row);
      }
      syncPickups();
      markLoad("pickups-ready");
    }
    syncCapture();
    if (optFacePickup && !pickups.empty()) {   // --facepickup: turn toward the nearest pickup (for captures)
      size_t best = 0; double bd = 1e30; for (size_t k = 0; k < pickups.size(); ++k) { const double dx = pickups[k].pos[0] - cur.pos[0], dz = pickups[k].pos[2] - cur.pos[2], d = dx * dx + dz * dz; if (d < bd) { bd = d; best = k; } }
      const double dx = pickups[best].pos[0] - cur.pos[0], dy = pickups[best].pos[1] - (cur.pos[1] + 50), dz = pickups[best].pos[2] - cur.pos[2];
      g_input.yaw = atan2(dx, dz); g_input.pitch = atan2(dy, sqrt(dx * dx + dz * dz)); nc::logf("facing the nearest pickup, %.0f units away", sqrt(bd));
    }
  }

  // the pickups' motion records (qc_ses_items): the map's pickups first, then the custom ones; room for every one made now
  constexpr size_t CUSTOM_ITEMS = 24; std::vector<QcItemSpin> spins; double itemsAt = -1;
  const auto addSpin = [&](const double p[3], bool visible = true) { QcItemSpin it{}; it.baseY = it.y = p[1]; it.phase = fmod(p[0] * 0.013 + p[2] * 0.017, 6.283); it.visible = visible; spins.push_back(it); };
  const auto resetPickupSpins = [&] {
    spins.clear();
    spins.reserve(pickups.size() + CUSTOM_ITEMS);
    for (const Pickup& pk : pickups) addSpin(pk.pos, pk.index < 0 ? pk.visible : sim.itemVisible(pk.index));
    for (const CustomItem& item : customItems) addSpin(item.pos);
  };
  customItems.reserve(CUSTOM_ITEMS);
  resetPickupSpins();
  // the !showtriggers overlay for the held map and physics: built hidden at every load and again after a mode op (the physics decides which entities exist); its label images are uploaded here
  bool renderVql = !optPql;   // the physics version the render world shows: ours, or the first-person followed player's
  const auto buildTriggers = [&] { if (!haveWorld) return; world.buildTriggerOverlay(optSim ? simFixes : readText(optFixes), loadName, renderVql, optRunway); world.showTriggerOverlay(optShowTriggers || g_showTriggers); };
  markLoad("trigger-overlay-start");
  buildTriggers();
  markLoad("avatars-start");
  if (haveWorld) avatars.prepare(world);
  markLoad("pipeline-warm-start");
  if (haveWorld) world.warmPipelines();
  // Build enabled AO pipelines and targets during loading, before the first gameplay frame.
  if (haveWorld && qrazyOcclusion.load()) beginScene(&world, *g_set, 0);
  else if (haveWorld && g_set->antialias != 0) world.setSceneSamples(aaScenePass, aaSamples);
  markLoad("pipeline-warm-return");
  if (haveHud && (haveWorld && !optRunway)) { world.onProgress = nullptr; showLoading("Loading " + loadName + ": starting", 0.98, true); hud.endLoading(); }
  nc::Audio audio; bool haveAudio = false;
  if (sessionAudio && !optNoSound) { haveAudio = audio.init(&fs, audioMapArchive); }
  if (haveAudio) {
    std::string json;
    { std::lock_guard<std::mutex> g(g_pageMu); json = g_settingsJson; }
    nc::J settings;
    if (nc::parseJson(json, settings)) nc::applyHookStyle(settings.get("host"), &audio);
  }
  const bool pageSoundFeed = pageAudioFeed && sessionAudio && haveAudio;
  // what the client itself does with the settings values: once at the start and after each change
  const auto applyValues = [&]() {
    if (haveAudio) audio.setVoice(g_set->voice);
    nc::applyValues(*g_set, haveAudio ? &audio : nullptr, haveWorld ? &world : nullptr, haveHud ? &hud : nullptr, g_speedoMax);
  };
  applyValues();
  // a change of the shown physics on a map whose brush models differ: the render world again, everything else stays. The caller places the pickups, spins and trigger overlay.
  const auto rebuildWorld = [&] {
    const int64_t started = nc::qpcNow();
    world.unload();
    world.onProgress = [&](const char*, double) { if (host) hub.service(); };
    world.setLoadOptions((int)g_set->picmip, g_set->mapFx != 0);
    world.setPhysics(renderVql);
    if (!world.load(c, fs, optBsp, optScripts, optFiles, rp, readText(optFixes))) nc::fatal("map load failed");
    world.onProgress = nullptr;
    applyValues();
    pickups.clear(); pickupHandles.clear(); gunHandle.clear(); ownGun.clear(); raceFlagHandles.clear();
    const bool accessories = avatars.accessories; avatars = nc::AvatarView(); avatars.accessories = accessories;
    peerFx = nc::PeerFxView();
    pathRevision = UINT32_MAX; mmReset = true;
    buildViewWeapons();
    for (const auto& [weapon, gun] : customGuns) {
      const int h = world.addViewWeaponGlb(gun.glb, gun.scale); if (h < 0) continue;
      ownGun[weapon] = gunHandle.count(weapon) ? gunHandle[weapon] : -1; gunHandle[weapon] = h;
    }
    for (size_t i = 0; i < customItems.size() && i < customGlbs.size(); ++i) customItems[i].handle = world.addObjectGlb(customGlbs[i].glb, customGlbs[i].size, customGlbs[i].glow);
    avatars.prepare(world);
    world.warmPipelines();
    if (g_set->antialias != 0) world.setSceneSamples(aaScenePass, aaSamples);
    nc::logf("render world rebuilt for %s in %.1f ms", renderVql ? "VQL" : "PQL", double(nc::qpcNow() - started) * 1000.0 / (double)nc::qpcFrequency());
  };
  // true when the shown physics changed: the caller places the pickups and spins and builds the trigger overlay again
  const auto syncRenderPhysics = [&] {
    bool vql = !optPql;
    if (followN > 0) {
      if (!haveFollow) return false;   // between players, or no sample yet: keep what is shown
      QcPeerInfo info{};
      if (qc_peer_info(followPose.slot, &info) && info.number == followN && info.phys) vql = info.phys == 2;
    }
    if (vql == renderVql) return false;
    renderVql = vql;
    if (haveWorld && !optRunway) {
      if (nc::renderPhysicsInstant()) world.setPhysics(renderVql);
      else if (nc::renderPhysicsSupported() && world.physicsMatters()) rebuildWorld();   // an older core
    }
    return true;
  };
  struct ChatLine { int64_t at; std::string text; }; std::vector<ChatLine> chatLog; std::string chatShown; bool chatHistory = false; bool pageChat = false, chatOpen = false, consoleOpen = false, typingOn = false; std::string typingText, typingLabel, typingHint; uint32_t typingCaret = 0, typingFrom = 0, typingTo = 0;   // pageChat: the page sends the chat lines (then the native hub chat is not shown twice)   // the feed: the last 6 lines of the last 8 seconds
  bool haveNet = false;
  if (networkMatch && !host) {
    const char* token = getenv("QRAZY_TOKEN");
    hub.openStandalone(optHub, "{\"type\":\"hello\",\"name\":" + nc::jsonQuote(optName) +
                               ",\"token\":" + (token ? nc::jsonQuote(token) : "null") + "}");
  }
  int64_t nextTestSound = 0;
  if (optRunway && haveHud) {   // the runway's text boards: the core's rows (text, colour, place, size, turn)
    RcRunwayBoard row;
    for (int i = 0; rc_runway_board(i, &row); ++i) {
      if (text_board_bake((const uint8_t*)row.text, (uint32_t)strnlen(row.text, sizeof row.text), row.rgba) != 1) { nc::logf("board \"%s\": bake failed", row.text); continue; }
      const int h = world.addBoard(text_board_pixels(), TEXT_BOARD_W, TEXT_BOARD_H, row.z, row.y, row.width / 2, row.height / 2, row.yaw);   // addBoard copies the pixels (the next bake overwrites them)
      nc::logf("board \"%s\" at z %.0f: handle %d", row.text, row.z, h);
    }
  }
  int shownFps = -1; double p_listener[3] = {0, 0, 0}; std::array<QcCue, 128> cueBuf;
  // {op:'soundpack'}: sound archives added to the running match. A worker opens and indexes each one; this thread only appends the result.
  std::set<std::string> soundPacks;   // files mounted or being opened
  for (const auto& [spec, tier] : optPk3) soundPacks.insert(spec.substr(0, spec.rfind('@')));
  std::vector<std::pair<std::string, std::future<std::unique_ptr<nc::FileSource>>>> openingPacks;
  const auto addSoundPack = [&](const std::string& file) {
    if (!haveAudio || file.empty() || !soundPacks.insert(file).second) return;
    openingPacks.emplace_back(file, std::async(std::launch::async, [file]() -> std::unique_ptr<nc::FileSource> {
      auto pack = std::make_unique<nc::FileSource>();
      if (!pack->mountZip(file, nullptr, 4096)) return nullptr;   // the asset store's QAS1 header
      return pack;
    }));
  };
  const auto adoptSoundPacks = [&] {
    for (auto it = openingPacks.begin(); it != openingPacks.end();) {
      if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { ++it; continue; }
      if (auto pack = it->second.get()) {
        fs.append(std::move(*pack));
        audio.forgetMissing();
        nc::logf("sound pack added: %s", it->first.c_str());
      } else soundPacks.erase(it->first);   // not stored (yet): a later request may succeed
      it = openingPacks.erase(it);
    }
  };
  const auto drainAudio = [&] {
    adoptSoundPacks();
    if (!sessionAudio) return;
    for (;;) {
      const int count = qc_ses_cues(cueBuf.data(), int(cueBuf.size()));
      if (count == -2) { nc::logf("session audio overflow; draining retained cues"); continue; }
      if (count == -1) nc::logf("session audio drain rejected");
      if (count <= 0) break;
      // A backlog (back from the menu, a stalled frame) must not start dozens of one-shots at once: keep control cues and only the newest one-shots.
      int shots = 0;
      for (int i = 0; i < count; ++i) if (!(cueBuf[i].flags & (2 | 4 | 8 | 64 | QC_CUE_WORLD_MUTE | QC_CUE_STOP_FUNNY | QC_CUE_WR_CLIP | QC_CUE_UI))) ++shots;
      int skip = std::max(0, shots - 16);
      if (haveAudio) for (int i = 0; i < count; ++i) {
        const QcCue& cue = cueBuf[i];
        const int64_t cueStart = nc::qpcNow();
        struct CueGuard { int64_t t0, f; const QcCue& c; ~CueGuard() {   // cue handling must stay well under 1 ms on the main thread
          const double ms = double(nc::qpcNow() - t0) * 1000.0 / double(f);
          if (ms > 1.0) nc::logf("QRAZY cue-slow: %.2f ms flags=%d name=%s", ms, c.flags, c.name ? c.name : ""); } } cueGuard{cueStart, nc::qpcFrequency(), cue};
        if (skip > 0 && !(cue.flags & (2 | 4 | 8 | 64 | QC_CUE_WORLD_MUTE | QC_CUE_STOP_FUNNY | QC_CUE_WR_CLIP | QC_CUE_UI))) { --skip; continue; }
        audio.cue(cue.name, cue.pos, cue.gain, cue.flags, cue.emitter,
          cue.group == 1 ? nc::SoundGroup::Footstep : cue.group == 2 ? nc::SoundGroup::Ambient : nc::SoundGroup::Effects);
      }
    }
  };
  const auto inBackground = [&] {
      bool background = !g_input.focused();
#if defined(NC_WINDOWS)
      // Audio only: any window of this process in the foreground counts, looser than the input gate (which is also closed behind the menu, where previews must be heard).
      if (background) { DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid); background = pid != GetCurrentProcessId(); }
#else
      if (background && host) background = (SDL_GetWindowFlags(host) & SDL_WINDOW_INPUT_FOCUS) == 0;   // the input gate is also closed behind the menu
#endif
      return background;
  };
  const auto soundMute = [&](bool active) {
    if (haveAudio) audio.setMuted(g_set->muteBackground != 0 && inBackground());
    if (!sessionAudio) return;
    QcCue mute{};
    const bool chat = (nc::tf::state() & (TF_STATE_CHAT | TF_STATE_TEAM)) != 0;
    mute.flags = int(active) | (int(chat) << 1) | (int(haveNet) << 2);
    nc::soundEvent(QC_SOUND_MUTE, mute);
  };
  const auto resetPeerSound = [&] {
    if (!sessionAudio) return;
    nc::soundEvent(QC_SOUND_FOLLOW_END);
    nc::soundEvent(QC_SOUND_RESET);
  };

  if (!networkMatch) qc_peer_reset();
  peerOptions(0);
  int64_t fakeAt = 0;
  if (!networkMatch && nc::coreNet() && !optFakePeers.empty()) { std::string w = "{\"type\":\"welcome\",\"id\":\"me\",\"n\":1,\"peers\":["; for (size_t i = 0; i < optFakePeers.size(); ++i) { const FakePeer& f = optFakePeers[i]; if (i) w += ','; w += "{\"id\":\"fake" + std::to_string(i + 2) + "\",\"n\":" + std::to_string(i + 2) + ",\"name\":\"" + f.name + "\",\"color\":\"" + f.color + "\",\"x\":0,\"y\":0,\"z\":0,\"yaw\":0,\"spec\":false,\"loading\":false,\"phys\":\"pql\",\"wm\":\"s\",\"profileId\":\"\",\"paused\":false,\"lag\":false,\"g\":false}"; } w += "]}"; qc_peer_reset(); peerOptions(0); nc::coreNet().in(0, reinterpret_cast<const uint8_t*>(w.data()), int(w.size()), nc::inputSeconds(nc::qpcNow())); }
  uint64_t chatRevision = 0;
  nc::LatencyLog latency;
  int64_t pumpEnd = 0;
  // Commands whose answer changes something on this side, by id.
  struct Pending { int op; int arg; int64_t at; };
  std::map<int64_t, Pending> pending;
  std::vector<nc::Sim::Event> evs;
  std::vector<QcAction> actions;
  std::vector<QcCmdReply> replies;
  QcViewInfo view{};
  bool newSnapshot = false;
  const auto pump = [&] {
    g_input.pollFocus();
#if defined(NC_WINDOWS)
    if (!host || hostVisible->load()) g_input.ensureRaw();   // only while the native view is the shown one: the page owns the raw mouse while its own view (route viewer) is up
#endif
    if (g_input.focused()) syncCapture();
    platPump(host);
    g_input.consume(actions);
    if (latency.active()) pumpEnd = nc::qpcNow();
  };
  unsigned netGeneration = hub.generation();
  unsigned soundMapRevision = hub.mapRevision();
  nc::FollowSoundQueue followSounds;
  double peerPoseTime = 0;
  uint32_t speedRevision[3]{};
  const auto advertiseMode = [&] {
    // The hub uses the gameplay weapon mode. The profile ID identifies the Hook board.
    if (networkMatch) hub.fact(QC_NET_PHYS, optPql ? 1 : 2,
                               (optHook || optWeaponS) ? 's' : 'w', 0, profileId);
  };
  const auto netService = [&](bool suspended = false) {
    const double now = nc::inputSeconds(nc::qpcNow());
    if (!networkMatch && nc::coreNet() && !optFakePeers.empty() && nc::qpcNow() >= fakeAt) { fakeAt = nc::qpcNow() + nc::qpcFrequency() * 66 / 1000; for (size_t i = 0; i < optFakePeers.size(); ++i) { const FakePeer& f = optFakePeers[i]; QcWireState ws; memset(&ws, 0, sizeof ws); ws.full = 1; ws.number = (int)i + 2; ws.x = f.x; ws.y = f.y; ws.z = f.z; ws.yaw = f.yawDeg * M_PI / 180.0; ws.weapon = f.weapon; uint8_t b[32]; const int n = qc_wire_encode_peer(&ws, ws.number, 1, b, sizeof b); if (n > 0) nc::coreNet().in(1, b, n, now); } }
    if (networkMatch) {
      hub.fact(QC_NET_WATCH_VIEW, followN < 0, g_watchPaused || suspended || g_input.typing.load());
      if (suspended) followSounds.clear();
      const auto onFollow = [&](int bits, const std::string& text, double receivedAt) {
        const bool watchedSound = (bits & QC_NET_FOLLOW_SOUND) && haveAudio && !suspended && followN > 0;
        const bool legacyWatchedState = (bits & QC_NET_FOLLOW_STATE) && !coreProvidesHudKeys;
        // Run and world updates only affect a followed player. Older cores still need key messages.
        if (!traceFollowHud && !watchedSound && !legacyWatchedState &&
            (!(bits & QC_NET_FOLLOW_STATE) || followN <= 0)) return;
        nc::J message;
        if (!nc::parseJson(text, message)) return;
        if ((bits & QC_NET_FOLLOW_STATE) && followN > 0 && message.str("type") == "run" && nc::isFollowedSender(followN, message.str("id"))) {
          const std::string state = message.str("r"); const double t = message.num("t", 0);
          const double previous = trailRunTime + (trailRun == "running" && !trailRunPaused ? std::max(0.0, now - trailRunAt) : 0);
          if (!trailRun.empty() && state != "finished" && (state != trailRun || (state == "running" && t < previous - 0.1))) qc_sim_trail_clear();
          trailRun = state; trailRunTime = t; trailRunAt = now; const nc::J* paused = message.get("p"); trailRunPaused = paused && paused->t == nc::J::Bool && paused->b;
        }
        if ((bits & QC_NET_FOLLOW_STATE) && followN > 0 && message.str("type") == "world" && nc::isFollowedSender(followN, message.str("id"))) {
          if (const nc::J* mv = message.get("m"); mv && mv->t == nc::J::Arr && mv->a.size() <= 512) {
            watchedMovers.clear();
            for (const nc::J& e : mv->a) {
              if (e.t != nc::J::Arr || e.a.size() < 5) continue;
              bool ok = true; for (int k = 0; k < 5; ++k) ok = ok && e.a[k].t == nc::J::Num;
              if (ok) for (int k = 0; k < 5; ++k) watchedMovers.push_back(e.a[k].n);
            }
            watchedMoversFollow = followN; watchedMoversAt = nc::inputSeconds(nc::qpcNow());
          }
          if (const nc::J* it = message.get("it"); it && it->t == nc::J::Arr && it->a.size() <= 2048) {
            watchedTaken.clear();
            for (const nc::J& e : it->a)
              if (e.t == nc::J::Arr && !e.a.empty() && e.a[0].t == nc::J::Num && e.a[0].n >= 0 && e.a[0].n < 65536) watchedTaken.push_back(int32_t(e.a[0].n));
            watchedTakenFollow = followN; viewItemsDirty = true;
          }
        }
        if (watchedSound) {
          const int slot = nc::followedSenderSlot(followN, message.str("id"));
          if (slot >= 0) followSounds.enqueue(std::move(message), nc::followSoundTime(slot, receivedAt));
        } else if ((bits & QC_NET_FOLLOW_STATE) && message.str("type") == "keys") {
          const double mask = message.num("k", -1);
          const std::string sender = message.str("id");
          if (!sender.empty() && mask >= 0 && mask <= 63 && std::floor(mask) == mask) {
            if (traceFollowHud)
              nc::logf("follow HUD net keys: mask=%d follow=%d senderMatches=%d coreKeys=%d",
                       int(mask), followN, nc::isFollowedSender(followN, sender), nc::matchHudKeys(followN));
            if (legacyWatchedState) {
              watchedKeysSender = sender;
              watchedKeys = static_cast<uint32_t>(mask);
              watchedKeysGeneration = hub.generation();
            }
          }
        }
      };
      // service invokes the callback synchronously. Borrow the closure instead of copying its captures.
      hub.service(std::cref(onFollow));
      haveNet = hub.connected();
      if (soundMapRevision != hub.mapRevision()) {
        soundMapRevision = hub.mapRevision();
        followSounds.clear();
      }
      if (netGeneration != hub.generation()) {
        netGeneration = hub.generation();
        followSounds.clear();
        watchedMoversFollow = 0;
        watchedTakenFollow = 0; viewItemsDirty = true;
        followClockBoundary = nc::qpcNow();
        ghostClock = {};
        if (traceFollowHud) nc::logf("follow HUD clock cleared: hub generation %u", netGeneration);
        resetPeerSound();
        haveFollow = false;
        slickBelow = false;
        slickCheckAt = 0;
        peerOptions(followN);
        if (haveNet && !host) hub.fact(QC_NET_LOADED, int(optMapName.size()), 0, 0, optMapName);
        advertiseMode();
      }
      if (followN > 0 && haveFollow) {
        QcPeerPose pose{};
        const bool got = qc_peer_pose(followN, &pose) != 0;
        if (!got || (pose.flags & 4)) {   // target left or went loading again (a paused / lagging target keeps its pose and is not lost)
          followSounds.clear();
          if (!followLostSent && g_pageJs) { followLostSent = true; g_pageJs(("if(window.qrazyNativeFollow)window.qrazyNativeFollow({n:" + std::to_string(followN) + ",ok:false,reason:'core'})").c_str()); }
          if (!got) { if (sessionAudio) nc::soundEvent(QC_SOUND_FOLLOW_END); haveFollow = false; }
        } else followLostSent = false;
      }
      
    } else if (host) {
      hub.service();
    }
    if (!sharedMatch && g_pageJs) g_runs.service(now, g_pageJs);
  };
  // ops that must work behind the menu too (the rest wait for the match to show again)
  const auto reportOp = [&](const nc::J& j, const std::string& op) {
    if (op == "runack") g_runs.ack((int)j.num("serial", 0));
    else if (op == "capture") {
      const int serial = (int)j.num("serial", 0);
      const int64_t id = split.post(QC_CMD_RUN_CAPTURE);
      if (id > 0) { pending[id] = {QC_CMD_RUN_CAPTURE, serial, 0}; g_runs.expectCapture(serial); }
      else nc::logf("capture %d: command refused (%lld)", serial, (long long)id);
    }
    else if (op == "watchsound") { const std::string t = j.str("text"); qc_watch_sound((int)j.num("kind", 0), (int)j.num("value", 0), t.data(), (int)t.size()); }
    else if (op == "soundpack") addSoundPack(j.str("file"));
    else if (op == "soundfact") {
      if (pageSoundFeed) {
        const int kind = nc::soundInt(j.num("kind"));
        if (kind == QC_SOUND_FUNNY || kind == QC_SOUND_WR_CLIP) {
          // Funny packs may finish downloading after the match starts.
          int64_t mountT0 = 0; bool mounted = false;
          for (auto pack = funnyPacks.begin(); pack != funnyPacks.end();) {
            std::error_code ec;
            if (soundPacks.count(pack->first)) pack = funnyPacks.erase(pack);   // {op:'soundpack'} has it
            else if (std::filesystem::is_regular_file(pack->first, ec) && (mountT0 = nc::qpcNow(), mounted = fs.mountZip(pack->first, nullptr, pack->second),
                       (double(nc::qpcNow() - mountT0) * 1000.0 / double(nc::qpcFrequency()) > 1.0 ? nc::logf("QRAZY funny-pack mount %s: %.2f ms (main thread)", pack->first.c_str(), double(nc::qpcNow() - mountT0) * 1000.0 / double(nc::qpcFrequency())) : (void)0), mounted)) {
              soundPacks.insert(pack->first);
              pack = funnyPacks.erase(pack);
            } else ++pack;
          }
        }
        nc::pageSound(j);
      }
    }
    else return false;
    return true;
  };

  const uint32_t captureAttack = !host && optAttack ? qc_ses_code("Mouse0", 6) : 0;
  const int64_t freq = nc::qpcFrequency(), t0 = nc::qpcNow();
  int64_t last = t0, ticksRun = 0;
#if defined(NC_WINDOWS)
#endif
  bool wasHidden = false; double hiddenPushAt = 0;
#if !defined(NC_WINDOWS)
  // The host's menu draws in this same window while the match is hidden.
  const auto yieldSurface = [&] { if (c.surf) { nc::releaseSurface(c, sc); g_surfaceHeld = false; } };
  const auto reclaimSurface = [&] {
    if (c.surf) return;
    g_surfaceHeld = true;
    nc::acquireSurface(c, hwnd);
    platSize(hwnd, g_w, g_h);
    nc::buildSwapchain(c, sc, std::max(g_w, 1), std::max(g_h, 1), pm, rp);
    g_resized = false;
  };
#else
  const auto yieldSurface = [] {};
  const auto reclaimSurface = [] {};
#endif
  bool captureMenuFrame = false;
  nc::Buf shotBuf; int shotW = 0, shotH = 0; bool shotPending = false;
  if (optSim) {
    if (nc::matchOp(QC_MATCH_START, nc::inputSeconds(t0)) < 0) nc::fatal("sim: match start refused");
    if (sharedMatch) {
      nc::matchOp(QC_MATCH_CHAT_RESET);
      nc::matchOp(QC_MATCH_CHAT_VIEW, QC_HUD_CHAT_FEED);
      setLoading(false, -1);
      nc::matchHud(matchFeed.sent);
      nc::logf("match HUD: Stage 3b");
    }
  }
  g_hudFeed = sharedMatch;
  g_audioFeed = pageSoundFeed;
  if (networkMatch) {
    hub.mapReady(optMapName);
    advertiseMode();
  }
  if (optSim) g_started = true;
  if (optSim && !split.begin(g_input)) nc::fatal("sim: split begin refused");
  if (optSim && (optHasPos || optHasYaw || optLookPitch > -999)) {   // capture runs: start at a given place and view
    const double in[16] = {cur.pos[0], cur.pos[1], cur.pos[2], 0, 0, 0, g_input.yaw, g_input.pitch};
    split.post(QC_CMD_RESTORE_POSITION, in);
  }
  if (optSim) latency.start(t0, freq);
  std::vector<PageMessage> ops;
  std::string joined, simPush, pageActions;
  pageActions.reserve(256 * 96);
  uint64_t shownRevision = UINT64_MAX;
  size_t lastShownFirst = 0;
  uint32_t shownChatFirst = UINT32_MAX, shownChatEnd = UINT32_MAX;
  g_input.recordMotion = latency.active();
  g_input.takeMotionReceipt();
  long frames = 0, windowFrames = 0; double windowStart = 0, worst = 0;
  int64_t resizeStarted = 0;
  std::unique_ptr<nc::ReplayView> replay;
  std::vector<ReplayMessage> replayBatch;
  int replayId = 0;
  int replayTicks = 0;
  double replayProgress = 0;
  bool replayReady = false, replayDrag = false;
  double replayTime = 0;
  auto lastDrag = nc::ReplayClock::Clock::time_point{};
  const auto replayClick = [&](int action, double fraction) {
    if (!g_pageJs) return;
    char js[192];
    snprintf(js, sizeof js, "window.qrazyNativeClick&&window.qrazyNativeClick({element:42,index:%d,x:%.17g})",
             action, std::clamp(fraction, 0.0, 1.0));
    g_pageJs(js);
  };
  int64_t replayTextAt = 0;
  const auto clearReplay = [&] {
    if (nc::tf::state()) {   // an open console does not leak into the menu or the match
      nc::CoreDispatchScope dispatch(replay->session().core().dispatch());
      const uint32_t before = nc::tf::state(); nc::tf::close(6); textSync(before);
    }
    replay->close();
    replayVisibleId.compare_exchange_strong(replayId, 0);
    replayId = 0;
    replayDrag = false;
    replayHand = false;
  };
  const auto replayState = [&](int id, const char* state, const std::string& fields = {}) {
    if (!g_pageJs) return;
    const std::string js = "window.qrazyNativeReplayState&&window.qrazyNativeReplayState({id:" +
        std::to_string(id) + ",state:'" + state + "'" + fields + "})";
    g_pageJs(js.c_str());
  };
  // ---- one frame path for live matches and replays: they supply the scene and the HUD, this paces, post-processes and presents
  int64_t lastRender = 0, lastService = last;
  const auto backgroundFps = [&] {
    if (!hostBackgroundCap) return 0;
    const int fps = hostBackgroundCap->load();
#if NC_WIN
    return fps && !platForeground(hwnd) ? fps : 0;
#else
    return fps && !(SDL_GetWindowFlags(host) & SDL_WINDOW_INPUT_FOCUS) ? fps : 0;
#endif
  };
  const auto renderDue = [&](int fps) {
    return QrazyRender::FrameDue(false, fps, nc::qpcNow() - lastRender, freq);
  };
  const auto publishMatchFrame = [&] {
    if (g_pageJs) {
      for (size_t i = 0; i < g_deferredTextCount; ++i) g_pageJs(g_deferredTextJs[i].c_str());
      if (sharedMatch) {
        const std::string delta = matchFeed.delta(sessionHud, optMapName);
        if (!delta.empty() || !simPush.empty()) {
          if (simPush.empty()) simPush = "{";
          else if (!delta.empty()) simPush += ',';
          if (!delta.empty()) { simPush += "\"hud\":"; simPush += delta; }
          simPush += '}';
          const std::string script = "window.qrazyNativeSim&&window.qrazyNativeSim(" + simPush + ")";
          g_pageJs(script.c_str());
          simPush.clear();
        }
        // Use the same ordered bridge queue for the finish HUD and the result.
        g_runs.service(nc::inputSeconds(nc::qpcNow()), g_pageJs);
      }
    }
    g_deferredTextCount = 0;
  };
  const auto paceFrame = [&](bool limitFps = true) {   // vsync / max fps, a resized window, the frame cap
    if (hostFrameCap) {
      const int fps = hostFrameCap->exchange(-1);
      if (fps >= 0) {
        pm = fps == 0 ? nc::PresentMode::Fifo : nc::PresentMode::Immediate;
        capFps = fps;
      }
    }
    const bool resized = g_resized;
    g_resized = false;
    if (resized || pm != sc.requested) {
      const int64_t buildStarted = resized && host ? nc::qpcNow() : 0;
      if (buildStarted) {
        if (!resizeStarted) resizeStarted = buildStarted;
        nc::logf("resize: native view %ux%u -> %dx%d", sc.w, sc.h, g_w, g_h);
      }
      nc::buildSwapchain(c, sc, g_w, g_h, pm, rp);
      if (buildStarted) nc::logf("resize: swapchain rebuilt in %.1f ms", 1000.0 * (nc::qpcNow() - buildStarted) / freq);
      if (resized && g_input.captured()) { g_input.setCapture(false); syncCapture(); }
    }
    if (limitFps && capFps > 0) {   // spin the last 2 ms: Sleep granularity is not enough at 240 fps
      
      const int64_t target = (int64_t)((double)freq / capFps);
      for (;;) { const int64_t dt = nc::qpcNow() - std::max(last, lastService); if (dt >= target || g_quit) break; if ((target - dt) * 1000 > 2 * freq) nc::sleepMs(1); }
      
    }
  };
  const auto acquireFrame = [&](uint32_t& idx) {
    
    const VkResult ar = vkAcquireNextImageKHR(c.dev, sc.sc, UINT64_MAX, acq, VK_NULL_HANDLE, &idx);
    
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) { nc::buildSwapchain(c, sc, g_w, g_h, pm, rp); return false; }
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) nc::fatal("acquire: %d", (int)ar);
    return true;
  };
  const auto endScene = [&](const SceneTarget& target, const QcSettings& s, uint32_t idx, const std::function<void(VkCommandBuffer)>& overlay) {
    if (target.usePost) target.post->record(cb, postPass, sc.fbs[idx], sc.w, sc.h, s.gamma, s.contrast, overlay);
    else if (target.useAa && overlay) nc::recordOverlayPass(cb, aaOverlayPass, sc.fbs[idx], sc.w, sc.h, overlay);
  };
  const auto clearFrame = [&](uint32_t idx, const VkClearColorValue& color, const std::function<void(VkCommandBuffer)>& overlay) {   // no scene: loading
    VkClearValue cv[2] = {}; cv[0].color = color; cv[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; rb.renderPass = rp; rb.framebuffer = sc.fbs[idx]; rb.renderArea = {{0, 0}, {(uint32_t)sc.w, (uint32_t)sc.h}}; rb.clearValueCount = 2; rb.pClearValues = cv;
    vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE); if (overlay) overlay(cb); vkCmdEndRenderPass(cb);
  };
  const auto submitFrame = [&](uint32_t idx, bool measure) {   // ends the command buffer and presents it
    vkEndCommandBuffer(cb);
    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO}; sub.waitSemaphoreCount = 1; sub.pWaitSemaphores = &acq; sub.pWaitDstStageMask = &wait;
    sub.commandBufferCount = 1; sub.pCommandBuffers = &cb; sub.signalSemaphoreCount = 1; sub.pSignalSemaphores = &sc.done[idx];
    NC_CK(vkResetFences(c.dev, 1, &fence));
    if (measure && latency.active()) latency.submit();
    
    NC_CK(vkQueueSubmit(c.queue, 1, &sub, fence));
    
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR}; pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &sc.done[idx]; pi.swapchainCount = 1; pi.pSwapchains = &sc.sc; pi.pImageIndices = &idx;
#if defined(__linux__)
    if (optBench) nc::ScreenTiming::get().request((SDL_Window*)hwnd);
#endif
    
    const VkResult pr = vkQueuePresentKHR(c.queue, &pi);
    
    if (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR) {
      ++g_presents;
      if (resizeStarted) {
        nc::logf("resize: first Vulkan present accepted after %.1f ms", 1000.0 * (nc::qpcNow() - resizeStarted) / freq);
        resizeStarted = 0;
      }
    }
    return pr;
  };
  std::string replayChat;
  const auto applyPageHud = [&] {
    if (g_hudDirty.exchange(false)) {   // chat lines and the typing line from the page (qrazyNativeHud)
      std::vector<PageMessage> msgs; { std::lock_guard<std::mutex> g(g_pageMu); msgs.swap(g_hudQueue); }
      for (const PageMessage& msg : msgs) {   // in arrival order
      nc::J r; const nc::J* chat = nullptr;
      if (!nc::parseJson(msg.json, r) || r.t != nc::J::Obj || (r.num("feed") == 1) != sharedMatch) continue;
      if (const nc::J* cu = r.get("cursor"); cu && cu->t == nc::J::Bool) g_input.cursor = cu->b;

      if (sharedMatch) {
        if (const nc::J* reset = r.get("chatReset"); reset && reset->t == nc::J::Bool && reset->b) {
          nc::matchOp(QC_MATCH_CHAT_RESET);
          matchChat.reset();
          shownChatEnd = UINT32_MAX;
          nc::logf("chat: reset by the page");
        }
        if (const nc::J* append = r.get("chatAppend"); append && append->t == nc::J::Arr) {
          const double receive = nc::inputSeconds(msg.receivedAt);
          unsigned added = 0;   // counts only: message text and names never go into the log
          for (const nc::J& entry : append->a) {
            const nc::J* line = entry.get("text");
            if (line && line->t == nc::J::Str &&
                nc::matchOp(QC_MATCH_CHAT_APPEND, receive - std::max(0.0, entry.num("ageMs")) / 1000.0) == 0)
              matchChat.append(line->s), ++added;
          }
          nc::logf("chat: %u of %u lines from the page, view %.0f", added, (unsigned)append->a.size(), pageChatView);
        }
        if (const nc::J* view = r.get("chatView"); view && view->t == nc::J::Num)
        { pageChatView = view->n; nc::logf("chat: view %.0f", pageChatView); nc::matchOp(QC_MATCH_CHAT_VIEW, pageChatView); }
        if (const nc::J* loading = r.get("loading")) {
          const bool on = loading->t == nc::J::Obj;
          setLoading(on, on ? std::clamp(loading->num("fraction", -1), -1.0, 1.0) : -1, loading->str("text"));
          if (haveHud) {
            nc::matchHud(sessionHud);
            if (sessionHud.matchFlags & QC_MATCH_LOADING_FLAG) hud.setLoading(sessionHud.loadingText, sessionHud.loadFraction);
            else hud.endLoading();
          }
        }
      } else {
        chat = r.get("chat");
        const nc::J* hi = r.get("history");
        chatHistory = hi && hi->t == nc::J::Bool && hi->b;
      }
      if (chat && chat->t == nc::J::Obj) {
        pageChat = true; ++chatRevision; chatLog.clear();   /* chat.open / console.open no longer matter here: the core's text field says whether a box is open */ const int64_t nowQ = nc::qpcNow(), fq = nc::qpcFrequency();
        if (const nc::J* lines = chat->get("lines")) if (lines->t == nc::J::Arr) for (const nc::J& l : lines->a) {
          if (l.t != nc::J::Obj) continue; const nc::J* sys = l.get("system"); const nc::J* team = l.get("team"); const bool isSys = sys && sys->t == nc::J::Bool && sys->b, isTeam = team && team->t == nc::J::Bool && team->b;
          const std::string body = l.str("text"), name = l.str("name"); const char one = 1;   // the game's chatLineText: 0x01 + RRGGBB switches the colour
          std::string line = isSys ? std::string(1, one) + "8ea0a8" + body : std::string(1, one) + "ffffff" + (isTeam ? "(" : "") + name + (isTeam ? "): " : ": ") + std::string(1, one) + (isTeam ? "33ffff" : "33ff33") + body;
          chatLog.push_back({nowQ - (int64_t)(l.num("ageMs", 0) * 0.001 * (double)fq), line});
        }
      }
      if (const nc::J* lg = r.get("log")) if (lg->t == nc::J::Arr && haveHud) for (const nc::J& op : lg->a) {   // the log views' operations since the last message: [view, op, ...args], applied in order
        if (op.t != nc::J::Arr || op.a.size() < 2 || op.a[1].t != nc::J::Str || op.a[1].s.empty()) continue; const auto num = [&](size_t i) { return i < op.a.size() && op.a[i].t == nc::J::Num ? op.a[i].n : 0.0; };
        const char kind = op.a[1].s[0]; const int view = (int)num(0);
        if (kind == 'a') hud.logOp(view, kind, op.a.size() > 2 && op.a[2].t == nc::J::Str ? op.a[2].s : std::string(), (uint32_t)(int64_t)num(3), (uint32_t)num(4), (uint32_t)num(5), 0);
        else if (kind == 'g') hud.logOp(view, kind, std::string(), 0, 0, (uint32_t)num(2), (uint32_t)num(3));
        else hud.logOp(view, kind, std::string(), 0, 0, 0, (uint32_t)num(2)); }
      if (const nc::J* stj = r.get("status"); stj && haveHud) {
        if (stj->t == nc::J::Str) hud.setTimerStatus(stj->s);
        else if (sharedMatch && stj->t == nc::J::Null) hud.setTimerStatus({});
      }
      if (const nc::J* rows = r.get("rows")) if (rows->t == nc::J::Obj && haveHud) {   // the page's elements: a delta of "set" and "clear" (the engine keeps the state); `until` is on the page's clock, `now` its clock when sent
        const double hostNow = nc::Hud::nowMs() - (sharedMatch ? nc::inputSeconds(nc::qpcNow() - msg.receivedAt) * 1000.0 : 0);
        const double pageNow = rows->num("now", -1);
        if (const nc::J* cl = rows->get("clear")) if (cl->t == nc::J::Arr) for (const nc::J& q : cl->a) if (q.t == nc::J::Num) hud.clearElement((int)q.n);
        if (const nc::J* st = rows->get("set")) if (st->t == nc::J::Arr) for (const nc::J& q : st->a) { if (q.t != nc::J::Obj) continue; nc::Hud::Element e;
          e.element = (int)q.num("element", 0); e.kind = (uint32_t)q.num("kind", 0); e.color = (uint32_t)q.num("color", 0); e.color2 = (uint32_t)q.num("color2", 0); e.flags = (uint32_t)q.num("flags", 0); e.aux = (uint32_t)q.num("aux", 0);
          e.num = q.num("num", 0); e.d0 = q.num("d0", 0); e.d1 = q.num("d1", 0); e.d2 = q.num("d2", 0); e.text = q.str("text");
          if (const nc::J* el = q.get("el")) if (el->t == nc::J::Obj) { e.elX = el->num("x", -1); e.elY = el->num("y", -1); e.elScale = el->num("scale", 0); }
          const double u = q.num("until", 0); e.until = u <= 0 ? 0 : pageNow >= 0 ? hostNow + (u - pageNow) : hostNow + u;
          if (u > 0 && e.until <= nc::Hud::nowMs()) { hud.clearElement(e.element); continue; }
          if (const nc::J* lk = q.get("links")) if (lk->t == nc::J::Arr) for (const nc::J& u : lk->a) e.links.push_back(u.t == nc::J::Str ? u.s : std::string());
          hud.setElement(e); }
      }
      if (r.t == nc::J::Obj) { if (const nc::J* wp = r.get("watchPaused")) if (wp->t == nc::J::Bool) g_watchPaused = wp->b;
        if (const nc::J* gc = r.get("ghostClock"); (gc || !sharedMatch) && msg.receivedAt >= followClockBoundary) {
          ghostClock.set(gc, nc::inputSeconds(msg.receivedAt));
          ghostClockReceived = msg.receivedAt;
          if (traceFollowHud && gc)
            nc::logf("follow HUD clock delta: present=%d running=%d paused=%d t=%.3f",
                     gc->t == nc::J::Obj, ghostClock.running, ghostClock.paused, ghostClock.t);
        }
        if (haveHud) {
          const nc::J* ck = r.get("clippy");
          if (ck && ck->t == nc::J::Obj)
            hud.setClippy(ck->num("ms", -1) + (sharedMatch ? nc::inputSeconds(nc::qpcNow() - msg.receivedAt) * 1000.0 : 0), ck->str("text"));
          else if (ck || !sharedMatch) hud.setClippy(-1, std::string());
        }
      }
      }
    }
  };
  // The longest step since the last frame report, so a long frame's log line says where the time went.
  int64_t stepAt = nc::qpcNow(), slowTicks = 0; int stepLine = 0, slowFrom = 0, slowTo = 0;
  const auto markStep = [&](int line) {
    if (!traceHitches) return;
    const int64_t at = nc::qpcNow();
    if (at - stepAt > slowTicks) { slowTicks = at - stepAt; slowFrom = stepLine; slowTo = line; }
    stepAt = at; stepLine = line;
  };
  const auto applyFollow = [&](int n, int64_t receivedAt) {
    if (followN != n) {
      followSounds.clear();
      watchedMoversFollow = 0;
      watchedTakenFollow = 0; viewItemsDirty = true;
      qc_sim_trail_clear(); trailRun.clear();
      // HUD deltas and sim ops drain separately. Keep a clock received after this follow op.
      followClockBoundary = std::max(followClockBoundary, receivedAt);
      if (n <= 0 || ghostClockReceived < followClockBoundary) ghostClock = {};
      tracedCoreKeys = -2; tracedHudKeys = -1; tracedTemplate = -1;
      if (sessionAudio) nc::soundEvent(QC_SOUND_FOLLOW_END); followN = n; followLostSent = false; haveFollow = false; slickBelow = false; slickCheckAt = 0; cur = sim.player(); poseDirty = true; pushRun = -1; }
    if (n > 0 && g_pageJs) g_pageJs(("if(window.qrazyNativeFollow)window.qrazyNativeFollow({n:" + std::to_string(n) + ",ok:true})").c_str());
    const bool pov = n > 0;
    if (g_input.followingPov.exchange(pov) != pov) syncCapture();
    peerOptions(n);
  };
  // VIEW: everything the split core hands over. Safe at any point of the frame, and after the split has ended for replies and runs.
  const auto takeRuns = [&] {
    QcViewRun run;
    while (qc_view_run_result(&run) == 1) {
      g_runs.take(run);
      qc_view_run_release(run.handle);
    }
  };
  const auto viewService = [&] {
    if (split.on()) {
      newSnapshot |= split.acquire(view);
      QcTickEvent batch[64];
      for (int pass = 0; pass < 256; ++pass) {   // pump, drain, again until nothing comes: the pump stops short of a full event list
        qc_view_pump();   // 1 (records lost) needs no missile cleanup: qc_sim_fx_frame draws them from the pinned snapshot
        int total = 0;
        for (int n; (n = qc_view_events(batch, 64)) > 0; total += n)
          for (int i = 0; i < n; ++i) {
            evs.push_back(nc::Sim::convert(batch[i].event));
            // Cut the previous life's sounds once, before this batch plays the death voice.
            const auto& e = evs.back();
            if (e.type == QC_EV_RESET && e.id >= 1 && e.id <= 3 && haveAudio) audio.discardShots();
          }
        drainAudio();
        if (!total) break;
      }
    }
    QcCmdReply reply;
    while (qc_cmd_poll(&reply) == 1)
      if (split.current(reply)) replies.push_back(reply);
    takeRuns();
  };
  // Frames that draw no match keep the events for the next one that does, not without limit.
  const auto parkView = [&] { if (evs.size() > 4096) evs.erase(evs.begin(), evs.end() - 4096); };
  const auto beginSplit = [&] {
    if (!split.begin(g_input)) nc::fatal("sim: split begin refused");
    if (followN >= 0) split.follow(followN);
  };
  const auto endSplit = [&] {
    split.stop();
    viewService();   // VIEW reads everything left
    split.end();
    takeRuns();
    g_runs.dropCaptures();
    pending.clear();
    replies.clear();
  };
  while (!g_quit && (!maxFrames || frames < maxFrames) && !(hostStop && hostStop->load())) {
    if (host) {
      { std::lock_guard<std::mutex> lock(replayMutex); replayBatch.swap(replayMessages); }
      for (auto& message : replayBatch) {
        if (message.kind == ReplayMessage::Kind::Open) {
          if (!replay) replay = std::make_unique<nc::ReplayView>();
          if (replayId) replayState(replayId, "ended");
          replayId = message.id;
          endSplit();   // replays run outside split mode
          replayReady = replayDrag = false;
          replayTime = 0;
          replayHand = false;
          replayTicks = 0;
          replayProgress = 0;
          g_input.setCapture(false);
          soundMute(false);
          std::string reason;
          bool opened = false;
          try {
            opened = replay->open(c, rp, *message.files, message.open, optFonts, optHudAssets, platDensity(hwnd), reason);
            if (opened) replay->prepareWorld(aaScenePass, aaSamples);   // during the load, not in the first frame
          } catch (const std::exception& e) {
            reason = e.what();
          }
          if (!opened) {
            replayState(replayId, "refused", ",reason:" + nc::jsonQuote(reason));
            clearReplay();
          }
        } else if (replayId && (!message.id || message.id == replayId)) {
          if (message.kind == ReplayMessage::Kind::Clock)
            replay->session().clock(message.id, std::move(message.clock));
          else if (message.kind == ReplayMessage::Kind::Close) {
            if (!message.id) replayState(replayId, "ended");
            clearReplay();
          } else if (message.kind == ReplayMessage::Kind::Pointer) {
            double fraction;
            const int index = replay->hit(message.x, message.y, fraction);
            replayHand = index >= 0;
            const auto time = nc::ReplayClock::Clock::now();
            if (message.action == 1) {
              replayDrag = index == TEXT_REPLAY_TIMELINE;
              lastDrag = time;
              replayClick(index < 0 ? TEXT_REPLAY_PLAY : index, fraction);
            } else if (message.action == 2) replayDrag = false;
            else if (replayDrag && index == TEXT_REPLAY_TIMELINE &&
                     time - lastDrag >= std::chrono::milliseconds(34)) {
              replayClick(index, fraction);
              lastDrag = time;
            }
          } else if (message.kind == ReplayMessage::Kind::TextKey) {
            nc::CoreDispatchScope dispatch(replay->session().core().dispatch());
            const uint32_t before = nc::tf::state();
            g_input.replayTextKey(int(message.x), (message.action & 1) != 0, (message.action & 2) != 0);
            textSync(before);
          } else if (message.kind == ReplayMessage::Kind::PageKey) {
            const int code = int(message.x);
            const bool down = (message.action & 1) != 0, repeat = (message.action & 2) != 0;
            if (code < 1000) g_input.replayNoteKey(code, down, repeat);
            const char* name = g_input.domName(code);
            if (g_pageJs && *name) {
              char js[192];
              snprintf(js, sizeof js, "window.qrazyNativeReplayKey&&window.qrazyNativeReplayKey({id:%d,code:'%s',down:%s,repeat:%s})",
                       replayId, name, down ? "true" : "false", repeat ? "true" : "false");
              g_pageJs(js);
            }
          } else if (message.kind == ReplayMessage::Kind::Text) {
            nc::CoreDispatchScope dispatch(replay->session().core().dispatch());
            const uint32_t before = nc::tf::state();
            nc::tf::open(message.action ? TF_TEAM : TF_CHAT, 0);   // 0: the opener is the key just pressed
            textSync(before);
          } else if (message.kind == ReplayMessage::Kind::Settings) {
            replay->applySettings(message.log);
          } else if (message.kind == ReplayMessage::Kind::Log) {
            nc::J parsed;
            if (nc::parseJson(message.log, parsed)) replay->log(parsed);
          } else if (message.kind == ReplayMessage::Kind::Key) {
            const double duration = replay->session().info().duration;
            const double fraction = message.x == -1e9 ? 0 : message.x == 1e9 ? 1 :
                                    duration > 0 ? (replayTime + message.x * replay->session().pageClock().seek) / duration : 0;
            replayClick(message.action, fraction);
          }
        }
      }
      replayBatch.clear();
    }
    markStep(__LINE__);
    if (replayId) {
      const auto now = nc::ReplayClock::Clock::now();
      {   // typed characters / IME text and the field's own tick
        nc::CoreDispatchScope dispatch(replay->session().core().dispatch());
        const int64_t tick = nc::qpcNow();
        const double dt = replayTextAt ? double(tick - replayTextAt) * 1000.0 / double(nc::qpcFrequency()) : 0.0;
        replayTextAt = tick;
        const uint32_t before = nc::tf::state(); nc::tf::frame(std::min(dt, 100.0)); textSync(before);
      }
      // The match behind the replay stays connected: server messages go to the page at once and its chat shows here.
      if (sharedMatch) nc::matchOp(QC_MATCH_CLOCK, nc::inputSeconds(nc::qpcNow()));
      split.setActive(false);
      viewService();
      parkView();
      if (networkMatch) netService(true); else nc::appHub().service();
      applyPageHud();
      if (sharedMatch) {
        nc::matchHud(sessionHud);
        matchChat.join(sessionHud, replayChat);
        replay->setChat(replayChat, sessionHud.chatView == QC_HUD_CHAT_HISTORY);
      }
      if (!replayReady) {
        const int remaining = nc::prepareReplayFrame([&] { return replay->prepare(); }, [&] {
          if (g_quit || (hostStop && hostStop->load())) return true;
          std::lock_guard<std::mutex> lock(replayMutex);
          return !replayMessages.empty();
        }, replayTicks);
        if (remaining < 0) {
          replayState(replayId, "refused", ",reason:'Could not prepare the replay.'");
          clearReplay();
          continue;
        }
        if (remaining == 0) {
          replayReady = true;
          const auto& info = replay->session().info();
          char fields[320];
          snprintf(fields, sizeof fields,
                   ",finished:%s,running:%s,elapsed:%.17g,rows:%d,duration:%.17g,suggestedStart:%.17g%s",
                   info.finished ? "true" : "false", info.running ? "true" : "false",
                   info.elapsed, info.rows, info.duration, info.suggestedStart,
                   replay->session().track() ? ",track:true" : "");
          replayState(replayId, "ready", std::string(fields) + ",consoleLog:1,liveSettings:1");   // the page may send ops "log" and "settings"
        } else {
          replayProgress = 1.0 - double(remaining) / replayTicks;
        }
      }
      platPump(host);
      replay->setBackground(inBackground());
      int pw = 0, ph = 0;
      platSize(hwnd, pw, ph);
      if (!hostVisible->load() || pw < 2 || ph < 2) { nc::sleepMs(4); continue; }
      reclaimSurface();
      if (pw != g_w || ph != g_h) { g_w = pw; g_h = ph; g_resized = true; }
#if !NC_WIN
      replay->setPixelDensity(platDensity(hwnd));
#endif
      paceFrame(replayReady);
      if (!renderDue(backgroundFps())) { drainAudio(); nc::sleepMs(1); continue; }
      if (g_quit) break;
      NC_CK(vkWaitForFences(c.dev, 1, &fence, VK_TRUE, UINT64_MAX));
      replay->refreshPicmip();
      uint32_t image = 0;
      if (!acquireFrame(image)) continue;
      last = lastRender = nc::qpcNow();
      vkResetCommandBuffer(cb, 0);
      VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      NC_CK(vkBeginCommandBuffer(cb, &begin));
      bool drawn = false;
      const auto replayHud = [&](VkCommandBuffer b) { replay->drawHud(b, sc.w, sc.h); };
      try {
        drawn = replay->update(cb, sc.w, sc.h, now, replayTime);
        if (drawn) {
          nc::CoreDispatchScope dispatch(replay->session().core().dispatch());   // beginScene may build the replay world's pipelines
          const QcSettings& s = *replay->settings();
          const SceneTarget target = beginScene(&replay->world(), s, image);
          replay->record(cb, target.fb, target.rw, target.rh, target.usePost || target.useAa ? std::function<void(VkCommandBuffer)>() : replayHud);
          endScene(target, s, image, replayHud);
        } else replay->prepareLoading(cb, sc.w, sc.h, replayProgress);
      } catch (const std::exception& e) {
        NC_CK(vkResetCommandBuffer(cb, 0));
        NC_CK(vkBeginCommandBuffer(cb, &begin));
        if (replayReady) replayState(replayId, "ended");
        else replayState(replayId, "refused", ",reason:" + nc::jsonQuote(e.what()));
        clearReplay();
        drawn = false;
      }
      if (!drawn) clearFrame(image, {{0.04f, 0.07f, 0.09f, 1}}, replayId ? std::function<void(VkCommandBuffer)>(replayHud) : nullptr);
    markStep(__LINE__);
      const VkResult presented = submitFrame(image, false);
      if (presented == VK_ERROR_OUT_OF_DATE_KHR) g_resized = true;
      else if (presented != VK_SUCCESS && presented != VK_SUBOPTIMAL_KHR) nc::fatal("present: %d", (int)presented);
      continue;
    }
    markStep(__LINE__);
    if (latency.active()) latency.begin(ticksRun);
    if (host && g_input.tabEdge) { const int edge = g_input.tabEdge; g_input.tabEdge = 0; for (int step = 0, steps = edge == 3 ? 2 : 1; step < steps; ++step) { const bool down = edge == 3 ? step == 0 : edge == 1; tabHeld = down; nc::logf("Tab %s", down ? "down" : "up"); if (!down && haveHud) hud.tabSetHeld(false); if (g_tabCb) g_tabCb(down); } }   // a Tab tapped between two looks (edge 3 = down then up) still shows the board for a moment; embedded: the page owns the information data, ask it
    if (g_boardDirty.exchange(false)) { std::string j; { std::lock_guard<std::mutex> g(g_boardMu); j = g_boardJson; } if (haveHud) { hud.tabSetJson(j, host && tabHeld); if (host && !tabHeld) hud.tabSetHeld(false); } }   // the page's JSON goes straight to the core; a late "held" after Tab-up stays hidden
    markStep(__LINE__);
    if (g_settingsDirty.exchange(false)) {   // the player's settings from the page (qrazyNativeSettings): look, view, audio, binds
      std::string j; { std::lock_guard<std::mutex> g(g_pageMu); j = g_settingsJson; } nc::J r;
      const int previousPicmip = (int)g_set->picmip;
      const bool accepted = coreSettings(j);
      if (accepted && haveWorld) world.updateGraphics();
      if (accepted && haveWorld && (int)g_set->picmip != previousPicmip)
        world.setPicmip((int)g_set->picmip);
      if (accepted && nc::parseJson(j, r) && r.t == nc::J::Obj) {
        auto flag = [](const nc::J* o, const char* k) { const nc::J* v = o ? o->get(k) : nullptr; return v && v->t == nc::J::Bool && v->b; };
        const nc::J* ho = r.get("host");   // what only the page can work out
        const auto part = [&](const char* k) { const nc::J* v = ho ? ho->get(k) : nullptr; return v && v->t == nc::J::Obj ? v : nullptr; };
        nc::logf("settings: page dpr %.3f", ho ? ho->num("dpr", 0) : 0.0);
        nc::applyPageHost(ho, haveAudio ? &audio : nullptr, haveHud ? &hud : nullptr, g_speedoMax);
        if (const nc::J* mj = part("minimap")) {
          MmCfg c; c.have = true; c.zoom = (uint32_t)mj->num("zoom", 0); c.flags = (uint32_t)mj->num("flags", 0); c.boxPx = (uint32_t)mj->num("boxPx", 0); c.trailColor = (uint32_t)mj->num("trailColor", 0); c.ghostColor = (uint32_t)mj->num("ghostColor", 0);
          c.range = mj->num("range", 0); c.speedScale = mj->num("speedScale", 0); c.x = (float)mj->num("x", -1); c.y = (float)mj->num("y", -1); c.scale = (float)mj->num("scale", 1);
          { std::lock_guard<std::mutex> lk(g_mmMu); g_mm = c; }
        }
        if (const nc::J* os = part("ownShadow")) { g_ownShadow[0] = os->num("scaleX", 0); g_ownShadow[1] = os->num("scaleZ", 0); }
        if (const nc::J* cg = part("cgaz")) { g_cgazOn = flag(cg, "on"); g_cgazY = cg->num("ypos", -1); }
        if (ho) if (const nc::J* tr = ho->get("showTriggers")) if (tr->t == nc::J::Bool) { if (tr->b != g_showTriggers) nc::logf("settings from the page: trigger overlay %s", tr->b ? "on" : "off"); g_showTriggers = tr->b; if (haveWorld) world.showTriggerOverlay(optShowTriggers || g_showTriggers); }
        peerOptions(followN); applyValues();
        nc::logf("settings from the page applied");
      } else nc::logf("settings from the page unreadable");
    }
    markStep(__LINE__);
    applyPageHud();
    { static int64_t tfLast = 0; const int64_t tn = nc::qpcNow(); const double tdt = tfLast ? (double)(tn - tfLast) * 1000.0 / (double)nc::qpcFrequency() : 0.0; tfLast = tn;
      const uint32_t tb = nc::tf::state(); nc::tf::frame(tdt); textSync(tb); chatOpen = (nc::tf::state() & (TF_STATE_CHAT | TF_STATE_TEAM)) != 0; consoleOpen = (nc::tf::state() & TF_STATE_CONSOLE) != 0; }   // queued characters / IME text, the drag tick, the field's events

    { const bool tp = g_input.typing.load(), free = g_input.mouseFree(); static bool prevFree = false; if (free != prevFree) { prevFree = free; syncCapture(); nc::logf("mouse %s (typing %d [chat %d, console %d], page cursor flag %d, captured %d)", free ? "free" : "taken", (int)tp, (int)chatOpen, (int)consoleOpen, (int)g_input.cursor.load(), (int)g_input.captured()); }   // a text box open: the mouse is free; closed: the view takes it back
      if (tp) g_input.typingRepeat(nc::qpcNow() * 1000000 / nc::qpcFrequency()); }
    markStep(__LINE__);
    if (host && g_input.menuRequested) {
      g_input.menuRequested = false;
      g_input.quitRequested = false;
      { const uint32_t tb = nc::tf::state(); if (tb) { nc::tf::close(6); textSync(tb); } }   // the menu never opens over a chat / console box left open
      captureMenuFrame = g_menuFrame && hostVisible->load() && haveWorld && g_w >= 2 && g_h >= 2;
      if (!captureMenuFrame && g_menuRequest) g_menuRequest();
    }   // embedded: Esc asks the host for the menu
    if (g_quit) break;
    if (host) {
      if (!hostVisible->load()) yieldSurface();
      if (sharedMatch && !g_hudReady) {
        const double now = nc::inputSeconds(nc::qpcNow());
        nc::matchOp(QC_MATCH_CLOCK, now);
        viewService();
        parkView();
        netService(true);
        nc::sleepMs(4);
        continue;
      }
      if (!hostVisible->load()) {
        pump();
        split.setActive(false);
        if (sharedMatch) {
          split.setPause(QC_MATCH_MENU);
          nc::matchOp(QC_MATCH_CLOCK, nc::inputSeconds(nc::qpcNow()));
        }
        viewService();
        parkView();
        netService(true);
        soundMute(false);
        { std::vector<PageMessage> ops, keep; { std::lock_guard<std::mutex> g(g_opMu); ops.swap(g_ops); } for (PageMessage& o : ops) { nc::J j; if (!(nc::parseJson(o.json, j) && j.t == nc::J::Obj && reportOp(j, j.str("op")))) keep.push_back(std::move(o)); } std::lock_guard<std::mutex> g(g_opMu); g_ops.insert(g_ops.begin(), std::make_move_iterator(keep.begin()), std::make_move_iterator(keep.end())); }
        drainAudio();
        if (sharedMatch && g_pageJs) g_runs.service(nc::inputSeconds(nc::qpcNow()), g_pageJs);
        if (optSim && g_simOut && (!wasHidden || nc::inputSeconds(nc::qpcNow()) - hiddenPushAt >= 0.25)) {   // behind the menu the page draws the background: it keeps the run's timer, not 00:00.000
          hiddenPushAt = nc::inputSeconds(nc::qpcNow()); nc::HudNumbers tn;
          if (sharedMatch) { nc::matchHud(sessionHud); nc::Sim::hudNumbers(sessionHud.numbers, tn); } else sim.hudFrame(tn);
          char hp[160]; snprintf(hp, sizeof hp, "{\"t\":%d,\"speed\":%d,\"tainted\":%s,\"run\":%d,\"events\":[]}", tn.timerMs, tn.speed, sim.tainted() ? "true" : "false", sim.runState());
          g_simOut(hp);
        }
        if (!wasHidden) { wasHidden = true; const uint32_t tb = nc::tf::state(); if (haveHud) nc::tf::keepConsole(); nc::tf::close(6); textSync(tb); g_input.setCapture(false); } nc::sleepMs(4); continue; }
      reclaimSurface();
      if (wasHidden) { wasHidden = false; last = nc::qpcNow(); syncCapture(); }
      if (haveHud) { const uint32_t tb = nc::tf::state(); nc::tf::restoreConsole(); textSync(tb); }
    }
    if (host || !NC_WIN) { int pw = 0, ph = 0; platSize(hwnd, pw, ph); if (pw != g_w || ph != g_h) { g_w = pw; g_h = ph; g_resized = true; } }
#if !NC_WIN
    if (haveHud) hud.setPixelDensity(platDensity(hwnd));
#endif
    if (g_w < 2 || g_h < 2) {
      pump();
      if (sharedMatch) nc::matchOp(QC_MATCH_CLOCK, nc::inputSeconds(nc::qpcNow()));
      split.setActive(false);
      viewService();
      parkView();
      nc::sleepMs(10);
      continue;
    }
    markStep(__LINE__);
    paceFrame();
    if (g_quit) break;
    markStep(__LINE__);
    
    NC_CK(vkWaitForFences(c.dev, 1, &fence, VK_TRUE, UINT64_MAX));
    
    if (hostStop && hostStop->load()) break;
    if (haveWorld && !g_settingsDirty.load()) {
      world.refreshPicmip();
      if (haveHud) if (const char* message = world.takeGraphicsNotice())
        hud.logOp(1, 'a', message, 0xffffffffu, 0, 0, 0);
    }
    if (shotPending) { shotPending = false; writePngBgra(optShot, shotBuf.ptr, shotW, shotH); }
    if (optBench && qValid && frames >= 30) {
      uint64_t ts[4] = {};
      const uint32_t count = mmQueryValid ? 4 : 2;
      if (vkGetQueryPoolResults(c.dev, qpool, 0, count, count * sizeof(uint64_t), ts, sizeof(uint64_t),
                                VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        benchGpu.push_back((double)(ts[1] - ts[0]) * c.timestampPeriod / 1e6);
        if (mmQueryValid && benchMinimapGpu.size() < benchMinimapGpu.capacity())
          benchMinimapGpu.push_back((double)(ts[3] - ts[2]) * c.timestampPeriod / 1e6);
      }
    }
    mmQueryValid = false;
    markStep(__LINE__);
    const int background = backgroundFps();
    lastService = nc::qpcNow();
    uint32_t idx = 0;
    double ft = 0;
    const auto acquireLiveFrame = [&] {
      if (!acquireFrame(idx)) return false;
      const int64_t acquiredAt = nc::qpcNow();
      ft = double(acquiredAt - last) / freq;
      last = lastRender = acquiredAt;
      return true;
    };
    if (!background && !acquireLiveFrame()) continue;
    markStep(__LINE__);
    pump();
    if (g_input.takeOverflow()) {
      nc::logf("session input queue overflow");
      g_input.releaseAllKeys();
    }
    if (optSim && !split.on()) beginSplit();   // a replay was closed
    viewService();
    markStep(__LINE__);
    netService();
    if (!optOp.empty() && frames == 20) { appSimOp(optOp); optOp.clear(); }
    markStep(__LINE__);
    if (optSim) {   // the page's ops for the sim (respawn, mode, cmd ...) and the restart key, applied before the tick
      ops.clear(); { std::lock_guard<std::mutex> g(g_opMu); ops.swap(g_ops); }
      auto restartSim = [&](const char* why, bool keepFly = false) {   // keepFly: only the spectator's own restart key re-enters free fly; the page's respawn (JOIN GAME) must not taint the new run
        if (!sharedMatch && (view.flags & QC_VIEW_FROZEN)) return;
        const double in[16] = {keepFly && followN == 0 ? 1.0 : 0.0};
        const int64_t id = split.post(QC_CMD_RESTART, in);
        nc::logf("%s: posted %lld", why, (long long)id);
      };
      for (const QcCmdReply& reply : replies) {
        const auto found = pending.find(reply.id);
        if (found == pending.end()) continue;
        const Pending was = found->second;
        pending.erase(found);
        if (was.op == QC_CMD_RUN_CAPTURE) { if (reply.result != 1) g_runs.captureFailed(was.arg); }
        else if (was.op == QC_CMD_FOLLOW) {
          if (reply.result < 0) {
            if (was.arg > 0 && g_pageJs) g_pageJs(("if(window.qrazyNativeFollow)window.qrazyNativeFollow({n:" + std::to_string(was.arg) + ",ok:false,reason:'core'})").c_str());
          } else applyFollow(was.arg, was.at);
        } else {
          double state[31]; memcpy(state, reply.state, sizeof state);
          nc::Sim::CommandReply r; r.bits = reply.result; r.state = reply.stateValid ? state : nullptr;
          r.reply.assign(reply.text, size_t(std::clamp<int>(reply.textLen, 0, int(sizeof reply.text))));
          r.source.assign(reply.source, strnlen(reply.source, sizeof reply.source));
          sim.noteCommand(r.state);
          if (r.bits & 1) { poseDirty = true; pushRun = -1; }
          nc::logf("cmd %d -> bits %d", was.arg, r.bits); if (g_pageJs) g_pageJs(commandScript(was.arg, r).c_str());
          if (was.arg == 10 && spawnAfterMode) { spawnAfterMode = false; if (r.state && ((int)r.state[0] & 128)) restartSim("custom spawn after mode reload", true); }   // PR_SPAWNSLOT with PRF_SPAWN
        }
      }
      replies.clear();
      for (const PageMessage& message : ops) {
        const std::string& opJson = message.json;
        nc::J j; if (!nc::parseJson(opJson, j) || j.t != nc::J::Obj) continue; const std::string op = j.str("op"); if (reportOp(j, op)) continue; nc::logf("op %s: %.80s", op.c_str(), opJson.c_str()); 
        if (op == "menu") { if (host && !g_input.menuRequested) { g_input.menuRequested = true; g_input.quitRequested = true; } }   // the page asks for the Esc menu: exactly the Esc key
        else if (op == "respawn") restartSim("respawn (page)");
        else if (op == "cmd") {   // a command that acts on the game: the core decides everything, the answer goes back to the page
          double in[16] = {}; if (const nc::J* a = j.get("in")) if (a->t == nc::J::Arr) for (size_t i = 0; i < 16 && i < a->a.size(); ++i) in[i] = a->a[i].n;
          const int cmd = (int)j.num("cmd", -1);
          if (cmd == 16) { const double on[16] = {in[0] != 0 ? 1.0 : 0.0}; split.post(QC_CMD_FREEZE, on); continue; }
          std::string cmdText = j.str("text");
          if (cmd == 5 && followN > 0) {   // save the same watched pose the native camera displays
            if (!haveFollow) { nc::logf("savepos: watched pose unavailable"); continue; }
            in[0] = 1;
            for (int k = 0; k < 3; ++k) { in[1 + k] = followPose.pos[k]; in[4 + k] = followPose.vel[k]; }
            in[7] = followPose.yaw; in[8] = followPose.pitch;
            QcPeerInfo info{};
            cmdText = qc_peer_info(followPose.slot, &info) && info.number == followN ? info.name : "player";
          }
          if (cmd == 5 && followN <= 0) {   // a normal save keeps the view at this moment, mouse not yet ticked included (the core's own angles are the last tick's)
            QcInputView v{}; qc_ses_view_input(nc::inputSeconds(nc::qpcNow()), &v);
            in[9] = v.yaw; in[10] = v.pitch; in[11] = 1;
          }
          if (cmdText.size() > 383) cmdText.resize(383);
          const int64_t id = split.post(QC_CMD_PRACTICE + cmd, in, cmdText.data(), int(cmdText.size()));
          if (id > 0) pending[id] = {QC_CMD_PRACTICE, cmd, 0};
          else nc::logf("cmd %d: command refused (%lld)", cmd, (long long)id);
        }
        else if (op == "giveitem") { const std::string nm = j.str("name"); const double in[16] = {j.num("count", 0), j.num("capSeconds", 0)}; split.post(QC_CMD_GIVE_ITEM, in, nm.data(), int(std::min<size_t>(nm.size(), 383))); }
        else if (op == "stat") { const double in[16] = {double((int)j.num("id", 0)), j.num("v", 0)}; split.post(QC_CMD_SET_STAT, in); }   // not sent by the page yet: health 0, armor 1, flight fuel 2
        else if (op == "removepowerups") split.post(QC_CMD_REMOVE_POWERUPS);
        else if (op == "openText") {   // the page's chat / team chat bind (the key went to the page, which decided): {mode: "chat" | "team" | "console" (or 1 / 2 / 3)}; the key still held is the opener (its character must not type)
          const nc::J* mj = j.get("mode"); uint32_t mode = TF_CHAT; if (mj && mj->t == nc::J::Str) mode = mj->s == "team" ? TF_TEAM : mj->s == "console" ? TF_CONSOLE : TF_CHAT; else if (mj && mj->t == nc::J::Num) mode = (uint32_t)mj->n;
          const uint32_t tb = nc::tf::state(); nc::tf::open(mode, 0); textSync(tb); }
        else if (op == "closeText") { const uint32_t tb = nc::tf::state(); nc::tf::close(6); textSync(tb); }   // the page closes the box (menu opened, a map load)
        else if (op == "ghost") ghost.set(j);
        else if (op == "follow") { const int n = (int)j.num("n", -1);
          if (n > 0 && n != followN) {   // no POV of a player who is unspawned, loading or downloading the map (no visible pose yet)
            QcPeerPose target{};
            const bool have = qc_peer_pose(n, &target) != 0;
            if (!have || (target.flags & 4)) {   // the visible flag is not a spawn state (it is false for a loaded, playing peer too): only no pose / loading refuse
              const char* why = !have ? "nopose" : "loading";
              nc::logf("follow %d refused: %s", n, why);
              if (g_pageJs) g_pageJs(("if(window.qrazyNativeFollow)window.qrazyNativeFollow({n:" + std::to_string(n) + ",ok:false,reason:'" + why + "'})").c_str());
              continue;
            }
          }
          const int64_t id = split.follow(n);
          if (id > 0) pending[id] = {QC_CMD_FOLLOW, n, message.receivedAt};
          else if (n > 0 && g_pageJs) g_pageJs(("if(window.qrazyNativeFollow)window.qrazyNativeFollow({n:" + std::to_string(n) + ",ok:false,reason:'core'})").c_str()); }
        else if (op == "custommodel") { const int w = (int)j.num("weapon", 0); const nc::J* cl = j.get("clear");
          if (cl && cl->t == nc::J::Bool && cl->b) { customGuns.erase(w); auto f = ownGun.find(w); if (f != ownGun.end()) { if (f->second < 0) gunHandle.erase(w); else gunHandle[w] = f->second; ownGun.erase(f); } }
          else if (haveWorld && w >= 1 && w <= 10) { CustomGun gun{nc::unbase64(j.str("glb")), j.num("scale", 1)}; const int h = world.addViewWeaponGlb(gun.glb, gun.scale); if (h >= 0) { customGuns[w] = std::move(gun); if (!ownGun.count(w)) ownGun[w] = gunHandle.count(w) ? gunHandle[w] : -1; gunHandle[w] = h; } nc::logf("custommodel weapon %d: %s", w, h >= 0 ? "loaded" : "refused"); } }
        else if (op == "custompickup") { const nc::J* cl = j.get("clear");
          if (cl && cl->t == nc::J::Bool && cl->b) { const double away[3] = {0, -1e5, 0}; for (const CustomItem& c2 : customItems) world.setObject(c2.handle, away, 0, false); customItems.clear(); customGlbs.clear(); spins.resize(pickups.size()); }
          else if (haveWorld && customItems.size() < CUSTOM_ITEMS) { double size = j.num("size", 0); const auto visual = pickupVisuals.find(j.str("classname")); if (!(size > 0)) size = visual == pickupVisuals.end() ? 26 : visual->second.size;
            const uint32_t glow = visual == pickupVisuals.end() ? 0xffffffu : visual->second.glow;
            CustomGlb item{nc::unbase64(j.str("glb")), size, glow}; const int h = world.addObjectGlb(item.glb, size, glow); if (h >= 0) customGlbs.push_back(std::move(item)); if (h >= 0) customItems.push_back({h, {cur.pos[0] + 40 * sin(g_input.yaw), cur.pos[1] + 15, cur.pos[2] + 40 * cos(g_input.yaw)}}); if (h >= 0) addSpin(customItems.back().pos); nc::logf("custompickup: %s", h >= 0 ? "placed" : "refused"); } }
        else if (op == "spray") {   // the page's sprays (it decides which exist and computes their geometry): {id, mv, pos, normal, right, up, size, verts, w, h, rgba} | {id, remove} | {clear}
          const nc::J* cl = j.get("clear"); const nc::J* rm = j.get("remove"); const int id = (int)j.num("id", 0);
          if (!haveWorld) continue;
          if (cl && cl->t == nc::J::Bool && cl->b) world.removeSpray(0);
          else if (rm && rm->t == nc::J::Bool && rm->b) { if (id > 0) world.removeSpray(id); }
          else {
            nc::World::SprayIn s; s.id = id; s.mover = (int)j.num("mv", 0); s.size = j.num("size", 64); s.w = (int)j.num("w", 0); s.h = (int)j.num("h", 0);
            auto vec = [&](const char* key, double* out) { const nc::J* a = j.get(key); if (!a || a->t != nc::J::Arr || a->a.size() != 3) return false; for (int k = 0; k < 3; ++k) out[k] = a->a[k].n; return true; };
            const bool whole = vec("pos", s.pos) && vec("normal", s.normal) && vec("right", s.right) && vec("up", s.up);
            if (const nc::J* a = j.get("verts")) if (a->t == nc::J::Arr) for (const nc::J& v : a->a) s.verts.push_back((float)v.n);
            s.rgba = nc::unbase64(j.str("rgba"));
            const bool placed = whole && world.spray(s);
            nc::logf("spray %d: %s", id, placed ? "placed" : "refused");
          } }
        else if (op == "pose") poseNowWanted = true;   // answered after this frame's pose is published
        else if (op == "mode") {   // the held map again with the new weapon set / hook / physics: no asset or world work
          const bool oldPql = optPql, oldStrafe = optWeaponS, oldHook = optHook;
          const nc::J* v = j.get("vql"); const nc::J* h = j.get("hook"); if (v && v->t == nc::J::Bool) optPql = !v->b; if (h && h->t == nc::J::Bool) optHook = h->b; if (j.get("weaponMode")) optWeaponS = j.str("weaponMode") == "s";
          profileId = j.str("profileId");
          endSplit();   // the match takes a mode change only outside split mode
          if (sharedMatch && nc::matchOp(QC_MATCH_MODE, !optPql, optWeaponS, optHook) != 1) {
            beginSplit();
            advertiseMode();
            continue;
          }
          const int64_t r0 = nc::qpcNow();
          if (!loadSim()) {
            if (sharedMatch) {
              optPql = oldPql; optWeaponS = oldStrafe; optHook = oldHook;
              nc::matchOp(QC_MATCH_MODE, !optPql, optWeaponS, optHook);
              nc::fatal("sim: mode reload refused: %s", sim.error().c_str());
            }
            nc::logf("mode: the sim could not be loaded again: %s", sim.error().c_str());
            beginSplit();
            continue;
          }
          syncRenderPhysics();
          if (sharedMatch && nc::matchOp(QC_MATCH_RELOAD, nc::inputSeconds(nc::qpcNow())) < 0)
            nc::fatal("sim: match reload refused");
          followSounds.clear();
          advertiseMode();
          syncPickups();
          resetPickupSpins();
          // A physics mode change keeps the same map and peer roster.
          if (!networkMatch) qc_peer_clear_samples();
          slickBelow = false;
          slickCheckAt = 0;
          buildTriggers();
          cur = sim.player(); g_input.yaw = optHasYaw ? optYaw * M_PI / 180.0 : sim.spawnYaw(); g_input.pitch = sim.spawnPitch(); poseDirty = true;
          ownHook.on = false; world.fxHookEnd(); world.fxClearOwnProjectiles(); pushRun = -1;
          beginSplit();
          nc::logf("mode reload: %.1f ms", double(nc::qpcNow() - r0) * 1000.0 / (double)freq);
          spawnAfterMode = true;
        }
      }
      pageActions.clear();
      for (size_t i = 0; i < actions.size(); ++i) {
        const QcAction& action = actions[i];
        const std::string_view name = qc_ses_action_name(int(action.action));
        if (name.empty() || false) continue;   // a /pause hold still opens the chat / team chat / console boxes
        if (name == "restart") {
          if (followN <= 0) restartSim("respawn (key)", true);
          else if (g_simOut) {   // spectator POV: the page owns the follow, so it leaves for free fly (jump) and then does its own restart (spawn, practice aids off)
            pageActions += pageActions.empty() ? "{\"inputActions\":[" : ",";
            const std::string code = g_input.domCode(action.code);
            pageActions += "{\"action\":\"jump\",\"code\":\"" + code + "\"},{\"action\":\"restart\",\"code\":\"" + code + "\"}";
          }
        } else if (name == "menu") {
          g_input.menuRequested = true;
          g_input.quitRequested = true;
        } else if (name == "taunt" && (pageSoundFeed || (!host && haveAudio))) {
          if (followN >= 0) continue;
          QcCue cue{};
          cue.gain = nc::inputSeconds(nc::qpcNow());
          if (nc::soundEvent(QC_SOUND_TAUNT, cue) == 0 && haveNet)
            hub.sendText("{\"type\":\"taunt\",\"voice\":" + nc::jsonQuote(g_set->voice) + "}");
        } else if (name == "chat" || name == "teamChat") {
          nc::logf("chat: %s key, hud %d", name == "chat" ? "chat" : "team chat", int(haveHud));
          if (!haveHud) continue;
          int scan = 0;
          g_input.domCode(action.code, &scan);
          const uint32_t tb = nc::tf::state();
          nc::tf::open(name == "chat" ? TF_CHAT : TF_TEAM,
            scan > 0 ? uint32_t(scan) + 1u : 0u);
          textSync(tb);
        } else if (g_simOut) {
          if (pageActions.empty()) pageActions = "{\"inputActions\":[";
          else pageActions += ',';
          pageActions += "{\"action\":\"";
          pageActions += name;
          pageActions += "\",\"code\":\"";
          pageActions += g_input.domCode(action.code);
          pageActions += "\"}";
        }
      }
      actions.clear();
      g_input.textHint = false;
      if (!pageActions.empty()) {
        pageActions += "]}";
        g_simOut(pageActions.c_str());
      }
    }
    if ((g_quit || g_input.menuRequested) && !host) break;
    markStep(__LINE__);
    if (optSim) {
      g_input.pollFocus();
      if (sharedMatch) {
        split.setPause((g_input.menuRequested ? QC_MATCH_MENU : 0) |

                       (g_input.typing.load() ? QC_MATCH_BOX : 0));
        nc::matchOp(QC_MATCH_CLOCK, nc::inputSeconds(nc::qpcNow()));
      }
      const bool active = g_input.focused() && !g_input.menuRequested &&
        (sharedMatch || (haveNet || !g_input.typing.load()));
      nc::statPlaying.store(active, std::memory_order_relaxed);
      split.setActive(active);
      soundMute(!g_input.menuRequested);
      if (captureAttack && frames == 5) g_input.testHold(captureAttack);
      if (newSnapshot) {
        newSnapshot = false;
        const int64_t ran = view.sim_tick - ticksRun;
        ticksRun = view.sim_tick;
        if (ran > 0 && awaitingMovement && active && !g_input.typing.load() && followN < 0 &&
            !(view.flags & QC_VIEW_FROZEN) && (qc_view_held_mask() & 15)) {
          markLoad("first-active-tick-with-direction-held");
          awaitingMovement = false;
        }
        cur = sim.player();
        poseDirty = true;
      }
    }
    if (haveNet && split.on() && followN < 0 && hub.viewState(nc::clockNs()) == QC_E_STALE) {   // our own state frame: the core owns the send window; none while spectating
      newSnapshot |= split.acquire(view);
      hub.viewState(nc::clockNs());
    }
    if (followN > 0) haveFollow = qc_peer_pose(followN, &followPose) != 0;
    const double followedFrameTime = peerPoseTime;
    {
      const bool physicsChanged = syncRenderPhysics();
      int want = followN > 0 ? viewItems : -1;   // between players, or no sample yet: keep what is shown
      QcPeerInfo info{};
      if (followN > 0 && haveFollow && qc_peer_info(followPose.slot, &info) && info.number == followN) {
        const bool hook = info.wm ? info.wm == 'h' : optHook, strafe = info.wm ? info.wm != 'w' : optHook || optWeaponS;
        want = int(info.phys ? info.phys == 2 : !optPql) | int(strafe) << 1 | int(hook) << 2;
      }
      const bool modeChanged = want != viewItems;
      viewItems = want;
      if (physicsChanged || modeChanged || (viewItemsDirty && viewItems >= 0)) syncPickups();
      if (physicsChanged || modeChanged) resetPickupSpins();
      if (physicsChanged) buildTriggers();
      viewItemsDirty = false;
    }
    if (followN > 0 && haveFollow) { for (int k = 0; k < 3; ++k) { cur.pos[k] = followPose.pos[k]; cur.vel[k] = followPose.vel[k]; } cur.crouched = followPose.crouched != 0; g_input.yaw = followPose.yaw; g_input.pitch = followPose.pitch; qc_sim_trail_push(cur.pos[0], cur.pos[2]); }   // the camera, speedometer and minimap are the followed player's
    if (sharedMatch) nc::matchHud(sessionHud);
    if (haveNet && sharedMatch) {
      const int board = (optPql ? 0 : 3) + (optHook ? 2 : optWeaponS ? 0 : 1);
      for (int kind = 0; kind < 3; ++kind) {
        if (speedRevision[kind] == sessionHud.boardRevision[kind]) continue;
        speedRevision[kind] = sessionHud.boardRevision[kind];
        hub.fact(QC_NET_SPEED, board, kind | ((sessionHud.boardCarried & (1u << kind)) ? 4 : 0),
                 sessionHud.boardSpeed[kind]);
      }
    }
    const auto liveNumbers = [&](nc::HudNumbers& n) {
      if (sharedMatch) nc::Sim::hudNumbers(sessionHud.numbers, n);
      else sim.hudFrame(n);
    };
    markStep(__LINE__);
    if (optSim && haveWorld) {
      for (const nc::Sim::Event& e : evs) {
        if (nc::activeRouteTrace && (e.type == QC_EV_FIRE || e.type == QC_EV_EXPLOSION ||
            e.type == QC_EV_IMPACT || e.type == QC_EV_WEAPON_PICKUP || e.type == QC_EV_PICKUP))
          routeTrace.add("simulation-event", 1, "type=%d weapon=%d id=%d", e.type, e.weapon, e.id);
        if (e.type == QC_EV_SHOT) { const auto g = gunHandle.find(e.weapon); if (followN < 0 && g != gunHandle.end()) world.viewGunFired(g->second); }
        if (haveNet && followN < 0) {
          if (e.type == QC_EV_FIRE) {
            hub.effect(QC_NET_FIRE, e.surface, e.weapon, optPql ? 1 : 2,
                       e.pos, e.dir[0], e.dir[1]);
          } else if (e.type == QC_EV_MAP_SHOOTER) {
            const bool aimed = (e.surface & QC_MAP_SHOOTER_AIMED) != 0;
            hub.effect(QC_NET_SHOT, aimed, e.id, optPql ? 1 : 2, aimed ? e.to : nullptr);
          } else if (e.type == QC_EV_HOOK_UPDATE)
            hub.effect(QC_NET_HOOK, e.id ? 2 : 1, 0, 0, e.id ? e.pos : nullptr);
          else if (e.type == QC_EV_HOOK_END)
            hub.effect(QC_NET_HOOK, 0, 0, 0, nullptr);
        }
        if (e.type == QC_EV_RESET) pushRun = -1;
      }
      if (g_simOut) {   // the page's state push: events (all but the per-tick weapon flight updates: pickups, start speed, checkpoints, jump speeds ...) plus the core's taint and run state, which follow the core even without events. Sent with events, when taint or run change, and 4 times a second while the clock runs
        std::string& js = heldEvents;
        for (const nc::Sim::Event& e : evs) {
          if (e.type == QC_EV_FIRE || e.type == QC_EV_MAP_SHOOTER) continue;
          if (sharedMatch) {
            if (e.type != QC_EV_RUN_START && e.type != QC_EV_CHECKPOINT && e.type != QC_EV_RUN_FINISH &&
                e.type != QC_EV_RUN_ABORT && e.type != QC_EV_RESET && e.type != QC_EV_DEATH) continue;
          } else if (e.type <= QC_EV_BEAM || e.type == QC_EV_HOOK_UPDATE) continue;
          appendEventJson(js, e);
        }
        const int tnt = sim.tainted() ? 1 : 0, run = sim.runState(); const double nowS = (double)nc::qpcNow() / (double)freq;
        if (!js.empty() || tnt != pushTainted || run != pushRun || (!sharedMatch && run == 1 && nowS - simPushAt >= 0.25)) {
          pushTainted = tnt; pushRun = run; simPushAt = nowS; nc::HudNumbers tn; liveNumbers(tn); char head[160]; snprintf(head, sizeof head, "{\"t\":%d,\"speed\":%d,\"tainted\":%s,\"run\":%d,\"events\":[", tn.timerMs, tn.speed, tnt ? "true" : "false", run); simPush.assign(head); simPush += js; simPush += "]";
          if (!sharedMatch) { simPush += '}'; g_simOut(simPush.c_str()); simPush.clear(); }
        }
        js.clear();
      }
    }
    markStep(__LINE__);
    if (background) {
      // Keep input, match ticks, networking and event delivery on the normal service path.
      // Only a due render acquires a swapchain image.
      if ((!captureMenuFrame && !renderDue(backgroundFps())) || !acquireLiveFrame()) {
        publishMatchFrame();
        drainAudio();
        nc::sleepMs(1);
        continue;
      }
    }
    if (optSim && haveWorld) {   // the leaderboard ghost this frame (the core's): whether it is drawn, its clock, route line and minimap track; camera-independent
      QcComposeIn in{}; in.now = nc::inputSeconds(nc::qpcNow()); in.duration = ghost.time; in.followT = ghostClock.t; in.followAt = ghostClock.at; in.ownRun = -1; in.plateKey = (int32_t)ghost.plateKey;
      in.flags = (ghost.on ? QC_COMPOSE_GHOST : 0) | (ghost.show.value_or(g_set->showGhost != 0) ? QC_COMPOSE_SHOW : 0) | (ghost.path.value_or(g_set->ghostPath != 0) ? QC_COMPOSE_PATH : 0)
                 | (followN > 0 ? QC_COMPOSE_FOLLOWING : 0) | (ghostClock.running ? QC_COMPOSE_FOLLOW_RUNNING : 0) | (ghostClock.paused ? QC_COMPOSE_FOLLOW_PAUSED : 0);
      qc_ses_compose(&in, &compose);
    }
    MmCfg mc;
    if (optSim && haveHud && haveWorld) {
      { std::lock_guard<std::mutex> lk(g_mmMu); mc = g_mm; }
      mmView = QcMinimapOut{};
      if (mc.have && g_set->minimap != 0) {
        if (!(mc.flags & 1u)) {   // the view and the ghost track window (the core's), on the whole map's bounds
          QcMinimapIn in{}; in.cx = mmCx; in.cz = mmCz; in.S = mmSide; in.px = cur.pos[0]; in.pz = cur.pos[2]; in.yaw = g_input.yaw; in.speed = hypot(cur.vel[0], cur.vel[2]); in.dt = std::min(0.1, ft); in.range = mc.range; in.speedScale = mc.speedScale;
          in.zoom = (int32_t)mc.zoom; in.ghostSample = compose.track ? compose.pathSample : -1;
          in.flags = (mc.flags & 2u ? 0 : QC_MINIMAP_ROTATE) | (mmReset ? QC_MINIMAP_RESET : 0);
          if (qc_ses_minimap(&in, &mmView, mmGhost, QC_MINIMAP_TRACK_POINTS) != 0) mmView = QcMinimapOut{};
          else mmReset = false;
        }
      }
    }
    const double composeTime = nc::inputSeconds(nc::qpcNow() - t0);
    markStep(__LINE__);
    if (haveWorld) {
      if (optSim) {
        const int count = nc::raceFlags(nullptr, 0);
        if (count >= 0 && count <= 1024) {
          raceFlags.resize((size_t)count);
          if (!count || nc::raceFlags(raceFlags.data(), count) == count) {
            while (raceFlagHandles.size() < raceFlags.size()) { const int h = world.addRaceFlag(); if (h < 0) break; raceFlagHandles.push_back(h); }
            for (size_t i = 0; i < raceFlags.size() && i < raceFlagHandles.size(); ++i) { const auto& f = raceFlags[i]; const double dx = f.origin[0] - camera.eye[0], dy = f.origin[1] + 150 - camera.eye[1], dz = f.origin[2] - camera.eye[2];
              world.setRaceFlag(raceFlagHandles[i], f.origin, f.kind, f.taken != 0, f.expected == 1, std::max(1.0, sqrt(dx*dx + dy*dy + dz*dz) / 700.0)); }
          }
        }
      }
      for (size_t i = 0; i < pickups.size(); ++i)
        spins[i].visible = pickups[i].index < 0 ? pickups[i].visible : sim.itemVisible(pickups[i].index);
      qc_ses_items(composeTime, itemsAt < 0 ? 0 : std::min(0.1, composeTime - itemsAt), spins.data(), (int)spins.size()); itemsAt = composeTime;
      const auto placeItem = [&](int handle, const double pos[3], const QcItemSpin& it) { const double p[3] = {pos[0], it.y, pos[2]}; world.setObject(handle, p, it.yaw, it.visible != 0, it.baseY - it.y); };
      for (size_t i = 0; i < pickups.size(); ++i) placeItem(pickups[i].handle, pickups[i].pos, spins[i]);
      for (size_t i = 0; i < customItems.size() && pickups.size() + i < spins.size(); ++i) placeItem(customItems[i].handle, customItems[i].pos, spins[pickups.size() + i]);
      const bool viewMovers = optSim && followN > 0 && haveFollow && watchedMoversFollow == followN;
      if (!viewMovers && viewingMovers) { qc_dry_set_movers(nullptr, 0); viewingMovers = false; poseDirty = true; }
      if (optSim && poseDirty) { nPoses = sim.poses(poseBytes); poseDirty = false; moversNew = true; }
      if (viewMovers) {   // the followed player's doors, advanced from their last world message; the live sim's movers are not theirs
        const int cap = std::max(qc_sim_pose_count(), 1) * 64; if ((int)viewPoseBytes.size() != cap) viewPoseBytes.assign((size_t)cap, 0);
        const double age = std::max(0.0, nc::inputSeconds(nc::qpcNow()) - watchedMoversAt);
        const int got = qc_view_movers(watchedMovers.data(), (int)(watchedMovers.size() / 5), age, viewPoseBytes.data(), cap);
        if (got >= 0) { poseBytes.assign(viewPoseBytes.begin(), viewPoseBytes.begin() + (size_t)got * 64); nPoses = got; moversNew = true; viewingMovers = true; }
      }
    }
    const bool following = followN > 0 && haveFollow;
    if (haveHud) hud.setPlayerHudView(followN < 0, following);
    nc::HudNumbers gunState{};
    if (optSim && !gunHandle.empty()) liveNumbers(gunState);
    if (sharedMatch && haveHud) {
      if (sessionHud.chatFirst != shownChatFirst || sessionHud.chatEnd != shownChatEnd) {
        shownChatFirst = sessionHud.chatFirst;
        shownChatEnd = sessionHud.chatEnd;
        matchChat.join(sessionHud, joined);
        hud.setChat(joined);
      }
      hud.setChatHistory(sessionHud.chatView == QC_HUD_CHAT_HISTORY);   // Tab held: the history view
    }
    const int held = !optSim ? -1 : following ? followPose.weapon :
      gunState.weaponInHand > 0 ? gunState.weaponInHand : sim.weaponHeld();
    const double cameraDelta = std::clamp(ft, 0.0, 0.1);
    g_deferTextJs = true;
    markStep(__LINE__);
    pump();
    g_deferTextJs = false;
    const int64_t nowQ = nc::qpcNow();
    const double ta = nc::inputSeconds(nowQ), t = nc::inputSeconds(nowQ - t0);
    uint32_t heldMask = 0;
    markStep(__LINE__);
    if (split.on()) {
      if (g_h > 0 && g_w > 0) split.setAspect((double)sc.w / sc.h);
      QcViewCameraIn in{};
      in.aspect = sc.h ? (double)sc.w / sc.h : 16.0 / 9;
      in.mode = following ? 1 : 0;
      in.drawGun = followN == 0 ? 0 : g_set->drawGun;   // the other camera settings are the core's own
      in.weapon = held > 0 ? held : 0;   // the weapon shown: picks its cg_<w>_gun offsets
      { const auto g = gunHandle.find(held); in.customFire = g != gunHandle.end() && world.viewGunAnimatesFire(g->second); }   // a model that animates its own shots gets no kick
      QcCamera next{};
      int result = qc_view_camera(nc::clockNs(), &in, &next);
      if (result == QC_E_STALE) { newSnapshot |= split.acquire(view); result = qc_view_camera(nc::clockNs(), &in, &next); }   // this thread stalled for a whole lap of the input ring
      if (result == QC_E_NOPOSE) { in.mode = 0; result = qc_view_camera(nc::clockNs(), &in, &next); }
      if (result == 0) {
        camera = next;
        haveCamera = true;
        g_input.yaw = camera.yaw;
        g_input.pitch = camera.pitch;
      }
      heldMask = qc_view_held_mask();
      if (haveWorld && latency.active()) {
        const nc::MotionReceipt motion = g_input.takeMotionReceipt();
        latency.camera(pumpEnd, following ? nc::MotionReceipt{} : motion);
      }
    }
    if (frames > 0 && ft > worst) worst = ft;
    if (frames > 0 && g_input.focused() && !g_input.menuRequested) nc::statAdd(nc::Stat::Frame, int64_t(ft * 1e9));
    { static int64_t dumped = 0; const int64_t q = nc::qpcNow(); if (q - dumped >= 30 * freq) { nc::statsDump(nc::logf, "30s"); dumped = q; } }
    markStep(__LINE__);
    if (traceHitches && frames > 0 && ft > 0.007 && g_input.focused() && !g_input.menuRequested) {
      char what[64]; snprintf(what, sizeof what, "frame (step %d-%d took %.1f ms)", slowFrom, slowTo, slowTicks * 1000.0 / freq);
      hitchLog(what, ft * 1000);
    }
    slowTicks = 0;
#if defined(__linux__)
    if (optBench) {   // when frames reached the screen, not only when they were made
      nc::ScreenTiming& screen = nc::ScreenTiming::get();
      screen.late = [](double ms, int dropped) {
        if (!g_input.focused() || g_input.menuRequested) return;
        char what[64]; snprintf(what, sizeof what, "screen gap (%d frames dropped)", dropped);
        hitchLog(what, ms);
      };
      screen.poll();
    }
#endif
    if (optBench && frames >= 30) { benchInterval.push_back(ft * 1000); benchCpu.push_back(world.stats().planMs + world.stats().recordMs); }
    markStep(__LINE__);
    vkResetCommandBuffer(cb, 0); VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; vkBeginCommandBuffer(cb, &bi);
    if (optBench) { vkCmdResetQueryPool(cb, qpool, 0, 4); vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0); }
    bool poseReady = false;
    markStep(__LINE__);
    const SceneTarget target = beginScene(haveWorld ? &world : nullptr, *g_set, idx);
    std::function<void(VkCommandBuffer)> overlay;
    const auto drawHud = [&](VkCommandBuffer b) {
      float box[4];
      if (mmView.w > 0 && hud.minimapBox(sc.w, sc.h, box)) {
        const int64_t start = optBench ? nc::qpcNow() : 0;
        uint64_t allocs = 0;
        struct AllocationScope {
          uint64_t* previous = nc::frameAllocations;
          uint64_t& count;
          ~AllocationScope() { nc::frameAllocations = previous; if (previous) *previous += count; }
        } counters{nc::frameAllocations, allocs};
        if (optBench) nc::frameAllocations = &allocs;
        // Use the same position as the minimap centre, including a followed player.
        const double playerY = cur.pos[1];
        mmQueryValid = world.recordMinimap(b, sc.w, sc.h, box, mmView, playerY, mmMinY,
                                           t, poseBytes.data(), nPoses, optBench ? qpool : VK_NULL_HANDLE);
        if (optBench) benchMinimapAllocs += allocs;
        if (optBench && mmQueryValid && frames >= 30 && benchMinimapCpu.size() < benchMinimapCpu.capacity())
          benchMinimapCpu.push_back(1000 * nc::inputSeconds(nc::qpcNow() - start));
      }
      hud.record(b, sc.w, sc.h);
    };
    markStep(__LINE__);
    if (haveWorld) {
      nc::CameraIn cam;
      if (optSim && haveCamera) {
        memcpy(p_listener, camera.eye, sizeof camera.eye);
        fov = camera.fovY;
        cam = nc::makeCameraView(camera.eye, camera.quaternion, (double)sc.w / sc.h, camera.fovY, world.farPlane());
        poseReady = true;
      } else cam = nc::makeCamera(eye, yaw0 + (optOrbit ? t * 20.0 : 0.0), pitch, (double)sc.w / sc.h, fov, world.farPlane());
      if (optSim) {
        if (haveHud && !sharedMatch) {
          const bool showHistory = chatHistory || (camera.inputFlags & 1u);   // Tab held shows the history too
          const size_t shownMax = showHistory && !chatOpen ? 14 : 6;
          size_t first = chatLog.size() > shownMax ? chatLog.size() - shownMax : 0;
          if (!showHistory) {
            const int64_t cutoff = nowQ - 8 * freq;
            while (first < chatLog.size() && chatLog[first].at < cutoff) ++first;
          }
          if (shownRevision != chatRevision || first != lastShownFirst) {
            shownRevision = chatRevision;
            lastShownFirst = first;
            joined.clear();
            for (size_t k = first; k < chatLog.size(); ++k) {
              if (!joined.empty()) joined += '\n';
              joined += chatLog[k].text;
            }
            if (joined != chatShown) { chatShown = joined; hud.setChat(joined); }
          } hud.setChatHistory(showHistory && !chatOpen);
        }
        if (optSim && haveHud) {
          int coreKeys = -1;
          uint32_t hudKeys = heldMask;
          if (followN >= 0) {
            hudKeys = 0;
            if (following) {
              if (coreProvidesHudKeys) {
                coreKeys = nc::matchHudKeys(followN);
                if (coreKeys >= 0) hudKeys = static_cast<uint32_t>(coreKeys);
              }
              else if (watchedKeysGeneration == hub.generation() &&
                       nc::isFollowedSender(followN, watchedKeysSender)) hudKeys = watchedKeys;
            }
          }
          const double* feet = followN < 0 ? cur.pos : following && !(followPose.flags & (4 | 8)) ? followPose.pos : nullptr;
          if (!feet) {
            slickBelow = false;
            slickCheckAt = 0;
          } else if (ta >= slickCheckAt) {
            // The native view displays the local sim's movers even in followed POV.
            slickBelow = qc_dry_slick_below(feet) == 1;
            slickCheckAt = ta + 0.1;
          }
          hud.setLive(g_input.pitch * 180.0 / M_PI, slickBelow, hudKeys, sim.liquid());
          if (traceFollowHud && followN > 0) {
            const int hasTemplate = hud.hasInputCmdsTemplate();
            if (coreKeys != tracedCoreKeys || int(hudKeys) != tracedHudKeys || hasTemplate != tracedTemplate) {
              nc::logf("follow HUD element 12: follow=%d pose=%d template=%d coreKeys=%d liveKeys=%u",
                       followN, following, hasTemplate, coreKeys, hudKeys & 63u);
              tracedCoreKeys = coreKeys; tracedHudKeys = int(hudKeys); tracedTemplate = hasTemplate;
            }
          }
        }
        if (haveHud && host && !tabHeld) hud.tabSetHeld(false);   // embedded: the board shows only while Tab is physically down
        if (haveWorld) {   // the other players and the leaderboard ghost: the core's node records for this frame's camera
          QcPeerCamera pc; for (int k = 0; k < 3; ++k) { pc.eye[k] = cam.pos[k]; pc.forward[k] = -cam.view[k * 4 + 2]; }
          memcpy(pc.quat, camera.quaternion, sizeof pc.quat);
          static QcPeerNode nodes[QC_PEER_MAX * 4]; avatars.begin(); avatars.accessories = g_set->showDickModels != 0;
          const int pn = qc_peer_frame(ta, &pc, nodes, QC_PEER_MAX * 4);
          peerPoseTime = ta;
          avatars.apply(world, haveHud ? &hud : nullptr, nodes, pn, 0, [](int slot, std::string& name, std::string& sub) { QcPeerInfo pi; if (!qc_peer_info(slot, &pi)) return false; name = pi.name; sub = pi.subline; return true; });
          {   // the ghost's records for the final camera, then every ground shadow of the frame (the core picks who casts one)
            QcPeerNode gn[4]; const int n4 = qc_ses_view(&pc, gn, 4);
            if (n4 > 0) avatars.apply(world, haveHud ? &hud : nullptr, gn, n4, nc::AvatarView::GHOST_SLOT, [&](int, std::string& name, std::string& sub) { name = ghost.name; sub = ghost.sub; return true; });
            static_assert(QC_SHADOW_MAX == nc::World::SHADOWS, "shadow slots");
            QcShadowIn in{}; in.flags = QC_SHADOW_WORLD; in.followed = followN > 0 ? followN : 0;
            if (followN < 0) { in.flags |= QC_SHADOW_SELF; in.self[0] = haveCamera ? camera.eye[0] : cur.pos[0]; in.self[1] = cur.pos[1]; in.self[2] = haveCamera ? camera.eye[2] : cur.pos[2]; in.selfYaw = g_input.yaw; in.selfAccX = g_ownShadow[0]; in.selfAccZ = g_ownShadow[1]; }
            static QcShadow quads[QC_SHADOW_MAX]; const int count = std::max(0, qc_ses_shadows(&in, quads, QC_SHADOW_MAX));
            world.updateShadows(quads, count);
          }
          avatars.end(world);
          {   // cg_ghostPath (main.js drawGhostPath): the ghost's route, passed and ahead
            const bool path = compose.path != 0 && g_set->ghostPathOpacity > 0;
            if (path && pathRevision != ghost.revision) { pathRevision = ghost.revision; world.buildGhostPath(ghost.rows.data(), ghost.count); }
            double rgb[3]; for (int k = 0; k < 3; ++k) rgb[k] = nc::srgbToLinear(((compose.pathColor >> (16 - 8 * k)) & 255) / 255.0);
            const double dpr = haveHud ? std::max(0.5, (double)hud.uiScale()) : 1.0;
            world.drawGhostPath(path, compose.pathSample, g_set->ghostPathWidth, g_set->ghostPathOpacity, rgb, sc.w / dpr, sc.h / dpr);
          }
        }
        if (optSim && haveHud && haveWorld) {
          TextMinimapState st{};
          st.px = cur.pos[0]; st.pz = cur.pos[2];
          st.flags = mc.flags; st.boxPx = mc.boxPx; st.trailColor = mc.trailColor; st.ghostColor = mc.ghostColor;
          st.fovTenths = (uint32_t)lround(g_set->fov * 10); st.x = mc.x; st.y = mc.y; st.scale = mc.scale;
          static float trailBuf[2000];
          if (followN != 0 && mmView.w > 0 && (mc.flags & 4u)) st.trailCount = (uint32_t)sim.trail(trailBuf, 1000);
          hud.setMinimap(st, mmView, trailBuf, mmGhost);
        }
        if (optSim && haveHud) { uint8_t cg[136]; const bool have = sim.cgaz(cg); hud.setCgaz(g_cgazOn && have, cg, g_input.yaw * 180.0 / M_PI, 2 * atan(tan(fov * M_PI / 360) * ((double)sc.w / sc.h)) * 180 / M_PI, g_cgazY, g_set->cgazFull != 0 ? 2u : 0u); }   // the strafe HUD: this frame's view angle and horizontal fov
        if (haveHud) {
          nc::HudNumbers hn;
          liveNumbers(hn);
          hn.fps = g_set->showFps != 0 ? shownFps : -1;
          hn.hideVitals = followN == 0;
          hud.prepare(cb, sc.w, sc.h, hn);
          overlay = [&drawHud](VkCommandBuffer b) { drawHud(b); };
        }
        if (optSim && haveWorld) {   // the sim's weapon events -> the effects: shots kick the gun, hits leave marks and sparks, projectiles fly, explosions flash, the rail draws its beam
          double hookFrom[3]; world.hookOrigin(cam, camera.gun, hookFrom);   // the first-person cable and its sparks: this frame's camera and gun
          const int shotMode = optPql ? 0 : 1; const double eyeNow[3] = {cur.pos[0], cur.pos[1] + (cur.crouched ? 36 : 50), cur.pos[2]};
          for (size_t ei = 0; ei < evs.size(); ++ei) { const nc::Sim::Event& e = evs[ei]; switch (e.type) {
            case 2: nc::fxShot(world, QC_SESFX_HITSCAN, e.weapon, shotMode, optRunway, eyeNow, e.pos, e.dir, e.surface, 0.5); break;   // IMPACT: it exists only below fraction 1, which is all the core reads of it
            case 7: { const double* n = e.dir[0] * e.dir[0] + e.dir[1] * e.dir[1] + e.dir[2] * e.dir[2] > 0.5 ? e.dir : nullptr; nc::fxShot(world, QC_SESFX_EXPLOSION, e.weapon, shotMode, optRunway, nullptr, e.pos, n); break; }   // EXPLOSION: the blast is the core's record, the scorches its events
            case 8: {   // BEAM: the rail. Its IMPACT (when it hit) follows: one call for the shot, so one beam
              const nc::Sim::Event* hit = ei + 1 < evs.size() && evs[ei + 1].type == 2 && evs[ei + 1].weapon == e.weapon && !memcmp(evs[ei + 1].pos, e.to, sizeof e.to) ? &evs[ei + 1] : nullptr;
              nc::fxShot(world, QC_SESFX_HITSCAN, e.weapon, shotMode, optRunway, e.pos, e.to, hit ? hit->dir : nullptr, hit ? hit->surface : 0, hit ? 0.5 : 1.0); if (hit) ++ei; break; }
            case 10: nc::fxShot(world, QC_SESFX_HOOK_LAND, e.weapon, shotMode, optRunway, hookFrom, e.pos, nullptr); break;   // HOOK_ATTACH
            case 11: ownHook.on = true; ownHook.attached = e.id == 1; ownHook.time = ta; memcpy(ownHook.pos, e.pos, sizeof ownHook.pos); break;   // HOOK_UPDATE: the head; the cable is drawn below, every frame
            case 12: ownHook.on = false; world.fxHookEnd(); break;
            case QC_EV_RESET: ownHook.on = false; world.fxHookEnd(); world.fxClearOwnProjectiles(); break;
          } }
          if (ownHook.on) { if (followN < 0) world.fxHook(hookFrom, ownHook.pos, ownHook.time, ownHook.attached); else world.fxHookEnd(); }
          if (optFxTest && frames == 5) { const double o[3] = {0, 50, 300}; static const char* nm[6] = {"+x", "-x", "+y", "-y", "+z", "-z"}; static const double ax[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
            for (int k = 0; k < 6; ++k) { double d = -1, n[3] = {}; int fl = 0; const bool h = sim.trace(o, ax[k], d, n, fl); nc::logf("trace %s: %s dist %.1f normal %.2f %.2f %.2f", nm[k], h ? "hit" : "none", d, n[0], n[1], n[2]); } }
          if (optFxTest && frames == (optShot.empty() ? 40 : optShotFrame - 2)) {   // one of each, in front of the start: a rocket and its blast, a plasma ball, a BFG ball, a grenade, a rail beam, a plasma scorch
            const double up[3] = {0, 1, 0}, p1[3] = {-40, 30, 300}, v1[3] = {0, 0, 1}, p2[3] = {0, 30, 300}, p3[3] = {40, 30, 300}, p4[3] = {80, 30, 300}, e1[3] = {-30, 1, 400}, e2[3] = {30, 1, 400}, b0[3] = {20, 40, 20}, b1[3] = {20, 40, 700};
            world.fxProjectile(1, 5, p1, v1, true); world.fxProjectile(2, 8, p2, v1, true); world.fxProjectile(3, 9, p3, v1, true); world.fxProjectile(4, 4, p4, v1, true); world.fxBlast(5, e1, 120); world.fxMark(3, e1, up, 100, optRunway); world.fxBlast(8, e2, 60); world.fxMark(5, e2, up, 0, optRunway); world.fxMark(4, e2, up, 0, optRunway); world.fxBeam(b0, b1); const double h0[3] = {-15, 40, 10}, h1[3] = {-60, 60, 380}; world.fxHook(h0, h1, 0.5, true); }
          peerFx.update(world, ta, optRunway, following ? followN : 0, hookFrom, followN < 0);
          if (sessionAudio) {
            QcCue peerClock{};
            peerClock.gain = ta;
            nc::soundEvent(QC_SOUND_PEERS, peerClock);
          }
          world.fxUpdate(std::min(0.1, ft), cam);
        }
        if (!gunHandle.empty()) {
          const bool firing = following ? ta - followPose.reserved[0] < 0.15 : gunState.weaponState == 1;
          const bool attack = following ? (held == 1 ? (followPose.flags & 16) != 0 : firing)
                                        : followN < 0 && (heldMask & (1u << 7));
          const auto it = gunHandle.find(held);
          world.placeViewGun(it == gunHandle.end() ? -1 : it->second, camera.gun);
          world.setViewGunLook(followN == 0 ? 0 : g_set->drawGun);
          if (following) {   // every weapon: each new shot of the followed player plays the gun's fire animation (their shots are not our sim events)
            const int key = followN * 64 + held;
            const double shot = followPose.reserved[0];
            if (key != followShotKey) { followShotKey = key; followShotSeen = shot; }   // new player or weapon: a shot from before is not replayed
            else if (shot > followShotSeen) { followShotSeen = shot; if (it != gunHandle.end() && ta - shot < 0.25) world.viewGunFired(it->second); }
          } else followShotKey = -1;
          if (camera.gun[0] != 0) world.viewGunUpdate(it == gunHandle.end() ? -1 : it->second, cameraDelta, attack);
          if (!attack || followN >= 0) emptyClicked = false;
          else if (!emptyClicked && it != gunHandle.end() && gunState.ammo == 0) { emptyClicked = true; world.viewGunEmptied(it->second); }
          uint32_t glow = following ? (uint32_t)qc_ses_follow_glow() : 0;
          if (followN < 0) for (uint32_t i = 0; i < gunState.puCount && i < 8; ++i) glow |= gunState.puIndex[i] == 0 ? 1u : gunState.puIndex[i] == 3 ? 2u : gunState.puIndex[i] == 1 ? 4u : 0u;
          world.setGunGlow(glow, ta);
          world.spinViewRotors(cameraDelta, held, firing, attack ? 1 : 0);
        }
        world.record(cb, target.fb, target.rw, target.rh, cam, t, poseBytes.data(), nPoses, target.usePost || target.useAa ? nullptr : overlay);
      }
      else world.record(cb, target.fb, target.rw, target.rh, cam, t);
#if !defined(NC_WINDOWS)
      writeWorldReport();
#endif
      endScene(target, *g_set, idx, overlay);
    } else {
      const float k = optRunway ? 0.12f : 0.15f + 0.1f * (float)((frames / 30) & 1);   // no world: a steady dark colour for the runway (not drawn yet), the diagnostic flash otherwise
      clearFrame(idx, optRunway ? VkClearColorValue{{0.12f, 0.14f, 0.18f, 1}} : VkClearColorValue{{k, 0.05f, 0.1f, 1}}, nullptr);
    }
    const bool captureShot = !optShot.empty() && frames == optShotFrame;
    if (captureShot || captureMenuFrame) {   // copy the finished image out of the swapchain (it is in PRESENT_SRC after the screen pass)
      shotW = sc.w; shotH = sc.h; shotBuf = nc::makeBuf(c, (size_t)shotW * shotH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      nc::imageBarrier(cb, sc.images[idx], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      VkBufferImageCopy bc = {}; bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; bc.imageExtent = {(uint32_t)shotW, (uint32_t)shotH, 1};
      vkCmdCopyImageToBuffer(cb, sc.images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shotBuf.buf, 1, &bc);
      nc::imageBarrier(cb, sc.images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
      shotPending = captureShot;
    }
    if (optBench) { vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1); qValid = true; }
    markStep(__LINE__);
    const VkResult pr = submitFrame(idx, true);
    if (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR) {
      if (traceMapLoad && haveWorld) {
        const int64_t now = nc::qpcNow();
        if (previousGameplayPresent) routeIntervals.push_back((now - previousGameplayPresent) * 1000.0 / freq);
        previousGameplayPresent = now;
        ++routeTrace.nextFrame;
        nc::activeRouteTrace = &routeTrace;
      }
      if (awaitingGameplayPresent && haveWorld) {
        markLoad("first-gameplay-present-accepted");
        awaitingGameplayPresent = false;
      }
    }
    markStep(__LINE__);
    if (captureMenuFrame) {
      captureMenuFrame = false;
      NC_CK(vkWaitForFences(c.dev, 1, &fence, VK_TRUE, UINT64_MAX));
      if (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR) g_menuFrame(shotBuf.ptr, shotW, shotH);
      if (shotPending) writePngBgra(optShot, shotBuf.ptr, shotW, shotH);
      shotPending = false;
      vkDestroyBuffer(c.dev, shotBuf.buf, nullptr);
      vkFreeMemory(c.dev, shotBuf.mem, nullptr);
      shotBuf = {};
      if (g_menuRequest) g_menuRequest();
    }
    markStep(__LINE__);
    const int64_t presentReturned = latency.active() ? nc::qpcNow() : 0;
    publishMatchFrame();
    markStep(__LINE__);
    if (haveAudio) {
      audio.setListener(p_listener, g_input.yaw);
      if (!optSound.empty() && nowQ >= nextTestSound) {
        nextTestSound = nowQ + 2 * freq;
        audio.play(optSound, nullptr);
      }
    }
    markStep(__LINE__);
    // The camera uses the pose sampled by the preceding peer frame.
    if ((pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR) && following && !(followPose.flags & (4 | 8)))
      followSounds.playThrough(followedFrameTime, followN);
    drainAudio();
    if (presentReturned) latency.present(ticksRun, presentReturned);
    if (optSim && bool(camera.inputFlags & 1u) != inputHistory) {
      inputHistory = bool(camera.inputFlags & 1u);
      if (g_simOut) g_simOut(inputHistory ? "{\"inputHistory\":true}" : "{\"inputHistory\":false}");
    }
    markStep(__LINE__);
    if (poseReady) {
      const double* p = p_listener;
#if !defined(NC_WINDOWS)
      if (traceHitches && g_input.focused() && !g_input.menuRequested) recordFrame(ft * 1000, p, g_input.yaw, g_input.pitch);
#endif
      { std::lock_guard<std::mutex> pg(g_poseMu); if (moversNew) { g_poseMovers.assign(poseBytes.begin(), poseBytes.begin() + (size_t)std::max(nPoses, 0) * sizeof(rc::fp::Pose)); moversNew = false; } g_pose[0] = p[0]; g_pose[1] = p[1]; g_pose[2] = p[2]; g_pose[3] = g_input.yaw; g_pose[4] = g_input.pitch; for (int k = 0; k < 3; ++k) { g_pose[5 + k] = cur.pos[k]; g_pose[8 + k] = cur.vel[k]; } g_pose[11] = sim.out()[6] != 0; g_pose[12] = cur.crouched; g_pose[13] = followN > 0 && haveFollow ? followPose.weapon : sim.weaponHeld(); g_poseValid = true; }
      if (poseNowWanted) { poseNowWanted = false; g_poseNow = true; }   // where the player is: [0..2] the eye, [3] yaw, [4] pitch (radians), [5..7] the feet, [8..10] the velocity, [11] on ground, [12] crouched; the page's menu background and its /viewpos
    }
    if (pr == VK_ERROR_OUT_OF_DATE_KHR) continue; if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) nc::fatal("present: %d", (int)pr);
    markStep(__LINE__);
    evs.clear();   // every consumer of this frame has seen them
    ++frames; ++windowFrames;
    if (t - windowStart >= 2.0) {
#if !defined(NC_WINDOWS)
      if (traceHitches) saveRecording();
#endif
      if (traceHitches || optBench) {
        const nc::WorldStats& st = world.stats();
        nc::logf("%.1f fps, worst frame %.2f ms | plan %.2f ms record %.2f ms | passes %d draws %d | ticks %lld", windowFrames / (t - windowStart), worst * 1000, st.planMs, st.recordMs, st.passes, st.worldDraws, (long long)ticksRun);
        if (haveAudio) { const nc::AudioStats as = audio.stats(); nc::logf("audio: %d voices, played %llu, missing %llu, underruns %llu", as.voices, (unsigned long long)as.played, (unsigned long long)as.missing, (unsigned long long)as.underruns); }
#if defined(__linux__)
        if (optBench) {
          nc::ScreenTiming& screen = nc::ScreenTiming::get();
          nc::logf("screen: %.1f shown/s, %.1f dropped/s, worst gap %.2f ms, %d of %d direct to display", screen.shown / (t - windowStart), screen.dropped / (t - windowStart), screen.worst, screen.direct, screen.shown);
          screen.shown = screen.dropped = screen.direct = 0; screen.worst = 0;
        }
#endif
      }
      shownFps = (int)(windowFrames / (t - windowStart) + 0.5); windowStart = t; windowFrames = 0; worst = 0;
    }
  }
  g_input.recordMotion = false;
  // When a match is slow to stop, these lines show which step took the time (at= is a steady millisecond clock).
  const auto stopStep = [](const char* step) { nc::logf("match stop: %s at=%lld", step, (long long)(nc::qpcNow() * 1000 / nc::qpcFrequency())); };
  stopStep("loop-left");
  nc::statsDump(nc::logf, "stop");
  latency.finish();
  split.stop();
  viewService();
  split.end();
  takeRuns();   // results outlive the split: all of them, before the next map load
  if (g_pageJs) g_runs.service(nc::inputSeconds(nc::qpcNow()), g_pageJs);
  if (stopMatch.managed) {
    nc::matchOp(QC_MATCH_STOP);
    stopMatch.managed = false;
  }
  if (haveHud) hud.tabClear();
  audio.shutdown(); g_input.setCapture(false);
  stopStep("audio-closed");
  if (optBench) {
    auto pct = [](std::vector<double> v, double p) { if (v.empty()) return 0.0; std::sort(v.begin(), v.end()); return v[std::min(v.size() - 1, (size_t)(p * (double)v.size()))]; };
    auto mean = [](const std::vector<double>& v) { double s = 0; for (double x : v) s += x; return v.empty() ? 0.0 : s / (double)v.size(); };
    nc::logf("bench %zu frames | interval ms: mean %.3f p50 %.3f p95 %.3f p99 %.3f max %.3f (%.1f fps)", benchInterval.size(), mean(benchInterval), pct(benchInterval, .5), pct(benchInterval, .95), pct(benchInterval, .99), pct(benchInterval, 1.0), 1000.0 / std::max(1e-9, mean(benchInterval)));
    nc::logf("bench cpu plan+record ms: mean %.3f p99 %.3f max %.3f | gpu ms: mean %.3f p50 %.3f p99 %.3f max %.3f", mean(benchCpu), pct(benchCpu, .99), pct(benchCpu, 1.0), mean(benchGpu), pct(benchGpu, .5), pct(benchGpu, .99), pct(benchGpu, 1.0));
    if (!benchMinimapCpu.empty() && !benchMinimapGpu.empty())
      nc::logf("bench minimap ms: CPU mean %.3f p99 %.3f | GPU mean %.3f p99 %.3f (%zu samples), %llu C++ allocations",
               mean(benchMinimapCpu), pct(benchMinimapCpu, .99), mean(benchMinimapGpu),
               pct(benchMinimapGpu, .99), benchMinimapGpu.size(), (unsigned long long)benchMinimapAllocs);
  }
  vkDeviceWaitIdle(c.dev); stopStep("gpu-idle"); if (shotPending) writePngBgra(optShot, shotBuf.ptr, shotW, shotH);
  if (replayId) clearReplay();
  replay.reset();
  world.stopGraphics();
  nc::destroyMatchGraphics(c, sc); gpuGuard.done = true;   // release all match resources before the next match
  stopStep("graphics-freed");
  stopStep("window-released");
  nc::activeRouteTrace = nullptr;
  if (!routeIntervals.empty()) {
    auto sorted = routeIntervals;
    std::sort(sorted.begin(), sorted.end());
    const auto percentile = [&](size_t p) { return sorted[(sorted.size()*p+99)/100-1]; };
    const double median = percentile(50);
    nc::logf("map-load intervals n=%zu p50_ms=%.3f p95_ms=%.3f p99_ms=%.3f max_ms=%.3f",
      sorted.size(), median, percentile(95), percentile(99), sorted.back());
    for (size_t i = 0; i < routeIntervals.size(); ++i)
      nc::logf("map-load frame=%zu delta_ms=%.4f spike=%d", i+2, routeIntervals[i], routeIntervals[i] > 2*median);
  }
  std::map<std::string, size_t> lateCounts;
  for (const auto& event : routeTrace.events) {
    lateCounts[event.kind] += event.count;
    nc::logf("map-load frame=%zu kind=%s count=%u %s", event.frame, event.kind.c_str(), event.count, event.detail.c_str());
  }
  for (const auto& count : lateCounts)
    nc::logf("map-load late kind=%s count=%zu", count.first.c_str(), count.second);
  nc::logf("exit after %ld frames", frames);
  return 0;
}
