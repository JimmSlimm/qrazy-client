#include "nc_hub.h"
#include "qrazy_core_api.h"
#include "nc_gpuexec.h"   // logCoreState
#include "nc_platform.h"
#include "nc_vk.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <utility>

namespace nc {

Hub& appHub() {
  static Hub hub;
  return hub;
}

double Hub::now() const {
  return double(qpcNow()) / double(qpcFrequency());
}

void Hub::post(HubRequest request) {
  std::lock_guard<std::mutex> lock(requestsMutex_);
  requests_.push_back(std::move(request));
}

void Hub::takeRequests() {
  std::lock_guard<std::mutex> lock(requestsMutex_);
  if (work_.empty()) work_.swap(requests_);
  else if (!requests_.empty()) {
    work_.insert(work_.end(), std::make_move_iterator(requests_.begin()),
                 std::make_move_iterator(requests_.end()));
    requests_.clear();
  }
}

// ---- the core's session
bool HubCall::run() {
  uint8_t message[CORE_RECORD_HEADER + sizeof in], answer[CORE_RECORD_HEADER + 64];
  uint32_t n = 0, got = 0;
  if (!core_record_put(message, sizeof message, &n, CR_HUB_INPUT, 1, &in, sizeof in) ||
      !coreLiveExchange(message, n, answer, sizeof answer, got)) return false;
  CoreRecordReader reader = {answer, got, 0};
  CoreRecord c;
  while (core_record_next(&reader, &c))
    if (c.type == CR_HUB_LIST && c.version == 1) {
      std::memcpy(&out, c.payload, std::min<size_t>(c.size, sizeof out));
      const bool ready = (out.flags & CR_HUB_READY) != 0;
      logCoreState("hub", ready, "CR_HUB_LIST", "the core has no hub session");
      return ready;
    }
  logCoreState("hub", false, "CR_HUB_INPUT", "the core did not answer");
  return false;
}

CrHubRow HubCall::row(uint32_t i) const {
  CrHubRow r{};
  std::memcpy(&r, reinterpret_cast<const uint8_t*>(uintptr_t(out.rows)) + size_t(i) * out.stride, std::min<size_t>(sizeof r, out.stride));
  return r;
}

// Runs one op and carries out its rows in order.
bool Hub::call(HubCall& c, const Follow* follow) {
  if (!c.run()) return false;
  if (c.out.flags & CR_HUB_PUMP) pump();
  if (c.out.flags & CR_HUB_NEW_SESSION) ++generation_;
  if (c.out.flags & CR_HUB_NEW_MAP) ++mapRevision_;
  bool refuse = false, room = false;
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
  room = room_ != nullptr;
#endif
  for (uint32_t i = 0; i < c.out.count; ++i) {
    const CrHubRow r = c.row(i);
    const std::string_view data = hubData<char>(r);
    if (r.what == CR_HUB_CONNECT) {
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
      if (offeredRoom_ > 0 && localLaunch_) {
        roomSid_ = offeredRoom_;
        room_ = std::make_unique<PrivateRoom>(socket_);
        opening_ = std::async(std::launch::async, [this] {
          const char* port = std::getenv("QRAZY_FIXTURE_PORT");
          return port && room_->open(std::strtoul(port, nullptr, 10), std::getenv("QRAZY_FIXTURE_CA"));
        });
        continue;
      }
#endif
      refuse = !approvedHub(data, localLaunch_);
      if (!refuse) opening_ = std::async(std::launch::async, [this, url = std::string(data), local = localLaunch_] { return socket_.connect(url, local); });
    } else if (r.what == CR_HUB_DISCONNECT) {
      socket_.close();
      live_ = false;
      inputCount_ = inputOffset_ = 0;
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
      room_.reset();
      roomSid_ = 0;
#endif
    } else if (r.what == CR_HUB_DROP) socket_.discardUnsentMapState();
    else if (r.what == CR_HUB_PAGE) {
      // A private channel takes one terminal close: an "error" before it would be refused as an unexpected frame.
      if (sink_ && !(room && std::string_view(reinterpret_cast<const char*>(uintptr_t(r.name))) == "error")) sink_({r.a, reinterpret_cast<const char*>(uintptr_t(r.name)), data, r.code, r.clean != 0, r.b != 0});
    } else if (r.what == CR_HUB_INBOX) {
      HubRequest own{HubRequest::Page};
      own.a = 1;
      own.text = data;
      post(std::move(own));
    } else if (r.what == CR_HUB_LOG) logf("hub: %.*s", int(data.size()), data.data());
    else if (follow && *follow) (*follow)(r);
  }
  if (refuse) {
    static const char why[] = "unapproved hub";
    HubCall closed(CR_HUB_OP_CLOSED, why, sizeof why - 1);
    closed.in.a = 1006;
    call(closed);
  }
  return true;
}

// False = not taken now. A private room's connection lets only what its allowlist knows through: the page's own text whole or not at all, the core's other messages where they have a place there.
bool Hub::send(const CrHubRow& r) {
  const auto* p = reinterpret_cast<const uint8_t*>(uintptr_t(r.data));
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
  if (room_) {
    if (r.a || work_.empty() || !work_.front().room || work_.front().op != HubRequest::Page || hubData<char>(r) != work_.front().plain) return room_->forward(p, r.size, r.a != 0);
    if (room_->sendText(work_.front().plain)) return true;
    HubCall closed(CR_HUB_OP_CLOSED);
    closed.in.a = 1008;
    call(closed);
    return false;
  }
#endif
  return socket_.send(r.a != 0, p, r.size, r.b != 0);
}

// Sends what the core has to say while the socket has room.
void Hub::pump() {
  while (live_ && socket_.sendable()) {
    HubCall next(CR_HUB_OP_NEXT);
    next.in.now = now();
    if (!next.run()) return;
    if (next.out.result != refused_) {
      refused_ = next.out.result;
      if (refused_ < 0) logf("session network output returned %d", refused_);
    }
    if (!next.out.count) return;
    const CrHubRow r = next.row(0);
    if (!send(r)) return;
    HubCall(CR_HUB_OP_TOOK).run();
  }
}

void Hub::service(const Follow& follow) {
  takeRequests();
  const auto closed = [&](const NetClose& info) {
    HubCall c(CR_HUB_OP_CLOSED, info.reason.data(), info.reason.size());
    c.in.a = info.code;
    c.in.b = info.clean;
    call(c);
  };
  if (opening_.valid()) {
    if (opening_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    live_ = opening_.get();
    if (live_) { HubCall c(CR_HUB_OP_OPENED); call(c); }
    else closed({1006, socket_.error(), false});
  }
  while (!work_.empty()) {
    HubRequest& r = work_.front();
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
    if (r.op == HubRequest::RoomInput) {
      if (room_ && live_ && r.sid == roomSid_ && room_->ready()) {
        if (room_->projected.size() >= 256) closed({1008, {}, false});
        else room_->projected.push_back({r.a != 0, std::move(r.text)});
      }
      work_.pop_front();
      continue;
    }
#endif
    const auto offer = [&] {
      HubCall c(CR_HUB_OP_PAGE, r.text.data(), r.text.size());
      c.in.a = r.a;
      localLaunch_ = r.localLaunch;
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
      offeredRoom_ = r.room ? r.sid : 0;
#endif
      call(c);
      return (c.out.flags & CR_HUB_HELD) != 0;
    };
    if (offer()) {
      if (!socket_.connected()) break;   // the close below makes it void
      pump();
      if (offer()) {   // still held: only a message that ends or replaces this connection gets past it
        const auto next = std::find_if(work_.begin() + 1, work_.end(), [](const HubRequest& later) {
          if (later.op != HubRequest::Page) return false;
          HubCall c(CR_HUB_OP_PEEK, later.text.data(), later.text.size());
          return c.run() && (c.out.flags & CR_HUB_SUPERSEDES);
        });
        if (next == work_.end()) break;
        work_.erase(work_.begin(), next);
        continue;
      }
    }
    work_.pop_front();
    if (opening_.valid()) return;
  }
  pump();
  if (inputOffset_ == inputCount_) {
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
    if (room_) {   // raw frames go to the trusted page and never into the core; what the page made of them does
      incoming_.clear();
      incoming_.swap(room_->projected);
      inputCount_ = incoming_.size();
      const size_t count = socket_.poll(room_->wire);
      for (size_t i = 0; i < count; ++i) {
        const NetRaw& frame = room_->wire[i];
        if (!sink_ || count > 256 || !room_->acceptFrame(frame)) { closed({1008, {}, false}); return; }
        sink_({roomSid_, frame.binary ? "roombinary" : "roomframe", frame.data});
      }
    } else
#endif
    inputCount_ = socket_.poll(incoming_);
    inputOffset_ = 0;
  }
  while (inputOffset_ < inputCount_) {
    const NetRaw& r = incoming_[inputOffset_];
    HubCall c(CR_HUB_OP_FRAME, r.data.data(), r.data.size());
    c.in.a = r.binary;
    c.in.now = now();
    call(c, &follow);
    if (c.out.flags & CR_HUB_HELD) {
      pump();
      call(c, &follow);
      if (c.out.flags & CR_HUB_HELD) break;
    }
    ++inputOffset_;
  }
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
  if (room_ && live_ && !socket_.connected()) { closed({1006, {}, false}); return; }
#endif
  if (live_ && !socket_.connected()) closed(socket_.closeInfo());
  else pump();
}

void Hub::shutdown() {
  if (opening_.valid()) live_ = opening_.get();
  if (!live_) return;
  HubCall c(CR_HUB_OP_CLOSED);
  c.in.a = 1000;
  c.in.b = 1;
  call(c);
}

void Hub::openStandalone(const std::string& url, const std::string& name, const char* token) {
  const std::string text = url + '\n' + name + (token ? '\n' + std::string(token) : std::string());
  HubCall c(CR_HUB_OP_STANDALONE, text.data(), text.size());
  call(c);
}

void Hub::mapLoading() {
  HubCall c(CR_HUB_OP_MAP_LOADING);
  call(c);
}

void Hub::mapReady(std::string_view map) {
  HubCall c(CR_HUB_OP_MAP_READY, map.data(), map.size());
  call(c);
}

void Hub::matchBegin() {
  HubCall(CR_HUB_OP_MATCH).run();
}

int Hub::viewState(int64_t nowNs) {
  if (!connected()) return 0;
  HubCall c(CR_HUB_OP_POSE);
  c.in.time = nowNs;
  return c.run() ? c.out.result : 0;
}

void Hub::view(int follow, bool paused, bool suspended) {
  HubCall c(CR_HUB_OP_VIEW);
  c.in.a = follow;
  c.in.b = paused;
  c.in.c = suspended;
  c.in.now = now();
  c.run();
}

void Hub::mode(bool pql, bool hook, bool strafe, std::string_view profile) {
  HubCall c(CR_HUB_OP_MODE, profile.data(), profile.size());
  c.in.a = pql ? 1 : 2;
  c.in.b = (hook ? CR_HUB_MODE_HOOK : 0) | (strafe ? CR_HUB_MODE_STRAFE : 0);
  call(c);
}

void Hub::event(const QcEvent& event) {
  if (!connected()) return;
  HubCall c(CR_HUB_OP_EVENT, &event, sizeof event);
  c.in.now = now();
  c.run();
}

void Hub::speeds(const QcHudFrame& hud) {
  if (!connected()) return;
  HubCall c(CR_HUB_OP_SPEEDS, &hud, sizeof hud);
  c.run();
}

void Hub::taunt(const std::string& voice) {
  HubCall c(CR_HUB_OP_TAUNT, voice.data(), voice.size());
  c.in.now = now();
  call(c);
}

void Hub::loaded(std::string_view map) {
  if (!connected()) return;
  HubCall c(CR_HUB_OP_LOADED, map.data(), map.size());
  call(c);
}

}  // namespace nc
