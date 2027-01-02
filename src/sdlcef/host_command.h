#pragma once
// The page's ops in the browser process: reading a request, checking its payload and building the reply, once for Windows and Linux.
// Whether an op may run now is DesktopPolicy::Refusal. What it then does (windows, files, the clipboard) is each platform's Command handler.
#include <string>
#include "include/cef_browser.h"
#include "include/cef_parser.h"
#include "include/cef_process_message.h"
#include "include/cef_values.h"
#include "background_frame_cap.h"
#include "desktop_policy.h"
#include "host_ops.h"
#include "page_rules.h"
namespace HostOps {
constexpr int CardUpdateId = 0x3fffffff;   // the recovery card's own update request: works without the page, whose ids stay below it

// --- reading ---
// Whether a message came from the game page shown in `game`.
inline bool FromGamePage(CefProcessId source, CefRefPtr<CefBrowser> sender, CefRefPtr<CefFrame> frame, CefRefPtr<CefBrowser> game, bool (*trusted)(const CefString&)) {
  return source == PID_RENDERER && game && sender->GetIdentifier() == game->GetIdentifier() && frame->IsMain() &&
    frame->GetIdentifier() == game->GetMainFrame()->GetIdentifier() && trusted(frame->GetURL()) && trusted(game->GetMainFrame()->GetURL());
}
struct Command { int id = 0; std::string op; CefString json; };
// False: malformed; it gets no answer.
inline bool ReadCommand(CefRefPtr<CefListValue> args, Command& out) {
  if (args->GetSize() != 3 || args->GetType(0) != VTYPE_STRING || args->GetType(1) != VTYPE_INT || args->GetType(2) != VTYPE_STRING) return false;
  out.id = args->GetInt(1); out.op = args->GetString(0).ToString(); out.json = args->GetString(2);
  return out.json.length() <= PayloadLimit(out.op) && out.id >= 0 && out.id < CardUpdateId;
}
// The payload as a dictionary; nullptr when it is anything else. The checks below take that nullptr too.
using Payload = CefRefPtr<CefDictionaryValue>;
inline Payload ReadPayload(const CefString& json) {
  auto value = CefParseJSON(json, JSON_PARSER_RFC);
  return value && value->GetType() == VTYPE_DICTIONARY ? value->GetDictionary() : nullptr;
}
inline CefString Text(const Payload& payload, const char* name) {
  return payload && payload->GetType(name) == VTYPE_STRING ? payload->GetString(name) : CefString();
}
inline bool ValidStatus(const Payload& payload) {
  const auto text = [&](const char* name) { return Text(payload, name).ToString16(); };
  return DesktopPolicy::ValidStatus(text("phase"), text("stage"), text("recovery"), text("message"), text("code"), text("details"));
}
// {op, args} of an `assets` request. False: malformed; it gets no answer.
inline bool ReadAssetCall(const Payload& payload, std::string& operation, CefRefPtr<CefListValue>& args) {
  if (!payload || payload->GetType("op") != VTYPE_STRING || payload->GetType("args") != VTYPE_LIST) return false;
  operation = payload->GetString("op").ToString(); args = payload->GetList("args");
  return DesktopPolicy::AssetArguments(operation) == static_cast<int>(args->GetSize());
}
// file.pick {extensions: ["glb", ...], maxBytes}: what the player may choose. False: refused.
inline bool ReadPick(const Payload& payload, std::string& types, int& max_bytes) {
  if (!payload || payload->GetType("extensions") != VTYPE_LIST || payload->GetType("maxBytes") != VTYPE_INT || payload->GetInt("maxBytes") < 1) return false;
  auto list = payload->GetList("extensions"); std::vector<CefString> wanted;
  if (list->GetSize() > 8) return false;
  for (size_t i = 0; i < list->GetSize(); ++i) { if (list->GetType(i) != VTYPE_STRING) return false; wanted.push_back("." + list->GetString(i).ToString()); }
  max_bytes = std::min(payload->GetInt("maxBytes"), FileAccess::MaxBytes);
  return PageRules::PickerPattern(wanted, types);
}
// file.save {name, base64}. False: refused.
inline bool ReadSave(const Payload& payload, std::string& name, std::string& base64) {
  name = Text(payload, "name").ToString(); base64 = Text(payload, "base64").ToString();
  return payload && payload->GetType("base64") == VTYPE_STRING && !FileAccess::SaveType(name).empty() && FileAccess::Base64(base64);
}
// The value of vsync-set, max-fps-set and background-max-fps-set: nullptr, or the error for the page.
inline const char* RenderSettingError(const std::string& op, const Payload& payload) {
  const bool number = payload && payload->GetType("value") == VTYPE_INT;
  if (op == "background-max-fps-set")
    return number && QrazyRender::ValidBackgroundFps(payload->GetInt("value")) ? nullptr : "com_maxfps_background takes a whole number from 0 to 10000";
  const bool valid = op == "vsync-set" ? payload && payload->GetType("enabled") == VTYPE_BOOL : number && QrazyRender::ValidMaxFps(payload->GetInt("value"));
  return valid ? nullptr : op == "vsync-set" ? "r_swapinterval takes 0 or 1" : "com_maxfps takes a whole number from 30 to 10000";
}

// --- replying ---
inline CefRefPtr<CefDictionaryValue> Error(const char* text) {
  auto d = CefDictionaryValue::Create(); d->SetBool("ok", false); d->SetString("error", text); return d;
}
inline CefRefPtr<CefDictionaryValue> Error(const DesktopPolicy::Refused& refused) {
  auto d = Error(refused.text); d->SetString("code", refused.code); return d;
}
inline CefRefPtr<CefDictionaryValue> Success(CefRefPtr<CefValue> value = nullptr) {
  auto d = CefDictionaryValue::Create(); d->SetBool("ok", true); if (value) d->SetValue("data", value); return d;
}
inline CefRefPtr<CefValue> Value(CefRefPtr<CefDictionaryValue> d) { auto v = CefValue::Create(); v->SetDictionary(d); return v; }
inline std::string Serialize(CefRefPtr<CefDictionaryValue> d) { return CefWriteJSON(Value(d), JSON_WRITER_DEFAULT); }
inline CefRefPtr<CefDictionaryValue> ReplyEnvelope(int id, CefRefPtr<CefDictionaryValue> result) {
  auto reply = CefDictionaryValue::Create();
  reply->SetString("type", "reply"); reply->SetInt("id", id); reply->SetDictionary("value", result);
  return reply;
}
inline CefRefPtr<CefDictionaryValue> CoreState(long long build, int interface_version, bool update_failed) {
  auto d = Success(); d->SetDouble("build", static_cast<double>(build)); d->SetInt("interfaceVersion", interface_version); d->SetBool("updateFailed", update_failed);
  return d;
}
}
