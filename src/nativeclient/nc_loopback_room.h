#pragma once
#include "nc_net.h"
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
#include <chrono>
#include <regex>

namespace nc {
// Private Linux integration only. The Hub must route every send through this filter. One instance per ticket, no reconnect or URL API.
class PrivateRoom {
 public:
  explicit PrivateRoom(Net& socket) : socket_(socket) {}
  bool open(unsigned port, const char* issuer) {
    if (attempted_ || !port || port > 65535 || !issuer || !*issuer) return false;
    attempted_ = true;
    socket_.close();
    socket_.error_.clear();
    socket_.close_ = {};
    socket_.stop_ = false;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return false;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    auto* c = handle.get();
    route_.resolve = curl_slist_append(nullptr, ("::127.0.0.1:" + std::to_string(port)).c_str());
    if (!c || !route_.resolve || !route_.add("Origin: https://game.fixture.test") ||
        curl_easy_setopt(c, CURLOPT_URL, "wss://room.fixture.test/mp/rooms/fixture?wireMin=1&wireMax=1") ||
        curl_easy_setopt(c, CURLOPT_CONNECT_TO, route_.resolve) ||
        curl_easy_setopt(c, CURLOPT_PROXY, "") ||
        curl_easy_setopt(c, CURLOPT_CAINFO, issuer) ||
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, route_.headers) ||
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L) ||
        curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 3000L) ||
        curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 2L) || curl_easy_perform(c)) return false;
    long status = 0;
    if (curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status) || status != 101) return false;
    socket_.ws_ = handle.release();
    socket_.up_ = true;
    socket_.th_ = std::thread(&Net::run, &socket_);
    return true;
  }

  // The trusted game's externalDecoder owns protocol negotiation, roster,
  // rate limits and pose validation. Raw frames must never enter qc_ses_net_in.
  std::vector<NetRaw> wire, projected;
  bool acceptFrame(const NetRaw& frame) {
    // Limit traffic before encoding it for CEF, even if the page stalls.
    const auto now = std::chrono::steady_clock::now();
    if (now - window_ >= std::chrono::seconds(1)) {
      window_ = now;
      bytes_ = texts_ = poses_ = 0;
    }
    bytes_ += frame.data.size();
    return bytes_ <= 131072 && (frame.binary
        ? frame.data.size() <= 29 && ++poses_ <= 2048
        : frame.data.size() <= 16384 && ++texts_ <= 64);
  }
  bool forward(const uint8_t* p, size_t n, bool binary) {
    if (!socket_.sendable()) return false;
    if (!sentHello_) return true;
    if (binary) {
      if ((n != 26 && n != 28) || p[0] != 1) return true;
      return socket_.send(true, p, n, true);
    }
    const std::string_view line(reinterpret_cast<const char*>(p), n);
    if (line == R"({"type":"timed"})") return sendText(R"({"type":"timed","on":true})");
    if (line == R"({"type":"loaded","map":"runway"})" ||
        line.find(R"({"type":"loaded","map":"runway","pbs":)") == 0)
      return sendText(R"({"type":"loaded","map":"runway"})");
    if (line.find(R"({"type":"pingr",)") == 0 && n < 48) sendText(std::string(line));
    return true; // Drop all other core facts and effects.
  }
  bool ready() const { return sentHello_; }
  bool sendText(const std::string& data) {
    if (data.empty() || data.size() > 1700) return false;
    if (!sentHello_) {
      static const std::regex hello(R"(\{"type":"hello","ticket":"mp1\.[a-z0-9-]{1,32}\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]{86}","name":"[A-Za-z0-9][A-Za-z0-9 ._-]{0,23}"\})");
      if (!std::regex_match(data, hello) || data[data.size() - 3] == ' ') return false;
    } else {
      static const std::regex allowed(R"(\{"type":"(loaded","map":"runway"|timed","on":true|bye"|pingr","n":[0-9]{1,10}|chat","text":"[A-Za-z0-9][A-Za-z0-9 .,?'_-]{0,149}")\})");
      if (!std::regex_match(data, allowed)) return false;
      static const std::regex dev(R"("text":"dev_)", std::regex::icase);
      if (std::regex_search(data, dev)) return false;
    }
    if (!socket_.send(false, reinterpret_cast<const uint8_t*>(data.data()), data.size())) return false;
    sentHello_ = true;
    return true;
  }
 private:
  std::chrono::steady_clock::time_point window_{};
  size_t bytes_ = 0, texts_ = 0, poses_ = 0;
  privateServer::Request route_;
  Net& socket_;
  bool attempted_ = false, sentHello_ = false;
};
} // namespace nc
#endif
