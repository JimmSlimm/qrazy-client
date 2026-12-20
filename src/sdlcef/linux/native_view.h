#pragma once

#include "../native_hub.h"
#include "../native_replay.h"
#include "nc_app.h"
#include "command_context.h"
#include "nc_sha256.h"
#include "include/cef_image.h"
#include "include/cef_parser.h"

// nc_embed owns the render thread. The host owns the one Wayland window and SDL events; the window's Vulkan
// surface belongs to the match while it is shown and to the menu presenter otherwise.
bool tc_prepare_core();
void tc_core_prepare(const char* cacheDir, bool fetch, bool staging);
void tc_core_state(long long* build, int* interfaceVersion, bool* updateFailed);
void tc_core_wait();
void tc_start(NativeWindow window, const char* args);
void tc_stop();
void tc_set_visible(bool visible);
void tc_set_frame_cap(int fps);
void tc_set_background_frame_cap(int fps);
void tc_set_menu_request(void (*callback)());
void tc_set_menu_frame(void (*callback)(const uint8_t*, int, int));
void tc_set_tab(void (*callback)(bool));
void tc_set_sim_out(void (*callback)(const char*));
void tc_set_js_out(void (*callback)(const char*));
bool tc_take_error(char* reason, size_t size);
std::string tc_error_code();

namespace QrazyLinuxNative {
inline constexpr struct Binding {
  const char* name;
  size_t limit;
} bindings[] = {
  {"qrazyNativeMatch", 12582912},
  {"qrazyNativeInfo", 262144},
  {"qrazyNativeSettings", 65536},
  {"qrazyNativeHud", 262144},
  {"qrazyNativeReplay", QrazyNativeReplay::MessageLimit},
  {"qrazyNativeCommandContext", 10},
};

class View {
  bool running_ = false;
  bool shown_ = false;
  bool replayShown_ = false, replayOnly_ = false;
  int replayId_ = 0;
  SDL_Cursor* replayArrow_ = nullptr;
  SDL_Cursor* replayHand_ = nullptr;
  bool started_ = false;
  Uint64 next_pose_ = 0;
  void (*take_window_)() = nullptr;   // releases the menu presenter's surface
  std::string command_;
  std::vector<std::string> held_;
  std::atomic<bool> menu_{false};
  std::mutex messages_lock_;
  std::vector<std::string> messages_;
  std::mutex menu_frame_lock_;
  std::string menu_frame_url_;   // the match picture shown behind the menu
  inline static View* instance_ = nullptr;

  void Queue(std::string message) {
    std::lock_guard<std::mutex> lock(messages_lock_);
    if (messages_.size() < 256) messages_.push_back(std::move(message));
  }

  static std::filesystem::path Asset(const std::filesystem::path& profile,
      const std::string& kind, const std::string& key) {
    if (!QrazyNativeMatch::NativeText(key, 2048)) return {};
    const auto name = kind + '\0' + key;
    auto file = profile / "desktop-assets" / (nc::sha256Hex(name.data(), name.size()) + ".asset");
    std::error_code error;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(file, error))) return {};
    if (kind == "map") return QrazyNativeMatch::MapPayload(file, key);
    const auto bytes = QrazyNativeMatch::NativePayloadSize(file);
    if (!bytes || std::filesystem::file_size(file, error) != QrazyNativeMatch::AssetHeader + bytes || error) return {};
    return file;
  }

  // Render thread. Without a picture the page draws the map behind the menu itself, which stalls it.
  void KeepMenuFrame(const uint8_t* pixels, int width, int height) {
    auto image = CefImage::CreateImage();
    std::string url;
    if (image && image->AddBitmap(1, width, height, CEF_COLOR_TYPE_BGRA_8888, CEF_ALPHA_TYPE_OPAQUE,
                                  pixels, size_t(width) * height * 4)) {
      int w = 0, h = 0;
      auto jpeg = image->GetAsJPEG(1, 80, w, h);
      if (jpeg) {
        std::vector<uint8_t> bytes(jpeg->GetSize());
        if (!bytes.empty() && jpeg->GetData(bytes.data(), bytes.size(), 0) == bytes.size())
          url = "data:image/jpeg;base64," + CefBase64Encode(bytes.data(), bytes.size()).ToString();
      }
    }
    std::lock_guard<std::mutex> lock(menu_frame_lock_);
    menu_frame_url_ = std::move(url);
  }

  static void Script(CefRefPtr<CefFrame> frame, const std::string& js) {
    if (frame) frame->ExecuteJavaScript(js, "qrazy-native-view", 0);
  }

  void Drain(CefRefPtr<CefFrame> frame) {
    std::vector<std::string> pending;
    {
      std::lock_guard<std::mutex> lock(messages_lock_);
      pending.swap(messages_);
    }
    for (const auto& js : pending) Script(frame, js);
  }

  static void State(CefRefPtr<CefFrame> frame, const char* state,
      const std::string& code = {}, const std::string& reason = {}) {
    auto packet = CefDictionaryValue::Create();
    packet->SetString("state", state);
    if (!code.empty()) packet->SetString("code", code);
    if (!reason.empty()) packet->SetString("reason", reason);
    if (std::strcmp(state, "started") == 0) {
      packet->SetInt("soundPack", 1);   // the page may send {op:'soundpack'}
      if (appHudFeed()) packet->SetInt("hudFeed", 1);
      if (appAudioFeed()) packet->SetInt("audioFeed", 1);
    }
    auto value = CefValue::Create();
    value->SetDictionary(packet);
    Script(frame, "window.qrazyNativeMatchState&&window.qrazyNativeMatchState(" +
        CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString() + ")");
  }

  void Show(SDL_Window* window, CefRefPtr<CefFrame> frame, bool visible) {
    shown_ = visible;
    // Mouse and text input belong to whoever draws; each side sets up its own.
    SDL_SetWindowRelativeMouseMode(window, false);
    SDL_StopTextInput(window);
    if (visible && take_window_) take_window_();   // before the match may create its surface
    tc_set_visible(visible);
    nc::logf("window: handed to %s flags=0x%llx", visible ? "game" : "menu", (unsigned long long)SDL_GetWindowFlags(window));
    Script(frame, visible ? "window.__qtcOn=true" : "window.__qtcOn=false");
  }

  void EndReplay(SDL_Window* window, CefRefPtr<CefFrame> frame) {
    if (!replayShown_) return;
    appCloseReplay();
    if (frame) frame->GetBrowser()->GetHost()->SetAudioMuted(SDL_GetKeyboardFocus() != window);
    replayShown_ = false;
    replayId_ = 0;
    SDL_SetCursor(SDL_GetDefaultCursor());
    if (replayArrow_) SDL_DestroyCursor(replayArrow_);
    if (replayHand_) SDL_DestroyCursor(replayHand_);
    replayArrow_ = replayHand_ = nullptr;
    tc_set_visible(shown_);
    if (replayOnly_) {
      replayOnly_ = false;
      appTakeStarted();
      Stop(window, frame);
    }
  }

  void ReplayMessage(SDL_Window* window, CefRefPtr<CefFrame> frame,
                     const std::filesystem::path& profile, const std::string& json,
                     bool vsync, int cap) {
    if (!nc::coreHasReplay()) return;
    QrazyNativeReplay::Request request;
    using Operation = QrazyNativeReplay::Request::Operation;
    if (!QrazyNativeReplay::Parse(json, nc::ReplayClock::Clock::now(), request)) {
      if (request.id) Script(frame, QrazyNativeReplay::Refused(request.id, "Invalid replay message."));
      return;
    }
    if (request.operation == Operation::Clock) {
      appClockReplay(request.id, std::move(request.clock));
      return;
    }
    if (request.operation == Operation::Settings) {
      appReplaySettings(request.id, std::move(request.open.settings));
      return;
    }
    if (request.operation == Operation::Log) {
      appReplayLog(request.id, json);
      return;
    }
    if (request.operation == Operation::Close) {
      appCloseReplay(request.id);
      return;
    }
    if (request.operation == Operation::Text) {
      appReplayText(request.id, request.team);
      return;
    }
    nc::FileSource files;
    std::string reason;
    if (!QrazyNativeReplay::Mount(request,
        [&](const std::string& kind, const std::string& key) { return Asset(profile, kind, key); },
        files, reason)) {
      Script(frame, QrazyNativeReplay::Refused(request.id, reason));
      return;
    }
    if (!replayShown_) {
      if (take_window_) take_window_();
      SDL_SetWindowRelativeMouseMode(window, false);
      SDL_StopTextInput(window);
      replayArrow_ = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
      replayHand_ = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
      if (replayArrow_) SDL_SetCursor(replayArrow_);
      SDL_ShowCursor();
      replayShown_ = true;
    }
    replayId_ = request.id;
    appOpenReplay(std::move(request.open), std::move(files));
    tc_set_visible(true);
    if (frame) frame->GetBrowser()->GetHost()->SetAudioMuted(true);   // the page is under the replay: its menu music stays silent
    if (!running_) {
      replayOnly_ = running_ = true;
      if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO))
        nc::logf("audio: SDL audio init failed: %s", SDL_GetError());
      instance_ = this;
      tc_set_js_out([](const char* js) { instance_->Queue(js); });
      const std::string args = vsync ? "--pm fifo" : "--pm immediate --cap " + std::to_string(cap);
      tc_start(window, args.c_str());
    }
  }

 public:
  bool Shown() const { return replayShown_ || shown_; }
  // False while the match renderer may still hold the window's surface.
  bool WindowFree() const { return !Shown() && !appSurfaceHeld(); }
  void SetWindowTaker(void (*take)()) { take_window_ = take; }
  void SetFrameCap(int fps) { if (running_) tc_set_frame_cap(fps); }

  void InstallHub() {
    nc::appHub().setSink([](const nc::HubEvent& event) {
      hub_view_->Queue("window.qrazyNativeHubEvent&&window.qrazyNativeHubEvent(" +
          QrazyNativeMatch::EncodeHubEvent(event) + ")");
    });
    hub_view_ = this;
  }

  void ShutdownHub() {
    nc::appHub().setSink(nullptr);
    nc::appHub().shutdown();
    hub_view_ = nullptr;
  }

  void Stop(SDL_Window* window, CefRefPtr<CefFrame> frame = {}) {
    if (!running_) return;
    if (replayShown_) { replayOnly_ = false; EndReplay(window, frame); }
    if (shown_) Show(window, frame, false);
    tc_stop();   // joins the render thread, which has then released the surface
    running_ = false;
    started_ = false;
    command_.clear();
    held_.clear();
    menu_ = false;
    menu_frame_url_.clear();
    instance_ = nullptr;
  }

  void Message(SDL_Window* window, CefRefPtr<CefFrame> frame, const std::filesystem::path& profile,
      int operation, const std::string& payload, bool vsync, int cap, bool localLaunch) {
    if (operation == 1) { appSetBoard(payload); return; }
    if (operation == 2) { appSetSettings(payload); return; }
    if (operation == 3) { appSetPageHud(payload); return; }
    if (operation == 5) { qrazySetCommandContext(payload); return; }
    if (operation == 4) { ReplayMessage(window, frame, profile, payload, vsync, cap); return; }
    if (QrazyNativeMatch::HandleHub(payload, localLaunch)) return;
    QrazyNativeMatch::NativeMatch request;
    if (!QrazyNativeMatch::ParseNativeMatch(payload,
        [&profile](const std::string& kind, const std::string& key) { return Asset(profile, kind, key); },
        profile / "native-match", profile / "desktop-assets", request)) {
      State(frame, "refused", request.code, request.error);
      return;
    }
    if (request.start || request.resume || request.stop) EndReplay(window, frame);
    if (request.stop) { Stop(window, frame); return; }
    if (request.menu) { if (started_ && shown_) appSimOp(payload); return; }   // the Esc path, only while the match is shown
    if (request.resume) {
      if (started_ && !shown_) {
        for (const auto& pending : held_) appSimOp(pending);
        held_.clear();
        Show(window, frame, true);
      }
      return;
    }
    if (request.simop) {
      if (!request.forward.empty()) { if (running_) appSimOp(request.forward); }
      else if (shown_ || request.soundfact || payload.find("\"runack\"") != std::string::npos) appSimOp(payload);
      else if (running_ && held_.size() < 256) held_.push_back(payload);
      return;
    }
    if (!request.start || (running_ && command_ == request.cmdline)) return;
    Stop(window, frame);
    if (!tc_prepare_core()) {
      char reason[512] = "Verified native core unavailable";
      tc_take_error(reason, sizeof(reason));
      State(frame, "refused", "core", reason);
      return;
    }
    instance_ = this;
    tc_set_menu_frame([](const uint8_t* pixels, int width, int height) { instance_->KeepMenuFrame(pixels, width, height); });
    tc_set_menu_request([] { instance_->menu_ = true; });
    tc_set_tab([](bool down) {
      // The game's Tab handlers listen on document.
      instance_->Queue(std::string("document.dispatchEvent(new KeyboardEvent('") +
          (down ? "keydown" : "keyup") + "',{code:'Tab',key:'Tab',bubbles:true,cancelable:true}))");
    });
    tc_set_sim_out([](const char* json) {
      instance_->Queue(std::string("window.qrazyNativeSim&&window.qrazyNativeSim(") + json + ")");
    });
    tc_set_js_out([](const char* js) { instance_->Queue(js); });
    command_ = request.cmdline;
    next_pose_ = 0;
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO))
      nc::logf("audio: SDL audio init failed: %s", SDL_GetError());
    const std::string args = command_ + (vsync ? " --pm fifo" : " --pm immediate --cap " + std::to_string(cap));
    running_ = true;
    Show(window, frame, true);   // the menu lets go of the window before the match thread starts
    tc_start(window, args.c_str());
  }

  // Input and window events while the match is shown.
  void Event(SDL_Window* window, const SDL_Event& event) {
    if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
        event.key.scancode == SDL_SCANCODE_RETURN && (event.key.mod & SDL_KMOD_ALT)) {
      SDL_SetWindowFullscreen(window, !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
      return;
    }
    if (replayShown_) {
      const double scale = SDL_GetWindowPixelDensity(window);
      if (event.type == SDL_EVENT_MOUSE_MOTION)
        appReplayPointer(0, event.motion.x * scale, event.motion.y * scale);
      if ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
          event.button.button == SDL_BUTTON_LEFT)
        appReplayPointer(event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? 1 : 2,
                         event.button.x * scale, event.button.y * scale);
      if (event.type == SDL_EVENT_TEXT_INPUT || event.type == SDL_EVENT_TEXT_EDITING) appOnSdlEvent(event);
      if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) appReplayReleasePageKeys();
      if ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
          event.button.button > SDL_BUTTON_LEFT && event.button.button <= SDL_BUTTON_X2)   // SDL 2..5 = DOM 1..4
        appReplayPageKey(999 + event.button.button, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN, false);
      if (event.type == SDL_EVENT_MOUSE_WHEEL) {
        const int notches = event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -event.wheel.integer_y : event.wheel.integer_y;
        for (int i = 0; i < std::abs(notches) && i < 8; ++i) appReplayPageKey(notches > 0 ? 1100 : 1101, true, false);
      }
      if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) {
        const auto scan = event.key.scancode;
        const bool down = event.type == SDL_EVENT_KEY_DOWN;
        const bool used = down && (scan == SDL_SCANCODE_GRAVE || scan == SDL_SCANCODE_SPACE || scan == SDL_SCANCODE_UP ||
            scan == SDL_SCANCODE_DOWN || scan == SDL_SCANCODE_K || scan == SDL_SCANCODE_L || scan == SDL_SCANCODE_ESCAPE ||
            scan == SDL_SCANCODE_LEFT || scan == SDL_SCANCODE_RIGHT || scan == SDL_SCANCODE_HOME || scan == SDL_SCANCODE_END);
        const bool system = down && (event.key.mod & SDL_KMOD_ALT) && (scan == SDL_SCANCODE_F4 || scan == SDL_SCANCODE_TAB);
        if (!used && !system && appReplayPageKey(scan, down, event.key.repeat)) return;
      }
      if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
          (appTyping() || event.key.scancode == SDL_SCANCODE_GRAVE)) {
        appReplayTextKey(event.key.scancode, event.type == SDL_EVENT_KEY_DOWN, event.key.repeat);
        return;
      }
      if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat) {
        switch (event.key.scancode) {
          case SDL_SCANCODE_SPACE: appReplayKey(TEXT_REPLAY_PLAY); break;
          case SDL_SCANCODE_UP: appReplayKey(TEXT_REPLAY_FASTER); break;
          case SDL_SCANCODE_DOWN: appReplayKey(TEXT_REPLAY_SLOWER); break;
          case SDL_SCANCODE_K: appReplayKey(TEXT_REPLAY_KEYS); break;
          case SDL_SCANCODE_L: appReplayKey(TEXT_REPLAY_COPY); break;
          case SDL_SCANCODE_ESCAPE: appReplayKey(TEXT_REPLAY_EXIT); break;
          case SDL_SCANCODE_LEFT: appReplayKey(TEXT_REPLAY_TIMELINE, -1); break;
          case SDL_SCANCODE_RIGHT: appReplayKey(TEXT_REPLAY_TIMELINE, 1); break;
          case SDL_SCANCODE_HOME: appReplayKey(TEXT_REPLAY_TIMELINE, -1e9); break;
          case SDL_SCANCODE_END: appReplayKey(TEXT_REPLAY_TIMELINE, 1e9); break;
          default: break;
        }
      }
      return;
    }
    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && event.button.button == SDL_BUTTON_LEFT &&
        !SDL_GetWindowRelativeMouseMode(window)) {
      const float density = SDL_GetWindowPixelDensity(window);
      int element = 0, index = 0;
      char url[1024] = {};
      const int result = appClickElement(static_cast<int>(event.button.x * density),
          static_cast<int>(event.button.y * density), &element, &index, url, sizeof(url));
      if (result == 1) {
        Queue("window.qrazyNativeClick&&window.qrazyNativeClick({element:" +
            std::to_string(element) + ",index:" + std::to_string(index) + "})");
        return;
      }
      if (result == 2) {
        if (!std::strncmp(url, "https://", 8) || !std::strncmp(url, "http://", 7)) SDL_OpenURL(url);
        return;
      }
    }
    appOnSdlEvent(event);
  }

  void Pump(SDL_Window* window, CefRefPtr<CefFrame> frame) {
    if (!running_) {
      nc::appHub().service();
      Drain(frame);
      return;
    }
    char reason[512];
    if (tc_take_error(reason, sizeof(reason))) {
      if (replayShown_) Script(frame, QrazyNativeReplay::Refused(replayId_, reason));
      if (!replayOnly_) State(frame, started_ ? "ended" : "refused", tc_error_code(), reason);
      Stop(window, frame);
      return;
    }
    if (replayShown_) {
      if (!appReplayActive()) {
        Drain(frame);
        EndReplay(window, frame);
      } else {
        SDL_Cursor* cursor = appReplayHand() ? replayHand_ : replayArrow_;
        if (cursor && cursor != SDL_GetCursor()) SDL_SetCursor(cursor);
        const bool typing = appTextInputWanted();
        if (SDL_TextInputActive(window) != typing) { if (typing) SDL_StartTextInput(window); else SDL_StopTextInput(window); }
        Drain(frame);
      }
      return;
    }
    if (appTakeStarted()) {
      started_ = true;
      State(frame, "started");
      appHudReady();
    }
    if (menu_.exchange(false) && shown_) {
      Show(window, frame, false);
      std::string detail, backdrop;
      {
        std::lock_guard<std::mutex> lock(menu_frame_lock_);
        backdrop.swap(menu_frame_url_);
      }
      double p[14];
      if (appGetPose(p)) {
        char pose[256];
        std::snprintf(pose, sizeof(pose), "x:%.3f,y:%.3f,z:%.3f,yaw:%.6f,pitch:%.6f", p[0], p[1], p[2], p[3], p[4]);
        detail = pose;
      }
      if (!backdrop.empty()) detail += std::string(detail.empty() ? "" : ",") + "backdropUrl:'" + backdrop + "'";
      nc::logf("menu backdrop: %zu characters", backdrop.size());
      Script(frame, detail.empty() ? std::string("window.dispatchEvent(new Event('qrazy-native-menu'))")
                                   : "window.dispatchEvent(new CustomEvent('qrazy-native-menu',{detail:{" + detail + "}}))");
    }
    if (shown_) {
      const bool capture = appCaptureWanted() && SDL_GetKeyboardFocus() == window;
      if (SDL_GetWindowRelativeMouseMode(window) != capture) SDL_SetWindowRelativeMouseMode(window, capture);
      const bool typing = appTextInputWanted();
      if (SDL_TextInputActive(window) != typing) { if (typing) SDL_StartTextInput(window); else SDL_StopTextInput(window); }
      if (appTakePoseRequest() || SDL_GetTicks() >= next_pose_) {
        next_pose_ = SDL_GetTicks() + 100;
        if (appPoseScript(pose_js_)) {
          Script(frame, pose_js_);
        }
      }
    }
    Drain(frame);
  }
 private:
  inline static View* hub_view_ = nullptr;
  std::string pose_js_;   // reused between pose pushes
};
}  // namespace QrazyLinuxNative
