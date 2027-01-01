#include <set>
// SDL-owned Wayland production host. No copied game simulation or input sampling.
#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <map>
#include <vector>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <unistd.h>
#include <cstring>
#include <strings.h>
#include <fcntl.h>
#include <csignal>
#include <sys/stat.h>
#include <sys/file.h>
#include <functional>
#include "include/cef_cookie.h"
#include "include/cef_request_context.h"
#include "include/cef_urlrequest.h"
#include "include/cef_task.h"
#include "include/base/cef_compiler_specific.h"
#include "include/cef_version.h"
#include "include/cef_load_handler.h"
#include "include/cef_download_handler.h"
#include "../demo_download.h"
#include "../demo_drop.h"
#include "demo_open.h"
#include "../freeze_log.h"
#include "include/cef_dialog_handler.h"
#ifdef NC_PRIVATE_ROOM
#include "include/cef_jsdialog_handler.h"
#endif
#include "include/cef_context_menu_handler.h"
#include "desktop_worker.h"
#include "server_retry.h"
#include "include/cef_app.h"
#include "../image_binding.h"
#include "include/cef_client.h"
#include "include/cef_parser.h"
#include "include/cef_render_handler.h"
#include "include/cef_v8.h"
#include "../date_binding.h"
#include "date_format.h"
#include "include/wrapper/cef_helpers.h"
#include "frame_pacing.h"
#include "pacing_watchdog.h"
#include "menu_presenter.h"
#ifdef QRAZY_NATIVE_VULKAN
#include "native_view.h"
#include "loopback_page.h"
#ifdef QRAZY_NATIVE_VULKAN
#include "nc_splitstats.h"
#endif
#endif

namespace {
/* --localhost loads the local game server with its own profile, as on Windows. */
#ifdef QRAZY_LOCALHOST_SMOKE
bool localhost_launch = true;
#else
bool localhost_launch = false;
#endif
/* Renderers learn it from the switch the browser process appends to them. */
bool Localhost() {
  if (localhost_launch) return true;
  auto line = CefCommandLine::GetGlobalCommandLine();
  return line && line->HasSwitch("qrazy-localhost");
}
const char* Origin() { return Localhost() ? "https://qrazy.localhost:5173/" : "https://qrazy-game.onrender.com/"; }
const char* ProfileName() { return Localhost() ? "profile-sdlcef-linux-dev" : "profile-sdlcef-linux"; }
SDL_Window* window = nullptr;
MenuPresenter menu_presenter; /* draws the menu into the window whenever no match does */
bool closing = false, closed = false, captured = false, hidden_check = false;
int generation = 0, frames = 0, copies = 0, errors = 0, presentations = 0;
/* Freeze diagnostics: when the main loop last started a pass and last got a picture on screen. */
Uint64 loop_at = 0, shown_at = 0, stall_logged_at = 0; int paints_this_pass = 0;
/* One memory copy per picture and loop pass: copying every frame can keep Chromium's pump from ever going idle. */
unsigned copied_this_pass = 0, dropped_this_pass = 0;
double copy_ms = 0, swap_ms = 0, pump_ms = 0, import_ms = 0, wait_ms = 0;unsigned passes = 0;
std::string bridge_source;
std::string close_action;
int CloseCode(int result){return result||close_action.empty()?result:close_action=="restart"?43:42;}
std::string installed_title="Qrazy";
bool amd_mesa_renderer = false;
/* NVIDIA cannot render into the linear DMA-BUFs CEF asks for in shared-texture OSR (chromiumembedded/cef#4237), so no frame
   ever arrives. There, take frames through memory (OnPaint) instead. Remove once the bundled CEF is fixed. */
bool memory_paint = false;
std::string menu_version; /* what the drawing method is remembered for */
MenuFallback::State menu_method;
bool always_copies = false;
Uint64 picture_check_at = 0;
QrazyWindows::ServerRetry server_retry;
uint64_t connect_started=0;
int render_rate = 0;
FramePacing pacing; /* VSync-off frame pacing, see frame_pacing.h */
/* Bench mode: time spent in the client's browser callbacks, which run inside CefDoMessageLoopWork on the thread that reads the mouse.
   Every call is counted; a minute's totals are logged, and a single call over 5 ms is logged at once. */
struct SlowCall {
  const char* what; std::string detail; std::chrono::steady_clock::time_point at = std::chrono::steady_clock::now();
  static bool On() { static const bool on = std::getenv("QRAZY_NC_BENCH") != nullptr; return on; }
  static std::map<std::string, std::pair<long, double>>& Totals() { static std::map<std::string, std::pair<long, double>> t; return t; }
  static void Add(const std::string& key, double ms) { auto& e = Totals()[key]; ++e.first; e.second += ms; }
  explicit SlowCall(const char* name) : what(name) {}
  ~SlowCall() {
    if (!On()) return;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - at).count();
    Add(detail.empty() ? std::string(what) : std::string(what) + " " + detail, ms);
    if (ms < 5) return;
    const time_t wall = time(nullptr); char clock[16] = ""; if (const tm* local = localtime(&wall)) strftime(clock, sizeof clock, "%H:%M:%S", local);
    std::fprintf(stderr, "hitch %s browser call %s %s took %.1f ms\n", clock, what, detail.c_str(), ms);
  }
  static void Report(double busy_ms_per_s) {   // once a minute
    long pages = 0; if (FILE* f = std::fopen("/proc/self/statm", "r")) { long total = 0, resident = 0; if (std::fscanf(f, "%ld %ld", &total, &resident) == 2) pages = resident; std::fclose(f); }
    std::vector<std::pair<double, std::string>> rows;
    for (auto& [key, e] : Totals()) { char line[200]; std::snprintf(line, sizeof line, "%s n=%ld %.0f ms", key.c_str(), e.first, e.second); rows.push_back({e.second, line}); }
    std::sort(rows.rbegin(), rows.rend());
    const time_t wall = time(nullptr); char clock[16] = ""; if (const tm* local = localtime(&wall)) strftime(clock, sizeof clock, "%H:%M:%S", local);
    std::string text; for (size_t i = 0; i < rows.size() && i < 9; ++i) text += " | " + rows[i].second;
    std::fprintf(stderr, "stats %s rss=%ldMB cef-busy=%.0fms/s%s\n", clock, pages * sysconf(_SC_PAGESIZE) / 1048576, busy_ms_per_s, text.c_str());
    Totals().clear();
  }
};
TimerBeginClock pacing_clock;
DesktopWorker desktop_worker,update_worker;
constexpr int CardUpdateId=0x3fffffff;   /* the recovery card's own update command: works without the page */
std::string card_update="CHECK FOR UPDATE";
static void ResetWorkers(){desktop_worker.Reset();update_worker.Reset();if(card_update=="CHECKING...")card_update="CHECK FOR UPDATE";}
#include "profile_lock.h"
#include "desktop_policy.h"
#include "window_state.h"
#include "recovery_ui.h"
struct DialogResult {
  int id; unsigned epoch; bool save, error; std::string path, text;
  std::chrono::steady_clock::time_point expires=std::chrono::steady_clock::now()+std::chrono::minutes(5);
  bool model=false;
};
std::mutex dialog_mutex;
std::deque<DialogResult> dialog_results;
std::atomic<bool> dialog_active{false};
void SDLCALL FileChosen(void* userdata,const char* const* files,int) {
  std::unique_ptr<DialogResult> result(static_cast<DialogResult*>(userdata));
  result->error=!files;result->path.clear();
  if(files&&files[0]){result->path=files[0];if(result->save){const std::string& p=result->path;if(p.size()<4||strcasecmp(p.c_str()+p.size()-4,".cfg")!=0)result->path+=".cfg";}}
  std::lock_guard<std::mutex> lock(dialog_mutex);dialog_results.push_back(std::move(*result));dialog_active=false;
}
class CookieFlushed final : public CefCompletionCallback {
 public: bool done=false;void OnComplete() override { done=true; }
 private: IMPLEMENT_REFCOUNTING(CookieFlushed);
};

// CEF takes integer fps. Round up fractional Hz so it never caps below the
// reported display rate; SDL's swap interval controls visible presentation.
int RateForRefresh(double hz) {
  if (!std::isfinite(hz) || hz <= 0 || hz > std::numeric_limits<int>::max()) return 0;
  return static_cast<int>(std::ceil(hz));
}
int DisplayRenderRate() {
  auto display = SDL_GetDisplayForWindow(window);
  const auto* mode = display ? SDL_GetCurrentDisplayMode(display) : nullptr;
  if (!mode) { std::fprintf(stderr, "QRAZY cannot query display refresh: %s\n", SDL_GetError()); return 0; }
  double hz = mode->refresh_rate;
  if (mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0)
    hz = static_cast<double>(mode->refresh_rate_numerator)/mode->refresh_rate_denominator;
  int rate = RateForRefresh(hz);
  if (rate && rate != render_rate)
    std::fprintf(stderr, "QRAZY display=%u refresh-hz=%.6f CEF-target-fps=%d (not measured presentation)\n", display, hz, rate);
  return rate;
}

bool Trusted(const CefString& url) {
  CefURLParts parts;
  if (!CefParseURL(url, parts) || !CefString(&parts.username).empty() ||
      !CefString(&parts.password).empty()) return false;
  if (Localhost())
    return CefString(&parts.scheme) == "https" && CefString(&parts.host) == "qrazy.localhost" &&
      CefString(&parts.port) == "5173";
  return CefString(&parts.scheme) == "https" &&
    CefString(&parts.host) == "qrazy-game.onrender.com" &&
    (CefString(&parts.port).empty() || CefString(&parts.port) == "443");
}
CefRefPtr<CefDictionaryValue> Dict() { return CefDictionaryValue::Create(); }
// URLs the client may open in the real browser for Steam sign-in: the game's /auth/steam/ pages or Steam's OpenID page.
bool SteamExternalUrl(const CefString& url) {
  CefURLParts parts;
  if (!CefParseURL(url, parts)) return false;
  const std::string path = CefString(&parts.path).ToString();
  if (Trusted(url)) return path.rfind("/auth/steam/", 0) == 0;
  return CefString(&parts.scheme) == "https" && CefString(&parts.host) == "steamcommunity.com" &&
    CefString(&parts.username).empty() && CefString(&parts.password).empty() && path.rfind("/openid/", 0) == 0;
}

class Native final : public CefV8Handler {
 public:
  bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
               CefRefPtr<CefV8Value>& value, CefString& exception) override {
    auto context = CefV8Context::GetCurrentContext();
    auto frame = context ? context->GetFrame() : nullptr;
    if (!frame || !frame->IsMain() || !Trusted(frame->GetURL()) || args.size() != 3 || !args[2]->IsString() || args[2]->GetStringValue().length()>1500000 ||
        !args[0]->IsString() || !args[1]->IsInt()) { exception = "Unauthorized native bridge call"; return true; }
    const auto op = args[0]->GetStringValue().ToString();
    if (op != "model-import" && op != "capture" && op != "release" && op != "clock" && op != "quit" && op != "core-state" && op != "fullscreen-state" && op != "fullscreen-toggle" && op != "assets" && op != "status" && op != "restart-game" && op != "refresh-game" && op != "retry" && op != "diagnostics" && op != "clipboard-write" && op != "config-import" && op != "config-export" && op != "update-notice" && op != "update-state" && op != "update-check" && op != "update-install" && op != "changelog" && op != "open-folder" && op != "menu-entry-get" && op != "menu-entry-set" && op != "vsync-get" && op != "vsync-set" && op != "max-fps-get" && op != "max-fps-set" && op != "background-max-fps-get" && op != "background-max-fps-set" && op != "steam-start" && op != "steam-cancel") {
      exception = "Unknown native operation"; return true;
    }
    auto message = CefProcessMessage::Create("qrazy-command-v1");
    message->GetArgumentList()->SetString(0, op);
    message->GetArgumentList()->SetInt(1, args[1]->GetIntValue());
    message->GetArgumentList()->SetString(2,args[2]->GetStringValue());
    frame->SendProcessMessage(PID_BROWSER, message);
    value = CefV8Value::CreateUndefined(); return true;
  }
 private:
  IMPLEMENT_REFCOUNTING(Native);
};

#ifdef QRAZY_NATIVE_VULKAN
QrazyLinuxNative::View native_view;

class NativeMatchSink final : public CefV8Handler {
  int operation_;
 public:
  explicit NativeMatchSink(int operation) : operation_(operation) {}
  bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
               CefRefPtr<CefV8Value>& value, CefString& exception) override {
    auto context = CefV8Context::GetCurrentContext();
    auto frame = context ? context->GetFrame() : nullptr;
    if (!frame || !frame->IsMain() || !Trusted(frame->GetURL()) || args.size() != 1 ||
        !args[0]->IsString() || args[0]->GetStringValue().length() > QrazyLinuxNative::bindings[operation_].limit) {
      exception = "Unauthorized native match call";
      return true;
    }
    auto message = CefProcessMessage::Create("qrazy-linux-match-v1");
    message->GetArgumentList()->SetInt(0, operation_);
    message->GetArgumentList()->SetString(1, args[0]->GetStringValue());
    frame->SendProcessMessage(PID_BROWSER, message);
    value = CefV8Value::CreateUndefined();
    return true;
  }
 private:
  IMPLEMENT_REFCOUNTING(NativeMatchSink);
};
#endif

// One window serves the menu and the match: "the page has focus" also means no match is on screen.
bool MatchShown() {
#ifdef QRAZY_NATIVE_VULKAN
  return native_view.Shown();
#else
  return false;
#endif
}
bool PageFocused() { return !MatchShown() && SDL_GetKeyboardFocus() == window; }

/* CEF 154 ignores CefScreenInfo::device_scale_factor on native Wayland (the picture stayed at the logical size and was
   stretched). So the page's view is the window's real pixels, and the desktop scale is applied as page zoom, which also
   gives the page the right devicePixelRatio. Mouse positions are therefore sent in pixels. */
float PageScale() {
  int w = 0, h = 0, pw = 0, ph = 0; SDL_GetWindowSize(window, &w, &h); SDL_GetWindowSizeInPixels(window, &pw, &ph);
  return DesktopPolicy::PixelScale(w, pw);
}
double PageZoom() { return std::log(static_cast<double>(PageScale())) / std::log(1.2); }
CefMouseEvent PageMouse(float x, float y) {
  CefMouseEvent mouse; const float s = PageScale(); mouse.x = static_cast<int>(x * s); mouse.y = static_cast<int>(y * s); return mouse;
}

/* AMD draws through Vulkan and the others through OpenGL; the fallback ladder tries the opposite. */
const char* Angle() { return amd_mesa_renderer != (menu_method.stage == MenuFallback::OtherAngle) ? "vulkan" : "gl-egl"; }

class App final : public CefApp, public CefRenderProcessHandler, public CefBrowserProcessHandler {
  struct Binding { CefRefPtr<CefV8Context> context; CefRefPtr<CefV8Value> dispatch; };
  std::map<int, Binding> bindings;
 public:
  CefRefPtr<CefRenderProcessHandler> GetRenderProcessHandler() override { return this; }
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  void OnBeforeChildProcessLaunch(CefRefPtr<CefCommandLine> line) override {
    /* Lets the renderer's bridge know, synchronously at load, whether VSync-off pacing is active. */
    if (pacing.active) line->AppendSwitch("qrazy-frame-pacing");
    if (localhost_launch) line->AppendSwitch("qrazy-localhost");
    if (line->GetSwitchValue("type") != "gpu-process") return;
    // Log only this fixed set of graphics controls, never the full command line.
    // Hardware captures confirm disable-angle-features already reaches the child.
    std::fprintf(stderr, "QRAZY GPU-child angle=%s disabled-angle-features=%s software-disabled=%d sandbox-fatal=%s\n",
      line->GetSwitchValue("use-angle").ToString().c_str(),
      line->GetSwitchValue("disable-angle-features").ToString().c_str(),
      line->HasSwitch("disable-software-rasterizer"),
      line->GetSwitchValue("gpu-sandbox-failures-fatal").ToString().c_str());
  }
  void OnBeforeCommandLineProcessing(const CefString& process_type, CefRefPtr<CefCommandLine> line) override {
    // Deliberately no user-controlled switches in the browser process launch path.
    // Extensions are outside this game's trust boundary, including distro auto-installed ones.
    line->AppendSwitch("disable-extensions");
    if (process_type.empty() && localhost_launch) {
      line->AppendSwitchWithValue("host-resolver-rules", "MAP qrazy.localhost 127.0.0.1");
      line->AppendSwitch("no-proxy-server");
    }
    line->AppendSwitchWithValue("ozone-platform", "wayland");
    // Select in the browser after SDL identifies the driver. GPU children must
    // retain the inherited selection rather than overwrite it with their default.
    if (process_type.empty()) {
      if (menu_method.stage == MenuFallback::Software) {
        line->AppendSwitchWithValue("use-angle", "swiftshader");
        line->AppendSwitch("enable-unsafe-swiftshader");
        line->AppendSwitch("ignore-gpu-blocklist");
      } else {
        line->AppendSwitchWithValue("use-angle", Angle());
        line->AppendSwitch("disable-software-rasterizer");
      }
      /* Level 3: a 32 MB V8 young generation makes minor-GC pauses rarer (the game allocates ~25 MB/s; the Windows native mode measured
         9-14 ms hitches at the heap drops). The browser copies js-flags to its renderers; it applies at startup. */
      if (pacing.active) line->AppendSwitchWithValue("js-flags", "--min-semi-space-size=32 --max-semi-space-size=32");
      if (amd_mesa_renderer) {
        // VA-API warming can create radeonsi command/shader workers before
        // sandbox initialization even when ANGLE itself uses Vulkan.
        line->AppendSwitch("disable-accelerated-video-decode");
        line->AppendSwitch("disable-accelerated-video-encode");
        // These select synchronous cleanup work. Pinned ANGLE still creates its
        // cleanup thread unconditionally; this is not a sandbox-startup fix.
        line->AppendSwitchWithValue("disable-angle-features", "asyncGarbageCleanup,asyncCommandBufferReset");
      }
    }
    line->AppendSwitchWithValue("class", "qrazy-sdl-cef");
    line->AppendSwitchWithValue("enable-logging", "stderr");
    // Linux compatibility workaround: Mesa/ANGLE starts graphics worker threads
    // before Chromium's GPU sandbox, causing "Current process is not mono-threaded"
    // and repeated GPU-process crashes on the reported Radeon/Wayland system.
    // Disable ONLY GPU-process isolation; renderer sandboxes and hardware rendering
    // remain enabled. This reduces GPU-process containment and needs hardware retesting.
    if (process_type.empty() || process_type == "gpu-process")
      line->AppendSwitch("disable-gpu-sandbox");
  }
  void OnContextCreated(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefV8Context> context) override {
    if (!frame->IsMain() || !Trusted(frame->GetURL())) return;
    QrazyDate::Install(context, Trusted, [](double ms, bool date, bool time, bool seconds, int clock) {
      return CefString(QrazyDate::FormatLinux(ms, date, time, seconds, clock));
    }, desktop_clock_);
#ifdef QRAZY_NATIVE_VULKAN
    context->GetGlobal()->SetValue("qrazyImageStrength", CefV8Value::CreateFunction("qrazyImageStrength", new ImageStrengthSink), V8_PROPERTY_ATTRIBUTE_READONLY);
    ResetImageBridge(frame);
    for (int i = 0; i < static_cast<int>(std::size(QrazyLinuxNative::bindings)); ++i) {
      const auto* name = QrazyLinuxNative::bindings[i].name;
      if (i == 4 && !replay_browsers_.count(browser->GetIdentifier())) continue;
      context->GetGlobal()->SetValue(name, CefV8Value::CreateFunction(name, new NativeMatchSink(i)), V8_PROPERTY_ATTRIBUTE_READONLY);
    }
    if (replay_track_browsers_.count(browser->GetIdentifier()))
      context->GetGlobal()->SetValue("qrazyNativeReplayTracks", CefV8Value::CreateBool(true), V8_PROPERTY_ATTRIBUTE_READONLY);
    context->GetGlobal()->SetValue("qrazyNativeSplit", CefV8Value::CreateBool(true), V8_PROPERTY_ATTRIBUTE_READONLY);
#ifdef NC_PRIVATE_ROOM
    if (Localhost())
      context->GetGlobal()->SetValue("qrazyPrivateRoomVersion", CefV8Value::CreateInt(1), V8_PROPERTY_ATTRIBUTE_READONLY);
#endif
    context->GetGlobal()->SetValue("qrazyNativeHubVersion", CefV8Value::CreateInt(1), V8_PROPERTY_ATTRIBUTE_READONLY);
#endif
    auto native = CefV8Value::CreateFunction("qrazyNative", new Native);
    // Temporary bootstrap slot; removed before any website script runs. Dispatcher stays private.
    native->SetValue("pacing", CefV8Value::CreateBool(CefCommandLine::GetGlobalCommandLine()->HasSwitch("qrazy-frame-pacing")), V8_PROPERTY_ATTRIBUTE_READONLY);
    context->GetGlobal()->SetValue("__qrazyBootstrap", native, V8_PROPERTY_ATTRIBUTE_NONE);
    CefRefPtr<CefV8Value> dispatch; CefRefPtr<CefV8Exception> exception;
    bool ok = context->Eval(bridge_source + "(__qrazyBootstrap,'linux')", "qrazy-native-bridge", 1, dispatch, exception);
    context->GetGlobal()->DeleteValue("__qrazyBootstrap");
    if (ok && dispatch && dispatch->IsFunction()) {
      bindings[browser->GetIdentifier()] = {context, dispatch};
      std::fprintf(stderr, "QRAZY trusted main-frame bridge installed\n");
    }
    else std::fprintf(stderr, "QRAZY bridge bootstrap failed\n");
  }
  std::set<int> replay_browsers_, replay_track_browsers_;
  void OnBrowserCreated(CefRefPtr<CefBrowser> browser, CefRefPtr<CefDictionaryValue> extra_info) override {
    if (extra_info && extra_info->GetBool("nativeReplay")) replay_browsers_.insert(browser->GetIdentifier());
    if (extra_info && extra_info->GetBool("nativeReplayTracks")) replay_track_browsers_.insert(browser->GetIdentifier());
    desktop_clock_ = extra_info ? extra_info->GetInt("desktopClock") : 0;
  }
  void OnBrowserDestroyed(CefRefPtr<CefBrowser> browser) override {
    replay_browsers_.erase(browser->GetIdentifier());
    replay_track_browsers_.erase(browser->GetIdentifier());
  }
  void OnContextReleased(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefV8Context> context) override {
    auto it = bindings.find(browser->GetIdentifier());
    if (frame->IsMain() && it != bindings.end() && it->second.context->IsSame(context)) bindings.erase(it);
  }
  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefProcessId source, CefRefPtr<CefProcessMessage> message) override {
    if (source != PID_BROWSER || message->GetName() != "qrazy-event-v1" || !frame->IsMain() || !Trusted(frame->GetURL())) return false;
    auto it = bindings.find(browser->GetIdentifier());
    if (it == bindings.end() || !it->second.context->IsValid()) return true;
    auto& binding = it->second;
    binding.context->Enter();
    auto args = message->GetArgumentList();
    CefV8ValueList values{CefV8Value::CreateString(args->GetString(0))};
    if (args->GetSize() == 2 && args->GetType(1) == VTYPE_BINARY) {
      auto bytes = args->GetBinary(1);
      const size_t size = bytes->GetSize();
      auto store = size && size <= 1048576 ? CefV8BackingStore::Create(size) : nullptr;
      if (store && bytes->GetData(store->Data(), size, 0) == size) {
        auto buffer = CefV8Value::CreateArrayBufferFromBackingStore(store);
        if (buffer) values.push_back(buffer);
      }
    }
    binding.dispatch->ExecuteFunction(nullptr, values);
    binding.context->Exit(); return true;
  }
 private:
  int desktop_clock_ = 0;
  IMPLEMENT_REFCOUNTING(App);
};

/* Steam login for the desktop client: the page asks for it (qrazyDesktop.openSteam), the real browser opens the sign-in URL, and this polls
   /auth/steam/claim?c=<code>. The server answers 302 once the browser finished (setting the session cookie in this client's cookie jar), and the
   game page then loads the returned location. Only one claim runs at a time; a new code or a cancel stops the old one. UI thread only. */
class SteamTask final : public CefTask {
 public:
  explicit SteamTask(std::function<void()> fn) : fn_(std::move(fn)) {}
  void Execute() override { fn_(); }
 private:
  std::function<void()> fn_;
  IMPLEMENT_REFCOUNTING(SteamTask);
};
class SteamClaim final : public CefURLRequestClient {
 public:
  using Done = std::function<void(const std::string&)>;
  using Fail = std::function<void(const char*)>;
  static bool ValidCode(const std::string& code) {
    if (code.size() < 32 || code.size() > 64) return false;
    for (char c : code) if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') return false;
    return true;
  }
  static void Cancel() { current_.clear(); }
  static void Start(const std::string& code, Done done, Fail fail) {
    current_ = code;
    Poll(code, std::move(done), std::move(fail), std::chrono::steady_clock::now() + std::chrono::minutes(10));
  }
 private:
  static constexpr const char* kSite = "https://qrazy-game.onrender.com";
  SteamClaim(std::string code, Done done, Fail fail, std::chrono::steady_clock::time_point deadline) : code_(std::move(code)), done_(std::move(done)), fail_(std::move(fail)), deadline_(deadline) {}
  static void Poll(const std::string& code, Done done, Fail fail, std::chrono::steady_clock::time_point deadline) {
    if (code != current_) return;
    auto request = CefRequest::Create(); request->SetURL(std::string(kSite) + "/auth/steam/claim?c=" + code); request->SetMethod("GET");
    request->SetFlags(UR_FLAG_STOP_ON_REDIRECT | UR_FLAG_SKIP_CACHE | UR_FLAG_ALLOW_STORED_CREDENTIALS); /* without the last flag the session cookie of the 302 is not saved */
    request->SetFirstPartyForCookies(std::string(kSite) + "/"); /* the cookie is SameSite=Strict */
    CefURLRequest::Create(request, new SteamClaim(code, std::move(done), std::move(fail), deadline), CefRequestContext::GetGlobalContext());
  }
  void Again(int delay_ms) {
    if (code_ != current_) return;
    if (std::chrono::steady_clock::now() >= deadline_) { current_.clear(); if (fail_) fail_("timeout"); return; }
    auto self = CefRefPtr<SteamClaim>(this);
    CefPostDelayedTask(TID_UI, new SteamTask([self] { Poll(self->code_, self->done_, self->fail_, self->deadline_); }), delay_ms);
  }
  void OnRequestComplete(CefRefPtr<CefURLRequest> request) override {
    if (code_ != current_) return;
    auto response = request->GetResponse(); const int status = response ? response->GetStatus() : 0;
    if (status == 301 || status == 302 || status == 303) {
      std::string location = response->GetHeaderByName("Location").ToString();
      if (!location.empty() && location[0] == '/') location = std::string(kSite) + location;
      current_.clear();
      if (Trusted(location)) { if (done_) done_(location); } else if (fail_) fail_("failed");
      return;
    }
    /* The server only knows the code once the browser has opened the sign-in URL, so an early 404 just means "not yet". */
    if (status == 404 && std::chrono::steady_clock::now() >= deadline_ - std::chrono::minutes(10) + std::chrono::seconds(45)) { current_.clear(); if (fail_) fail_("expired"); return; }
    Again(status == 429 ? 10000 : 2000); /* 204 pending; 429 backs off; network errors and 5xx keep trying until the deadline */
  }
  void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  void OnDownloadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  void OnDownloadData(CefRefPtr<CefURLRequest>, const void*, size_t) override {}
  bool GetAuthCredentials(bool, const CefString&, int, const CefString&, const CefString&, CefRefPtr<CefAuthCallback>) override { return false; }
  std::string code_; Done done_; Fail fail_; std::chrono::steady_clock::time_point deadline_;
  static inline std::string current_;
  IMPLEMENT_REFCOUNTING(SteamClaim);
};
class Client final :
#ifdef NC_PRIVATE_ROOM
                     public CefJSDialogHandler,
#endif
                     public DesktopPolicy::RecoveryState, public CefClient, public CefFrameHandler, public CefRenderHandler, public CefLifeSpanHandler,
                     public CefRequestHandler, public CefDisplayHandler, public CefLoadHandler, public CefDownloadHandler, public CefDialogHandler,public CefPermissionHandler,public CefContextMenuHandler {
 public:
  CefRefPtr<CefBrowser> browser;
  CefRect popup_rect;
  bool popup_visible = false, dirty = false;
  /* Pictures skipped during a match, and whether the menu picture is therefore out of date. */
  uint64_t skipped_paints = 0, stale_deadline = 0, return_started = 0;
  bool page_stale = false;
  SDL_Cursor* cursor = nullptr;
  bool composing=false;
  void CancelPreedit() {
    if(!composing)return;
    composing=false;
    if(browser)browser->GetHost()->ImeCancelComposition();
  }
  bool install_confirmation=false,card_install=false;   /* card_install: asked from the recovery card */
  int install_reply=0;
  bool MayClose() const {return DesktopPolicy::AllowCloseAction(closing,recovering&&!card_install,loading&&!card_install,captured,PageFocused(),hidden_check);}
  void CardUpdate() {
    if(card_update=="CHECKING..."||install_confirmation)return;
    if(card_update=="INSTALL UPDATE"){card_install=install_confirmation=true;install_reply=CardUpdateId;return;}
    auto request=Dict();request->SetString("op","update-check");request->SetList("args",CefListValue::Create());auto value=CefValue::Create();value->SetDictionary(request);
    card_update=update_worker.Submit(CardUpdateId,update_worker.epoch.load(),CefWriteJSON(value,JSON_WRITER_DEFAULT))?"CHECKING...":"UPDATER BUSY - TRY AGAIN";
  }
  void CardQuit(){closing=true;}
  void ConfirmInstall(bool accepted) {
    if(!install_confirmation)return;
    install_confirmation=false;
    auto result=Dict();result->SetBool("ok",true);
    if(!accepted||!MayClose()){
      card_install=false;
      auto data=Dict();data->SetString("phase","cancelled");data->SetString("message","Installation cancelled. Qrazy remains open.");result->SetDictionary("data",data);Reply(install_reply,result);return;
    }
    auto request=Dict();request->SetString("op","update-install");request->SetList("args",CefListValue::Create());auto value=CefValue::Create();value->SetDictionary(request);
    if(!update_worker.Submit(install_reply,update_worker.epoch.load(),CefWriteJSON(value,JSON_WRITER_DEFAULT))){result->SetBool("ok",false);result->SetString("error","Updater busy; try again");Reply(install_reply,result);}
  }
  std::string selection;
  double wheel_x=0,wheel_y=0;
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
  /* Chromium asks before a page's second download; allow only that, only for the game page (else every save after the first is dropped). */
  CefRefPtr<CefPermissionHandler> GetPermissionHandler() override { return this; }
  bool OnShowPermissionPrompt(CefRefPtr<CefBrowser> value,uint64_t,const CefString& origin,uint32_t requested,CefRefPtr<CefPermissionPromptCallback> callback) override {
    if(requested!=CEF_PERMISSION_TYPE_MULTIPLE_DOWNLOADS||closing||!value||!Trusted(origin)||!Trusted(value->GetMainFrame()->GetURL()))return false;
    callback->Continue(CEF_PERMISSION_RESULT_ACCEPT);return true;
  }
#ifdef NC_PRIVATE_ROOM
  // Windowless CEF cancels its default dialogs. Keep the fixture's consent
  // synchronous and fail closed on dismissal or a missing dialog backend.
  CefRefPtr<CefJSDialogHandler> GetJSDialogHandler() override { return this; }
  bool OnJSDialog(CefRefPtr<CefBrowser> value, const CefString& origin, JSDialogType type,
                  const CefString& message, const CefString&, CefRefPtr<CefJSDialogCallback> callback,
                  bool& suppress) override {
    if (type != JSDIALOGTYPE_CONFIRM || closing || !value || !window || !Localhost() ||
        !Trusted(origin) || !Trusted(value->GetMainFrame()->GetURL())) return false;
    const auto text = message.ToString();
    if (text.rfind("Community server \xC2\xB7 room.fixture.test\n", 0) != 0 ||
        text.size() > 1024 || text.find('\0') != std::string::npos) return false;
    const SDL_MessageBoxButtonData buttons[] = {
      {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 0, "Cancel"},
      {0, 1, "Join"}
    };
    const SDL_MessageBoxData dialog{SDL_MESSAGEBOX_INFORMATION, window, "Community server privacy",
                                    text.c_str(), 2, buttons, nullptr};
    int choice = 0;
    const bool shown = SDL_ShowMessageBox(&dialog, &choice);
    callback->Continue(shown && choice == 1, CefString());
    return true;
  }
#endif
  CefRefPtr<CefDialogHandler> GetDialogHandler() override { return this; }
  bool CanDownload(CefRefPtr<CefBrowser> value,const CefString& url,const CefString& method) override {return !closing && value && Trusted(value->GetMainFrame()->GetURL()) && method=="GET" && DemoDownload::TrustedBlob(url.ToString(),Origin());}
  bool OnBeforeDownload(CefRefPtr<CefBrowser> value,CefRefPtr<CefDownloadItem> item,const CefString& name,CefRefPtr<CefBeforeDownloadCallback> callback) override {if(!closing && !dialog_active && value && Trusted(value->GetMainFrame()->GetURL()) && DemoDownload::TrustedBlob(item->GetOriginalUrl().ToString(),Origin()) && DemoDownload::ExportName(name.ToString())) {Release("export-save");DemoDownload::Save(window,name.ToString(),callback);}return true;}
  void OnDownloadUpdated(CefRefPtr<CefBrowser>,CefRefPtr<CefDownloadItem> item,CefRefPtr<CefDownloadItemCallback> callback) override {if(!DemoDownload::TrustedBlob(item->GetOriginalUrl().ToString(),Origin()))callback->Cancel();}
  // Single-file pickers from the trusted page (e.g. replay "choose file"); filter derived from the page's accept list.
  struct PickerState{CefRefPtr<CefFileDialogCallback> callback;std::string pattern;SDL_DialogFileFilter filter;};
  static void SDLCALL PickerChosen(void* userdata,const char* const* files,int) {
    std::unique_ptr<PickerState> state(static_cast<PickerState*>(userdata));
    std::fprintf(stderr,"QRAZY file picker: %s\n",files?(files[0]?"file selected":"cancelled"):"SDL dialog failed");
    if(files&&files[0])state->callback->Continue({CefString(std::string(files[0]))});else state->callback->Cancel();
    dialog_active=false;
  }
  static bool BuildPickerPattern(const std::vector<CefString>& filters,std::string& pattern){
    static const char* denied[]={"exe","dll","bat","cmd","com","scr","msi","ps1","vbs","js","jse","wsf","lnk","reg","hta","jar","sh","pif","cpl","desktop","appimage","so","run","bin"};
    std::vector<std::string> exts;
    auto add=[&](const std::string& e)->bool{
      if(e.empty()||e.size()>8)return false;
      for(char c:e)if(!std::isalnum(static_cast<unsigned char>(c))&&c!='_')return false;
      for(const char* d:denied)if(e==d)return false;
      for(const auto& x:exts)if(x==e)return true;
      exts.push_back(e);return true;
    };
    if(filters.empty())return false;
    for(const auto& entry:filters){
      std::string f=entry.ToString();for(char& c:f)c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if(f.size()>1&&f[0]=='.'){if(!add(f.substr(1)))return false;}
      else if(f=="image/*"){for(const char* e:{"png","jpg","jpeg","gif","webp","bmp"})add(e);}
      else if(f=="image/png"){add("png");}
      else if(f=="image/jpeg"){add("jpg");add("jpeg");}
      else if(f=="image/gif"){add("gif");}
      else if(f=="image/webp"){add("webp");}
      else if(f=="image/bmp"){add("bmp");}
      else if(f=="model/gltf-binary"){add("glb");}
      else if(f=="application/json"){add("json");}
      else return false;
    }
    if(exts.empty())return false;
    for(size_t i=0;i<exts.size();i++){if(i)pattern+=';';pattern+=exts[i];}
    return true;
  }
  bool OnFileDialog(CefRefPtr<CefBrowser> value,FileDialogMode mode,const CefString&,const CefString&,const std::vector<CefString>& filters,const std::vector<CefString>&,const std::vector<CefString>&,CefRefPtr<CefFileDialogCallback> callback) override {
    std::string pattern;
    if((static_cast<int>(mode)&0xFF)!=static_cast<int>(FILE_DIALOG_OPEN)||!BuildPickerPattern(filters,pattern)||closing||recovering||loading||!PageFocused()||DemoDownload::active||!value||!Trusted(value->GetMainFrame()->GetURL())||dialog_active.exchange(true)){
      std::fprintf(stderr,"QRAZY file picker rejected: mode=%d filters=%zu closing=%d recovering=%d loading=%d focused=%d dialog=%d\n",static_cast<int>(mode),filters.size(),(int)closing,(int)recovering,(int)loading,(int)PageFocused(),(int)dialog_active.load());
      callback->Cancel();return true;
    }
    Release("file-picker");
    auto* state=new PickerState{callback,std::move(pattern),{}};state->filter={"Files",state->pattern.c_str()};
    SDL_ShowOpenFileDialog(PickerChosen,state,window,&state->filter,1,nullptr,false);return true;
  }
  bool GetScreenInfo(CefRefPtr<CefBrowser>,CefScreenInfo& info) override {
    SlowCall call("screen-info");
    int pw,ph;SDL_GetWindowSizeInPixels(window,&pw,&ph);
    info.device_scale_factor=1;
    info.rect=CefRect(0,0,pw,ph);info.available_rect=info.rect;return true;
  }
  /* The window learns its monitor's scale only once it is on screen, so this runs again on every size, scale and load change. */
  float reported_scale=0;
  void SyncScale() {
    if(!browser||closing)return;
    const float scale=PageScale();
    if(scale!=reported_scale){reported_scale=scale;std::fprintf(stderr,"QRAZY page scale=%.4f\n",scale);}
    if(std::abs(browser->GetHost()->GetZoomLevel()-PageZoom())>0.0001)browser->GetHost()->SetZoomLevel(PageZoom());
    browser->GetHost()->NotifyScreenInfoChanged();browser->GetHost()->WasResized();
  }
  Uint64 scale_retry_at=0;
  void OnTextSelectionChanged(CefRefPtr<CefBrowser>,const CefString& text,const CefRange&) override { selection=text.ToString().substr(0,1048576); }
  void OnImeCompositionRangeChanged(CefRefPtr<CefBrowser>,const CefRange&,const RectList& bounds) override {
    if(hidden_check||bounds.empty())return;
    const auto& r=bounds.back();const float s=PageScale();SDL_Rect rect{static_cast<int>(r.x/s),static_cast<int>(r.y/s),static_cast<int>(r.width/s),static_cast<int>(r.height/s)};SDL_SetTextInputArea(window,&rect,rect.w);
  }
  void OnLoadStart(CefRefPtr<CefBrowser> b,CefRefPtr<CefFrame> frame,TransitionType) override {
    if(!frame->IsMain())return;
    // Zoom is remembered per site in the profile; it must be the desktop scale, nothing else.
    if(b&&std::abs(b->GetHost()->GetZoomLevel()-PageZoom())>0.0001)b->GetHost()->SetZoomLevel(PageZoom());
    // Admission occurs in OnBeforeBrowse/Retry. A late start must not clear failure.
    if(loading&&!recovering)SDL_SetWindowTitle(window,installed_title.c_str());
  }
  void OnLoadEnd(CefRefPtr<CefBrowser>,CefRefPtr<CefFrame> frame,int code) override {
    if(!frame->IsMain()||!loading||recovering||!Trusted(frame->GetURL()))return;
    renderer_failed=false; detached_until=0;
    if(code>=400){Fail("GAME SERVER UNAVAILABLE",code==502||code==503||code==504);return;}
    if(!FinishLoad(Trusted(frame->GetURL()),code))return;
    frame->ExecuteJavaScript(kFreezeLogJs,kFreezeLogUrl,0);
    // A completed navigation ends connection recovery. Leaving its timer active
    // interrupts an already connected game when the five-minute window expires.
    server_retry.Stop();
    picture_check_at=SDL_GetTicks()+MenuFallback::CheckAfterLoadMs;
    SDL_SetWindowTitle(window,installed_title.c_str());
    SyncScale();
    if(browser){
      // Retry can replace the renderer without an SDL focus event. Refresh CEF's
      // focus from the actual window so capture does not depend on Alt+Tab.
      // The game still decides when to request capture; menus stay uncaptured.
      const bool focused=!hidden_check&&SDL_GetKeyboardFocus()==window;
      browser->GetHost()->SetFocus(focused);
      browser->GetHost()->SetAudioMuted(!focused||appReplayActive());
      PacingKick("load-end");
    }
  }
  void OnLoadError(CefRefPtr<CefBrowser>,CefRefPtr<CefFrame> frame,ErrorCode code,const CefString&,const CefString& failed_url) override {
    if(frame->IsMain()&&loading&&!recovering&&code!=ERR_ABORTED)Fail("CONNECTION FAILED",Trusted(failed_url)&&(code==ERR_CONNECTION_TIMED_OUT||code==ERR_TIMED_OUT||code==ERR_CONNECTION_RESET||code==ERR_CONNECTION_CLOSED||code==ERR_CONNECTION_REFUSED||code==ERR_CONNECTION_FAILED||code==ERR_NAME_NOT_RESOLVED||code==ERR_INTERNET_DISCONNECTED||code==ERR_NETWORK_CHANGED));
  }
  void Fail(const char* title,bool temporary=false) {
    Release("failure");ResetWorkers();FailLoad();popup_visible=false;selection.clear();
    if(temporary){server_retry.Failure(SDL_GetTicks());}else server_retry.Stop();
    CancelPreedit();if(browser)browser->GetHost()->SetAudioMuted(true);
    SDL_SetWindowTitle(window,installed_title.c_str());std::fprintf(stderr,"QRAZY %s; Retry now or R; Alt-F4 exit\n",title);
  }
  void Retry(bool automatic=false) {
    if(!browser||closing)return;
    auto now=SDL_GetTicks();
    if(!automatic){if(hidden_check||!PageFocused())return;if(server_retry.pending)return;if(!server_retry.active)server_retry.Start(now);}
    if(!server_retry.Attempt(now))return;
    browser->StopLoad();Release("retry");ResetWorkers();BeginLoad();connect_started=now;popup_visible=false;selection.clear();CancelPreedit();
    browser->GetHost()->SetAudioMuted(true);
    browser->GetMainFrame()->LoadURL(Origin());
  }
  // A killed Linux zygote can leave a detached page without a termination callback.
  uint64_t detached_until = 0;
  bool renderer_failed = false;
  CefRefPtr<CefFrameHandler> GetFrameHandler() override { return this; }
  void OnFrameDetached(CefRefPtr<CefBrowser> owner,CefRefPtr<CefFrame> frame) override {
    if(closing || !browser || !frame->IsMain())return;
    auto main=owner->GetMainFrame();
    if(main && main->GetIdentifier()==frame->GetIdentifier())
      detached_until=SDL_GetTicks()+1000;
  }
  void OnFrameAttached(CefRefPtr<CefBrowser>,CefRefPtr<CefFrame> frame,bool) override {
    if(frame->IsMain())detached_until=0;
  }
  void PumpRetry() {
    if(closing||!browser)return;
    auto now=SDL_GetTicks();
    if(detached_until && now>=detached_until && !MatchShown() && !loading && !recovering){
      detached_until=0;
      renderer_failed=true;
      Fail("MENU DISCONNECTED");
      return;
    }
    if(server_retry.Expire(now)){browser->StopLoad();Fail("RETRY WINDOW EXPIRED");server_retry.expired=true;return;}
    if(loading&&server_retry.pending&&now-connect_started>=QrazyWindows::ServerConnectTimeoutMs){browser->StopLoad();Fail("CONNECTION TIMED OUT",true);}
    if(server_retry.Due(now))Retry(true);
  }
  void Reply(int id,CefRefPtr<CefDictionaryValue> result,CefRefPtr<CefBinaryValue> binary=nullptr) {
    if(id==CardUpdateId){
      auto data=result->GetDictionary("data");const auto phase=data?data->GetString("phase").ToString():std::string();
      card_update=!result->GetBool("ok")?"UPDATE FAILED - TRY AGAIN":phase=="ready"||phase=="cancelled"?"INSTALL UPDATE":"NO UPDATE - CHECK AGAIN";
      return;
    }
    auto data=Dict();data->SetString("type","reply");data->SetInt("id",id);data->SetDictionary("value",result);Send(data,binary);
  }
  void PumpDesktop() {
    for(auto* worker:{&desktop_worker,&update_worker})for(auto& job:worker->Take()) {
      if(job.epoch!=worker->epoch.load())continue;
      auto value=CefParseJSON(job.response,JSON_PARSER_RFC);
      if(value&&value->GetType()==VTYPE_DICTIONARY) {
        auto response=value->GetDictionary();
        auto request=CefParseJSON(job.request,JSON_PARSER_RFC);
        auto command=request?request->GetDictionary():nullptr;
        auto data=response->GetDictionary("data");
        if(command&&response->GetBool("ok")&&data&&data->GetString("phase")=="close-required"&&
           (command->GetString("op")=="update-install")) {
          if(MayClose()) {
            close_action="install";closing=true;
          }else{response->SetBool("ok",false);response->SetString("error","Installation cancelled: return to the focused menu and select it again");}
        }
        Reply(job.id,response,job.binary.empty()?nullptr:CefBinaryValue::Create(job.binary.data(),job.binary.size()));
      }
    }
    std::deque<DialogResult> results;{std::lock_guard<std::mutex> lock(dialog_mutex);results.swap(dialog_results);}
    for(auto& selected:results) {
      if(closing||selected.epoch!=desktop_worker.epoch.load())continue;
      auto result=Dict();result->SetBool("ok",!selected.error);
      if(std::chrono::steady_clock::now()>=selected.expires){result->SetBool("ok",false);result->SetString("error","File dialog expired; select the action again");Reply(selected.id,result);continue;}
      if(selected.path.empty()){auto data=Dict();data->SetBool("cancelled",true);result->SetDictionary("data",data);if(selected.error)result->SetString("error","Native file dialog unavailable");Reply(selected.id,result);continue;}
      auto request=Dict();request->SetString("op",selected.model?"model-read":selected.save?"config-write":"config-read");auto args=CefListValue::Create();args->SetString(0,selected.path);if(selected.save)args->SetString(1,selected.text);request->SetList("args",args);
      auto value=CefValue::Create();value->SetDictionary(request);
      if(!desktop_worker.Submit(selected.id,selected.epoch,CefWriteJSON(value,JSON_WRITER_DEFAULT))){result->SetBool("ok",false);result->SetString("error","Desktop worker busy; try again");Reply(selected.id,result);}
    }
  }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
#ifdef QRAZY_NATIVE_VULKAN
  CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(
      CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
      bool navigation, bool download, const CefString&, bool& disableDefault) override {
    if (!localhost_launch || !navigation || download || !frame || !frame->IsMain() ||
        request->GetMethod() != "GET" || request->GetURL() != nc::privateServer::home) return nullptr;
    disableDefault = true;
    return new PrivatePage::Handler;
  }
#endif
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  // Website console payloads can contain user data. Keep them out of native
  // production diagnostics; loading/rendering failures have separate handlers.
  // The one exception: the client's own freeze log (freeze_log.h).
  bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t, const CefString& message,
                        const CefString& source, int) override {
    SlowCall call("console");
    if(source.ToString()==kFreezeLogUrl)std::fprintf(stderr,"%s\n",message.ToString().substr(0,600).c_str());
    return true;
  }
  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override { SlowCall call("view-rect"); int w,h; SDL_GetWindowSizeInPixels(window, &w,&h); rect = CefRect(0,0,std::max(w,1),std::max(h,1)); }
  void OnAfterCreated(CefRefPtr<CefBrowser> b) override {
    browser = b;
    SyncScale();
    SetMenuFrameRate();
    if (hidden_check) browser->GetHost()->SetAudioMuted(true);
    else browser->GetHost()->SetFocus(SDL_GetKeyboardFocus() == window);
    server_retry.BeginNavigation(SDL_GetTicks(),connect_started);
    std::fprintf(stderr, "QRAZY browser-created renderer-sandbox requested=true GPU-sandbox disabled=true\n");
  }
  void OnBeforeClose(CefRefPtr<CefBrowser>) override { Release("close"); browser = nullptr; closed = true; }
  CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override { return this; }
  void OnBeforeContextMenu(CefRefPtr<CefBrowser>,CefRefPtr<CefFrame>,CefRefPtr<CefContextMenuParams> params,CefRefPtr<CefMenuModel> model) override {
    model->Clear();
    if(!captured && !params->GetSelectionText().empty())model->AddItem(MENU_ID_COPY,"Copy");
  }
  void OpenWebLink(CefRefPtr<CefFrame> frame,const CefString& url,bool gesture) {
    if(!gesture || captured || closing || !frame || !frame->IsMain() || !Trusted(frame->GetURL()))return;
    CefURLParts parts;
    if(!CefParseURL(url,parts) || CefString(&parts.host).empty() ||
       !CefString(&parts.username).empty() || !CefString(&parts.password).empty())return;
    auto scheme=CefString(&parts.scheme).ToString();
    if(scheme=="https" || scheme=="http")SDL_OpenURL(url.ToString().c_str());
  }
  bool OnBeforePopup(CefRefPtr<CefBrowser>,CefRefPtr<CefFrame> frame,int,const CefString& url,const CefString&,
      cef_window_open_disposition_t,bool gesture,const CefPopupFeatures&,CefWindowInfo&,CefRefPtr<CefClient>&,CefBrowserSettings&,CefRefPtr<CefDictionaryValue>&,bool*) override {
    OpenWebLink(frame,url,gesture);return true;
  }
  bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request, bool gesture, bool) override {
    if (frame->IsMain()) {
      if(!Trusted(request->GetURL())){OpenWebLink(frame,request->GetURL(),gesture);return true;}
#ifdef QRAZY_NATIVE_VULKAN
      native_view.Stop(window);
#endif
      Release("navigation");ResetWorkers();selection.clear();popup_visible=false;BeginLoad();
      server_retry.BeginNavigation(SDL_GetTicks(),connect_started);
      CancelPreedit();if(browser)browser->GetHost()->SetAudioMuted(true);
      return false;
    }
    return false;
  }
  void OnRenderProcessTerminated(CefRefPtr<CefBrowser>, TerminationStatus, int code, const CefString&) override {
    renderer_failed=true; detached_until=0;
    Fail("RENDERER FAILED"); ++errors; if(hidden_check)closing=true;
    std::fprintf(stderr, "QRAZY renderer terminated code=%d\n",code);
  }
  void OnPopupShow(CefRefPtr<CefBrowser>, bool show) override { popup_visible=show; dirty=true; }
  void OnPopupSize(CefRefPtr<CefBrowser>, const CefRect& rect) override { popup_rect=rect; dirty=true; }
  bool OnCursorChange(CefRefPtr<CefBrowser>, CefCursorHandle, cef_cursor_type_t type, const CefCursorInfo&) override {
    SlowCall call("cursor");
    if (hidden_check || MatchShown()) return true; /* the hidden page does not pick the match's cursor */
    SDL_SystemCursor shape = SDL_SYSTEM_CURSOR_DEFAULT;
    if (type == CT_HAND) shape = SDL_SYSTEM_CURSOR_POINTER;
    else if (type == CT_IBEAM) shape = SDL_SYSTEM_CURSOR_TEXT;
    else if (type == CT_CROSS) shape = SDL_SYSTEM_CURSOR_CROSSHAIR;
    auto next = SDL_CreateSystemCursor(shape);
    if (next) { SDL_SetCursor(next); if (cursor) SDL_DestroyCursor(cursor); cursor = next; }
    return true;
  }
  void Send(CefRefPtr<CefDictionaryValue> data,CefRefPtr<CefBinaryValue> binary=nullptr) {
    if (!browser || !Trusted(browser->GetMainFrame()->GetURL())) return;
    auto value = CefValue::Create(); value->SetDictionary(data);
    auto msg = CefProcessMessage::Create("qrazy-event-v1"); msg->GetArgumentList()->SetString(0, CefWriteJSON(value, JSON_WRITER_DEFAULT));
    if(binary)msg->GetArgumentList()->SetBinary(1,binary);
    browser->GetMainFrame()->SendProcessMessage(PID_RENDERER, msg);
  }
  void Release(const char* reason) {
    // Must be safe even if SDL's compositor constraint disappeared first.
    if (!MatchShown()) SDL_SetWindowRelativeMouseMode(window, false);
    if (!captured) return;
    captured = false; ++generation;
    if(!hidden_check&&PageFocused())SDL_StartTextInput(window);
    auto data = Dict(); data->SetString("type", "state"); data->SetString("reason", reason); Send(data);
    std::fprintf(stderr, "QRAZY capture-released reason=%s\n", reason);
  }
  Uint64 presentation_started=SDL_GetTicksNS();
  unsigned presentation_count=0;
  unsigned begin_count=0;int paint_mark=0;Uint64 gap_last=0;float gap_p99_last=0,gap_max_last=0;std::vector<float> gap_ms;
  void NotePresent(){const Uint64 t=SDL_GetTicksNS();if(gap_last&&gap_ms.size()<4096)gap_ms.push_back(static_cast<float>((t-gap_last)/1e6));gap_last=t;}
  unsigned lp_passes=0;double lp_pump=0,lp_copy=0,lp_swap=0,lp_import=0,lp_wait=0;unsigned trace_n=0,trace_passes=0,trace_req=0,trace_present=0;int trace_frames=0;double trace_pump=0,trace_copy=0,trace_swap=0;Uint64 trace_at=SDL_GetTicksNS();
  /* Re-applies what Alt+Tab re-applies on the host side, with no focus/blur sent to the page (that would release the mouse and clear keys): the CEF rate (toggled, so it is not skipped as unchanged), the view size, a repaint, and the adaptive-rate history. Players saw a persistent ~130 fps ceiling after a map load that only Alt+Tab cleared. */
  PacingWatchdog watchdog;
  int MenuBackgroundCap() const {
    return !MatchShown() && SDL_GetKeyboardFocus()!=window
        ? QrazyRender::BackgroundFps(pacing.background_fps,pacing.max_fps) : 0;
  }
  int MenuFrameRate() const {
    int normal=pacing.Target(render_rate); const int background=MenuBackgroundCap();
    if(menu_method.stage==MenuFallback::Software)normal=std::min(normal,MenuFallback::SoftwareFps);
    return background ? std::min(normal,background) : normal;
  }
  void SetMenuFrameRate() {
    if (!browser || closing) return;
    auto host=browser->GetHost();
    const int target=MenuFrameRate();
    if (target!=host->GetWindowlessFrameRate()) host->SetWindowlessFrameRate(target);
  }
  void PacingKick(const char* why) {
    if(!browser||closing)return;
    auto host=browser->GetHost();
    const int target=MenuFrameRate();
    host->SetWindowlessFrameRate(std::min(30,target));host->SetWindowlessFrameRate(target);
    host->WasResized();host->Invalidate(PET_VIEW);
    adapt_at=0;adapt_ring_n=0;adapt_ring_i=0;watchdog.Reset();
    {auto event=Dict();event->SetString("type","pacing-kick");event->SetString("why",why);event->SetInt("target",request_target);event->SetInt("cefRate",host->GetWindowlessFrameRate());Send(event);}
    std::fprintf(stderr,"QRAZY pacing-kick why=%s target=%d cefRate=%d\n",why,request_target,host->GetWindowlessFrameRate());
  }
  /* With VSync on CEF paces itself at the display rate, so the shortfall is judged against that rate over 1 s windows. */
  Uint64 wd_at=0;int wd_mark=0;
  void WatchPaintRate() {
    const Uint64 now=SDL_GetTicksNS();
    if(!wd_at){wd_at=now;wd_mark=frames;return;}
    if(now-wd_at<1000000000ull)return;
    const double painted=(frames-wd_mark)*1e9/static_cast<double>(now-wd_at);
    wd_at=now;wd_mark=frames;
    const bool eligible=!hidden_check&&!loading&&!recovering&&!closing&&PageFocused();
    if(watchdog.Update(static_cast<int64_t>(now),painted,render_rate,eligible))PacingKick("paint-shortfall");
  }
  void PresentationTick() { /* VSync-off pacing only: measured successful swaps per second, sent about twice a second */
    if(!pacing.active){WatchPaintRate();return;}
    const Uint64 now=SDL_GetTicksNS(),elapsed=now-presentation_started;
    if(elapsed<500000000ull)return;
    auto data=Dict();data->SetString("type","presentation-rate");
    data->SetDouble("fps",presentation_count*1e9/static_cast<double>(elapsed));
    data->SetDouble("intervalMs",elapsed/1e6);data->SetInt("presents",static_cast<int>(presentation_count));
    data->SetDouble("requestedFps",begin_count*1e9/static_cast<double>(elapsed));
    data->SetDouble("paintedFps",(frames-paint_mark)*1e9/static_cast<double>(elapsed));
    {const bool eligible=!hidden_check&&!loading&&!recovering&&!closing&&PageFocused();
     if(watchdog.Update(static_cast<int64_t>(now),(frames-paint_mark)*1e9/static_cast<double>(elapsed),begin_count*1e9/static_cast<double>(elapsed),eligible))PacingKick("paint-shortfall");}
    data->SetInt("cap",pacing.max_fps);data->SetInt("target",request_target);data->SetInt("cefRate",browser?browser->GetHost()->GetWindowlessFrameRate():-1);
    if(!gap_ms.empty()){std::sort(gap_ms.begin(),gap_ms.end());gap_p99_last=gap_ms[gap_ms.size()/2]; /* median of the half-second window */gap_max_last=gap_ms.back();data->SetDouble("gapMed",gap_p99_last);data->SetDouble("gapMax",gap_max_last);gap_ms.clear();}
    data->SetDouble("passFps",(passes-lp_passes)*1e9/static_cast<double>(elapsed));
    data->SetDouble("pumpMs",(pump_ms-lp_pump)*1e9/static_cast<double>(elapsed));
    data->SetDouble("copyMs",(copy_ms-lp_copy)*1e9/static_cast<double>(elapsed));
    data->SetDouble("swapMs",(swap_ms-lp_swap)*1e9/static_cast<double>(elapsed));
    data->SetDouble("impMs",(import_ms-lp_import)*1e9/static_cast<double>(elapsed));
    data->SetDouble("waitMs",(wait_ms-lp_wait)*1e9/static_cast<double>(elapsed));
    lp_import=import_ms;lp_wait=wait_ms;
    lp_passes=passes;lp_pump=pump_ms;lp_copy=copy_ms;lp_swap=swap_ms;
    trace_req+=begin_count;trace_present+=presentation_count;
    if(++trace_n%4==0){ /* VSync-off pacing only: one log line about every 2 seconds, per-second averages */
      const double sec=(now-trace_at)/1e9;
      std::fprintf(stderr,"QRAZY pacing-trace tgt=%d passes=%.0f req=%.0f paint=%.0f present=%.0f pump-ms/s=%.0f copy-ms/s=%.0f swap-ms/s=%.0f gap=%.1f/%.1f\n",request_target,
                   (passes-trace_passes)/sec,trace_req/sec,(frames-trace_frames)/sec,trace_present/sec,(pump_ms-trace_pump)/sec,(copy_ms-trace_copy)/sec,(swap_ms-trace_swap)/sec,gap_p99_last,gap_max_last);
      trace_at=now;trace_passes=passes;trace_frames=frames;trace_pump=pump_ms;trace_copy=copy_ms;trace_swap=swap_ms;trace_req=0;trace_present=0;
    }
    begin_count=0;paint_mark=frames;
    Send(data);presentation_count=0;presentation_started=now;
  }
  /* Request begin-frames at the best rate CEF delivered in the last second (+25%), never above the player's cap. */
  int request_target=0,adapt_rate=0,adapt_mark=0,adapt_ring_i=0,adapt_ring_n=0;Uint64 adapt_at=0;double adapt_ring[10]={};
  int AdaptiveTarget(int cap) {
    const int floor_rate=std::min(cap,240);
    const Uint64 now=SDL_GetTicksNS();
    if(!adapt_at){adapt_at=now;adapt_mark=frames;adapt_rate=floor_rate;return adapt_rate;}
    if(now-adapt_at>=100000000ull){
      const double painted=(frames-adapt_mark)*1e9/static_cast<double>(now-adapt_at);
      adapt_ring[adapt_ring_i]=painted;adapt_ring_i=(adapt_ring_i+1)%10;if(adapt_ring_n<10)++adapt_ring_n;
      double best=0;for(int i=0;i<adapt_ring_n;++i)best=std::max(best,adapt_ring[i]);
      adapt_rate=std::clamp(static_cast<int>((best*1.25+20)/10)*10,floor_rate,cap);
      adapt_at=now;adapt_mark=frames;
    }
    return std::clamp(adapt_rate,floor_rate,cap);
  }
  void RequestFrame() { /* VSync-off pacing only; request after input and presentation */
    if(!pacing.active)return;
    const int background=MenuBackgroundCap();
    request_target=background||menu_method.stage==MenuFallback::Software ? MenuFrameRate() : AdaptiveTarget(pacing.Target(render_rate));
    pacing_clock.Configure(request_target);
    if(!browser||closing||!pacing_clock.Take())return;
    ++begin_count;
    browser->GetHost()->SendExternalBeginFrame();
  }
  CefRefPtr<CefDictionaryValue> VSyncState() {
    auto state = pacing.VSyncState();
#ifdef QRAZY_NATIVE_VULKAN
    // The match renderer can change the Vulkan present mode without restarting CEF.
    state->SetBool("activeEnabled", pacing.vsync);
    state->SetBool("restartRequired", false);
#endif
    return state;
  }
  void RenderSettingsChanged() {
    auto event=Dict();event->SetString("type","render-settings");event->SetDictionary("vsync",VSyncState());event->SetDictionary("maxFps",pacing.MaxFpsState());Send(event);
  }
  void FullscreenState() {
    auto data=Dict(); data->SetString("type","fullscreen"); data->SetBool("value",!!(SDL_GetWindowFlags(window)&SDL_WINDOW_FULLSCREEN)); Send(data);
  }
  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> b, CefRefPtr<CefFrame> frame, CefProcessId source, CefRefPtr<CefProcessMessage> msg) override {
    SlowCall call("message");
    if (SlowCall::On()) call.detail = msg->GetName().ToString();
    if(source==PID_RENDERER && frame && frame->IsMain() && msg->GetName()=="qrazy.imageStrength"){
      auto args=msg->GetArgumentList();
      if(args->GetSize()==1 && args->GetType(0)==VTYPE_INT){
        int v=args->GetInt(0);
        // Keep the 200 offset compatible with existing AO bridges.
        if(v==-1) qrazyOcclusionAvailable.store(false);
        else if(v>=200 && v<=300){
          qrazyOcclusion.store(v-200);
          qrazyOcclusionAvailable.store(true);
        }
      }
      return true;
    }
    const auto name = msg->GetName();
#ifdef QRAZY_NATIVE_VULKAN
    const bool native_match = name == "qrazy-linux-match-v1";
    if (name != "qrazy-command-v1" && !native_match) return false;
#else
    if (name != "qrazy-command-v1") return false;
#endif
    if (source != PID_RENDERER || !browser || b->GetIdentifier() != browser->GetIdentifier() || !frame->IsMain() ||
        frame->GetIdentifier() != browser->GetMainFrame()->GetIdentifier() || !Trusted(frame->GetURL()) || !Trusted(browser->GetMainFrame()->GetURL())) return true;
    auto args = msg->GetArgumentList();
#ifdef QRAZY_NATIVE_VULKAN
    if (native_match) {
      if (hidden_check || closing || args->GetSize() != 2 || args->GetType(0) != VTYPE_INT ||
          args->GetType(1) != VTYPE_STRING) return true;
      const int operation = args->GetInt(0);
      if (operation < 0 || operation >= static_cast<int>(std::size(QrazyLinuxNative::bindings)) ||
          args->GetString(1).length() > QrazyLinuxNative::bindings[operation].limit) return true;
      if (SlowCall::On()) call.detail = "native op " + std::to_string(operation);
      native_view.Message(window, frame, prototype_profile, operation, args->GetString(1).ToString(), pacing.vsync, pacing.max_fps, Localhost());
      if (native_view.Shown() && captured) Release("native-match");
      return true;
    }
#endif
    if (args->GetSize() != 3 || args->GetType(2)!=VTYPE_STRING || args->GetString(2).length()>1500000 || args->GetType(0) != VTYPE_STRING || args->GetType(1) != VTYPE_INT) return true;
    const int id = args->GetInt(1); if (id < 0 || id >= CardUpdateId) return true;
    const auto op = args->GetString(0).ToString();
    auto result = Dict(); result->SetBool("ok", true);
    auto payload=CefParseJSON(args->GetString(2),JSON_PARSER_RFC);
    auto data_payload=payload&&payload->GetType()==VTYPE_DICTIONARY?payload->GetDictionary():nullptr;
    if(op=="assets"||op=="update-notice"||op=="update-state"||op=="update-check"||op=="update-install"||op=="changelog"||op=="open-folder"||op=="menu-entry-get"||op=="menu-entry-set") {
      auto request=Dict();
      if((op=="update-install"||op=="open-folder")&&!DesktopPolicy::AllowCloseAction(closing,recovering,loading,captured,PageFocused(),hidden_check)) {
        result->SetBool("ok",false);result->SetString("error","This action requires a focused menu");Reply(id,result);return true;
      }
      if(op=="assets") {
        static const std::map<std::string,size_t> operations={{"has",2},{"hasMaps",1},{"openRead",2},{"readChunk",1},{"readBinary",1},{"closeRead",1},{"beginWrite",1},{"writeChunk",2},{"finishWrite",1},{"abortWrite",1},{"listRequestedMaps",0},{"removeRequestedMaps",1}};
        if(!data_payload||data_payload->GetType("op")!=VTYPE_STRING||data_payload->GetType("args")!=VTYPE_LIST)return true;
        auto operation=data_payload->GetString("op").ToString();auto list=data_payload->GetList("args");auto it=operations.find(operation);
        if(it==operations.end()||list->GetSize()!=it->second)return true;
        request->SetString("op",operation);request->SetList("args",list->Copy());
      }else{request->SetString("op",op);auto list=CefListValue::Create();
        if(op=="update-install") {
          if(install_confirmation){result->SetBool("ok",false);result->SetString("error","Installation confirmation already open");Reply(id,result);return true;}
          install_confirmation=true;install_reply=id;return true;
        }
        if(op=="menu-entry-set") {
          if(!data_payload||data_payload->GetType("enabled")!=VTYPE_BOOL)return true;
          list->SetBool(0,data_payload->GetBool("enabled"));
        }
        request->SetList("args",list); }
      auto value=CefValue::Create();value->SetDictionary(request);
      auto& worker=op.rfind("update-",0)==0?update_worker:desktop_worker;
      if(worker.Submit(id,worker.epoch.load(),CefWriteJSON(value,JSON_WRITER_DEFAULT)))return true;
      result->SetBool("ok",false);result->SetString("error","Desktop worker unavailable or busy; normal loading can continue");Reply(id,result);return true;
    }
    if(op=="status") {
      if(!data_payload||data_payload->GetType("phase")!=VTYPE_STRING||data_payload->GetType("message")!=VTYPE_STRING)return true;
      std::string phase=data_payload->GetString("phase"),stage=data_payload->GetString("stage"),recovery=data_payload->GetString("recovery");
      if((phase!="ready"&&phase!="loading"&&phase!="warning"&&phase!="error")||
        (stage!="server"&&stage!="map"&&stage!="assets"&&stage!="graphics"&&stage!="game")||
        (recovery!="none"&&recovery!="reload")||(recovery=="reload"&&phase!="error")||data_payload->GetString("message").length()>500||data_payload->GetString("details").length()>2000||data_payload->GetString("code").length()>80)return true;
      if(phase=="error")Release("game-error");
    } else if(op=="core-state") {
#ifdef QRAZY_NATIVE_VULKAN
      long long build=0;int iface=0;bool failed=false;tc_core_state(&build,&iface,&failed);
      result->SetBool("ok",true);result->SetDouble("build",static_cast<double>(build));result->SetInt("interfaceVersion",iface);result->SetBool("updateFailed",failed);
#else
      result->SetBool("ok",false);
#endif
    } else if(op=="restart-game") {
      const bool ok=browser&&!install_confirmation&&DesktopPolicy::AllowCloseAction(closing,recovering,loading,captured,PageFocused(),hidden_check);
      result->SetBool("ok",ok);
      if(ok){close_action="restart";Release("restart");closing=true;browser->GetHost()->CloseBrowser(true);}
    } else if(op=="refresh-game") {
      bool ok=browser&&!closing&&!loading&&!hidden_check&&PageFocused();result->SetBool("ok",ok);
      if(ok){Release("refresh");ResetWorkers();BeginLoad();connect_started=SDL_GetTicks();server_retry.Start(connect_started);server_retry.Attempt(connect_started);popup_visible=false;selection.clear();CancelPreedit();browser->GetHost()->SetAudioMuted(true);browser->ReloadIgnoreCache();}
    } else if(op=="retry") { Retry(); }
    else if(op=="steam-cancel") SteamClaim::Cancel();
    else if(op=="steam-start") {
      const std::string code=data_payload&&data_payload->GetType("code")==VTYPE_STRING?data_payload->GetString("code").ToString():"",url=data_payload&&data_payload->GetType("url")==VTYPE_STRING?data_payload->GetString("url").ToString():"";
      const bool ok=!closing&&SteamClaim::ValidCode(code)&&SteamExternalUrl(url);
      result->SetBool("ok",ok);
      if(!ok)result->SetString("error","Steam login request refused");
      else{
        SDL_OpenURL(url.c_str());
        auto self=CefRefPtr<Client>(this);
        SteamClaim::Start(code,
          [self](const std::string& location){if(self->browser&&!closing)self->browser->GetMainFrame()->LoadURL(location);},
          [self](const char* reason){auto event=Dict();event->SetString("type","steam-failed");event->SetString("reason",reason);self->Send(event);});
      }
    }
    else if(op=="clipboard-write") {
      auto text=data_payload?data_payload->GetString("text").ToString():std::string();
      const bool allowed=DesktopPolicy::AllowClipboardWrite(closing,recovering,loading,SDL_GetKeyboardFocus()==window,hidden_check,text);
      result->SetBool("ok",allowed&&SDL_SetClipboardText(text.c_str()));
      if(!result->GetBool("ok"))result->SetString("error","Clipboard unavailable; focus the game window and try again");
    } else if(op=="diagnostics") {
      auto d=Dict();d->SetString("client",installed_title);d->SetInt("sdlVersion",SDL_GetVersion());
      d->SetString("cefVersion",CEF_VERSION);
      d->SetString("videoDriver",SDL_GetCurrentVideoDriver());d->SetString("glRenderer",menu_presenter.DeviceName());
      d->SetString("glVersion",std::string("Vulkan ")+menu_presenter.DriverInfo());d->SetInt("cefTargetFps",render_rate);
      d->SetInt("swapInterval",pacing.SwapInterval());d->SetDouble("displayScale",SDL_GetWindowDisplayScale(window));
      int w,h;SDL_GetWindowSizeInPixels(window,&w,&h);d->SetInt("pixelWidth",w);d->SetInt("pixelHeight",h);
      d->SetBool("sandboxRequested",true);d->SetBool("gpuSandboxDisabled",true);d->SetBool("gpuSandboxFailuresFatal",false);d->SetBool("mesaDiskCachesDisabled",true);
      d->SetString("verification","Sandbox configuration, not a live per-thread audit. Presentation, input latency and physical GPU performance unverified.");result->SetDictionary("data",d);
    } else if(op=="config-import"||op=="config-export"||op=="model-import") {
      /* /custommodel, /custompickup and config export are typed in the console or chat, also while a match has the window: they need a focused window, not the menu (as on Windows). */
      const bool focused=op=="config-import"?PageFocused():SDL_GetKeyboardFocus()==window;
      bool allowed=!hidden_check&&(!captured||op=="config-export"||op=="model-import")&&!closing&&!recovering&&!loading&&focused&&!DemoDownload::active&&!dialog_active.exchange(true);
      if(!allowed){result->SetBool("ok",false);result->SetString("error","File dialogs require a focused window and no active dialog");Reply(id,result);return true;}
      auto selected=new DialogResult{id,desktop_worker.epoch.load(),op=="config-export",false,{},{}};
      selected->model=op=="model-import";
      static const SDL_DialogFileFilter filter={"Qrazy configuration","cfg"};
      static const SDL_DialogFileFilter model_filter={"GLB model","glb"};
      if(selected->save){
        std::string name=data_payload?data_payload->GetString("name").ToString():"";selected->text=data_payload?data_payload->GetString("text").ToString():"";
        bool valid=name.size()>=5&&name.size()<=100&&name.substr(name.size()-4)==".cfg"&&name.find_first_of("/\\\r\n")==std::string::npos&&selected->text.size()<=1048576&&selected->text.find('\0')==std::string::npos;
        if(!valid){delete selected;dialog_active=false;result->SetBool("ok",false);result->SetString("error","Expected a cfg filename and at most 1 MiB of text");Reply(id,result);return true;}
        selected->path=name;
        Release("export-save");SDL_ShowSaveFileDialog(FileChosen,selected,window,&filter,1,selected->path.c_str());
      }else {if(selected->model)Release("file-picker");SDL_ShowOpenFileDialog(FileChosen,selected,window,selected->model?&model_filter:&filter,1,nullptr,false);}
      return true;
    } else if (op == "release") { Release("release"); return true; }
    else if (op == "clock") result->SetDouble("time", SDL_GetTicksNS()/1e6);
    else if (op == "capture") {
      bool ok = !hidden_check && !closing && !recovering && !loading && !dialog_active && PageFocused() && SDL_GetMouseFocus() == window && SDL_SetWindowRelativeMouseMode(window, true);
      captured = ok;
      if(ok)SDL_StopTextInput(window);
      result->SetBool("ok", ok); result->SetInt("generation", ++generation);
      std::fprintf(stderr, "QRAZY capture-request accepted=%d%s\n", ok, ok ? " (compositor acknowledgement not exposed by SDL)" : SDL_GetError());
    } else if (op == "quit") { Release("quit"); closing = true; browser->GetHost()->CloseBrowser(true); }
    else if (op == "fullscreen-toggle") {
      bool enabled = !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN);
      result->SetBool("ok", !hidden_check && SDL_SetWindowFullscreen(window, enabled));
      result->SetBool("fullscreen", !!(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
    } else if (op == "fullscreen-state") result->SetBool("fullscreen", !!(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
    else if (op == "background-max-fps-get" || op == "background-max-fps-set") {
      if (op == "background-max-fps-get") result->SetDictionary("data", pacing.BackgroundMaxFpsState());
      else if (closing || recovering || loading || hidden_check || SDL_GetKeyboardFocus() != window ||
               !data_payload || data_payload->GetType("value") != VTYPE_INT ||
               !QrazyRender::ValidBackgroundFps(data_payload->GetInt("value"))) {
        result->SetBool("ok", false);
        result->SetString("error", "Return to the focused game and give com_maxfps_background as an integer from 0 to 10000");
      } else {
        const int previous = pacing.background_fps;
        pacing.background_fps = data_payload->GetInt("value");
        if (!pacing.Save()) {
          pacing.background_fps = previous;
          result->SetBool("ok", false);
          result->SetString("error", "Rendering setting could not be saved");
        } else {
#ifdef QRAZY_NATIVE_VULKAN
          tc_set_background_frame_cap(QrazyRender::BackgroundFps(pacing.background_fps, pacing.max_fps));
#endif
          result->SetDictionary("data", pacing.BackgroundMaxFpsState());
          auto event=Dict();event->SetString("type","background-max-fps");
          event->SetDictionary("backgroundMaxFps",pacing.BackgroundMaxFpsState());Send(event);
        }
      }
    }
    else if (op == "vsync-get" || op == "max-fps-get" || op == "vsync-set" || op == "max-fps-set") {
      const bool is_vsync = op == "vsync-get" || op == "vsync-set", is_set = op == "vsync-set" || op == "max-fps-set";
      const bool focused = SDL_GetKeyboardFocus() == window; /* menu or match: the same window */
      if (!is_set) result->SetDictionary("data", is_vsync ? VSyncState() : pacing.MaxFpsState());
      else if (closing || recovering || loading || hidden_check || !focused) { result->SetBool("ok", false); result->SetString("error", "Return to the focused game before changing rendering settings"); }
      else if (!data_payload || (is_vsync ? data_payload->GetType("enabled") != VTYPE_BOOL : data_payload->GetType("value") != VTYPE_INT) || (!is_vsync && (data_payload->GetInt("value") < 30 || data_payload->GetInt("value") > 10000))) {
        result->SetBool("ok", false); result->SetString("error", "Expected a VSync boolean or com_maxfps integer from 30 to 10000");
      } else {
        /* The CEF pacing mode is selected at startup. The native match applies
           the saved value through its live Vulkan frame-cap setting. */
        const FramePacing previous = pacing;
        if (is_vsync) pacing.vsync = data_payload->GetBool("enabled"); else pacing.max_fps = data_payload->GetInt("value");
        if (!pacing.Save()) {
          pacing = previous;
          result->SetBool("ok", false); result->SetString("error", "Rendering setting could not be saved");
        } else {
#ifdef QRAZY_NATIVE_VULKAN
          native_view.SetFrameCap(pacing.vsync ? 0 : pacing.max_fps);
          tc_set_background_frame_cap(QrazyRender::BackgroundFps(pacing.background_fps, pacing.max_fps));
#endif
          SetMenuFrameRate();
          result->SetDictionary("data", is_vsync ? VSyncState() : pacing.MaxFpsState());
          RenderSettingsChanged();
        }
      }
    }
    else return true;
    Reply(id,result);
    return true;
  }
  void Motion(const SDL_MouseMotionEvent& e) {
    if (!captured || !PageFocused()) return;
    auto sample = Dict(); sample->SetInt("generation", generation); sample->SetDouble("time", e.timestamp/1e6); sample->SetDouble("dx", e.xrel); sample->SetDouble("dy", e.yrel);
    if (!pacing.active) { /* normal path unchanged: one message per motion event */
      auto list = CefListValue::Create(); list->SetDictionary(0, sample);
      auto data = Dict(); data->SetString("type", "move"); data->SetList("samples", list); Send(data);
      return;
    }
    move_batch->SetDictionary(move_batch->GetSize(), sample); /* VSync-off pacing only: batched per loop pass */
  }
  CefRefPtr<CefListValue> move_batch = CefListValue::Create(); /* captured-mouse samples from one loop pass go out as one message */
  void FlushMotion() {
    if (!move_batch->GetSize()) return;
    auto list = move_batch; move_batch = CefListValue::Create();
    if (!browser) return;
    auto data = Dict(); data->SetString("type", "move"); data->SetList("samples", list); Send(data);
  }
  /* The window is the match's during a match: never spend a copy on a menu picture then. */
  bool SkipPaint() {
    if (!MatchShown()) return false;
    ++skipped_paints;
    return true;
  }
  /* The last resort: everything a developer needs in one file the player can drop into a chat. Sent nowhere. */
  bool menu_dead = false, report_saved = false;
  void WriteMenuReport() {
    const char* downloads = SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS);
    const char* home = getenv("HOME");
    const auto folder = downloads ? std::filesystem::path(downloads) : std::filesystem::path(home ? home : "/tmp") / "Downloads";
    std::error_code ec; std::filesystem::create_directories(folder, ec);
    std::string header = "Qrazy menu report\nclient " + menu_version + "\ngpu " + menu_presenter.DeviceName() + "\ndriver " + menu_presenter.DriverInfo() + "\n";
    for (const char* name : {"XDG_CURRENT_DESKTOP", "XDG_SESSION_TYPE"}) { const char* value = getenv(name); header += std::string(name) + " " + (value ? value : "?") + "\n"; }
    header += MenuFallback::Tail("/etc/os-release", 2000) + MenuFallback::Tail("/proc/version", 500);
    report_saved = MenuFallback::WriteReport(folder / "qrazy-report.txt", header, prototype_profile);
    std::fprintf(stderr, "QRAZY menu report saved=%d\n", report_saved);
  }
  /* Once per load, when the menu is up and visible: did a real picture arrive? If not, restart with the next way of drawing. */
  void CheckMenuPicture() {
    if (!picture_check_at || SDL_GetTicks() < picture_check_at) return;
    if (closing || hidden_check || loading || recovering || !browser || MatchShown() ||
        (SDL_GetWindowFlags(window) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED))) return;
    picture_check_at = 0;
    if (menu_presenter.Has(MenuPresenter::kView) && !menu_presenter.Flat(MenuPresenter::kView)) {
      menu_method.attempts = 0; MenuFallback::Save(prototype_profile, menu_version, menu_method); return;
    }
    const int failed = menu_method.stage, next = MenuFallback::Next(failed, always_copies);
    std::fprintf(stderr, "QRAZY menu picture blank: method=%d next=%d\n", failed, next);
    if (!MenuFallback::Save(prototype_profile, menu_version, {next, 0})) return; /* unremembered, it would restart forever */
    if (next == MenuFallback::GiveUp) { WriteMenuReport(); menu_dead = true; card_dirty = true; card_key.clear(); return; }
    MenuFallback::KeepLog(prototype_profile, failed, failed == MenuFallback::Shared);
    close_action = "restart"; Release("restart"); closing = true;
  }
  void Painted(PaintElementType type, bool ok, std::chrono::steady_clock::time_point begin) {
    if (type == PET_VIEW) page_stale = false;
    if (ok) { ++copies; dirty = true; }
    else { ++errors; Release("graphics-error"); closing = true; }
    const Uint64 tick = SDL_GetTicks(); ++paints_this_pass;
    if (loop_at && tick - loop_at >= 1000 && tick - stall_logged_at >= 1000) { /* the pump has not returned */
      stall_logged_at = tick;
      std::fprintf(stderr, "QRAZY stall pump-ms=%llu paints=%d paint-ms=%.2f\n", static_cast<unsigned long long>(tick - loop_at), paints_this_pass,
        std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count());
    }
    copy_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-begin).count();
  }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType type, const RectList&, const void* pixels, int w, int h) override {
    SlowCall call("paint");
    if (memory_paint) {
      ++frames;
      if (SkipPaint()) return;
      const unsigned bit = type == PET_VIEW ? 1u : 2u;
      if (copied_this_pass & bit) { dropped_this_pass |= bit; return; }
      copied_this_pass |= bit;
      const auto begin = std::chrono::steady_clock::now();
      Painted(type, menu_presenter.Upload(type == PET_VIEW ? MenuPresenter::kView : MenuPresenter::kPopup, pixels, w, h), begin);
      return;
    }
    ++errors; std::fprintf(stderr, "QRAZY required accelerated rendering missing; CPU paint rejected\n"); closing = true;
  }
  void OnAcceleratedPaint(CefRefPtr<CefBrowser>, PaintElementType type, const RectList&, const CefAcceleratedPaintInfo& info) override {
    SlowCall call("accelerated-paint");
    ++frames;
    if (SkipPaint()) return;
    const auto begin = std::chrono::steady_clock::now();
    bool ok = info.plane_count == 1 && (info.format == CEF_COLOR_TYPE_RGBA_8888 || info.format == CEF_COLOR_TYPE_BGRA_8888) &&
      info.planes[0].offset <= INT32_MAX && info.planes[0].stride <= INT32_MAX;
    if (ok) {
      const auto& p = info.planes[0];
      const auto& r = info.extra.visible_rect;
      ok = menu_presenter.Import(type == PET_VIEW ? MenuPresenter::kView : MenuPresenter::kPopup,
        {p.fd, static_cast<uint32_t>(p.offset), p.stride, info.modifier, info.format == CEF_COLOR_TYPE_BGRA_8888,
         info.extra.coded_size.width, info.extra.coded_size.height, {r.x, r.y, r.width, r.height}});
    }
    Painted(type, ok, begin);
  }
  std::string logged_sizes; /* picture and window size, logged on change: a mismatch looks blurred */
  MenuPresenter::Result Draw() {
    int w = 0, h = 0, pw = 0, ph = 0; SDL_GetWindowSize(window, &w, &h); SDL_GetWindowSizeInPixels(window, &pw, &ph);
    const MenuPresenter::Rect area{popup_rect.x, popup_rect.y, popup_rect.width, popup_rect.height}; /* view coordinates are window pixels */
    const auto result = menu_presenter.Present(MenuPresenter::kView, popup_visible ? &area : nullptr);
    int vw = 0, vh = 0; menu_presenter.Size(MenuPresenter::kView, vw, vh);
    const std::string sizes = "picture=" + std::to_string(vw) + "x" + std::to_string(vh) + " window=" + std::to_string(pw) + "x" + std::to_string(ph) +
      " logical=" + std::to_string(w) + "x" + std::to_string(h) + " scale=" + std::to_string(SDL_GetWindowDisplayScale(window));
    if (result == MenuPresenter::Result::Shown && sizes != logged_sizes) { logged_sizes = sizes; std::fprintf(stderr, "QRAZY menu-picture %s\n", sizes.c_str()); }
    if (result == MenuPresenter::Result::Shown) dirty = false;
    /* A picture of the wrong size is stretched (blurred): tell Chromium the size and scale again, at most twice a second. */
    if (result == MenuPresenter::Result::Shown && !menu_presenter.Fits(MenuPresenter::kView) && SDL_GetTicks() >= scale_retry_at) { scale_retry_at = SDL_GetTicks() + 500; SyncScale(); }
    return result;
  }
  /* The native cards are drawn once per change, not every loop pass. */
  std::vector<uint32_t> card_pixels;
  std::string card_key;
  bool card_dirty = false;
  MenuPresenter::Result DrawCard(const char* title, const char* action, bool confirmation, bool buttons = true) {
    int w = 0, h = 0, lw = 0, lh = 0; SDL_GetWindowSizeInPixels(window, &w, &h); SDL_GetWindowSize(window, &lw, &lh);
    if (w <= 0 || h <= 0) return MenuPresenter::Result::Skipped;
    const std::string key = std::string(title) + '|' + action + '|' + (confirmation ? '1' : '0') + '|' + std::to_string(w) + 'x' + std::to_string(h) + card_update;
    if (key != card_key) {
      card_pixels.resize(static_cast<size_t>(w) * h);
      RecoveryCard(card_pixels.data(), w, h, buttons?lw:0, buttons?lh:0, title, action, confirmation, card_update.c_str());
      if (!menu_presenter.Upload(MenuPresenter::kCard, card_pixels.data(), w, h)) return MenuPresenter::Result::Failed;
      card_key = key; card_dirty = true;
    }
    if (!card_dirty && menu_presenter.HasSurface()) return MenuPresenter::Result::Skipped;
    const auto result = menu_presenter.Present(MenuPresenter::kCard);
    if (result == MenuPresenter::Result::Shown) card_dirty = false;
    return result;
  }
  /* Everything the page was not told while the match had the window. */
  void BackFromMatch() {
    held_keys.clear();
    int count = 0; const bool* keys = SDL_GetKeyboardState(&count);
    for (int i = 0; i < count; ++i) if (keys[i]) held_keys.push_back(static_cast<SDL_Scancode>(i));
    const bool focused = !hidden_check && SDL_GetKeyboardFocus() == window;
    if (focused) SDL_StartTextInput(window);
    page_stale = true; stale_deadline = SDL_GetTicks() + 100; skipped_paints = 0;
    return_started = SDL_GetTicks(); dirty = true; card_dirty = true;
    if (!browser) return;
    auto host = browser->GetHost();
    SyncScale(); host->SetFocus(focused);
    host->SetAudioMuted(!focused || recovering || loading);
    FullscreenState();
    auto data = Dict(); data->SetString("type", "focus"); data->SetBool("focused", focused); Send(data);
    PacingKick("menu-return");
  }
  /* Keys already down when the menu came back (Esc): the page never saw them go down. */
  std::vector<SDL_Scancode> held_keys;
  bool SwallowKey(const SDL_KeyboardEvent& e) {
    auto it = std::find(held_keys.begin(), held_keys.end(), e.scancode);
    if (it == held_keys.end()) return false;
    if (e.type == SDL_EVENT_KEY_DOWN && !e.repeat) { held_keys.erase(it); return false; }
    if (e.type == SDL_EVENT_KEY_UP) held_keys.erase(it);
    return true;
  }
 private:
  IMPLEMENT_REFCOUNTING(Client);
};

int Modifiers(SDL_Keymod mod) {
  int result = 0;
  if (mod & SDL_KMOD_SHIFT) result |= EVENTFLAG_SHIFT_DOWN;
  if (mod & SDL_KMOD_CTRL) result |= EVENTFLAG_CONTROL_DOWN;
  if (mod & SDL_KMOD_ALT) result |= EVENTFLAG_ALT_DOWN;
  if (mod & SDL_KMOD_GUI) result |= EVENTFLAG_COMMAND_DOWN;
  if (mod & SDL_KMOD_CAPS) result |= EVENTFLAG_CAPS_LOCK_ON;
  if (mod & SDL_KMOD_NUM) result |= EVENTFLAG_NUM_LOCK_ON;
  return result;
}
// Hardware positions: SDL USB scancode -> Linux evdev code. CEF expects evdev+8 on Linux.
int Evdev(SDL_Scancode code) {
  static const int letters[] = {30,48,46,32,18,33,34,35,23,36,37,38,50,49,24,25,16,19,31,20,22,47,17,45,21,44};
  if (code >= SDL_SCANCODE_A && code <= SDL_SCANCODE_Z) return letters[code-SDL_SCANCODE_A];
  if (code >= SDL_SCANCODE_1 && code <= SDL_SCANCODE_9) return 2 + code-SDL_SCANCODE_1;
  if (code >= SDL_SCANCODE_F1 && code <= SDL_SCANCODE_F10) return 59 + code-SDL_SCANCODE_F1;
  switch (code) {
    case SDL_SCANCODE_0:return 11; case SDL_SCANCODE_RETURN:return 28; case SDL_SCANCODE_ESCAPE:return 1;
    case SDL_SCANCODE_BACKSPACE:return 14; case SDL_SCANCODE_TAB:return 15; case SDL_SCANCODE_SPACE:return 57;
    case SDL_SCANCODE_MINUS:return 12; case SDL_SCANCODE_EQUALS:return 13; case SDL_SCANCODE_LEFTBRACKET:return 26;
    case SDL_SCANCODE_RIGHTBRACKET:return 27; case SDL_SCANCODE_BACKSLASH:return 43; case SDL_SCANCODE_SEMICOLON:return 39;
    case SDL_SCANCODE_APOSTROPHE:return 40; case SDL_SCANCODE_GRAVE:return 41; case SDL_SCANCODE_COMMA:return 51;
    case SDL_SCANCODE_PERIOD:return 52; case SDL_SCANCODE_SLASH:return 53; case SDL_SCANCODE_CAPSLOCK:return 58;
    case SDL_SCANCODE_F11:return 87; case SDL_SCANCODE_F12:return 88; case SDL_SCANCODE_PRINTSCREEN:return 99;
    case SDL_SCANCODE_SCROLLLOCK:return 70; case SDL_SCANCODE_PAUSE:return 119; case SDL_SCANCODE_INSERT:return 110;
    case SDL_SCANCODE_HOME:return 102; case SDL_SCANCODE_PAGEUP:return 104; case SDL_SCANCODE_DELETE:return 111;
    case SDL_SCANCODE_END:return 107; case SDL_SCANCODE_PAGEDOWN:return 109; case SDL_SCANCODE_RIGHT:return 106;
    case SDL_SCANCODE_LEFT:return 105; case SDL_SCANCODE_DOWN:return 108; case SDL_SCANCODE_UP:return 103;
    case SDL_SCANCODE_KP_0:return 82;case SDL_SCANCODE_KP_1:return 79;case SDL_SCANCODE_KP_2:return 80;case SDL_SCANCODE_KP_3:return 81;
    case SDL_SCANCODE_KP_4:return 75;case SDL_SCANCODE_KP_5:return 76;case SDL_SCANCODE_KP_6:return 77;case SDL_SCANCODE_KP_7:return 71;case SDL_SCANCODE_KP_8:return 72;case SDL_SCANCODE_KP_9:return 73;
    case SDL_SCANCODE_KP_ENTER:return 96;case SDL_SCANCODE_KP_PLUS:return 78;case SDL_SCANCODE_KP_MINUS:return 74;case SDL_SCANCODE_KP_MULTIPLY:return 55;case SDL_SCANCODE_KP_DIVIDE:return 98;case SDL_SCANCODE_KP_PERIOD:return 83;case SDL_SCANCODE_NONUSBACKSLASH:return 86;
    case SDL_SCANCODE_LCTRL:return 29; case SDL_SCANCODE_RCTRL:return 97; case SDL_SCANCODE_LSHIFT:return 42;
    case SDL_SCANCODE_RSHIFT:return 54; case SDL_SCANCODE_LALT:return 56; case SDL_SCANCODE_RALT:return 100;
    case SDL_SCANCODE_LGUI:return 125; case SDL_SCANCODE_RGUI:return 126;
    default:return 0;
  }
}
int VirtualKey(SDL_Scancode code) {
  if (code >= SDL_SCANCODE_A && code <= SDL_SCANCODE_Z) return 'A'+code-SDL_SCANCODE_A;
  if (code >= SDL_SCANCODE_1 && code <= SDL_SCANCODE_9) return '1'+code-SDL_SCANCODE_1;
  if (code >= SDL_SCANCODE_F1 && code <= SDL_SCANCODE_F12) return 0x70+code-SDL_SCANCODE_F1;
  switch (code) {
    case SDL_SCANCODE_KP_0:return 96;case SDL_SCANCODE_KP_1:return 97;case SDL_SCANCODE_KP_2:return 98;case SDL_SCANCODE_KP_3:return 99;
    case SDL_SCANCODE_KP_4:return 100;case SDL_SCANCODE_KP_5:return 101;case SDL_SCANCODE_KP_6:return 102;case SDL_SCANCODE_KP_7:return 103;case SDL_SCANCODE_KP_8:return 104;case SDL_SCANCODE_KP_9:return 105;
    case SDL_SCANCODE_KP_ENTER:return 13;case SDL_SCANCODE_KP_PLUS:return 107;case SDL_SCANCODE_KP_MINUS:return 109;case SDL_SCANCODE_KP_MULTIPLY:return 106;case SDL_SCANCODE_KP_DIVIDE:return 111;case SDL_SCANCODE_KP_PERIOD:return 110;case SDL_SCANCODE_NONUSBACKSLASH:return 226;
    case SDL_SCANCODE_0:return '0'; case SDL_SCANCODE_RETURN:return 13; case SDL_SCANCODE_ESCAPE:return 27;
    case SDL_SCANCODE_BACKSPACE:return 8; case SDL_SCANCODE_TAB:return 9; case SDL_SCANCODE_SPACE:return 32;
    case SDL_SCANCODE_LEFT:return 37; case SDL_SCANCODE_UP:return 38; case SDL_SCANCODE_RIGHT:return 39; case SDL_SCANCODE_DOWN:return 40;
    case SDL_SCANCODE_LCTRL:case SDL_SCANCODE_RCTRL:return 17; case SDL_SCANCODE_LSHIFT:case SDL_SCANCODE_RSHIFT:return 16;
    case SDL_SCANCODE_LALT:case SDL_SCANCODE_RALT:return 18; case SDL_SCANCODE_LGUI:return 91; case SDL_SCANCODE_RGUI:return 92;
    case SDL_SCANCODE_DELETE:return 46; case SDL_SCANCODE_INSERT:return 45; case SDL_SCANCODE_HOME:return 36; case SDL_SCANCODE_END:return 35;
    case SDL_SCANCODE_PAGEUP:return 33; case SDL_SCANCODE_PAGEDOWN:return 34; case SDL_SCANCODE_GRAVE:return 192;
    case SDL_SCANCODE_MINUS:return 189; case SDL_SCANCODE_EQUALS:return 187; case SDL_SCANCODE_LEFTBRACKET:return 219;
    case SDL_SCANCODE_RIGHTBRACKET:return 221; case SDL_SCANCODE_BACKSLASH:return 220; case SDL_SCANCODE_SEMICOLON:return 186;
    case SDL_SCANCODE_APOSTROPHE:return 222; case SDL_SCANCODE_COMMA:return 188; case SDL_SCANCODE_PERIOD:return 190; case SDL_SCANCODE_SLASH:return 191;
    default:return 0;
  }
}
int MouseModifiers() {
  int mod = Modifiers(SDL_GetModState()); Uint32 buttons = SDL_GetMouseState(nullptr,nullptr);
  if (buttons & SDL_BUTTON_LMASK) mod |= EVENTFLAG_LEFT_MOUSE_BUTTON;
  if (buttons & SDL_BUTTON_RMASK) mod |= EVENTFLAG_RIGHT_MOUSE_BUTTON;
  if (buttons & SDL_BUTTON_MMASK) mod |= EVENTFLAG_MIDDLE_MOUSE_BUTTON;
  return mod;
}
void Keyboard(Client* client, const SDL_KeyboardEvent& event) {
  if (!client->browser) return;
  bool down = event.type == SDL_EVENT_KEY_DOWN;
  if ((event.mod & SDL_KMOD_ALT) && !(event.mod & SDL_KMOD_CTRL) && event.scancode == SDL_SCANCODE_F4) {
    if (down && !event.repeat) { client->Release("shortcut-close"); closing = true; } return;
  }
  if ((event.mod & SDL_KMOD_ALT) && event.scancode == SDL_SCANCODE_RETURN) {
    if (down && !event.repeat) SDL_SetWindowFullscreen(window, !(SDL_GetWindowFlags(window)&SDL_WINDOW_FULLSCREEN));
    return;
  }
  if((client->recovering||client->loading)&&down&&!event.repeat){if(event.scancode==SDL_SCANCODE_U)client->CardUpdate();else if(event.scancode==SDL_SCANCODE_Q)client->CardQuit();}
  if(client->recovering){if(down&&!event.repeat&&event.scancode==SDL_SCANCODE_R)client->Retry();return;}
  if(client->loading)return;
  if(down&&!event.repeat&&(event.mod&SDL_KMOD_CTRL)&&!(event.mod&(SDL_KMOD_ALT|SDL_KMOD_GUI))&&!captured&&PageFocused()) {
    if(event.scancode==SDL_SCANCODE_V){char* text=SDL_GetClipboardText();if(text){if(strlen(text)<=1048576)client->browser->GetHost()->ImeCommitText(text,CefRange(UINT32_MAX,UINT32_MAX),0);SDL_free(text);}return;}
    // Without a DOM selection the key goes to the page: the console's selection is drawn by the game, not by Chromium.
    if((event.scancode==SDL_SCANCODE_C||event.scancode==SDL_SCANCODE_X)&&!client->selection.empty()){SDL_SetClipboardText(client->selection.c_str());if(event.scancode==SDL_SCANCODE_X)client->browser->GetMainFrame()->Cut();return;}
  }
  // Native capture has no Chromium pointer-lock Escape interception. Deliver
  // both edges to the game's existing menu/chat/console handlers; their release
  // operation frees SDL capture and menu resume happens on keyup.
  // Leave compositor shortcuts ungrabbed. No keyboard grab/shortcut-inhibit request.
  CefKeyEvent key; key.type = down ? KEYEVENT_RAWKEYDOWN : KEYEVENT_KEYUP;
  key.windows_key_code = VirtualKey(event.scancode); key.native_key_code = Evdev(event.scancode) + 8;
  key.modifiers = Modifiers(event.mod);
  if(event.scancode>=SDL_SCANCODE_KP_DIVIDE&&event.scancode<=SDL_SCANCODE_KP_PERIOD)key.modifiers|=EVENTFLAG_IS_KEY_PAD;
  if(event.scancode==SDL_SCANCODE_LSHIFT||event.scancode==SDL_SCANCODE_LCTRL||event.scancode==SDL_SCANCODE_LALT||event.scancode==SDL_SCANCODE_LGUI)key.modifiers|=EVENTFLAG_IS_LEFT;
  if(event.scancode==SDL_SCANCODE_RSHIFT||event.scancode==SDL_SCANCODE_RCTRL||event.scancode==SDL_SCANCODE_RALT||event.scancode==SDL_SCANCODE_RGUI)key.modifiers|=EVENTFLAG_IS_RIGHT;
  key.is_system_key = !!(event.mod & SDL_KMOD_ALT);
  if (event.repeat) key.modifiers |= EVENTFLAG_IS_REPEAT;
  if (key.windows_key_code) client->browser->GetHost()->SendKeyEvent(key);
  if (down && (event.scancode == SDL_SCANCODE_RETURN || event.scancode == SDL_SCANCODE_KP_ENTER || event.scancode == SDL_SCANCODE_TAB || event.scancode == SDL_SCANCODE_BACKSPACE)) {
    key.type = KEYEVENT_CHAR; key.character = key.unmodified_character = static_cast<char16_t>(key.windows_key_code);
    client->browser->GetHost()->SendKeyEvent(key);
  }
}
} // namespace

// Only the tiny process entry point may remain on Chromium's fork stack.
// Keep application/browser work in a separate stack-protected, non-inlined frame.
NOINLINE int RunBrowser(int argc, char** argv, const CefMainArgs& args, CefRefPtr<App> app,
                       const std::filesystem::path& executable) {
  // Mesa 26.2 creates cache queues even with MESA_SHADER_CACHE_DISABLE=true.
  // Their pthread_setschedparam calls target other threads and violate CEF's
  // GPU seccomp policy. Disable all disk-cache backends, not the sandbox.
  setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
  setenv("MESA_DISK_CACHE_MULTI_FILE", "false", 1);
  setenv("MESA_DISK_CACHE_DATABASE", "false", 1);
  setenv("MESA_DISK_CACHE_SINGLE_FILE", "false", 1);
  for (int i=1;i<argc;++i) if (std::string_view(argv[i]) == "--localhost") localhost_launch = true;
  auto cache_root=getenv("QRAZY_ROOT")?std::filesystem::path(getenv("QRAZY_ROOT")):executable.parent_path();
  setenv("XDG_CACHE_HOME", (cache_root / ProfileName() / "cache-graphics").c_str(), 1);
#ifdef QRAZY_NATIVE_VULKAN
  if (argc == 2 && std::string_view(argv[1]) == "--native-core-check") {
    if (tc_prepare_core()) return 0;
    char reason[512] = "Verified native core unavailable";
    tc_take_error(reason, sizeof(reason));
    std::fprintf(stderr, "QRAZY %s\n", reason);
    return 4;
  }
#endif
  if(argc==2&&std::string(argv[1])=="--desktop-worker-check") {
    auto fixture=executable/("worker-fixture-"+std::to_string(getpid()));
    if(std::filesystem::exists(fixture)||!std::filesystem::create_directory(fixture))return 25;
    {ProfileLock first,second;if(!first.Acquire(fixture)||second.Acquire(fixture))return 27;}
    {ProfileLock again;if(!again.Acquire(fixture))return 28;}
    bool ok=false;
    {
      DesktopWorker worker;
      if(worker.Start(executable,fixture)) {
        auto exchange=[&](int id,const std::string& request){
          if(!worker.Submit(id,worker.epoch.load(),request))return CefRefPtr<CefDictionaryValue>();
          auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
          while(std::chrono::steady_clock::now()<deadline){for(auto& job:worker.Take())if(job.id==id){auto value=CefParseJSON(job.response,JSON_PARSER_RFC);if(value&&value->GetType()==VTYPE_DICTIONARY)return value->GetDictionary();}std::this_thread::sleep_for(std::chrono::milliseconds(1));}
          return CefRefPtr<CefDictionaryValue>();
        };
        auto reply=exchange(1,"{\"op\":\"beginWrite\",\"args\":[{\"kind\":\"map\",\"key\":\"fixture\",\"size\":5}]}");
        if(reply&&reply->GetBool("ok")){auto token=reply->GetDictionary("data")->GetString("token").ToString();
          reply=exchange(2,"{\"op\":\"writeChunk\",\"args\":[\""+token+"\",\"aGVsbG8=\"]}");
          if(reply&&reply->GetBool("ok")){worker.Reset();reply=exchange(3,"{\"op\":\"has\",\"args\":[\"map\",\"fixture\"]}");ok=reply&&reply->GetBool("ok")&&!reply->GetBool("data");}
        }
      }
    }
    std::filesystem::remove_all(fixture);
    std::fprintf(stderr,"DESKTOP native worker check=%s; no SDL/browser initialization or live profile\n",ok?"passed":"failed");return ok?0:26;
  }
  if (argc==2 && std::string(argv[1])=="--policy-check") {
    for (auto hz : {59.94, 60.0, 74.99, 75.0, 119.88, 144.0, 165.0, 239.76, 360.0, 500.0}) {
      int rate = RateForRefresh(hz);
      if (rate < hz || rate >= hz+1) return 23;
    }
    if (RateForRefresh(0) || RateForRefresh(-1) || RateForRefresh(std::numeric_limits<double>::infinity()) ||
        RateForRefresh(std::numeric_limits<double>::quiet_NaN())) return 24;
    std::vector<const char*> good, bad;
    if (Localhost()) {
      good={Origin(),"https://qrazy.localhost:5173/path?query=1"};
      bad={"http://localhost:5173/","https://qrazy.localhost:5174/","https://qrazy-game.onrender.com/","http://localhost/","http://localhost:5174/","http://localhost.evil.example:5173/","http://user@localhost:5173/","http://127.0.0.1:5173/"};
    } else {
      good={Origin(),"https://qrazy-game.onrender.com/path?query=1","https://qrazy-game.onrender.com:443/"};
      bad={"http://qrazy-game.onrender.com/","https://qrazy-game.onrender.com.evil.example/","https://evil.example/?q=https://qrazy-game.onrender.com/","https://user@qrazy-game.onrender.com/","https://qrazy-game.onrender.com:444/","blob:https://qrazy-game.onrender.com/test","https://qrazy.localhost:5173/","file:///tmp/test.html","https://qrazy-game.onrender.com./"};
    }
    for(auto url:good) if(!Trusted(url)) return 20;
    for(auto url:bad) if(Trusted(url)) return 21;
    std::fprintf(stderr,"POLICY trusted-origin cases passed (no SDL or browser initialization)\n"); return 0;
  }
  for (int i=1;i<argc;++i) {
    if (std::string(argv[i]) == "--background-check") hidden_check = true;
    else if (std::string(argv[i]) == "--localhost") continue;
    else { std::fprintf(stderr, "QRAZY unknown browser-process argument rejected: %s\n", argv[i]); return 3; }
  }
  if (localhost_launch) {
#ifdef QRAZY_NATIVE_VULKAN
    if (!nc::privateServer::identity().ready()) {
      std::fprintf(stderr, "QRAZY private server identity unavailable\n");
      return 4;
    }
    const auto home = std::filesystem::path(getenv("HOME"))/".config/qrazy/private-v1/browser";
    const auto data = home/".local/share";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(data/"pki/nssdb/cert9.db", ec) ||
        setenv("HOME", home.c_str(), 1) || setenv("XDG_DATA_HOME", data.c_str(), 1) ||
        setenv("XDG_CONFIG_HOME", (home/".config").c_str(), 1) ||
        setenv("XDG_CACHE_HOME", (home/".cache").c_str(), 1)) {
      std::fprintf(stderr, "QRAZY isolated private browser profile unavailable\n");
      return 4;
    }
#else
    return 4;
#endif
  }
  auto profile_root=executable;
  const char* version=getenv("QRAZY_INSTALLED_VERSION");
  if(!version||!getenv("QRAZY_ROOT")){std::fprintf(stderr,"Launch using the distribution launch.sh so signatures and recovery are verified first\n");return 4;}
  installed_title="Qrazy v"+std::string(version);
  if(std::string(version).find("-local")!=std::string::npos)installed_title="devQrazy"; /* local test builds */
  if(const char* configured=getenv("QRAZY_ROOT")) {
    std::error_code ec;auto candidate=std::filesystem::canonical(configured,ec);
    if(!ec&&std::filesystem::is_directory(candidate))profile_root=candidate;
    else { std::fprintf(stderr,"QRAZY invalid isolated root\n");return 4; }
  }
  prototype_profile=profile_root/ProfileName();
  std::error_code profile_error;std::filesystem::create_directories(prototype_profile,profile_error);
  if(profile_error||std::filesystem::is_symlink(prototype_profile)){std::fprintf(stderr,"QRAZY unsafe/unavailable profile directory\n");return 4;}
  chmod(prototype_profile.c_str(),0700);signal(SIGPIPE,SIG_IGN);
  ProfileLock profile_lock;
  if(!profile_lock.Acquire(prototype_profile)){std::fprintf(stderr,"QRAZY profile already in use or unavailable; close its existing client before relaunching\n");return 4;}
#ifdef QRAZY_NATIVE_VULKAN
  struct CoreUpdateWait { ~CoreUpdateWait() { tc_core_wait(); } } core_update_wait;
  const bool core_staging = Localhost();
  tc_core_prepare((prototype_profile/(core_staging ? "core-private-v1" : "core-updates-v11")).string().c_str(), !hidden_check, core_staging);
  if (!tc_prepare_core()) {
    char reason[512] = "Verified native core unavailable";
    tc_take_error(reason, sizeof(reason));
    std::fprintf(stderr, "QRAZY %s\n", reason);
    return 4;
  }
  native_view.InstallHub();
#endif
  if(!desktop_worker.Start(executable,prototype_profile,&update_worker))std::fprintf(stderr,"QRAZY desktop worker unavailable; browser loading fallback retained\n");
  if(!hidden_check) {
    /* Frame pacing for VSync off. The marker file is removed on a clean exit; if it is still there
       next start, the experiment is switched off again. */
    pacing.Load(prototype_profile);
#ifdef QRAZY_NATIVE_VULKAN
    tc_set_background_frame_cap(QrazyRender::BackgroundFps(pacing.background_fps, pacing.max_fps));
#endif
    if(!pacing.vsync) {
      pacing.active=pacing_clock.Start();
      if(pacing.active){pacing_clock.SetSpin(true);pacing.MarkRunning();std::fprintf(stderr,"QRAZY frame pacing for VSync off active\n");}
      else std::fprintf(stderr,"QRAZY pacing clock unavailable; VSync stays on\n");
    }
  }
  // Configure flags inside CefApp rather than accepting arbitrary runtime security flags.
  SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER,"1");
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland"); SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SYSTEM_SCALE, "0"); SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SPEED_SCALE, "1");
  SDL_SetHint(SDL_HINT_MOUSE_AUTO_CAPTURE, "0");
  SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
  SDL_SetHint(SDL_HINT_APP_ID, "qrazy-sdl-cef");
  if (!SDL_Init(SDL_INIT_VIDEO)) return 4;
  auto flags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | (hidden_check ? SDL_WINDOW_HIDDEN : 0);
  window = SDL_CreateWindow(installed_title.c_str(), 1280, 800, flags);
  if (!window) { std::fprintf(stderr, "QRAZY SDL: %s\n", SDL_GetError()); return 5; }
  if(!hidden_check)saved_window.Restore();
  render_rate = DisplayRenderRate();
  if (!render_rate) { std::fprintf(stderr, "QRAZY display refresh unavailable; refusing arbitrary FPS fallback\n"); return 5; }
  if (!menu_presenter.Init(window, !pacing.active)) return 5;
  if (!hidden_check) SDL_StartTextInput(window);
#ifdef QRAZY_NATIVE_VULKAN
  native_view.SetWindowTaker([] { menu_presenter.Release(); });
#endif
  std::fprintf(stderr, "QRAZY SDL=%s version=%d hidden=%d renderer=%s vsync=%d\n", SDL_GetCurrentVideoDriver(), SDL_GetVersion(), hidden_check, menu_presenter.DeviceName(), !pacing.active);
  amd_mesa_renderer = menu_presenter.AmdGpu();
  menu_version = version;
  always_copies = menu_presenter.NvidiaDriver();
  menu_method = MenuFallback::Begin(MenuFallback::Load(prototype_profile, menu_version), always_copies);
  if (menu_method.stage != MenuFallback::Shared) MenuFallback::Save(prototype_profile, menu_version, menu_method);
  memory_paint = always_copies || menu_method.stage != MenuFallback::Shared;
  std::fprintf(stderr, "QRAZY menu-method=%d\n", menu_method.stage);
  std::fprintf(stderr, "QRAZY memory-paint=%d dma-buf-import=%d\n", memory_paint, menu_presenter.CanImport());
  std::fprintf(stderr, "QRAZY graphics-candidate=gpu-sandbox-workaround-seq7 CEF-angle=%s GPU-sandbox=disabled renderer-sandbox=enabled software-rasterizer=disabled AMD-video-acceleration=%s AMD-ANGLE-async-cleanup=%s\n", menu_method.stage == MenuFallback::Software ? "swiftshader" : Angle(), amd_mesa_renderer ? "disabled" : "default", amd_mesa_renderer ? "disabled" : "default");
  CefSettings settings; settings.windowless_rendering_enabled = true; settings.no_sandbox = false; settings.command_line_args_disabled = true;
  CefString(&settings.root_cache_path) = prototype_profile.string();
  CefString(&settings.cache_path) = prototype_profile.string();
  CefString(&settings.log_file) = (prototype_profile/"chromium.log").string();
  if (menu_method.stage != MenuFallback::Shared) settings.log_severity = LOGSEVERITY_INFO; /* for the report */
  // Keep session cookies transient; game/server owns remember-me policy.
  CefString(&settings.resources_dir_path) = executable.string(); CefString(&settings.locales_dir_path) = (executable/"locales").string();
  if (!CefInitialize(args, settings, app, nullptr)) return 6;
  int result = 0;
  {
    CefRefPtr<Client> client = new Client;
    CefWindowInfo info; info.SetAsWindowless(0); info.shared_texture_enabled = !memory_paint; info.external_begin_frame_enabled = pacing.active;
    CefBrowserSettings bs; bs.windowless_frame_rate = pacing.active ? pacing.Target(render_rate) : render_rate; bs.background_color = CefColorSetARGB(255,0,0,0);
    auto preferences = CefDictionaryValue::Create();
#ifdef QRAZY_NATIVE_VULKAN
    preferences->SetBool("nativeReplay", true);
    preferences->SetBool("nativeReplayTracks", true);
#endif
    preferences->SetInt("desktopClock", QrazyDate::DesktopClock());
    if (!CefBrowserHost::CreateBrowser(info, client, Origin(), bs, preferences, nullptr)) return 7;
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(25);
    auto inspect_at = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    bool inspected=false;
    bool close_sent = false;
    auto last_present = std::chrono::steady_clock::now();
    auto refresh_at = std::chrono::steady_clock::now();
    bool match_was_shown = false;
    const bool hide_page = std::getenv("QRAZY_HIDE_PAGE") != nullptr;
    const bool trace_input = std::getenv("QRAZY_NC_BENCH") != nullptr;
    std::chrono::steady_clock::time_point pass_began{};
    double last_cef = 0, last_other = 0, report_pump_ms = 0;
    std::chrono::steady_clock::time_point report_at{};
    const auto open_demo = [&](const char* path) {
      if (!client->browser || !Trusted(client->browser->GetMainFrame()->GetURL())) return;
      const std::string js = DemoDrop::Script(path);
      if (!js.empty()) client->browser->GetMainFrame()->ExecuteJavaScript(js, "qrazy-demo-drop", 0);
    };
    DemoOpen::Inbox demo_inbox;
    if (!hidden_check && !demo_inbox.Start(prototype_profile)) std::fprintf(stderr, "QRAZY demo files cannot be opened by double-click in this run\n");
    while (!closed) {
      ++passes;
      if (demo_inbox.Ready() && !client->loading && !client->recovering && !closing) {
        const auto demo = demo_inbox.Take();
        DemoOpen::Raise(window, demo.second);
        open_demo(demo.first.c_str());
      }
      loop_at = SDL_GetTicks(); paints_this_pass = 0; copied_this_pass = dropped_this_pass = 0;
      const auto pump_begin=std::chrono::steady_clock::now();
#ifdef QRAZY_NATIVE_VULKAN
      nc::statCefStart.store(int64_t(SDL_GetTicksNS()), std::memory_order_relaxed);
#endif
      CefDoMessageLoopWork();
#ifdef QRAZY_NATIVE_VULKAN
      nc::statCefEnd.store(int64_t(SDL_GetTicksNS()), std::memory_order_relaxed);
      appInputService();
#endif
      const auto cef_done=std::chrono::steady_clock::now();
      if(trace_input){SlowCall::Add("LOOP CefDoMessageLoopWork",std::chrono::duration<double,std::milli>(cef_done-pump_begin).count());if(cef_done>=report_at){if(report_at.time_since_epoch().count())SlowCall::Report((pump_ms-report_pump_ms)/60),report_pump_ms=pump_ms;if(client->browser)if(auto f=client->browser->GetMainFrame())f->ExecuteJavaScript(R"QJS((function(){var q=window.__qs;var nm=function(f){try{return typeof f==="function"?(f.name||String(f).replace(/\s+/g," ").slice(0,60)):"str"}catch(e){return"?"}};var hit=function(m,f){var k=nm(f);m[k]=(m[k]||0)+1};if(!q){q=window.__qs={raf:{},to:{},iv:{},fe:0,loaf:{},loafN:0,loafMs:0,last:performance.now()};var r=window.requestAnimationFrame;window.requestAnimationFrame=function(f){hit(q.raf,f);return r.call(window,f)};var t=window.setTimeout;window.setTimeout=function(f){hit(q.to,f);return t.apply(window,arguments)};var i=window.setInterval;window.setInterval=function(f){hit(q.iv,f);return i.apply(window,arguments)};var fe=window.fetch;if(fe)window.fetch=function(){q.fe++;return fe.apply(window,arguments)};try{new PerformanceObserver(function(l){l.getEntries().forEach(function(e){q.loafN++;q.loafMs+=e.duration;(e.scripts||[]).forEach(function(s){var k=Math.round(s.duration)>0?(s.sourceFunctionName||"?")+" "+String(s.sourceURL||"").split("?")[0].split("/").pop()+":"+s.sourceCharPosition+" "+String(s.invoker||"").split("/").pop():"";if(k)q.loaf[k]=(q.loaf[k]||0)+s.duration})})}).observe({type:"long-animation-frame"})}catch(e){}console.warn("page-stats installed");return}var n=(performance.now()-q.last)/1000;var top=function(m,d){return Object.keys(m).sort(function(a,b){return m[b]-m[a]}).slice(0,4).map(function(k){return k+"="+(d?(m[k]/n).toFixed(1)+"/s":Math.round(m[k])+"ms")}).join(" ; ")};console.warn("page-stats "+document.visibilityState+" qtcOn="+window.__qtcOn+" nodes="+document.getElementsByTagName("*").length+" heapMB="+(performance.memory?(performance.memory.usedJSHeapSize/1048576).toFixed(0):"?")+" fetch/s="+(q.fe/n).toFixed(1)+" loaf="+q.loafN+" ("+Math.round(q.loafMs)+"ms) | raf: "+top(q.raf,1)+" | timeout: "+top(q.to,1)+" | interval-set: "+top(q.iv,0).replace(/ms/g,"")+" | loaf-scripts: "+top(q.loaf,0));q.raf={};q.to={};q.iv={};q.fe=0;q.loaf={};q.loafN=0;q.loafMs=0;q.last=performance.now()})();)QJS",kFreezeLogUrl,0);report_at=cef_done+std::chrono::seconds(60);}}
      client->PumpDesktop();client->PumpRetry();
#ifdef QRAZY_NATIVE_VULKAN
      if (client->browser) native_view.Pump(window, client->browser->GetMainFrame(), dialog_active);
#endif
      /* Bench mode: a pass that kept mouse input from the match, and where the time went. */
      if(trace_input){
        const auto ms=[](auto a,auto b){return std::chrono::duration<double,std::milli>(b-a).count();};
        const double pass=pass_began.time_since_epoch().count()?ms(pass_began,pump_begin):0;
        if(MatchShown()&&(pass>10||last_cef+last_other>10)){
          const time_t wall=time(nullptr);char at[16]="";if(const tm* local=localtime(&wall))strftime(at,sizeof at,"%H:%M:%S",local);
          std::fprintf(stderr,"hitch %s input held %.1f ms (page work %.1f, client work %.1f)\n",at,pass,last_cef,last_other);
        }
        last_cef=ms(pump_begin,cef_done);last_other=ms(cef_done,std::chrono::steady_clock::now());pass_began=pump_begin;
      }
      /* Before this pass's events, so a key still held from the match never reaches the page. */
      /* Experiment (QRAZY_HIDE_PAGE=1): while a match is shown, tell Chromium the page is hidden so it stops compositing and painting it. */
      if (hide_page && client->browser && match_was_shown != MatchShown()) client->browser->GetHost()->WasHidden(!match_was_shown);
      if (match_was_shown && !MatchShown()) client->BackFromMatch();
      match_was_shown = MatchShown();
      pump_ms+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-pump_begin).count();
      // Also catch refresh changes that do not move or resize the window.
      if (std::chrono::steady_clock::now() >= refresh_at) {
        int rate = DisplayRenderRate();
        if (rate && rate != render_rate) {
          render_rate = rate;
          client->SetMenuFrameRate();
        } else if (!rate) {
          std::fprintf(stderr, "QRAZY display refresh unavailable; retaining last known target=%d\n", render_rate);
        }
        refresh_at = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      }
      if (hidden_check && !inspected && std::chrono::steady_clock::now()>inspect_at) {
        auto data=Dict();data->SetString("type","inspect");client->Send(data);inspected=true;
      }
      if (hidden_check && std::chrono::steady_clock::now() > end) closing = true;
      if (!hidden_check) { // no screen sleep while the game window is active
        static bool awake = false;
        const bool want = (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) && !(SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED);
        if (want != awake) { awake = want; if (want) { if (!SDL_DisableScreenSaver()) std::fprintf(stderr, "QRAZY idle inhibition request failed: %s\n", SDL_GetError()); } else SDL_EnableScreenSaver(); }
      }
      SDL_Event event;
      while (SDL_PollEvent(&event)) {
        if (hidden_check) continue; // Never act on input, focus or cursor during background checks.
        if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) closing = true;
        const bool focus_lost = event.type == SDL_EVENT_WINDOW_FOCUS_LOST || event.type == SDL_EVENT_WINDOW_MINIMIZED;
        const bool focus_gained = event.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
        // The page still plays vote announcements while the native match owns the window.
        if ((focus_lost || focus_gained) && client->browser && event.window.windowID == SDL_GetWindowID(window)) {
          client->browser->GetHost()->SetAudioMuted(focus_lost || client->recovering || client->loading || appReplayActive());
        }
        if (event.type == SDL_EVENT_DROP_FILE) {
          open_demo(event.drop.data);
          continue;
        }
#ifdef QRAZY_NATIVE_VULKAN
        if (native_view.Shown()) {
          if (client->cursor) { SDL_SetCursor(SDL_GetDefaultCursor()); SDL_DestroyCursor(client->cursor); client->cursor=nullptr; } /* a hand left over from the menu */
          // The match has the window: its input goes there. The page is brought up to date on return.
          if (SDL_GetWindowFromEvent(&event) == window) {
            native_view.Event(window, event);
            if (event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST) saved_window.Observe(); /* never per input event */
          }
          continue;
        }
#endif
        if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) && client->SwallowKey(event.key)) continue;
        if (event.type == SDL_EVENT_WINDOW_EXPOSED || event.type == SDL_EVENT_WINDOW_RESTORED || event.type == SDL_EVENT_WINDOW_SHOWN) client->dirty = client->card_dirty = true;
        if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) client->dirty = true;
        if (focus_lost) {
          client->ConfirmInstall(false);
          if (client->browser) client->browser->GetHost()->SetFocus(false);
          client->Release("focus");client->selection.clear();client->CancelPreedit();
          auto data=Dict(); data->SetString("type","focus"); data->SetBool("focused",false); client->Send(data);
        }
        if (focus_gained) {
          if(!captured)SDL_StartTextInput(window);
          if (client->browser) { client->browser->GetHost()->SetFocus(true); client->PacingKick("focus-gained"); }
          auto data=Dict(); data->SetString("type","focus"); data->SetBool("focused",true); client->Send(data);
        }
        if (event.type == SDL_EVENT_WINDOW_RESIZED || event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
          if (client->browser) { client->SyncScale(); /* a fractional scale can change the pixel size without a scale event */ }
        }
        if(event.type==SDL_EVENT_WINDOW_MOVED||event.type==SDL_EVENT_WINDOW_RESIZED||event.type==SDL_EVENT_WINDOW_MAXIMIZED||event.type==SDL_EVENT_WINDOW_RESTORED||event.type==SDL_EVENT_WINDOW_ENTER_FULLSCREEN||event.type==SDL_EVENT_WINDOW_LEAVE_FULLSCREEN)saved_window.Observe();
        if((event.type==SDL_EVENT_WINDOW_MAXIMIZED||event.type==SDL_EVENT_WINDOW_RESTORED||event.type==SDL_EVENT_WINDOW_ENTER_FULLSCREEN||event.type==SDL_EVENT_WINDOW_LEAVE_FULLSCREEN)&&client->browser){client->SyncScale();}
        if(event.type==SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED||event.type==SDL_EVENT_WINDOW_DISPLAY_CHANGED){if(client->browser){client->SyncScale();}}
        if(event.type==SDL_EVENT_TEXT_EDITING&&client->browser&&!captured&&!client->recovering&&!client->loading) {
          CefString text(event.edit.text);auto utf16=text.ToString16();
          if(SlowCall::On())SlowCall::Add(utf16.empty()?(client->composing?"ime-edit cancel":"ime-edit finish"):"ime-edit set",0);
          auto index=[&](int points){size_t n=0;for(int i=0;i<std::max(0,points)&&n<utf16.size();++i){char16_t c=utf16[n++];if(c>=0xd800&&c<=0xdbff&&n<utf16.size()&&utf16[n]>=0xdc00&&utf16[n]<=0xdfff)++n;}return static_cast<uint32_t>(n);};
          if(utf16.empty()){
            // Wayland can end a batch without preedit. OSR cancel sends an empty
            // SetComposition, which Blink can reject and send back as another cancel.
            if(client->composing)client->CancelPreedit();
            else client->browser->GetHost()->ImeFinishComposingText(true);
          }
          else {client->composing=true;CefCompositionUnderline line;line.range=CefRange(0,utf16.size());line.color=CefColorSetARGB(255,255,255,255);line.thick=false;
            client->browser->GetHost()->ImeSetComposition(text,{line},CefRange(UINT32_MAX,UINT32_MAX),CefRange(index(event.edit.start),index(event.edit.start+std::max(0,event.edit.length))));}
        }
        if (event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN || event.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) client->FullscreenState();
        if(client->install_confirmation){
          if(event.type==SDL_EVENT_KEY_DOWN&&!event.key.repeat){
            if(event.key.scancode==SDL_SCANCODE_ESCAPE)client->ConfirmInstall(false);
            else if(event.key.scancode==SDL_SCANCODE_RETURN)client->ConfirmInstall(true);
          }
          if(event.type==SDL_EVENT_MOUSE_BUTTON_UP&&event.button.button==SDL_BUTTON_LEFT&&SDL_GetKeyboardFocus()==window){
            int w,h;SDL_GetWindowSize(window,&w,&h);
            if(event.button.y>=h/2+85&&event.button.y<=h/2+125){
              if(event.button.x>=w/2-250&&event.button.x<=w/2-10)client->ConfirmInstall(false);
              else if(event.button.x>=w/2+10&&event.button.x<=w/2+250)client->ConfirmInstall(true);
            }
          }
          continue;
        }
        if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) Keyboard(client.get(),event.key);
        if((client->recovering||client->loading)&&event.type==SDL_EVENT_MOUSE_BUTTON_UP&&event.button.button==SDL_BUTTON_LEFT&&SDL_GetKeyboardFocus()==window){ /* the card's lower row */
          int w,h;SDL_GetWindowSize(window,&w,&h);const float x=event.button.x-w/2,y=event.button.y-h/2;
          if(y>=135&&y<=175){if(x>=-250&&x<=70)client->CardUpdate();else if(x>=80&&x<=250)client->CardQuit();}
        }
        if((client->recovering||client->loading)&&event.type==SDL_EVENT_MOUSE_BUTTON_UP&&event.button.button==SDL_BUTTON_LEFT&&!server_retry.pending&&SDL_GetKeyboardFocus()==window){
          int w,h;SDL_GetWindowSize(window,&w,&h);
          if(event.button.x>=w/2-130&&event.button.x<=w/2+130&&event.button.y>=h/2+85&&event.button.y<=h/2+125)client->Retry();
        }
        if(!DesktopPolicy::AllowInput(closing,client->recovering,client->loading))continue;
        if (event.type == SDL_EVENT_TEXT_INPUT && client->browser && !client->recovering && !captured) {
          if(client->composing)client->browser->GetHost()->ImeCommitText(event.text.text,CefRange(UINT32_MAX,UINT32_MAX),0);
          else {
            // Normal typing must respect the game's keydown preventDefault
            // (notably the console toggle); IME commits are only for preedit.
            CefString text(event.text.text);
            for(char16_t ch:text.ToString16()){CefKeyEvent key;key.type=KEYEVENT_CHAR;key.windows_key_code=ch;key.character=key.unmodified_character=ch;key.modifiers=Modifiers(SDL_GetModState());client->browser->GetHost()->SendKeyEvent(key);}
          }
          client->composing=false;
        }
        if (event.type == SDL_EVENT_MOUSE_MOTION && client->browser) {
          if (captured) client->Motion(event.motion);
          else { CefMouseEvent mouse = PageMouse(event.motion.x, event.motion.y); mouse.modifiers=MouseModifiers(); client->browser->GetHost()->SendMouseMoveEvent(mouse,false); }
        }
        if ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) && client->browser) {
          CefMouseEvent mouse = PageMouse(event.button.x, event.button.y); mouse.modifiers=MouseModifiers();
          if (event.button.button <= SDL_BUTTON_RIGHT) {
            auto button=event.button.button==SDL_BUTTON_LEFT ? MBT_LEFT : event.button.button==SDL_BUTTON_RIGHT ? MBT_RIGHT : MBT_MIDDLE;
            client->browser->GetHost()->SendMouseClickEvent(mouse,button,event.type==SDL_EVENT_MOUSE_BUTTON_UP,std::clamp<int>(event.button.clicks,1,2));
          } else if (event.button.button==SDL_BUTTON_X1 || event.button.button==SDL_BUTTON_X2) {
            auto data=Dict(); data->SetString("type","button"); data->SetInt("button",event.button.button==SDL_BUTTON_X1?3:4);
            data->SetBool("down",event.type==SDL_EVENT_MOUSE_BUTTON_DOWN);
            Uint32 bits=SDL_GetMouseState(nullptr,nullptr);
            int dom=(bits&SDL_BUTTON_LMASK?1:0)|(bits&SDL_BUTTON_RMASK?2:0)|(bits&SDL_BUTTON_MMASK?4:0)|(bits&SDL_BUTTON_X1MASK?8:0)|(bits&SDL_BUTTON_X2MASK?16:0);
            data->SetInt("buttons",dom);client->Send(data);
          }
        }
        if (event.type == SDL_EVENT_MOUSE_WHEEL && client->browser) {
          CefMouseEvent mouse = PageMouse(event.wheel.mouse_x, event.wheel.mouse_y); mouse.modifiers=MouseModifiers()&~static_cast<uint32_t>(EVENTFLAG_CONTROL_DOWN);
          float sign=(event.wheel.direction==SDL_MOUSEWHEEL_FLIPPED ? -1.f : 1.f)*PageScale(); /* wheel distances are view pixels too */
          client->browser->GetHost()->SendMouseWheelEvent(mouse,static_cast<int>(client->wheel_x+=120*event.wheel.x*sign),static_cast<int>(client->wheel_y+=120*event.wheel.y*sign));
          client->wheel_x-=static_cast<int>(client->wheel_x);client->wheel_y-=static_cast<int>(client->wheel_y);
        }
      }
      client->CheckMenuPicture();
      client->SetMenuFrameRate();
      client->FlushMotion();
      if (closing && client->browser && !close_sent) { client->Release("close"); client->browser->GetHost()->CloseBrowser(true); close_sent=true; }
#ifdef QRAZY_NATIVE_VULKAN
      const bool window_free = native_view.WindowFree(); /* the match releases its surface a moment after the menu opens */
#else
      const bool window_free = true;
#endif
      const bool native_card=!hidden_check&&(client->install_confirmation||client->recovering||client->loading);
      /* Level 2: present at most once per the player's own frame period; newer frames replace older ones while waiting. Not with VSync on: the display already paces presentation and the limiter would only skip frames. */
      const auto present_now=std::chrono::steady_clock::now();
      const int present_rate=pacing.Target(render_rate);
      const auto present_period=std::chrono::nanoseconds(1000000000ll/std::clamp(present_rate,30,10000));
      const bool background_due=QrazyRender::FrameDue(SDL_GetKeyboardFocus()==window,
          QrazyRender::BackgroundFps(pacing.background_fps,pacing.max_fps),
          std::chrono::duration_cast<std::chrono::nanoseconds>(present_now-last_present).count(),1000000000);
      const bool present_due=background_due&&(!pacing.active||present_now-last_present>=present_period*9/10);
      /* Back from a match: keep its last frame up until a fresh menu picture of the window's size arrives, 100 ms at most. */
      const bool awaiting_page = SDL_GetTicks() < client->stale_deadline && (client->page_stale || !menu_presenter.Fits(MenuPresenter::kView));
      auto shown = MenuPresenter::Result::Skipped;
      auto begin = std::chrono::steady_clock::now();
      if (window_free && !hidden_check && background_due) {
        if (client->install_confirmation) shown = client->DrawCard("INSTALL VERIFIED UPDATE","QRAZY WILL CLOSE. REOPEN MANUALLY",true);
        else if (client->recovering && client->renderer_failed)
          shown = client->DrawCard("MENU DISCONNECTED","PRESS R TO RETRY OR REOPEN QRAZY",false);
        else if (client->menu_dead && !native_card)
          shown = client->DrawCard("MENU CANNOT BE DRAWN",client->report_saved?"SEND QRAZY-REPORT.TXT FROM DOWNLOADS":"THE REPORT COULD NOT BE SAVED",false,false);
        else if (native_card) {
          char status[160];auto now=SDL_GetTicks();
          if(server_retry.expired)std::snprintf(status,sizeof(status),"RETRIES STOPPED AFTER 5 MINUTES");
          else if(server_retry.active&&!server_retry.pending)std::snprintf(status,sizeof(status),"ATTEMPT %u - RETRY IN %u SECONDS",server_retry.attempt,server_retry.Countdown(now));
          else std::snprintf(status,sizeof(status),"ATTEMPT %u - PLEASE WAIT",server_retry.attempt);
          shown = client->DrawCard(client->recovering?"GAME CONNECTION FAILED":"CONNECTING TO GAME",status,false);
        } else {
          if (!client->card_key.empty()) { client->card_key.clear(); client->dirty = true; } /* a card just closed: bring the page back */
          if (present_due && !awaiting_page && (client->dirty || !menu_presenter.HasSurface())) shown = client->Draw();
        }
      }
      if (shown == MenuPresenter::Result::Failed) {
        ++errors; client->Release("presentation-error"); closing=true;
      } else if (shown == MenuPresenter::Result::Shown) {
        swap_ms+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count();
        last_present=present_now;
        ++presentations;++client->presentation_count;client->NotePresent();
        if (client->return_started) {
          std::fprintf(stderr, "QRAZY menu-return wait-ms=%llu fresh=%d\n",
            static_cast<unsigned long long>(SDL_GetTicks() - client->return_started), !client->page_stale);
          client->return_started = 0;
        }
      }
      /* The loop runs but a waiting menu picture has not reached the screen for a second. */
      if (shown == MenuPresenter::Result::Shown || !client->dirty || !window_free) shown_at = SDL_GetTicks();
      else if (SDL_GetTicks() - shown_at >= 1000 && SDL_GetTicks() - stall_logged_at >= 1000) {
        stall_logged_at = SDL_GetTicks();
        std::fprintf(stderr, "QRAZY stall present-ms=%llu due=%d awaiting-page=%d card=%d window-flags=%llx\n", static_cast<unsigned long long>(stall_logged_at - shown_at),
          present_due, awaiting_page, native_card, static_cast<unsigned long long>(SDL_GetWindowFlags(window)));
      }
      /* A dropped frame may have been the last one: ask for the current picture again. */
      if (client->browser && (dropped_this_pass & 1u)) client->browser->GetHost()->Invalidate(PET_VIEW);
      if (client->browser && (dropped_this_pass & 2u)) client->browser->GetHost()->Invalidate(PET_POPUP);
      client->PresentationTick();
      client->RequestFrame();
      if(pacing.active)pacing_clock.Wait(std::chrono::microseconds(250));
      else SDL_WaitEventTimeout(nullptr, 1);   // input wakes the loop: this thread is the game's INPUT thread
    }
    /* Leave the screen at once; saving and shutting Chromium down takes a while. */
    const Uint64 quit_at = SDL_GetTicks();
    auto quit_step = [quit_at](const char* step) { std::fprintf(stderr, "QRAZY quit %s at-ms=%llu\n", step, static_cast<unsigned long long>(SDL_GetTicks() - quit_at)); };
    quit_step("begin");
#ifdef QRAZY_NATIVE_VULKAN
    native_view.Stop(window);
    quit_step("match-stopped");
#endif
    menu_presenter.Release();
    if (!hidden_check) { saved_window.Observe(); SDL_HideWindow(window); SDL_SyncWindow(window); }
#ifdef QRAZY_NATIVE_VULKAN
    native_view.ShutdownHub();
    quit_step("hub-closed");
#endif
    ResetWorkers();if(!hidden_check)saved_window.Save();
    CefRefPtr<CookieFlushed> flushed=new CookieFlushed;
    bool requested=CefCookieManager::GetGlobalManager(nullptr)->FlushStore(flushed);
    auto flush_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(requested&&!flushed->done&&std::chrono::steady_clock::now()<flush_deadline){CefDoMessageLoopWork();SDL_Delay(1);}
    std::fprintf(stderr,"QRAZY cookie flush completed=%d; Chromium shutdown follows\n",flushed->done);
    quit_step("cookies-saved");
    if (client->cursor) { SDL_SetCursor(SDL_GetDefaultCursor()); SDL_DestroyCursor(client->cursor); client->cursor=nullptr; }
    std::fprintf(stderr, "QRAZY result frames=%d copies=%d draws=%d errors=%d copy-total-ms=%.3f swap-total-ms=%.3f hidden=%d\n",frames,copies,presentations,errors,copy_ms,swap_ms,hidden_check);
    result = errors || (hidden_check && !frames) ||
      (!close_action.empty()&&!DesktopPolicy::ShutdownReady(requested,flushed->done)) ? 8 : 0;
    if(!close_action.empty()&&!DesktopPolicy::ShutdownReady(requested,flushed->done))
      std::fprintf(stderr,"QRAZY offline action refused: cookie flush failed or timed out; runtime unchanged\n");
    /* Data is saved. If Chromium or the graphics driver hangs from here on, end this process instead of leaving the user waiting. */
    std::thread([code = CloseCode(result)] {
      std::this_thread::sleep_for(std::chrono::seconds(2));
      std::fprintf(stderr, "QRAZY quit forced: shutdown still running after 2 s\n");
      _exit(code);
    }).detach();
  }
  pacing_clock.Stop();
  const Uint64 shutdown_at = SDL_GetTicks();
  auto shutdown_step = [shutdown_at](const char* step) { std::fprintf(stderr, "QRAZY quit %s after-loop-ms=%llu\n", step, static_cast<unsigned long long>(SDL_GetTicks() - shutdown_at)); };
  CefShutdown(); shutdown_step("chromium-closed"); app=nullptr; menu_presenter.Shutdown(); SDL_DestroyWindow(window); SDL_Quit();
  update_worker.Stop();desktop_worker.Stop(); std::fprintf(stderr, "QRAZY quit worker-stopped\n");
  if(result==0)pacing.MarkClean(); /* anything else leaves the marker, which switches the experiment off next start */
  if(result==0&&!close_action.empty())return CloseCode(result); // Launcher acts only after orderly shutdown.
  return result;
}

// CEF resets the stack guard after zygote fork. Its documented Linux contract
// requires this annotation on every frame leading to CefExecuteProcess. Do not
// disable guard changes, global stack protection, or the Chromium sandbox.
NO_STACK_PROTECTOR int main(int argc, char** argv) {
  QrazyDate::DateLocale();
  tzset();
  const auto executable = std::filesystem::canonical("/proc/self/exe").parent_path();
  std::ifstream bridge(executable / "bridge.js");
  std::ostringstream contents; contents << bridge.rdbuf(); bridge_source = contents.str();
  if (bridge_source.empty()) { std::fprintf(stderr, "QRAZY missing bridge.js\n"); return 2; }
  CefRefPtr<App> app = new App;
  CefMainArgs args(argc, argv);
  const int sub = CefExecuteProcess(args, app, nullptr);
  if (sub >= 0) return sub;
  return RunBrowser(argc, argv, args, app, executable);
}
