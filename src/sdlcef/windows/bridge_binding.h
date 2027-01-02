bool Trusted(const CefString& url) {
  return PageRules::Trusted(url, !localhost_mode ? PageRules::Site::Live : private_mode ? PageRules::Site::PrivateDev : PageRules::Site::PlainDev);
}
CefRefPtr<CefDictionaryValue> Dict() { return CefDictionaryValue::Create(); }


#ifdef QRAZY_TRUE_CLIENT
/* Dev-only (true client, Stage 2): qrazyFrame(ArrayBuffer) hands the page's game state to the browser process, where the native renderer reads it. One argument, at most 8 KB, trusted main frame only. */
class FrameSink final : public CefV8Handler {
 public:
  bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args, CefRefPtr<CefV8Value>& value, CefString& exception) override {
    auto context = CefV8Context::GetCurrentContext(); auto frame = context ? context->GetFrame() : nullptr;
    if (!frame || !frame->IsMain() || !Trusted(frame->GetURL()) || args.size() != 1 || !args[0]->IsArrayBuffer()) { exception = "Unauthorized frame sink call"; return true; }
    const size_t n = args[0]->GetArrayBufferByteLength(); void* data = args[0]->GetArrayBufferData();
    if (!data || n == 0 || n > 8192) { exception = "Bad frame size"; return true; }
    auto message = CefProcessMessage::Create("qrazy-frame-v1"); message->GetArgumentList()->SetBinary(0, CefBinaryValue::Create(data, n));
    frame->SendProcessMessage(PID_BROWSER, message); value = CefV8Value::CreateUndefined(); return true;
  }
 private:
  IMPLEMENT_REFCOUNTING(FrameSink);
};
#endif

#ifdef QRAZY_NATIVE_CLIENT
/* Dev-only (native client): qrazyNativeMatch(jsonString) tells the host that a match started on a map (with the asset keys, hub, name and account token) or ended. One string, at most 12 MB (a custom model), trusted main frame only. */
class MatchSink final : public CefV8Handler {
 public:
  bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args, CefRefPtr<CefV8Value>& value, CefString& exception) override {
    auto context = CefV8Context::GetCurrentContext(); auto frame = context ? context->GetFrame() : nullptr;
    if (!frame || !frame->IsMain() || !Trusted(frame->GetURL()) || args.size() != 1 || !args[0]->IsString() || args[0]->GetStringValue().length() > 12582912) { exception = "Unauthorized native match call"; return true; }
    auto message = CefProcessMessage::Create("qrazy-native-v1"); message->GetArgumentList()->SetString(0, args[0]->GetStringValue());
    frame->SendProcessMessage(PID_BROWSER, message); value = CefV8Value::CreateUndefined(); return true;
  }
 private:
  IMPLEMENT_REFCOUNTING(MatchSink);
};

/* The hold-Tab information board: qrazyNativeInfo(jsonString) hands the host the board data the page reported ({"held":bool,"snap":{...}}), so the native view can draw it. Trusted main frame only, 256 KB at most. */
/* The same shape for every "the page hands the native view some data" call: qrazyNativeInfo (board), qrazyNativeSettings (the player's settings and binds), qrazyNativeHud (chat lines and the typing line). */
class PageSink final : public CefV8Handler {
 public:
  PageSink(const char* messageName, size_t maxLength) : name_(messageName), max_(maxLength) {}
  bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args, CefRefPtr<CefV8Value>& value, CefString& exception) override {
    auto context = CefV8Context::GetCurrentContext(); auto frame = context ? context->GetFrame() : nullptr;
    if (!frame || !frame->IsMain() || !Trusted(frame->GetURL()) || args.size() != 1 || !args[0]->IsString() || args[0]->GetStringValue().length() > max_) { exception = "Unauthorized native call"; return true; }
    auto message = CefProcessMessage::Create(name_); message->GetArgumentList()->SetString(0, args[0]->GetStringValue());
    frame->SendProcessMessage(PID_BROWSER, message); value = CefV8Value::CreateUndefined(); return true;
  }
 private:
  std::string name_; size_t max_;
  IMPLEMENT_REFCOUNTING(PageSink);
};

#endif

class App final : public CefApp, public CefRenderProcessHandler {
  PageBridge bridge{Trusted};
  std::map<int, bool> native_browsers; /* browser id -> created as a windowed (native) browser; set from the host's extra_info */
 public:
  std::map<int, bool> hub_browsers, replay_browsers, replay_track_browsers;
  void OnBrowserCreated(CefRefPtr<CefBrowser> browser, CefRefPtr<CefDictionaryValue> extra_info) override {
    const int id = browser->GetIdentifier();
    // The browser host selects the origin. Sandboxed renderers need not inherit its environment.
    localhost_mode = extra_info && extra_info->GetBool("localhostMode");
    private_mode = extra_info && extra_info->GetBool("privateMode");
    native_browsers[id] = extra_info && extra_info->GetBool("nativeWindow");
    hub_browsers[id] = extra_info && extra_info->GetBool("nativeHub");
    replay_browsers[id] = extra_info && extra_info->GetBool("nativeReplay");
    replay_track_browsers[id] = extra_info && extra_info->GetBool("nativeReplayTracks");
  }
  void OnBrowserDestroyed(CefRefPtr<CefBrowser> browser) override {
    native_browsers.erase(browser->GetIdentifier());
    hub_browsers.erase(browser->GetIdentifier());
    replay_browsers.erase(browser->GetIdentifier());
    replay_track_browsers.erase(browser->GetIdentifier());
  }
  CefRefPtr<CefRenderProcessHandler> GetRenderProcessHandler() override { return this; }
  void OnBeforeCommandLineProcessing(const CefString& process_type, CefRefPtr<CefCommandLine> line) override {
    /* Opt-in via profile/net-log.on (see net_diag.h); browser process only, fixed values, nothing user-controlled. */
    if(process_type.empty()&&!NetDiag::net_log_path.empty()){line->AppendSwitchWithValue("log-net-log",NetDiag::net_log_path);line->AppendSwitchWithValue("net-log-capture-mode","Default");}
    // Deliberately no user-controlled switches in the browser process launch path.
    // Extensions are outside this game's trust boundary, including distro auto-installed ones.
    line->AppendSwitch("disable-extensions");
    /* Three minutes after the start Chromium launches a process that measures the GPU for its on-device AI models, which this client never uses.
       Its sandbox needs a function Wine does not have, and the missing function ends the whole client. No feature switch stops it (154.0.8037.98,
       PerformanceClassifier); a given result does: 8 is kGpuBlocked, "no such models on this machine". */
    if (process_type.empty()) line->AppendSwitchWithValue("optimization-guide-performance-class", "8");
#ifdef QRAZY_NATIVE_CLIENT
    if (process_type.empty() && localhost_mode && private_mode) {   // the private dev server: this machine only, and only its exact key
      line->AppendSwitchWithValue("host-resolver-rules", "MAP qrazy.localhost 127.0.0.1");
      line->AppendSwitch("no-proxy-server");
      line->AppendSwitchWithValue("ignore-certificate-errors-spki-list", nc::privateServer::identity().keyPin);
      line->AppendSwitchWithValue("user-data-dir", private_profile.wstring());   // Chromium honours the key list only with an explicit profile folder
    }
#endif
    /* Windowed mode: no VSync switch at all, so the VSync setting applies at runtime (the bridge picks rAF-paced or hop-driven frames). Chromium 154 presents through DirectComposition, which sets no DXGI sync interval, so disable-gpu-vsync showed no effect on presentation (2026-10-15 captures; the same capture without it is the check). Tried and rejected: disable-frame-rate-limit (presents decayed from 250/s to about 70/s) and disable-direct-composition ("Composed: Copy with GPU GDI", about 260 ms present-to-display). */

    /* Native mode only: a 64 MB V8 young generation (min and max; V8 caps min at max) makes scavenge (minor GC) pauses rarer: with the game allocating ~25 MB/s, heap drops went from ~21 MB every second to ~45 MB every ~4.4 s (2026-10-15 log). It costs memory (not measured). */
    if (native_window) line->AppendSwitchWithValue("js-flags", "--min-semi-space-size=64 --max-semi-space-size=64");
#ifdef QRAZY_NATIVE_CLIENT
    /* The page handles lobby messages and answers the native view while its window is hidden: Chromium must not slow a hidden page down. */
    line->AppendSwitch("disable-renderer-backgrounding"); line->AppendSwitch("disable-background-timer-throttling"); line->AppendSwitch("disable-backgrounding-occluded-windows");
#endif
    line->AppendSwitchWithValue("use-angle", "d3d11");
    line->AppendSwitchWithValue("class", "qrazy-sdl-cef-prototype");
    // Do not add enable-logging: Chromium creates a Windows console for this
    // switch even with a file destination. CefSettings selects the log file.
    // Preserve CEF's inherited sandbox log handle; "handle" does not create a
    // console and must not be replaced with a path in sandboxed subprocesses.
    if(line->GetSwitchValue("enable-logging")!="handle")line->RemoveSwitch("enable-logging");
    // Initialize Mesa before sealing the GPU sandbox; failure is always fatal.
    // Disk-cache workers are disabled below, so they cannot race this step.
    line->AppendSwitchWithValue("gpu-sandbox-failures-fatal", "yes");
  }
  void OnContextCreated(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefV8Context> context) override {
    if (!frame->IsMain() || !Trusted(frame->GetURL())) return;
    QrazyDate::Install(context, Trusted, [](double ms, bool date, bool time, bool seconds, int) {
      return CefString(QrazyDate::FormatWindows(ms, date, time, seconds));
    });
    auto native = bridge.Function();
#ifdef QRAZY_NATIVE_CLIENT
    context->GetGlobal()->SetValue("qrazyImageStrength", CefV8Value::CreateFunction("qrazyImageStrength", new ImageStrengthSink), V8_PROPERTY_ATTRIBUTE_READONLY);
    ResetImageBridge(frame);
    context->GetGlobal()->SetValue("qrazyNativeMatch", CefV8Value::CreateFunction("qrazyNativeMatch", new MatchSink), V8_PROPERTY_ATTRIBUTE_READONLY);
    context->GetGlobal()->SetValue("qrazyNativeInfo", CefV8Value::CreateFunction("qrazyNativeInfo", new PageSink("qrazy-native-info-v1", 262144)), V8_PROPERTY_ATTRIBUTE_READONLY);
    context->GetGlobal()->SetValue("qrazyNativeSettings", CefV8Value::CreateFunction("qrazyNativeSettings", new PageSink("qrazy-native-settings-v1", 65536)), V8_PROPERTY_ATTRIBUTE_READONLY);
    context->GetGlobal()->SetValue("qrazyNativeHud", CefV8Value::CreateFunction("qrazyNativeHud", new PageSink("qrazy-native-hud-v1", 262144)), V8_PROPERTY_ATTRIBUTE_READONLY);
    context->GetGlobal()->SetValue("qrazyNativeCommandContext", CefV8Value::CreateFunction("qrazyNativeCommandContext", new PageSink("qrazy-native-command-context-v1", 10)), V8_PROPERTY_ATTRIBUTE_READONLY);
    if (replay_browsers[browser->GetIdentifier()])
      context->GetGlobal()->SetValue("qrazyNativeReplay", CefV8Value::CreateFunction(
          "qrazyNativeReplay", new PageSink("qrazy-native-replay-v1", QrazyNativeReplay::MessageLimit)), V8_PROPERTY_ATTRIBUTE_READONLY);
    if (replay_track_browsers[browser->GetIdentifier()])
      context->GetGlobal()->SetValue("qrazyNativeReplayTracks", CefV8Value::CreateBool(true), V8_PROPERTY_ATTRIBUTE_READONLY);
    context->GetGlobal()->SetValue("qrazyNativeSplit", CefV8Value::CreateBool(true), V8_PROPERTY_ATTRIBUTE_READONLY);
    if (hub_browsers[browser->GetIdentifier()])
      context->GetGlobal()->SetValue("qrazyNativeHubVersion", CefV8Value::CreateInt(1), V8_PROPERTY_ATTRIBUTE_READONLY);
#endif
#ifdef QRAZY_TRUE_CLIENT
    context->GetGlobal()->SetValue("qrazyFrame", CefV8Value::CreateFunction("qrazyFrame", new FrameSink), V8_PROPERTY_ATTRIBUTE_READONLY);
#endif
    // Temporary mode flag, read synchronously by the bridge and removed together with the bootstrap slot.
    const auto mode = native_browsers.find(browser->GetIdentifier());
    const bool native_mode = mode != native_browsers.end() && mode->second;
    if (native_mode) context->GetGlobal()->SetValue("__qrazyNativeWindow", CefV8Value::CreateBool(true), V8_PROPERTY_ATTRIBUTE_NONE);
    const bool installed = bridge.Install(browser, context, native, bridge_source, "windows");
    if (native_mode) context->GetGlobal()->DeleteValue("__qrazyNativeWindow");
    std::fputs(installed ? "PROTOTYPE trusted main-frame bridge installed\n" : "PROTOTYPE bridge bootstrap failed\n", stderr);
  }
  void OnContextReleased(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefV8Context> context) override { bridge.ContextReleased(browser, frame, context); }
  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefProcessId source, CefRefPtr<CefProcessMessage> message) override {
    return bridge.Deliver(browser, frame, source, message);
  }
 private:
  IMPLEMENT_REFCOUNTING(App);
};

