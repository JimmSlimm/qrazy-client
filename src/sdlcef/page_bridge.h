#pragma once
// The page's side of the bridge, in the renderer process: the private function bridge.js calls (op, id, json), and the client's messages back to it.
#include <map>
#include <string>
#include "include/cef_browser.h"
#include "include/cef_v8.h"
#include "host_ops.h"
class PageBridge {
 public:
  using Trust = bool (*)(const CefString&);
  explicit PageBridge(Trust trusted) : trusted_(trusted) {}
  // The function itself, carrying what the page is told it can ask for (qrazyHost.ops). Needs an entered context.
  CefRefPtr<CefV8Value> Function() const {
    auto native = CefV8Value::CreateFunction("qrazyNative", new Native(trusted_));
    native->SetValue("ops", HostOps::List(), V8_PROPERTY_ATTRIBUTE_READONLY);
    return native;
  }
  // Runs bridge.js before any website script.
  bool Install(CefRefPtr<CefBrowser> browser, CefRefPtr<CefV8Context> context, CefRefPtr<CefV8Value> native, const std::string& source, const char* platform) {
    // Temporary bootstrap slot; removed before any website script runs. Dispatcher stays private.
    context->GetGlobal()->SetValue("__qrazyBootstrap", native, V8_PROPERTY_ATTRIBUTE_NONE);
    CefRefPtr<CefV8Value> dispatch; CefRefPtr<CefV8Exception> exception;
    const bool ok = context->Eval(source + "(__qrazyBootstrap,'" + platform + "')", "qrazy-native-bridge", 1, dispatch, exception);
    context->GetGlobal()->DeleteValue("__qrazyBootstrap");
    if (!ok || !dispatch || !dispatch->IsFunction()) return false;
    bindings_[browser->GetIdentifier()] = {context, dispatch};
    return true;
  }
  void ContextReleased(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefV8Context> context) {
    auto it = bindings_.find(browser->GetIdentifier());
    if (frame->IsMain() && it != bindings_.end() && it->second.context->IsSame(context)) bindings_.erase(it);
  }
  // True: the message was the client's message for the page.
  bool Deliver(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefProcessId source, CefRefPtr<CefProcessMessage> message) {
    if (source != PID_BROWSER || message->GetName() != "qrazy-event-v1" || !frame->IsMain() || !trusted_(frame->GetURL())) return false;
    auto it = bindings_.find(browser->GetIdentifier());
    if (it == bindings_.end() || !it->second.context->IsValid()) return true;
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
  class Native final : public CefV8Handler {
   public:
    explicit Native(Trust trusted) : trusted_(trusted) {}
    bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
                 CefRefPtr<CefV8Value>& value, CefString& exception) override {
      auto context = CefV8Context::GetCurrentContext();
      auto frame = context ? context->GetFrame() : nullptr;
      if (!frame || !frame->IsMain() || !trusted_(frame->GetURL()) || args.size() != 3 || !args[2]->IsString() ||
          !args[0]->IsString() || !args[1]->IsInt()) { exception = "Unauthorized native bridge call"; return true; }
      const auto op = args[0]->GetStringValue().ToString();
      if (!HostOps::Allowed(op)) {
        exception = "Unknown native operation"; return true;
      }
      if (args[2]->GetStringValue().length() > HostOps::PayloadLimit(op)) { exception = "Unauthorized native bridge call"; return true; }
      auto message = CefProcessMessage::Create("qrazy-command-v1");
      message->GetArgumentList()->SetString(0, op);
      message->GetArgumentList()->SetInt(1, args[1]->GetIntValue());
      message->GetArgumentList()->SetString(2, args[2]->GetStringValue());
      frame->SendProcessMessage(PID_BROWSER, message);
      value = CefV8Value::CreateUndefined(); return true;
    }
   private:
    Trust trusted_;
    IMPLEMENT_REFCOUNTING(Native);
  };
  struct Binding { CefRefPtr<CefV8Context> context; CefRefPtr<CefV8Value> dispatch; };
  Trust trusted_;
  std::map<int, Binding> bindings_;
};
