// Core library downloads: one optional, manually followed redirect to R2 or the previous Filebase origin.
// Pure logic (no platform HTTP), so the allow-list and hop rules can be tested alone.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace nc {

static constexpr char kCoreR2Prefix[] = "https://9760015e8dda58dc08fee0c525974236.r2.cloudflarestorage.com/qrazy-storage/native/";
static constexpr char kLegacyCorePrefix[] = "https://s3.filebase.io/";

// Accept only a pinned HTTPS prefix: exact host, default port, no userinfo,
// no whitespace, control characters or backslashes.
inline bool isAllowedCoreRedirect(const std::string& location) {
  if (location.size() > 8192) return false;
  if (location.rfind(kCoreR2Prefix, 0) == 0) {
    // Core filenames are plain ASCII. Exclude traversal, escaped separators and fragments.
    const auto file = location.substr(sizeof(kCoreR2Prefix)-1, location.find('?')-(sizeof(kCoreR2Prefix)-1));
    if (file.empty() || file == "." || file == ".." || file.find_first_of("/%#") != std::string::npos) return false;
  } else if (location.rfind(kLegacyCorePrefix, 0) != 0 || location.size() < sizeof(kLegacyCorePrefix)) return false;
  for (unsigned char ch : location)
    if (ch <= 0x20 || ch >= 0x7f || ch == '\\') return false;
  return true;
}

// Host part of an address, for log lines only (printable, capped).
inline std::string redirectHostForLog(const std::string& location) {
  size_t start = location.find("://"); start = start == std::string::npos ? 0 : start + 3;
  size_t end = location.find_first_of("/?#", start); if (end == std::string::npos) end = location.size();
  std::string host;
  for (size_t i = start; i < end && host.size() < 80; ++i) {
    const unsigned char ch = static_cast<unsigned char>(location[i]);
    host += (ch > 0x20 && ch < 0x7f) ? static_cast<char>(ch) : '?';
  }
  return host.empty() ? "none" : host;
}

inline bool isRedirectStatus(long status) { return status == 301 || status == 302 || status == 307 || status == 308; }

// One GET. sendCoreHeader adds "X-Qrazy-Core-Redirect: 1". Returns false on transport failure
// (error set); otherwise status, body (only kept for 200) and Location are filled.
using HttpFetch = std::function<bool(const std::string& url, bool sendCoreHeader, std::vector<uint8_t>& body,
                                     long& status, std::string& location, std::string& error)>;
using HttpLog = std::function<void(const std::string&)>;

inline bool coreGet(const HttpFetch& fetch, const HttpLog& log, const std::string& originUrl, bool allowRedirect,
                    std::vector<uint8_t>& body, std::string& error) {
  long status = 0; std::string location;
  body.clear();
  if (!fetch(originUrl, allowRedirect, body, status, location, error)) { body.clear(); return false; }
  if (status == 200) return true;
  body.clear();
  if (!allowRedirect || !isRedirectStatus(status)) { error = "HTTP " + std::to_string(status); return false; }
  if (!isAllowedCoreRedirect(location)) {
    error = "redirect refused (host " + redirectHostForLog(location) + ")";
    log("core download: " + error);
    return false;
  }
  long hopStatus = 0; std::string hopLocation, hopError;
  if (fetch(location, false, body, hopStatus, hopLocation, hopError)) {
    if (hopStatus == 200) return true;
    hopError = isRedirectStatus(hopStatus) ? "redirect refused (second redirect, host " + redirectHostForLog(hopLocation) + ")"
                                           : "HTTP " + std::to_string(hopStatus);
  }
  body.clear();
  error = "core download failed: " + hopError;
  log(error);
  return false;
}

}  // namespace nc
