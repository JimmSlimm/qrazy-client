#pragma once

#include "include/cef_parser.h"
#include "nc_replay.h"
#include "nc_assets.h"
#include "native_match.h"
#include <cmath>
#include <cstdlib>
#include <string_view>
#include <limits>

namespace QrazyNativeReplay {

// An input log and a fallback position track may share one open message.
inline constexpr int MessageLimit = 16 * 1024 * 1024;

struct Request {
  enum class Operation { Open, Clock, Close, Log, Settings, Text } operation = Operation::Close;
  bool team = false;
  int id = 0;
  nc::ReplayOpen open;
  nc::ReplayClock clock;
  CefRefPtr<CefDictionaryValue> mapAssets;
};

inline bool Number(CefRefPtr<CefDictionaryValue> object, const char* key,
                   double lower, double upper, double& out) {
  const auto type = object->GetType(key);
  if (type != VTYPE_INT && type != VTYPE_DOUBLE) return false;
  const double value = type == VTYPE_INT ? object->GetInt(key) : object->GetDouble(key);
  if (!std::isfinite(value) || value < lower || value > upper) return false;
  out = value;
  return true;
}

inline bool Parse(const std::string& json, nc::ReplayClock::Clock::time_point receipt,
                  Request& out) {
  out = {};
  if (json.size() > MessageLimit) return false;
  auto value = CefParseJSON(json, JSON_PARSER_RFC);
  if (!value || value->GetType() != VTYPE_DICTIONARY) return false;
  auto object = value->GetDictionary();
  if (object->GetType("id") != VTYPE_INT || object->GetInt("id") < 1) return false;
  out.id = object->GetInt("id");
  const std::string op = object->GetString("op");
  if (op == "close") return true;
  if (op == "text") {   // the page answers a chat bind: open the text field
    out.operation = Request::Operation::Text;
    const std::string mode = object->GetString("mode");
    out.team = mode == "team";
    return out.team || mode == "chat";
  }
  if (op == "log") { out.operation = Request::Operation::Log; return true; }   // the console's lines; the client reads the message itself
  if (op == "settings") {   // the same object as the open message's "settings"
    out.operation = Request::Operation::Settings;
    auto settings = object->GetValue("settings");
    if (!settings || settings->GetType() != VTYPE_DICTIONARY) return false;
    out.open.settings = CefWriteJSON(settings, JSON_WRITER_DEFAULT);
    return true;
  }
  if (op == "clock") {
    out.operation = Request::Operation::Clock;
    auto& clock = out.clock;
    const int flags = object->GetInt("flags");
    if (object->GetType("playing") != VTYPE_BOOL || object->GetType("flags") != VTYPE_INT ||
        flags < 0 || !Number(object, "t", 0, std::numeric_limits<double>::max(), clock.t) ||
        !Number(object, "speed", std::numeric_limits<double>::min(),
                std::numeric_limits<double>::max(), clock.speed)) return false;
    if (object->HasKey("seek") && !Number(object, "seek", 0, std::numeric_limits<double>::max(), clock.seek))
      return false;
    clock.received = receipt;
    clock.playing = object->GetBool("playing");
    clock.flags = static_cast<uint32_t>(flags);
    clock.info = object->GetString("info");
    return true;
  }
  if (op != "open") return false;
  out.operation = Request::Operation::Open;
  auto& run = out.open;
  run.id = out.id;
  run.runway = object->GetBool("runway");
  run.map = object->GetString("bsp");
  run.vql = object->GetBool("vql");
  run.strafe = object->GetString("weaponMode") == "s";
  run.hook = object->GetBool("hook");
  run.weaponPhysics = object->GetInt("weaponPhysics");
  run.voice = object->GetString("voice");
  run.lowAmmoMode = object->GetInt("lowAmmoSound");
  run.checkpointSound = object->GetInt("checkpointSound");
  Number(object, "lowAmmoPercentile", 0, 1, run.lowAmmoPercentile);
  run.fixes = object->GetString("fixes");
  auto settings = object->GetValue("settings");
  if (!settings || settings->GetType() != VTYPE_DICTIONARY) return false;
  run.settings = CefWriteJSON(settings, JSON_WRITER_DEFAULT);

  const auto decode = [&](const char* key, std::vector<uint8_t>& bytes) {
    const std::string encoded = object->GetString(key);
    auto binary = CefBase64Decode(encoded);
    if (!binary || !binary->GetSize()) return false;
    bytes.resize(binary->GetSize());
    return binary->GetData(bytes.data(), bytes.size(), 0) == bytes.size() &&
           CefBase64Encode(bytes.data(), bytes.size()).ToString() == encoded;
  };
  if (object->HasKey("track")) {
    if (object->HasKey("log") || object->HasKey("check") || object->HasKey("fallback") ||
        !decode("track", run.track)) return false;
  } else {
    auto spawn = object->GetDictionary("spawn");
    if (!spawn || !Number(object, "crouchSeconds", 0, 10, run.spawn.crouchSeconds)) return false;
    const char* coordinates[] = {"x", "y", "z", "yaw", "pitch"};
    for (size_t i = 0; i < 5; ++i)
      if (!Number(spawn, coordinates[i], -1e7, 1e7, run.spawn.spawn[i])) return false;
    run.spawn.spawnGround = spawn->GetBool("ground");
    run.spawn.hasMoverTime = spawn->HasKey("moverTime");
    if (run.spawn.hasMoverTime &&
        !Number(spawn, "moverTime", 0, std::numeric_limits<double>::max(), run.spawn.moverTime))
      return false;
    run.spawn.flags = QC_RP_APPLY_SPAWN;
    if (object->GetType("exactJump") == VTYPE_BOOL && !object->GetBool("exactJump"))
      run.spawn.flags |= QC_RP_NO_EXACT_JUMP;
    if (!decode("log", run.log)) return false;
    if (object->HasKey("check") || object->HasKey("fallback")) {
      auto point = object->GetList("check");
      if (!point || point->GetSize() != 3 || !decode("fallback", run.fallback)) return false;
      auto& check = run.check.emplace();
      for (size_t i = 0; i < check.size(); ++i) {
        const auto type = point->GetType(i);
        if (type != VTYPE_INT && type != VTYPE_DOUBLE) return false;
        check[i] = type == VTYPE_INT ? point->GetInt(i) : point->GetDouble(i);
        if (!std::isfinite(check[i])) return false;
      }
    }
  }
  out.mapAssets = object;
  return true;
}

template <class AssetPath>
bool Mount(const Request& request, AssetPath assetPath, nc::FileSource& files, std::string& reason) {
  // Use the match asset resolver so the archive and model ordering is identical.
  auto message = request.mapAssets->Copy(false);
  message->SetString("op", "start");
  message->Remove("fixes");
  message->Remove("settings");
  message->Remove("log");
  message->Remove("track");
  message->Remove("fallback");
  auto value = CefValue::Create();
  value->SetDictionary(message);
  QrazyNativeMatch::NativeMatch match;
  if (!QrazyNativeMatch::ParseNativeMatch(CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString(),
                                         assetPath, {}, {}, match)) {
    reason = match.error;
    return false;
  }
  std::string_view args = match.cmdline;
  while (!args.empty()) {
    const size_t start = args.find(' ');
    if (start == std::string_view::npos) break;
    args.remove_prefix(start + 1);
    const int tier = args.rfind("--pk3 ", 0) == 0 ? 2 :
                     args.rfind("--oa-pk3 ", 0) == 0 ? 1 :
                     args.rfind("--pooled-pk3 ", 0) == 0 ? 0 : -1;
    const bool model = args.rfind("--file ", 0) == 0;
    if (tier < 0 && !model) continue;
    const size_t quote = args.find('"');
    const size_t end = quote == std::string_view::npos ? quote : args.find('"', quote + 1);
    if (end == std::string_view::npos) { reason = "Invalid replay asset path."; return false; }
    const std::string path(args.substr(quote + 1, end - quote - 1));
    args.remove_prefix(end + 1);
    const size_t offset = path.rfind('@');
    if (tier >= 0) {
      if (offset == std::string::npos ||
          !files.mountZip(path.substr(0, offset), &reason,
                          path.substr(offset) == "@0" ? 0 : QrazyNativeMatch::AssetHeader, tier))
        return false;
    } else {
      const size_t eq = path.find('='), plus = path.rfind('+');
      if (eq == std::string::npos || offset == std::string::npos || plus == std::string::npos ||
          !(eq < offset && offset < plus)) continue;
      const uint64_t size = std::strtoull(path.c_str() + plus + 1, nullptr, 10);
      files.mountFile(path.substr(0, eq), path.substr(eq + 1, offset - eq - 1),
                      QrazyNativeMatch::AssetHeader, size);
    }
  }
  return true;
}

inline std::string Refused(int id, const std::string& reason) {
  auto packet = CefDictionaryValue::Create();
  packet->SetInt("id", id);
  packet->SetString("state", "refused");
  packet->SetString("reason", reason);
  auto value = CefValue::Create();
  value->SetDictionary(packet);
  return "window.qrazyNativeReplayState&&window.qrazyNativeReplayState(" +
      CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString() + ")";
}

}  // namespace QrazyNativeReplay
