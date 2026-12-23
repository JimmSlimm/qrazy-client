#include "nc_http.h"
#include "nc_http_redirect.h"
#include "nc_platform.h"
// logf lives in nc_vk.cpp; declared here to keep Vulkan headers out of this file.
namespace nc { void logf(const char* fmt, ...); }
#include <atomic>
#include <cstring>

#if defined(NC_WINDOWS)
#include <windows.h>
#include <winhttp.h>
#include "nc_loopback_windows.h"
#else
#include "nc_loopback_tls.h"
#endif

namespace nc {

static constexpr char kCoreOrigin[] = "https://qrazy-game.onrender.com";
#if defined(NC_WINDOWS)
static const char* stagingOrigin() { return privateServer::selected() ? privateServer::origin : "http://localhost:5173"; }
#else
static const char* stagingOrigin() { return privateServer::origin; }
#endif
static std::atomic<size_t> g_received{0};
size_t httpReceived() { return g_received; }

#if defined(NC_WINDOWS)
// One GET with redirects off. Storage hops (external=true) are re-checked after cracking:
// https, pinned host, port 443; cookies are disabled and only the presigned URL is sent.
static bool fetchOnce(const std::string& url, bool staging, bool external, bool sendCoreHeader, std::vector<uint8_t>& body,
                      size_t maxBytes, long& status, std::string& location, std::string& error, int timeoutMs) {
  body.clear(); status = 0; location.clear();
  std::wstring w(url.begin(), url.end()); URL_COMPONENTS uc; memset(&uc, 0, sizeof uc); uc.dwStructSize = sizeof uc;
  uc.dwSchemeLength = (DWORD)-1; uc.dwHostNameLength = (DWORD)-1; uc.dwUrlPathLength = (DWORD)-1; uc.dwExtraInfoLength = (DWORD)-1;
  if (!WinHttpCrackUrl(w.c_str(), 0, 0, &uc) || !uc.lpszHostName || !uc.dwHostNameLength) { error = "bad address"; return false; }
  const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
  if (uc.dwUserNameLength || uc.dwPasswordLength) { error = "bad address"; return false; }
  if (external && (uc.nScheme != INTERNET_SCHEME_HTTPS || uc.nPort != INTERNET_DEFAULT_HTTPS_PORT || !isAllowedCoreRedirect(url) ||
                   w.compare(8, w.find(L'/', 8) - 8, host) != 0)) {
    error = "redirect refused (host " + redirectHostForLog(url) + ")"; return false;
  }
  std::wstring requestPath = uc.lpszUrlPath ? std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength) : L"/";
  if (uc.lpszExtraInfo) requestPath.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
  const bool privateTarget = staging && !external && privateServer::selected();
  const bool secure = !staging || external || privateTarget;
  HINTERNET s = WinHttpOpen(L"Qrazy", staging && !external ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0); if (!s) { error = "WinHTTP unavailable"; return false; }
  WinHttpSetTimeouts(s, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
  HINTERNET c = WinHttpConnect(s, host.c_str(), uc.nPort, 0); HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", requestPath.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0) : nullptr;
  bool ok = false;
  DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  DWORD noCookies = WINHTTP_DISABLE_COOKIES;
  DWORD noAutoLogon = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
  const wchar_t* header = sendCoreHeader ? L"X-Qrazy-Core-Redirect: 1\r\n" : WINHTTP_NO_ADDITIONAL_HEADERS;
  const DWORD headerLength = sendCoreHeader ? (DWORD)-1L : 0;
  if (r && (!privateTarget || privateServer::allowIssuer(r)) && WinHttpSetOption(r, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof redirect) &&
      WinHttpSetOption(r, WINHTTP_OPTION_DISABLE_FEATURE, &noCookies, sizeof noCookies) &&
      WinHttpSetOption(r, WINHTTP_OPTION_AUTOLOGON_POLICY, &noAutoLogon, sizeof noAutoLogon) &&
      WinHttpSendRequest(r, header, headerLength, nullptr, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr) &&
      (!privateTarget || privateServer::pinned(r))) {
    DWORD code = 0, sz = sizeof code; WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &sz, nullptr);
    status = (long)code; ok = true;
    if (isRedirectStatus(status)) {
      DWORD bytes = 0; WinHttpQueryHeaders(r, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &bytes, WINHTTP_NO_HEADER_INDEX);
      if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && bytes > 0 && bytes < 32768) {
        std::wstring value(bytes / sizeof(wchar_t), L'\0');
        if (WinHttpQueryHeaders(r, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, value.data(), &bytes, WINHTTP_NO_HEADER_INDEX)) {
          value.resize(bytes / sizeof(wchar_t));
          for (wchar_t ch : value) location += (ch > 0 && ch < 0x80) ? (char)ch : '?';
        }
      }
    } else if (status == 200) {
      DWORD avail = 0;
      for (;;) {
        if (!WinHttpQueryDataAvailable(r, &avail)) { error = "read failed"; ok = false; break; }
        if (!avail) break;
        if (body.size() + avail > maxBytes) { error = "too large"; ok = false; break; }
        const size_t at = body.size(); body.resize(at + avail); DWORD got = 0;
        if (!WinHttpReadData(r, body.data() + at, avail, &got)) { error = "read failed"; ok = false; break; } body.resize(at + got); g_received = body.size();
      }
    }
  } else error = "request failed";
  if (r) WinHttpCloseHandle(r); if (c) WinHttpCloseHandle(c); WinHttpCloseHandle(s); if (!ok || status != 200) body.clear(); return ok;
}
#else
struct Download {
  std::vector<uint8_t>& body;
  size_t limit;
};
static size_t onData(char* bytes, size_t size, size_t count, void* user) {
  auto& download = *static_cast<Download*>(user);
  const size_t length = size * count;
  if (length > download.limit - download.body.size()) return 0;
  try {
    const auto* start = reinterpret_cast<const uint8_t*>(bytes);
    download.body.insert(download.body.end(), start, start + length);
    g_received = download.body.size();
  } catch (...) {
    return 0;
  }
  return length;
}
// One GET with redirects off. Storage hops (external=true) are https only; curl's cookie engine
// stays off and no auth or custom headers are set, so only the presigned URL is sent.
static bool fetchOnce(const std::string& url, bool staging, bool external, bool sendCoreHeader, std::vector<uint8_t>& body,
                      size_t maxBytes, long& status, std::string& location, std::string& error, int timeoutMs) {
  body.clear(); status = 0; location.clear();
  static const bool initialized = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
  CURL* c = initialized ? curl_easy_init() : nullptr; if (!c) { error = "curl unavailable"; return false; }
  Download download{body, maxBytes};
  curl_slist* headers = sendCoreHeader ? curl_slist_append(nullptr, "X-Qrazy-Core-Redirect: 1") : nullptr;
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
  curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
  curl_easy_setopt(c, CURLOPT_URL, url.c_str()); curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L); curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, (long)timeoutMs); curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, (long)timeoutMs);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onData); curl_easy_setopt(c, CURLOPT_WRITEDATA, &download); curl_easy_setopt(c, CURLOPT_USERAGENT, "Qrazy");
  curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
  curl_easy_setopt(c, CURLOPT_NETRC, (long)CURL_NETRC_IGNORED);
  if (headers) curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
  privateServer::Request request;
  if (staging && (external || !request.apply(c, url))) {
    curl_easy_cleanup(c);
    curl_slist_free_all(headers);
    error = "private core transport unavailable";
    return false;
  }
  const CURLcode rc = curl_easy_perform(c); curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
  if (rc == CURLE_OK && isRedirectStatus(status)) { char* next = nullptr; if (curl_easy_getinfo(c, CURLINFO_REDIRECT_URL, &next) == CURLE_OK && next) location = next; }
  curl_easy_cleanup(c); curl_slist_free_all(headers);
  if (rc != CURLE_OK) { error = curl_easy_strerror(rc); body.clear(); return false; }
  if (status != 200) body.clear();
  else if (body.size() > maxBytes) { error = "too large"; body.clear(); return false; }
  return true;
}
#endif

bool httpGet(const std::string& path, bool staging, std::vector<uint8_t>& body, size_t maxBytes, std::string& error, int timeoutMs, bool coreFile) {
  body.clear();
  if (path.rfind(staging ? "/native/staging/" : "/native/", 0) != 0) { error = "invalid core path"; return false; }
  const std::string url = std::string(staging ? stagingOrigin() : kCoreOrigin) + path;
  const HttpFetch fetch = [&](const std::string& target, bool sendCoreHeader, std::vector<uint8_t>& out, long& status, std::string& location, std::string& err) {
    const bool external = target != url;
    if (external && !isAllowedCoreRedirect(target)) { err = "redirect refused (host " + redirectHostForLog(target) + ")"; return false; }
    return fetchOnce(target, staging, external, sendCoreHeader, out, maxBytes, status, location, err, timeoutMs);
  };
  const bool ok = coreGet(fetch, [](const std::string& line) { logf("%s", line.c_str()); }, url, coreFile && !staging, body, error);
  if (ok && body.size() > maxBytes) { error = "too large"; body.clear(); return false; }
  return ok;
}

}  // namespace nc
