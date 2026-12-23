#include "nc_net.h"
#include "nc_vk.h"      // logf
#if defined(NC_WINDOWS)
#include <winhttp.h>
#else
#include <curl/curl.h>
#include <poll.h>
#endif
#include <chrono>
#include <cstring>


namespace nc {

static constexpr size_t maxMessage = 4 * 1024 * 1024;
// The hub sends every joined player a message each second, so this much silence is a dead connection. Below the hub's own 30 s.
static constexpr int64_t silenceMs = 15000;
static int64_t steadyMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static const char* originHeader(bool localLaunch) {
  if (!localLaunch) return "Origin: https://qrazy-game.onrender.com";
#if defined(NC_WINDOWS)
  if (!privateServer::selected()) return "Origin: http://localhost:5173";
  static const std::string header = std::string("Origin: ") + privateServer::origin; return header.c_str();
#else
  return "Origin: https://qrazy.localhost:5173";
#endif
}

#if defined(NC_WINDOWS)
static std::wstring widen(const std::string& s) { if (s.empty()) return {}; const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0); std::wstring w((size_t)n, L'\0'); MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n); return w; }
#endif

Net::~Net() { close(); }

void Net::armSilence() {
  int64_t none = 0;
  heardMs_.compare_exchange_strong(none, steadyMs());
}

bool Net::silent() {
  const int64_t heard = heardMs_;
  if (!heard || steadyMs() - heard < silenceMs) return false;
  logf("net: nothing received for %d s, the connection is dead", int(silenceMs / 1000));
  std::lock_guard<std::mutex> lock(mu_);
  close_.reason = "connection lost (silent)";
  return true;
}

#if defined(NC_WINDOWS)
// WinHTTP runs asynchronously, each of the two threads waiting for its own call. Its synchronous mode is not usable here: Wine answers a
// ping inside Receive without a lock against a Send on the other thread, which corrupts the frame and can loop both threads forever.
// Deleted only after HANDLE_CLOSING of both handles; until then a callback or a cancelled call may still write to it.
struct Net::Wire {
  HANDLE step = event(), sent = event(), received = event(), shut = event(), closed = event(), stop = event();
  HINTERNET session = nullptr, conn = nullptr, req = nullptr, ws = nullptr;
  DWORD stepError = 0, sentError = 0, receivedError = 0, got = 0, unusedLength = 0;
  WINHTTP_WEB_SOCKET_BUFFER_TYPE type{}, unusedType{};
  std::atomic<int> handles{0};
  bool sending = false;   // the writer gave up on a call that has not completed
  std::vector<uint8_t> out;
  std::array<char, 65536> in;
  static HANDLE event() { return CreateEventW(nullptr, TRUE, FALSE, nullptr); }
  bool ready() const { return step && sent && received && shut && closed && stop; }
  ~Wire() { for (HANDLE h : {step, sent, received, shut, closed, stop}) if (h) CloseHandle(h); }

  static void CALLBACK callback(HINTERNET handle, DWORD_PTR context, DWORD status, void* info, DWORD) {
    Wire* w = reinterpret_cast<Wire*>(context);
    if (!w) return;
    const auto done = [](DWORD& slot, DWORD error, HANDLE event) { slot = error; SetEvent(event); };
    switch (status) {
      case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
      case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE: done(w->stepError, NO_ERROR, w->step); break;
      case WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE: done(w->sentError, NO_ERROR, w->sent); break;
      case WINHTTP_CALLBACK_STATUS_READ_COMPLETE: {
        const auto& s = *static_cast<const WINHTTP_WEB_SOCKET_STATUS*>(info);
        w->got = s.dwBytesTransferred; w->type = s.eBufferType;
        done(w->receivedError, NO_ERROR, w->received); break;
      }
      case WINHTTP_CALLBACK_STATUS_SHUTDOWN_COMPLETE: SetEvent(w->shut); break;
      case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
        if (handle == w->req) { done(w->stepError, static_cast<const WINHTTP_ASYNC_RESULT*>(info)->dwError, w->step); break; }
        const auto& r = *static_cast<const WINHTTP_WEB_SOCKET_ASYNC_RESULT*>(info);
        if (r.Operation == WINHTTP_WEB_SOCKET_SEND_OPERATION) done(w->sentError, r.AsyncResult.dwError, w->sent);
        else if (r.Operation == WINHTTP_WEB_SOCKET_RECEIVE_OPERATION) done(w->receivedError, r.AsyncResult.dwError, w->received);
        else SetEvent(w->shut);
        break;
      }
      case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING: if (w->handles.fetch_sub(1) == 1) SetEvent(w->closed); break;
    }
  }
  bool watch(HINTERNET handle) {   // from here on the handle reports to this Wire, its end included
    DWORD_PTR self = reinterpret_cast<DWORD_PTR>(this);
    ++handles;   // first, and also when this fails: a WebSocket already has its request's callback
    return WinHttpSetOption(handle, WINHTTP_OPTION_CONTEXT_VALUE, &self, sizeof self) &&
           WinHttpSetStatusCallback(handle, callback, WINHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS, 0) != WINHTTP_INVALID_STATUS_CALLBACK;
  }
  // One step of the handshake: `started` is what the call returned. The error stays in GetLastError.
  bool finish(BOOL started) {
    if (!started) return false;
    const DWORD error = WaitForSingleObject(step, 30000) == WAIT_OBJECT_0 ? stepError : ERROR_WINHTTP_TIMEOUT;   // WinHTTP's own limits are shorter
    ResetEvent(step);
    SetLastError(error);
    return error == NO_ERROR;
  }
  static void release(Wire* w) {
    const bool watched = w->ws || w->req;
    if (w->ws) WinHttpCloseHandle(w->ws);
    if (w->req) WinHttpCloseHandle(w->req);
    if (w->conn) WinHttpCloseHandle(w->conn);
    if (w->session) WinHttpCloseHandle(w->session);
    // The event, not the count: the last callback may still be on its way to setting it.
    if (watched && WaitForSingleObject(w->closed, 2000) != WAIT_OBJECT_0) { logf("net: WinHTTP did not finish closing within 2 s, its buffers are left allocated"); return; }
    delete w;
  }
};

bool Net::connect(const std::string& url, bool localLaunch) {
  close(); error_.clear(); close_ = {}; stop_ = false; heardMs_ = 0;
  if (!approvedHub(url, localLaunch)) {
    error_ = "invalid WebSocket URL";
    return false;
  }
  URL_COMPONENTSW uc{};
  uc.dwStructSize = sizeof uc;
  uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = DWORD(-1);
  const std::wstring wurl = widen(url); std::wstring u = wurl; if (u.compare(0, 6, L"wss://") == 0) u = L"https://" + u.substr(6); else if (u.compare(0, 5, L"ws://") == 0) u = L"http://" + u.substr(5);
  if (!WinHttpCrackUrl(u.c_str(), 0, 0, &uc)) { error_ = "bad url"; return false; }
  const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
  std::wstring path = uc.dwUrlPathLength ? std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength) : L"/";
  if (uc.dwExtraInfoLength) path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
  const bool privateTarget = localLaunch && host == L"qrazy.localhost";
  const DWORD access = uc.nScheme == INTERNET_SCHEME_HTTP || privateTarget ? WINHTTP_ACCESS_TYPE_NO_PROXY
                                                         : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
  Wire* const w = new Wire;
  const auto refuse = [&](std::string why) { error_ = std::move(why); Wire::release(w); return false; };
  if (!w->ready()) return refuse("no events");
  w->session = WinHttpOpen(L"Qrazy-native", access, nullptr, nullptr, WINHTTP_FLAG_ASYNC); if (!w->session) return refuse("WinHttpOpen failed");
  WinHttpSetTimeouts(w->session, 5000, 5000, 5000, 5000);
  w->conn = WinHttpConnect(w->session, host.c_str(), uc.nPort, 0); if (!w->conn) return refuse("connect failed");
  HINTERNET req = w->req = WinHttpOpenRequest(w->conn, L"GET", path.c_str(), nullptr, nullptr, nullptr, uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
  if (!req || !w->watch(req)) return refuse("request failed");
  const auto origin = widen(originHeader(localLaunch));
  DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
  DWORD status = 0, length = sizeof status;
  if ((privateTarget && !privateServer::allowIssuer(req)) ||
      !WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof disabled) ||
      !WinHttpAddRequestHeaders(req, origin.c_str(), (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD) ||
      !WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
      !w->finish(WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, reinterpret_cast<DWORD_PTR>(w))) || !w->finish(WinHttpReceiveResponse(req, nullptr)) ||
      (privateTarget && !privateServer::pinned(req)) ||
      !WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           nullptr, &status, &length, nullptr) || status != 101) {
    const DWORD code = GetLastError();
    return refuse("upgrade failed (" + (status ? "status " + std::to_string(status) : std::to_string(code)) + ")" + (privateTarget && code == ERROR_WINHTTP_SECURE_FAILURE ? ": the certificate is not the private profile's" : "")); }
  w->ws = WinHttpWebSocketCompleteUpgrade(req, reinterpret_cast<DWORD_PTR>(w));
  if (!w->ws || !w->watch(w->ws)) return refuse("websocket upgrade refused");
  w->req = nullptr; WinHttpCloseHandle(req);
  DWORD receiveTimeout = 0;   // silent() decides, not WinHTTP
  WinHttpSetOption(w->ws, WINHTTP_OPTION_RECEIVE_TIMEOUT, &receiveTimeout, sizeof receiveTimeout);
  wire_ = w; up_ = true;
  th_ = std::thread([this] { run(); });
  writer_ = std::thread([this] { write(); });
  logf("net: WebSocket connected");
  return true;
}

// Every wait in here is bounded: it runs on the match thread, also when the connection is dead.
void Net::close() {
  {
    std::lock_guard<std::mutex> lock(sendMu_);
    stop_ = true;
    up_ = false;
  }
  if (wire_) SetEvent(wire_->stop);
  writable_.notify_one();
  if (writer_.joinable()) writer_.join();
  if (th_.joinable()) th_.join();
  pendingReady_ = false;
  if (wire_) {
    if (!wire_->sending && WinHttpWebSocketShutdown(wire_->ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0) == NO_ERROR)
      WaitForSingleObject(wire_->shut, 500);
    Wire::release(wire_);
    wire_ = nullptr;
  }
  rawCount_ = queuedBytes_ = 0;
}

void Net::write() {
  Wire& w = *wire_;
  std::unique_lock<std::mutex> lock(sendMu_);
  while (true) {
    writable_.wait(lock, [&] { return stop_ || pendingReady_; });
    if (stop_) return;
    const auto type = pendingBinary_ ? WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE :
                                       WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
    const uint8_t* data = pendingSize_ > pending_.size() ? largePending_.data() : pending_.data();
    w.out.assign(data, data + pendingSize_);   // keeps its storage: no allocation after the largest message
    pendingStarted_ = true;
    lock.unlock();
    armSilence();
    ResetEvent(w.sent);
    DWORD result = WinHttpWebSocketSend(w.ws, type, w.out.data(), (DWORD)w.out.size());
    if (result == NO_ERROR) {
      const HANDLE either[] = {w.sent, w.stop};
      if (WaitForMultipleObjects(2, either, FALSE, INFINITE) != WAIT_OBJECT_0 && WaitForSingleObject(w.sent, 500) != WAIT_OBJECT_0) {
        w.sending = true;   // close() ends the call with the handle
        return;
      }
      result = w.sentError;
    }
    lock.lock();
    if (result != NO_ERROR) {
      std::lock_guard<std::mutex> receiveLock(mu_);
      if (close_.reason.empty()) close_.reason = "send failed (" + std::to_string(result) + ")";
      up_ = false;
      SetEvent(w.stop);   // the reader waits for this too
      return;
    }
    pendingReady_ = false;
  }
}
#endif

bool Net::sendable() {
  std::lock_guard<std::mutex> lock(sendMu_);
  return up_ && !pendingReady_;
}

void Net::discardUnsentMapState() {
  std::lock_guard<std::mutex> lock(sendMu_);
  if (pendingReady_ && pendingMapState_ && !pendingStarted_) pendingReady_ = false;
}

bool Net::send(bool binary, const uint8_t* data, size_t size, bool mapState) {
  std::lock_guard<std::mutex> lock(sendMu_);
  if (!up_ || pendingReady_) return false;
  if (size > pending_.size()) largePending_.assign(data, data + size);
  else if (size) std::memcpy(pending_.data(), data, size);
  pendingSize_ = size;
  pendingBinary_ = binary;
  pendingMapState_ = mapState;
  pendingStarted_ = false;
  pendingReady_ = true;
#if defined(NC_WINDOWS)
  writable_.notify_one();
#endif
  return true;
}

void Net::receive(bool binary, std::string& message) {
  std::lock_guard<std::mutex> lock(mu_);
  if (rawCount_ < 4096 && message.size() <= 16 * 1024 * 1024 - queuedBytes_) {
    queuedBytes_ += message.size();
    if (rawCount_ == raw_.size()) raw_.emplace_back();
    auto& slot = raw_[rawCount_++];
    slot.binary = binary;
    slot.data.assign(message);
  } else {
    close_.reason = "receive queue full";
    up_ = false;
  }
  message.clear();
}

size_t Net::poll(std::vector<NetRaw>& out) {
  std::lock_guard<std::mutex> lock(mu_);
  out.swap(raw_);
  const size_t count = rawCount_;
  rawCount_ = queuedBytes_ = 0;
  return count;
}

NetClose Net::closeInfo() {
  std::lock_guard<std::mutex> lock(mu_);
  return close_;
}

#if defined(NC_WINDOWS)
void Net::run() {
  std::string message;
  Wire& w = *wire_;
  auto& buffer = w.in;
  const HINTERNET socket = w.ws;
  while (!stop_ && up_) {
    ResetEvent(w.received);
    DWORD err = WinHttpWebSocketReceive(socket, buffer.data(), (DWORD)buffer.size(), &w.unusedLength, &w.unusedType);
    if (err == NO_ERROR) {
      const HANDLE either[] = {w.received, w.stop};
      DWORD what;
      while ((what = WaitForMultipleObjects(2, either, FALSE, 1000)) == WAIT_TIMEOUT && !silent()) {}
      if (what != WAIT_OBJECT_0) break;
      err = w.receivedError;
    }
    if (err != NO_ERROR) {
      std::lock_guard<std::mutex> lock(mu_);
      close_.reason = "connection lost (" + std::to_string(err) + ")";
      break;
    }
    heardMs_ = steadyMs();
    const DWORD got = w.got;
    const auto type = w.type;
    if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
      USHORT code = 0;
      DWORD length = 0;
      if (WinHttpWebSocketQueryCloseStatus(socket, &code, buffer.data(), 123, &length) == NO_ERROR) {
        std::lock_guard<std::mutex> lock(mu_);
        close_ = {code, std::string(buffer.data(), length), true};
      }
      break;
    }
    if (got > maxMessage - message.size()) {
      std::lock_guard<std::mutex> lock(mu_);
      close_.reason = "message too large";
      break;
    }
    message.append(buffer.data(), got);
    if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
        type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE)
      receive(type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, message);
  }
  up_ = false;
}

#else
// ---- Linux transport: libcurl's WebSocket API (CURLOPT_CONNECT_ONLY 2). One worker thread owns the easy handle: it sends what the other threads queued and receives in between.
bool Net::connect(const std::string& url, bool localLaunch) {
  close(); error_.clear(); close_ = {}; stop_ = false; heardMs_ = 0;
  if (!approvedHub(url, localLaunch)) {
    error_ = "invalid WebSocket URL";
    return false;
  }
  static const bool globalInit = (curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
  if (!globalInit) { error_ = "curl initialization failed"; return false; }
  CURL* e = curl_easy_init(); if (!e) { error_ = "curl_easy_init failed"; return false; }
  privateServer::Request request;
  const bool localTarget = url.rfind("wss://qrazy.localhost:5173/", 0) == 0;
  if (!request.add(originHeader(localLaunch)) ||
      (localTarget && !request.apply(e, url)) ||
      curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 0L) ||
      curl_easy_setopt(e, CURLOPT_MAXREDIRS, 0L) ||
      curl_easy_setopt(e, CURLOPT_URL, url.c_str()) ||
      curl_easy_setopt(e, CURLOPT_CONNECT_ONLY, 2L) ||
      curl_easy_setopt(e, CURLOPT_HTTPHEADER, request.headers) ||
      curl_easy_setopt(e, CURLOPT_USERAGENT, "Qrazy-native") ||
      curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT_MS, 5000L)) {
    curl_easy_cleanup(e);
    error_ = "websocket setup failed";
    return false;
  }
  const CURLcode rc = curl_easy_perform(e);
  long status = 0;
  if (rc == CURLE_OK && (curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &status) || status != 101)) {
    error_ = "websocket upgrade refused";
    curl_easy_cleanup(e);
    return false;
  }
  if (rc != CURLE_OK) { error_ = std::string("websocket upgrade failed: ") + curl_easy_strerror(rc); curl_easy_cleanup(e); return false; }
  ws_ = e; up_ = true;
  th_ = std::thread([this] { run(); });
  logf("net: WebSocket connected");
  return true;
}

// libcurl before 8.x declares the frame pointer without const (the Debian 12 build baseline), newer releases with it.
template <class Frame>
static CURLcode wsRecv(CURLcode (*recv)(CURL*, void*, size_t, size_t*, Frame**), CURL* socket, void* data, size_t size, size_t* got, const curl_ws_frame*& meta) {
  Frame* frame = nullptr; const CURLcode rc = recv(socket, data, size, got, &frame); meta = frame; return rc;
}

void Net::close() {
  stop_ = true; up_ = false; if (th_.joinable()) th_.join();
  if (ws_) { size_t sent = 0; curl_ws_send((CURL*)ws_, "", 0, &sent, 0, CURLWS_CLOSE); curl_easy_cleanup((CURL*)ws_); ws_ = nullptr; }
  pendingReady_ = false;
  rawCount_ = queuedBytes_ = 0;
}

void Net::run() {
  CURL* socket = (CURL*)ws_;
  std::array<char, 65536> buffer;
  std::string message, closeReason;
  bool binary = false, assembling = false;
  size_t offset = 0;
  while (!stop_ && up_) {
    bool waitingToSend = false;
    {
      std::lock_guard<std::mutex> lock(sendMu_);
      if (pendingReady_) {
        size_t sent = 0;
        const uint8_t* data = pendingSize_ > pending_.size() ? largePending_.data() : pending_.data();
        pendingStarted_ = true;
        armSilence();
        const auto rc = curl_ws_send(socket, data + offset, pendingSize_ - offset, &sent, 0,
                                     pendingBinary_ ? CURLWS_BINARY : CURLWS_TEXT);
        offset += sent;
        if (rc != CURLE_OK && rc != CURLE_AGAIN) {
          closeReason = curl_easy_strerror(rc);
          break;
        }
        if (rc == CURLE_OK && offset == pendingSize_) {
          pendingReady_ = false;
          offset = 0;
        }
        waitingToSend = pendingReady_;
      }
    }
    size_t got = 0;
    const struct curl_ws_frame* meta = nullptr;
    const auto rc = wsRecv(curl_ws_recv, socket, buffer.data(), buffer.size(), &got, meta);
    if (rc == CURLE_AGAIN) {
      if (silent()) break;
      curl_socket_t fd = CURL_SOCKET_BAD;
      curl_easy_getinfo(socket, CURLINFO_ACTIVESOCKET, &fd);
      if (fd != CURL_SOCKET_BAD) { struct pollfd p = {fd, short(POLLIN | (waitingToSend ? POLLOUT : 0)), 0}; ::poll(&p, 1, 2); }
      else std::this_thread::sleep_for(std::chrono::milliseconds(2));
      continue;
    }
    if (rc != CURLE_OK) { closeReason = curl_easy_strerror(rc); break; }
    heardMs_ = steadyMs();
    if (!meta) continue;
    if (meta->flags & CURLWS_CLOSE) {
      std::lock_guard<std::mutex> lock(mu_);
      close_ = got >= 2 ? NetClose{(uint8_t(buffer[0]) << 8) | uint8_t(buffer[1]),
                                   std::string(buffer.data() + 2, got - 2), true}
                        : NetClose{1005, {}, true};
      break;
    }
    if (meta->flags & (CURLWS_PING | CURLWS_PONG)) continue;
    if (!assembling) {
      if (!(meta->flags & (CURLWS_TEXT | CURLWS_BINARY))) continue;
      binary = (meta->flags & CURLWS_BINARY) != 0;
      assembling = true;
    }
    if (got > maxMessage - message.size()) {
      std::lock_guard<std::mutex> lock(mu_);
      close_.reason = "message too large";
      break;
    }
    message.append(buffer.data(), got);
    if (meta->bytesleft == 0 && !(meta->flags & CURLWS_CONT)) {
      receive(binary, message);
      assembling = false;
    }
  }
  if (!closeReason.empty()) {
    std::lock_guard<std::mutex> lock(mu_);
    close_.reason = std::move(closeReason);
  }
  up_ = false;
}

#endif


}  // namespace nc
