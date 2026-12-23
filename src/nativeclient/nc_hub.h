#pragma once
#include "nc_coreload.h"
#include "nc_net.h"
#include "nc_loopback_room.h"
#include "core_records.h"
#include <deque>
#include <functional>
#include <future>
#include <string_view>

namespace nc {

struct HubRequest {
  enum Op { Page   // text = a message of the page for the hub, JSON, as it came
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
    , RoomInput   // a private room's message as the trusted page passed it on: text, or a = 1 binary
#endif
  } op;
  int sid = 0, kind = 0, a = 0, b = 0;
  double value = 0;
  std::string text;
  bool localLaunch = false;
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
  bool room = false;   // Page: for a private room of the localhost fixture; plain = its text, which the room's allowlist judges
  std::string plain;
#endif
};

struct HubEvent {
  int sid;
  const char* type;
  std::string_view data;
  int code = 0;
  bool clean = false;
  bool close = false;   // code and clean are meant
};

// One op of the core's hub session (core_records.h, CR_HUB_OP_*): the answer's rows by address. False = the core has no hub session.
struct HubCall {
  CrHubIn in{};
  CrHubAnswer out{};
  explicit HubCall(uint32_t op, const void* data = nullptr, size_t size = 0) { in.op = op; in.data = uint64_t(uintptr_t(data)); in.size = uint32_t(size); }
  bool run();
  CrHubRow row(uint32_t i) const;
};
template <class T> inline std::basic_string_view<T> hubData(const CrHubRow& r) { return {reinterpret_cast<const T*>(uintptr_t(r.data)), r.size}; }

// The socket to the hub, and the queue of the page's messages for it. What any message means is the core's (native-core/hub.hpp of qlrace2): this carries out its rows.
// The render thread owns this while a match runs. Between matches the host
// services it after joining the render thread and before starting another.
class Hub {
 public:
  using Follow = std::function<void(const CrHubRow&)>;   // CR_HUB_WATCHED, _MOVERS, _ITEMS
  void post(HubRequest request);
  void setSink(void (*sink)(const HubEvent&)) { sink_ = sink; }
  void service(const Follow& follow = {});
  void openStandalone(const std::string& url, const std::string& name, const char* token);
  void shutdown();
  void mapLoading();
  void mapReady(std::string_view map);
  void matchBegin();
  bool connected() const { return live_ && socket_.connected(); }
  unsigned generation() const { return generation_; }
  unsigned mapRevision() const { return mapRevision_; }
  int viewState(int64_t nowNs);   // the own pose, sampled by the split core
  void view(int follow, bool paused, bool suspended);
  void mode(bool pql, bool hook, bool strafe, std::string_view profile);
  void event(const QcEvent& event);
  void speeds(const QcHudFrame& hud);
  void taunt(const std::string& voice);
  void loaded(std::string_view map);   // a client without a page
 private:
  bool call(HubCall& c, const Follow* follow = nullptr);
  void pump();
  bool send(const CrHubRow& r);
  void takeRequests();
  double now() const;
  Net socket_;
  std::future<bool> opening_;
  void (*sink_)(const HubEvent&) = nullptr;
  std::mutex requestsMutex_;
  std::deque<HubRequest> requests_, work_;
  std::vector<NetRaw> incoming_;
  size_t inputOffset_ = 0, inputCount_ = 0;
  unsigned generation_ = 0, mapRevision_ = 0;
  int refused_ = 0;   // the core's last answer below zero to "anything to send?"
  bool live_ = false, localLaunch_ = false;
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
  std::unique_ptr<PrivateRoom> room_;   // this connection is a private room's
  int roomSid_ = 0, offeredRoom_ = 0;   // the page's number for it; the same of the message being offered (0 = an ordinary one)
#endif
};

Hub& appHub();

}  // namespace nc
