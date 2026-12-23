#pragma once
#include "nc_platform.h"
#if defined(NC_WINDOWS)
#include "nc_loopback_windows.h"
#else
#include "nc_loopback_tls.h"
#endif
#include <array>
#include <atomic>
#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace nc {

// Only these routes may carry the existing credential-bearing hello.
// Community sockets require a separate ticket-only sender and bounded decoder.
inline bool approvedHub(std::string_view url, bool localLaunch) {
  const auto query = url.find("?b=");
  const auto route = url.substr(0, query);
  if (route != "wss://qrazy-game.onrender.com/mp" &&
#if defined(NC_WINDOWS)
      !(localLaunch && (privateServer::selected() ? route == privateServer::hub   // the test room needs the owner header, which this client never sends
                                                  : route == "ws://localhost:5173/mp" || route == "ws://localhost:5173/mp/rooms/test")))
#else
      !(localLaunch && (route == privateServer::hub || route == privateServer::test)))
#endif
    return false;
  if (query == url.npos) return true;  // standalone
  const auto build = url.substr(query + 3);
  return build == "dev" || (build.size() == 7 && build.find_first_not_of("0123456789abcdef") == build.npos);
}

struct NetRaw { bool binary; std::string data; };
struct NetClose { int code = 1006; std::string reason; bool clean = false; };

class Net {
 public:
  ~Net();
  bool connect(const std::string& url, bool localLaunch = false);
  void close();
  bool connected() const { return up_; }
  const std::string& error() const { return error_; }
  bool send(bool binary, const uint8_t* data, size_t size, bool mapState = false);
  bool sendable();
  void discardUnsentMapState();
  size_t poll(std::vector<NetRaw>& out);
  NetClose closeInfo();
 private:
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
  friend class PrivateRoom;
#endif
  void run();
#if defined(NC_WINDOWS)
  void write();
  std::condition_variable writable_;
  std::thread writer_;
  struct Wire;   // everything WinHTTP may still touch after a call returned
  Wire* wire_ = nullptr;
#else
  void* ws_ = nullptr;
#endif
  void receive(bool binary, std::string& message);
  void armSilence();
  bool silent();   // true once: nothing arrived for silenceMs, the connection is dead
  std::atomic<int64_t> heardMs_{0};   // the last message, or the first send before any; 0 = nothing expected yet
  std::thread th_;
  std::atomic<bool> up_{false}, stop_{false};
  std::string error_;
  std::mutex mu_, sendMu_;
  std::vector<NetRaw> raw_;
  size_t rawCount_ = 0, queuedBytes_ = 0;
  NetClose close_;
  std::array<uint8_t, 81940> pending_{};
  std::vector<uint8_t> largePending_;
  size_t pendingSize_ = 0;
  bool pendingBinary_ = false, pendingReady_ = false;
  bool pendingStarted_ = false, pendingMapState_ = false;
};

}  // namespace nc
