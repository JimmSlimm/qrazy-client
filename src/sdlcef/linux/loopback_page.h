#pragma once
#include "nc_loopback_tls.h"
#include "include/cef_browser.h"
#include "include/cef_resource_request_handler.h"
#include "include/cef_task.h"
#include "include/base/cef_callback.h"
#include "include/base/cef_bind.h"
#include "include/wrapper/cef_closure_task.h"
#include <algorithm>
#include <atomic>
#include <cstring>

namespace PrivatePage {
// Only the top-level, unqualified GET / uses the native owner header. Never
// attach it to a Chromium request, a cookie, a redirected URL or a subresource.
class Document final : public CefResourceHandler {
  std::atomic<bool> cancelled{false};
  std::string body;
  size_t offset = 0, headerBytes = 0;
  CefResponse::HeaderMap headers;
  static size_t Data(char* data, size_t size, size_t count, void* context) {
    auto& self = *static_cast<Document*>(context);
    const size_t n = size * count;
    if (self.cancelled || n > 4 * 1024 * 1024 - self.body.size()) return 0;
    self.body.append(data, n);
    return n;
  }
  static size_t Header(char* data, size_t size, size_t count, void* context) {
    auto& self = *static_cast<Document*>(context);
    const size_t n = size * count;
    if (n > 65536 - self.headerBytes) return 0;
    self.headerBytes += n;
    std::string line(data, n);
    if (line.rfind("HTTP/", 0) == 0) self.headers.clear();
    auto split = line.find(':');
    if (split == std::string::npos) return n;
    auto key = line.substr(0, split);
    auto start = line.find_first_not_of(" \t", split + 1);
    auto end = line.find_last_not_of("\r\n \t");
    if (start > end || !strcasecmp(key.c_str(), "Content-Length") ||
        !strcasecmp(key.c_str(), "Content-Encoding") || !strcasecmp(key.c_str(), "Transfer-Encoding") ||
        !strcasecmp(key.c_str(), "Location") || !strcasecmp(key.c_str(), "Connection")) return n;
    self.headers.emplace(key, line.substr(start, end - start + 1));
    return n;
  }
 public:
  bool Fetch(const std::string& cookies) {
    if (cancelled || cookies.find_first_of("\r\n") != cookies.npos) return false;
    nc::privateServer::Request request;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> c(curl_easy_init(), curl_easy_cleanup);
    long status = 0;
    return c && request.apply(c.get(), nc::privateServer::home, true) &&
      !curl_easy_setopt(c.get(), CURLOPT_NOSIGNAL, 1L) &&
      !curl_easy_setopt(c.get(), CURLOPT_TIMEOUT_MS, 10000L) &&
      !curl_easy_setopt(c.get(), CURLOPT_ACCEPT_ENCODING, "") &&
      !curl_easy_setopt(c.get(), CURLOPT_COOKIE, cookies.empty() ? nullptr : cookies.c_str()) &&
      !curl_easy_setopt(c.get(), CURLOPT_HEADERFUNCTION, Header) &&
      !curl_easy_setopt(c.get(), CURLOPT_HEADERDATA, this) &&
      !curl_easy_setopt(c.get(), CURLOPT_WRITEFUNCTION, Data) &&
      !curl_easy_setopt(c.get(), CURLOPT_WRITEDATA, this) &&
      !curl_easy_perform(c.get()) && !curl_easy_getinfo(c.get(), CURLINFO_RESPONSE_CODE, &status) &&
      status == 200 && !body.empty();
  }
  bool Open(CefRefPtr<CefRequest> request, bool& handle, CefRefPtr<CefCallback> callback) override {
    handle = false;
    auto cookie = request->GetHeaderByName("Cookie").ToString();
    if (CefPostTask(TID_FILE_USER_VISIBLE, base::BindOnce(
          [](CefRefPtr<Document> self, CefRefPtr<CefCallback> done, std::string cookies) {
            if (self->Fetch(cookies) && !self->cancelled) done->Continue();
            else done->Cancel();
          }, CefRefPtr<Document>(this), callback, std::move(cookie)))) return true;
    handle = true;
    return false;
  }
  void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& length, CefString&) override {
    response->SetStatus(200);
    response->SetHeaderMap(headers);
    response->SetMimeType("text/html");
    response->SetCharset("utf-8");
    length = body.size();
  }
  bool Read(void* dst, int capacity, int& count, CefRefPtr<CefResourceReadCallback>) override {
    count = int(std::min(body.size() - offset, size_t(capacity)));
    if (!count) return false;
    memcpy(dst, body.data() + offset, count);
    offset += count;
    return true;
  }
  void Cancel() override { cancelled = true; }
  IMPLEMENT_REFCOUNTING(Document);
};

class Handler final : public CefResourceRequestHandler {
 public:
  CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                                                 CefRefPtr<CefRequest> request) override {
    if (frame && frame->IsMain() && request->GetMethod() == "GET" &&
        request->GetResourceType() == RT_MAIN_FRAME && request->GetURL() == nc::privateServer::home)
      return new Document;
    return nullptr;
  }
  IMPLEMENT_REFCOUNTING(Handler);
};
}  // namespace PrivatePage
