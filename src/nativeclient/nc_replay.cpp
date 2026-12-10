#include "nc_replay.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace nc {

bool ReplaySession::begin(const ReplayOpen& run, const std::vector<uint8_t>& bsp, std::string& reason) {
  close();
  reason.clear();
  const bool useTrack = !run.track.empty();
  const auto maxBytes = size_t(std::numeric_limits<int>::max());
  if (run.track.empty() == run.log.empty() || run.log.size() > maxBytes || run.track.size() > maxBytes ||
      run.fallback.size() > maxBytes || bool(run.check) != !run.fallback.empty() ||
      (useTrack && run.check) ||
      run.settings.size() > size_t(std::numeric_limits<int>::max()) ||
      run.voice.size() > size_t(std::numeric_limits<int>::max()) ||
      (!useTrack && run.weaponPhysics != 4 && run.weaponPhysics != 5) || (!run.runway && bsp.empty())) {
    reason = "Invalid replay data.";
    return false;
  }
  if (!core_.open()) {
    reason = "Could not load a separate replay core.";
    return false;
  }
  const auto& api = core_.api();
  const auto& setup = core_.setup();
  const auto fail = [&](const char* text) {
    reason = text;
    close();
    return false;
  };
  if ((useTrack && !api.beginTrack) || (run.check && (!api.beginTrack || !api.reproduces)))
    return fail("The loaded core does not support replay tracks or recording checks.");
  if (setup.settings(run.settings.data(), int(run.settings.size())) < 0)
    return fail("The replay settings were rejected.");
  voice_ = run.voice;
  lowAmmoMode_ = run.lowAmmoMode;
  lowAmmoPercentile_ = run.lowAmmoPercentile;
  checkpointSound_ = run.checkpointSound;
  setup.voice(run.voice.data(), int(run.voice.size()));
  setup.soundOptions(run.lowAmmoMode, run.lowAmmoPercentile, run.checkpointSound);
  setup.startWeapons(0, 0, 0);
  setup.mode(run.strafe, run.hook);
  if (!useTrack) setup.weaponPhysics(run.weaponPhysics);
  const int loaded = run.runway
      ? setup.runway(run.fixes.data(), run.fixes.size(), run.vql)
      : setup.map(bsp.data(), bsp.size(), run.fixes.data(), run.fixes.size(),
                  run.map.data(), run.map.size(), run.vql);
  if (loaded != 0) return fail("Could not load the replay map.");
  vql_ = run.vql;
  if (useTrack) {
    if (!beginTrack(run.track)) return fail("The core rejected the replay track.");
  } else {
    const int length = int(run.log.size());
    uint8_t* log = api.log(length);
    if (!log) return fail("The replay input log is too long.");
    std::memcpy(log, run.log.data(), run.log.size());
    if (api.begin(length, &run.spawn) != 0) return fail("The core rejected the replay input log.");
    check_ = run.check;
    fallback_ = run.fallback;
  }
  id_ = run.id;
  begun_ = true;
  return true;
}

bool ReplaySession::settings(const std::string& json) {
  if (!begun_ || json.size() > size_t(std::numeric_limits<int>::max())) return false;
  const auto& setup = core_.setup();
  if (setup.settings(json.data(), int(json.size())) < 0) return false;
  // The recording's own voice and sound options stay over the viewer's.
  setup.voice(voice_.data(), int(voice_.size()));
  setup.soundOptions(lowAmmoMode_, lowAmmoPercentile_, checkpointSound_);
  setup.startWeapons(0, 0, 0);
  return true;
}

bool ReplaySession::beginTrack(const std::vector<uint8_t>& bytes) {
  const auto& api = core_.api();
  const int length = int(bytes.size());
  auto* input = api.log(length);
  if (!input) return false;
  std::memcpy(input, bytes.data(), bytes.size());
  track_ = api.beginTrack(length, vql_ ? QC_RP_VQL : 0) == 0;
  return track_;
}

int ReplaySession::prepare() {
  if (!begun_) return -1;
  if (ready_) return 0;
  const auto& api = core_.api();
  if (!track_ && !stepped_) {
    const int remaining = api.step(512);
    if (remaining != 0) return remaining;
    stepped_ = true;
    if (check_) {
      const auto& point = *check_;
      if (api.reproduces(point[0], point[1], point[2]) == 0 && !beginTrack(fallback_))
        return -1;
      check_.reset();
      fallback_ = {};
    }
  }
  if (!track_) {
    const int preload = api.preload(512);
    if (preload != 0) return preload;
  }
  ready_ = api.info(&info_) == 1 && std::isfinite(info_.duration) && info_.duration >= 0;
  return ready_ ? 0 : -1;
}

bool ReplaySession::clock(int id, ReplayClock next) {
  if (!ready_ || id != id_ || !std::isfinite(next.t) || !std::isfinite(next.speed) || next.speed <= 0)
    return false;
  infoDirty_ = infoDirty_ || next.info != clock_.info;
  clock_ = std::move(next);
  clocked_ = true;
  return true;
}

bool ReplaySession::time(ReplayClock::Clock::time_point now, double& t, int& flags) const {
  if (!clocked_) return false;
  const double elapsed = std::chrono::duration<double>(now - clock_.received).count();
  t = std::clamp(clock_.t + (clock_.playing ? elapsed * clock_.speed : 0), 0.0, info_.duration);
  flags = clock_.playing ? QC_RP_PLAYING : 0;
  return true;
}

void ReplaySession::resize(uint32_t width, uint32_t height) {
  if (!begun_ || (width == width_ && height == height_)) return;
  width_ = width;
  height_ = height;
  const uint32_t strip = core_.api().strip(width, height);
  viewHeight_ = height > strip ? height - strip : 0;
  barDrawn_ = false;
}

void ReplaySession::drawBar(double time) {
  if (!width_ || !viewHeight_) return;
  const auto* info = infoDirty_ ? reinterpret_cast<const uint8_t*>(clock_.info.c_str()) : nullptr;
  const uint32_t flags = clock_.flags | (clock_.playing ? uint32_t(TEXT_REPLAY_F_PLAYING) : 0u);
  core_.api().bar(width_, height_, time, info_.duration, flags, clock_.speed, info,
                  info ? static_cast<uint32_t>(clock_.info.size()) : 0);
  infoDirty_ = false;
  barDrawn_ = true;
}

int ReplaySession::hit(double x, double y, double& fraction) const {
  fraction = 0;
  return barDrawn_ ? core_.api().hit(x, y, &fraction) : -1;
}

void ReplaySession::close() {
  if (begun_) core_.api().end();
  begun_ = ready_ = clocked_ = false;
  track_ = vql_ = stepped_ = false;
  check_.reset();
  fallback_ = {};
  id_ = 0;
  info_ = {};
  clock_ = {};
  width_ = height_ = viewHeight_ = 0;
  infoDirty_ = true;
  barDrawn_ = false;
}

}  // namespace nc
