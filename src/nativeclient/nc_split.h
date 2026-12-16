// The split core's host side: the one clock, the OWNER (physics) thread, suspend recovery and the VIEW-side command state.
// Design: qlrace2 research/CORE-SPLIT-DESIGN.md. No lock is shared between INPUT, OWNER and VIEW, and OWNER never waits for VIEW.
#pragma once
#include "nc_platform.h"
#include "qrazy_core_api.h"
#include <atomic>
#include <cstdint>
#include <thread>

namespace nc {

// ns on the monotonic clock that is given to qc_split_begin: the clock of the input timestamps (Windows QueryPerformanceCounter, Linux SDL_GetTicksNS).
inline int64_t qpcToNs(int64_t qpc) {
  const int64_t f = qpcFrequency();
  return qpc / f * 1000000000 + qpc % f * 1000000000 / f;   // split: qpc * 1e9 overflows after minutes at 10 MHz
}
inline int64_t clockNs() { return qpcToNs(qpcNow()); }
// Time the machine has spent asleep: a clock that includes suspend minus one that excludes it. A freeze moves both.
int64_t sleptNs();
extern std::atomic<int64_t> testSleptNs;   // tests only: added to sleptNs()

// What OWNER asks of the INPUT thread after a suspend. Every call is lock-free.
struct SplitInput {
  virtual void requestSuspendRelease() = 0;   // queue QC_KEY_UP for the keys no longer held
  virtual bool suspendReleaseDone() = 0;      // every one of them was accepted
  virtual bool ringFull() = 0;                // INPUT is retrying an event
  virtual void splitBegan() = 0;              // accept input; re-send held keys as QC_KEY_HELD
  virtual bool heldResent() = 0;
  virtual void splitEnding() = 0;             // returns once no qc_in_* call is running or can start
 protected:
  ~SplitInput() = default;
};

class Split {
 public:
  ~Split() { end(); }
  bool begin(SplitInput& input);   // VIEW; a map is loaded
  void stop();                     // VIEW; stops INPUT and OWNER: then read everything left
  void end();                      // VIEW; stop() if needed, then qc_split_end
  bool on() const { return on_; }

  // VIEW, any number of times per frame: posts QC_CMD_ACTIVE / PAUSE / ASPECT only when the wanted state changes.
  void setActive(bool active);
  void setPause(int mask);
  void setAspect(double aspect);
  // VIEW, once per frame: acquires the newest snapshot. True when it is a new one.
  bool acquire(QcViewInfo& info);
  int64_t post(int op, const double* in16 = nullptr, const char* text = nullptr, int len = 0);
  // A reply to a command posted before the last begin must be dropped.
  int64_t follow(int number) {
    if (!on_) return QC_E_MODE;
    const int64_t id = qc_view_post_follow(number);
    if (id > 0 && !firstId_) firstId_ = id;
    return id;
  }
  bool current(const QcCmdReply& reply) const { return firstId_ && reply.id >= firstId_; }
  uint32_t suspends() const { return suspends_.load(); }

 private:
  void owner();
  void recover();
  SplitInput* input_ = nullptr;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<uint32_t> suspends_{0};
  bool on_ = false, wantActive_ = false;
  int sentActive_ = -1, sentPause_ = -1, pause_ = 0;
  double aspect_ = 0, sentAspect_ = 0;
  uint32_t seenSuspends_ = 0;
  int64_t firstId_ = 0, slept_ = 0;
};

}  // namespace nc
