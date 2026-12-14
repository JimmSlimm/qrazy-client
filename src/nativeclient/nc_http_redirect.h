// Core library downloads: one optional, manually followed redirect to Filebase.
// Pure logic (no platform HTTP), so the allow-list and hop rules can be tested alone.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace nc {

static constexpr char kCoreRedirectPrefix[] = "https://s3.filebase.io/";

// Accepts only https://s3.filebase.io/<path>: exact host, default port, no userinfo,
// no whitespace, control characters or backslashes.
inline bool isAllowedCoreRedirect(const std::string& location) {
  const std::string prefix = kCoreRedirectPrefix;
  if (location.size() <= prefix.size() || location.size() > 8192) return false;
  if (location.compare(0, prefix.size(), prefix) != 0) return false;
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
  log("core download: Filebase download failed (" + hopError + "), retrying from origin");
  status = 0; location.clear();
  if (!fetch(originUrl, false, body, status, location, error)) { body.clear(); return false; }
  if (status == 200) return true;
  body.clear(); error = "HTTP " + std::to_string(status); return false;
}

}  // namespace nc
