// The decisions of the launch-time core update, without network or loading, so they can be tested alone.
#pragma once
#include "nc_json.h"
#include <cmath>
#include <string>
#include <string_view>

namespace nc {
struct CoreRelease { long long build = 0; std::string siteFile, sha; size_t size = 0; };

// The release the site's manifest lists for this platform and interface; false with a reason when it is not usable.
inline bool parseCoreManifest(const std::string& json, int iface, const char* platform, const char* extension,
                              size_t maxBytes, CoreRelease& out, const char*& why) {
  JP parser{json.data(), json.data() + json.size()};
  const J root = parser.value();
  parser.ws();
  if (!parser.ok || parser.p != parser.e || root.t != J::Obj || root.num("interfaceVersion", -1) != iface) { why = "invalid manifest or interface"; return false; }
  const double build = root.num("build", -1);
  if (!(build >= 1 && build <= 999999999999999.0) || std::floor(build) != build) { why = "invalid build"; return false; }
  const J* files = root.get("files");
  const J* entry = files && files->t == J::Obj ? files->get(platform) : nullptr;
  if (!entry || entry->t != J::Obj) { why = "no core for this platform"; return false; }
  CoreRelease r;
  r.build = static_cast<long long>(build);
  r.siteFile = entry->str("file");
  r.sha = entry->str("sha256");
  const double size = entry->num("size", -1);
  const std::string_view ext = extension;
  if (r.siteFile.empty() || r.siteFile.size() > 128 || r.siteFile.front() == '.' ||
      r.siteFile.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos ||
      r.siteFile.size() <= ext.size() || r.siteFile.compare(r.siteFile.size() - ext.size(), ext.size(), ext) != 0 ||
      r.sha.size() != 64 || r.sha.find_first_not_of("0123456789abcdef") != std::string::npos ||
      !(size >= 1 && size <= maxBytes) || std::floor(size) != size) { why = "invalid platform entry"; return false; }
  r.size = static_cast<size_t>(size);
  out = r;
  return true;
}

// An intact local core that makes downloading the listed one pointless.
inline bool coreCovers(long long haveBuild, const std::string& haveSha, const CoreRelease& listed) {
  return haveBuild > listed.build || (haveBuild == listed.build && haveSha == listed.sha);
}

// A newer core was listed than the one that ended up loaded. A locally built (dev) core is never out of date.
inline bool coreUpdateFailed(long long listedBuild, long long loadedBuild, bool devCore) {
  return !devCore && listedBuild > loadedBuild;
}
}  // namespace nc
