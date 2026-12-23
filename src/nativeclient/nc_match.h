// What a native match shows and reports from the core's own tables: other players and the leaderboard ghost (the core's node records), other players' shots and hooks, and finished-run records for the page.
// Included by nc_app.cpp only. All calls from the render thread (the core has one peer table per library instance).
#pragma once
#include "nc_shotfx.h"
#include "nc_hud.h"
#include "nc_json.h"
#include "nc_hub.h"
#include "nc_match_hud.h"
#include "qrazy_core_api.h"
#include "text_api.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace nc {

inline std::vector<uint8_t> unbase64(const std::string& s) {
  std::vector<uint8_t> r; r.reserve(s.size() / 4 * 3); uint32_t v = 0; int bits = 0;
  for (unsigned char c : s) { int d = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1; if (d < 0) continue; v = (v << 6) | (uint32_t)d; bits += 6; if (bits >= 8) { bits -= 8; r.push_back((uint8_t)(v >> bits)); } }
  return r;
}
inline float srgbToLinear(double s) { return (float)(s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4)); }

// Applies the core's avatar node records (4 per avatar: body, gun, accessory, plate) to scene nodes. Slots 0..15 = the peer table's, 16 = the track ghost. Nodes are created on first use and kept.
class AvatarView {
 public:
  static constexpr int SLOTS = 17, GHOST_SLOT = 16;
  bool accessories = false;   // render.showDick: off = no accessory is drawn
  void begin() { previous_.swap(shown_); shown_.clear(); }
  // At load, before the pipeline warm-up: the ghost's guns, and a hidden body and plate for their programs and pipelines, so a first appearance builds no pipeline.
  void prepare(World& w) {
    previous_.reserve(SLOTS * 4);
    shown_.reserve(SLOTS * 4);
    static const float white[3] = {1, 1, 1};
    const auto hide = [&w](int h) { static const double away[3] = {0, -1e5, 0}, q[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1}; w.setNodePose(h, away, q, s, false); return h; };   // a new node is visible at the map origin
    hide(w.addAvatarBody(white, 1000));   // outside body_'s ids: the real colours are not known yet
    for (int v = 0; v < 32; ++v) { QcPartSpec ps; const int key = GHOST_SLOT * 32 + v; if (qc_peer_part_spec(QC_PART_GUN, v, &ps)) gun_.emplace(key, hide(w.addAvatarGun(v, key))); }
    const std::vector<uint8_t> blank((size_t)TEXT_PLATE_W * TEXT_PLATE_H * 4, 0); hide(w.addPlate(blank.data(), TEXT_PLATE_W, TEXT_PLATE_H));
  }
  // name / sub of the plate image a slot asks for (called once per new plate key).
  template <class Text> void apply(World& w, Hud* hud, const QcPeerNode* n, int count, int slotBase, Text text) {
    if (count <= 0) return;
    int handles[QC_PEER_MAX * 4];  // Capacity passed to qc_peer_frame, also covers the four ghost parts.
    count = std::min(count, QC_PEER_MAX * 4);
    const auto before = shown_.size();
    for (int i = 0; i < count; ++i) {
      handles[i] = -1;
      const QcPeerNode& r = n[i]; if (!(r.flags & QC_NF_VISIBLE)) continue; const int slot = slotBase + r.slot; if (slot < 0 || slot >= SLOTS) continue; int h = -1;
      auto& last = lastParts_[slot];
      if (r.part == QC_PART_BODY) {
        auto lin = [](float v) { return (uint32_t)std::max(0.f, std::min(255.f, v * 255.f + .5f)); };
        const uint64_t key = (uint64_t)slot << 32 | lin(r.tint[0]) << 16 | lin(r.tint[1]) << 8 | lin(r.tint[2]);
        h = last.body.resolve(body_, key, [&] {
          if (body_.size() >= 96) return -1;
          return body_.emplace(key, w.addAvatarBody(r.tint, (int)body_.size() + 1)).first->second;
        });
      } else if (r.part == QC_PART_GUN) {
        const int key = slot * 32 + r.variant;
        h = last.gun.resolve(gun_, key, [&] {
          return gun_.emplace(key, w.addAvatarGun(r.variant, key)).first->second;
        });
      } else if (r.part == QC_PART_ACCESSORY) {
        if (!accessories || r.variant <= 0) continue;
        const int key = slot * 64 + r.variant;
        h = last.accessory.resolve(acc_, key, [&] {
          QcPartSpec ps;
          if (!qc_peer_part_spec(QC_PART_ACCESSORY, r.variant, &ps)) return -1;
          const uint32_t c = (uint32_t)ps.reserved[0];
          const float rgb[3] = {srgbToLinear(((c >> 16) & 255) / 255.0), srgbToLinear(((c >> 8) & 255) / 255.0), srgbToLinear((c & 255) / 255.0)};
          return acc_.emplace(key, w.addAvatarAccessory(rgb, key)).first->second;
        });
      } else if (r.part == QC_PART_PLATE) {
        if (!hud || !r.key) continue;
        const uint64_t key = (uint64_t)slot << 32 | r.key;
        h = last.plate.resolve(plate_, key, [&] {
          if (plate_.size() >= 96) return -1;
          std::string name, sub;
          if (!text(r.slot, name, sub)) return -1;
          if (text_plate_bake((const uint8_t*)name.data(), (uint32_t)name.size(), (const uint8_t*)sub.data(), (uint32_t)sub.size()) != 1) return -1;
          const int handle = w.addPlate(text_plate_pixels(), TEXT_PLATE_W, TEXT_PLATE_H);
          plate_.emplace(key, handle);
          logf("plate baked for key %u", r.key);
          return handle;
        });
      }
      if (h < 0) continue;
      handles[i] = h;
      shown_.push_back(h);
    }
    if (shown_.size() != before) w.updateAvatarPoses(n, handles, count);
  }
  void end(World& w) {
    // Poses change every frame, but the list of visible parts usually stays the same.
    const auto first = std::mismatch(previous_.begin(), previous_.end(), shown_.begin(), shown_.end()).first;
    if (first == previous_.end()) return;
    static const double away[3] = {0, -1e5, 0}, q[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1};
    // Keep the new list in core order for next frame. Hide old handles once in ascending order.
    auto stop = previous_.end();
    auto current = shown_.end();
    while (stop != first && current != shown_.begin() && stop[-1] == current[-1]) {
      --stop;
      --current;
    }
    std::sort(first, stop);
    const auto last = std::unique(first, stop);
    for (auto it = first; it != last; ++it) {
      if (std::find(shown_.begin(), shown_.end(), *it) == shown_.end())
        w.setNodePose(*it, away, q, s, false);
    }
  }
 private:
  // The model maps only grow during a match. Keep the last successful lookup
  // per slot and part, while allowing unavailable nameplates to be retried.
  template<class Key> struct LastHandle {
    Key key{};
    int handle = -1;
    template<class Create> int resolve(const std::map<Key, int>& models, Key wanted, Create create) {
      if (handle >= 0 && key == wanted) return handle;
      const auto found = models.find(wanted);
      const int result = found == models.end() ? create() : found->second;
      if (result >= 0) { key = wanted; handle = result; }
      return result;
    }
  };
  struct Parts {
    LastHandle<uint64_t> body, plate;
    LastHandle<int> gun, accessory;
  } lastParts_[SLOTS];
  std::map<uint64_t, int> body_; std::map<int, int> gun_, acc_; std::map<uint64_t, int> plate_; std::vector<int> shown_, previous_;
};

// Keep the core's emission order for fast comparisons and a sorted set for
// membership and removal. Only rebuild the set when the sequence changes.
class ActiveEffects {
 public:
  explicit ActiveEffects(size_t capacity) {
    order_.reserve(capacity);
    active_.reserve(capacity);
    next_.reserve(capacity);
  }
  bool track(int id) {
    const size_t index = seen_++;
    if (index < order_.size() && order_[index] == id) return false;
    changed_ = true;
    if (index == order_.size()) order_.push_back(id);
    else order_[index] = id;
    return !std::binary_search(active_.begin(), active_.end(), id);
  }
  template<class End> void finish(End end) {
    if (changed_ || seen_ != order_.size()) {
      order_.resize(seen_);
      next_.assign(order_.begin(), order_.end());
      std::sort(next_.begin(), next_.end());
      next_.erase(std::unique(next_.begin(), next_.end()), next_.end());
      auto current = next_.begin();
      for (int id : active_) {
        while (current != next_.end() && *current < id) ++current;
        if (current == next_.end() || *current != id) end(id);
      }
      active_.swap(next_);
    }
    seen_ = 0;
    changed_ = false;
  }
 private:
  std::vector<int> order_, active_, next_;
  size_t seen_ = 0;
  bool changed_ = false;
};

// Other players' shots and hooks, as the core's records say (qc_peer_fx_*): missiles and cables to draw, one-shot marks, and the due sounds.
class PeerFxView {
 public:
  // followed: the player watched in first person (0 none); their cable starts at followedFrom, the first-person hook origin
  void update(World& w, double now, bool runway, int followed, const double* followedFrom, bool own = false) {
    nWatched_ = 0; int n = qc_peer_fx_frame(now, fx_, QC_FX_MAX);
    if (own) { const int no = qc_sim_fx_frame(fx_ + n, QC_SIM_FX_MAX); if (no > 0) n += no; }   // the player's own shots: the same records, always solid
    for (int i = 0; i < n; ++i) { const QcPeerFx& r = fx_[i];
      if (r.kind == QC_FX_BLAST && r.id >= 0x40000000) { if (blasts_.track(r.id)) { const double* nn = (r.dir[0] * r.dir[0] + r.dir[1] * r.dir[1] + r.dir[2] * r.dir[2] > 0.5) ? r.dir : nullptr; w.fxBlast(r.reserved1 >> 1, r.pos, blastSplash(r.reserved1 >> 1, r.mode), nn, false); } continue; }
      if (r.kind == QC_FX_MISSILE) { const int variant = r.reserved1, id = ((variant & 1) ? World::PEER_PROJECTILE_BASE : World::WATCHED_PROJECTILE_BASE) + r.id; const bool isNew = missiles_.track(id); w.fxProjectile(id, variant >> 1, r.pos, r.dir, isNew); }   // the core's finished look: variant = weapon * 2 + ghost
      else if (r.kind == QC_FX_BLAST && !(r.reserved1 & 1) && nWatched_ < 8) memcpy(watched_[nWatched_++], r.from, sizeof watched_[0]);   // the spectated player's blast: its explosion event below is drawn solid
      else if (r.kind == QC_FX_HOOK) { const int s = r.slot + 1; hooks_.track(s); w.fxHook((r.flags & QC_FXF_FIRST_PERSON) ? followedFrom : r.from, r.pos, r.t, (r.flags & QC_FXF_ATTACHED) != 0, s); }
    }
    missiles_.finish([&](int id) { w.fxProjectileEnd(id); });
    hooks_.finish([&](int slot) { w.fxHookEnd(slot); });
    blasts_.finish([](int) {});
    const int ne = qc_peer_fx_events(now, ev_, 64);
    for (int i = 0; i < ne; ++i) { const QcPeerFxEvent& e = ev_[i];
      if (e.kind == QC_FXE_HITSCAN) fxShot(w, QC_SESFX_HITSCAN, e.weapon, e.mode, runway, e.a, e.b, e.c, (int)e.aux0, e.fraction);   // the rail's beam is among the core's commands
      else if (e.kind == QC_FXE_EXPLOSION) { const double* n = (e.flags & 4) ? e.c : nullptr; bool mine = false; for (int k = 0; k < nWatched_; ++k) mine = mine || (fabs(watched_[k][0] - e.a[0]) + fabs(watched_[k][1] - e.a[1]) + fabs(watched_[k][2] - e.a[2]) < 1.0); w.fxBlast(e.weapon, e.a, blastSplash(e.weapon, e.mode), n, !mine); fxShot(w, QC_SESFX_EXPLOSION, e.weapon, e.mode, runway, nullptr, e.a, n); }
      else if (e.kind == QC_FXE_HOOK_LAND) fxShot(w, QC_SESFX_HOOK_LAND, 0, e.mode, runway, e.a, e.b, nullptr);
    }
  }
 private:
  QcPeerFx fx_[QC_FX_MAX + QC_SIM_FX_MAX];
  QcPeerFxEvent ev_[64];
  ActiveEffects missiles_{QC_FX_MAX + QC_SIM_FX_MAX}, hooks_{QC_FX_MAX}, blasts_{QC_FX_MAX + QC_SIM_FX_MAX};
  double watched_[8][3]; int nWatched_ = 0;
};

// Carries out an op of the core's hub session (nc_hub.h) that concerns the match and hands each row to `take`; false = the core has no hub session.
template <class Take> bool matchCall(HubCall& c, Take take) {
  if (!c.run()) return false;
  for (uint32_t i = 0; i < c.out.count; ++i) {
    const CrHubRow r = c.row(i);
    if (r.what == CR_HUB_LOG) logf("%.*s", int(r.size), hubData<char>(r).data());
    else take(r);
  }
  return true;
}
inline void matchCall(uint32_t op, int a = 0) {
  HubCall c(op);
  c.in.a = a;
  matchCall(c, [](const CrHubRow&) {});
}

// Finished runs (and /record captures) on their way to the page: the core keeps, writes and repeats them, this runs the scripts. Process-wide: a record outlives its match.
class RunSender {
 public:
  typedef void (*Emit)(const char* js);
  void take(const QcViewRun& run) {
    HubCall c(CR_HUB_OP_RUN, &run, sizeof run);
    matchCall(c, [](const CrHubRow&) {});
  }
  void expectCapture(int serial) { matchCall(CR_HUB_OP_RUN_EXPECT, serial); }
  void captureFailed(int serial) { matchCall(CR_HUB_OP_RUN_FAILED, serial); }
  void dropCaptures() { matchCall(CR_HUB_OP_RUN_DROP); }
  void ack(int serial) { matchCall(CR_HUB_OP_RUN_ACK, serial); }
  void service(double now, Emit emit) {
    if (!emit) return;
    for (bool more = true; more;) {
      HubCall c(CR_HUB_OP_RUN_SEND);
      c.in.now = now;
      more = matchCall(c, [&](const CrHubRow& r) { if (r.what == CR_HUB_SCRIPT) emit(std::string(hubData<char>(r)).c_str()); }) && (c.out.flags & CR_HUB_MORE);
    }
  }
};

// The followed player's run clock, as of the last HUD message (qc_ses_compose reads it).
class FollowClock {
 public:
  bool running = false, paused = false, present = false;
  double t = 0, at = 0;   // the followed run time, valid at `at` (the qc_ses_advance clock)
  int timerMs(double now) const {
    HubCall c(CR_HUB_OP_CLOCK_MS);
    c.in.now = now;
    return c.run() ? c.out.result : -1;
  }
  void clear() { *this = {}; matchCall(CR_HUB_OP_CLOCK_CLEAR); }
  // A HUD message of the page: json its text, whole: without a clock in it there is none. True = it told the clock.
  bool set(const std::string& json, double received, bool whole) {
    HubCall c(CR_HUB_OP_CLOCK, json.data(), json.size());
    c.in.now = received;
    c.in.a = whole;
    bool told = false;
    matchCall(c, [&](const CrHubRow& row) {
      if (row.what != CR_HUB_CLOCK || row.size < sizeof(CrHubClock)) return;
      CrHubClock clock;
      std::memcpy(&clock, hubData<char>(row).data(), sizeof clock);
      show(clock);
      told = true;
    });
    return told;
  }
 private:
  void show(const CrHubClock& c) { t = c.t; at = c.at; present = c.present != 0; running = c.running != 0; paused = c.paused != 0; }
};

// The leaderboard ghost the page sends (op "ghost"): track slot 0 of the core. What is shown of it is the core's (qc_ses_compose / qc_ses_view).
struct Ghost {
  bool on = false; double time = 0; int count = 0; uint32_t plateKey = 0; std::string name, sub; std::vector<double> rows;
  std::optional<bool> show, path;   // older pages leave visibility to the settings
  uint32_t revision = 0;   // a new or dropped track (the ghost path is rebuilt from it)
  void clear() { set({}); }
  void set(const std::string& json) {   // the page's message
    ++revision;
    HubCall c(CR_HUB_OP_GHOST, json.data(), json.size());
    matchCall(c, [&](const CrHubRow& row) {
      if (row.what != CR_HUB_GHOST || row.size < sizeof(CrHubGhost)) return;
      CrHubGhost g;
      std::memcpy(&g, hubData<char>(row).data(), sizeof g);
      const auto text = [](uint64_t at, uint32_t size) { return std::string(reinterpret_cast<const char*>(uintptr_t(at)), size); };
      const auto choice = [](int v) { return v < 0 ? std::optional<bool>() : std::optional<bool>(v != 0); };
      on = g.on != 0; time = g.time; count = int(g.count); plateKey = g.plateKey;
      show = choice(g.show); path = choice(g.path);
      name = g.nameSize ? text(g.name, g.nameSize) : std::string(); sub = g.subSize ? text(g.sub, g.subSize) : std::string();
      const double* from = reinterpret_cast<const double*>(uintptr_t(g.rows));   // valid until another track changes: kept for the route
      if (on) rows.assign(from, from + size_t(g.count) * 14); else rows.clear();
      if (on) logf("ghost: %d rows, loaded", count);
    });
  }
};

// What changed in the match's HUD since the last message to the page, as JSON.
struct MatchHudFeed {
  void begin() { matchCall(CR_HUB_OP_HUD_RESET); }
  void told(const QcHudFrame& frame) {
    HubCall c(CR_HUB_OP_HUD, &frame, sizeof frame);
    c.in.a = 1;
    matchCall(c, [](const CrHubRow&) {});
  }
  std::string_view delta(const QcHudFrame& frame, const std::string& map) {
    HubCall c(CR_HUB_OP_HUD, &frame, sizeof frame);
    c.in.extra = uint64_t(uintptr_t(map.data()));
    c.in.extraSize = uint32_t(map.size());
    std::string_view out;   // the core's own memory, until its next op
    matchCall(c, [&](const CrHubRow& r) { if (r.what == CR_HUB_TEXT) out = hubData<char>(r); });
    return out;
  }
};

}  // namespace nc
