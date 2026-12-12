#pragma once
#include "nc_coreload.h"
#include <chrono>
#include <array>
#include <optional>
#include <string>
#include <vector>

namespace nc {

// Keep the first batch's count for progress, even when a frame finishes many batches.
template<class Prepare, class Cancelled, class Clock = std::chrono::steady_clock>
int prepareReplayFrame(Prepare prepare, Cancelled cancelled, int& total) {
  const auto deadline = Clock::now() + std::chrono::milliseconds(8);
  for (;;) {
    const int remaining = prepare();
    if (remaining <= 0) return remaining;
    if (!total) total = remaining + 512;
    if (Clock::now() >= deadline || cancelled()) return remaining;
  }
}

struct ReplayOpen {
  int id = 0;
  bool runway = false, vql = false, strafe = false, hook = false;
  int weaponPhysics = 5, lowAmmoMode = 0, checkpointSound = 0;
  double lowAmmoPercentile = 0.2;
  QcReplayOptions spawn{};
  std::string map, fixes, settings, voice;
  std::vector<uint8_t> log, track, fallback;
  std::optional<std::array<double, 3>> check;
};

struct ReplayClock {
  using Clock = std::chrono::steady_clock;
  Clock::time_point received;
  double t = 0, speed = 1;
  double seek = 1;
  bool playing = false;
  uint32_t flags = 0;
  std::string info;
};

class ReplaySession {
public:
  ~ReplaySession() { close(); }
  bool begin(const ReplayOpen& request, const std::vector<uint8_t>& bsp, std::string& reason);
  // One bounded preparation slice. Positive means work remains, zero means ready.
  int prepare();
  bool clock(int id, ReplayClock next);
  // The page's settings while open. Call under this core's dispatch.
  bool settings(const std::string& json);
  // The clock's instant and the qc_rp_at flags for it; false before the first clock.
  bool time(ReplayClock::Clock::time_point now, double& t, int& flags) const;
  void close();
  // Coordinates use the same pixels as text_hud_begin. Call on open and resize.
  void resize(uint32_t width, uint32_t height);
  uint32_t viewHeight() const { return viewHeight_; }
  // Draw between text_hud_begin and text_hud_finish.
  void drawBar(double time);
  int hit(double x, double y, double& fraction) const;
  bool track() const { return track_; }
  const QcReplayInfo& info() const { return info_; }
  const ReplayClock& pageClock() const { return clock_; }
  const ReplayCoreInstance& core() const { return core_; }

private:
  bool beginTrack(const std::vector<uint8_t>& bytes);
  ReplayCoreInstance core_;
  std::optional<std::array<double, 3>> check_;
  std::vector<uint8_t> fallback_;
  std::string voice_;
  int lowAmmoMode_ = 0, checkpointSound_ = 0;
  double lowAmmoPercentile_ = 0.2;
  bool track_ = false, vql_ = false, stepped_ = false;
  QcReplayInfo info_{};
  ReplayClock clock_{};
  int id_ = 0;
  uint32_t width_ = 0, height_ = 0, viewHeight_ = 0;
  bool infoDirty_ = true, barDrawn_ = false;
  bool begun_ = false, ready_ = false, clocked_ = false;
};

}  // namespace nc
