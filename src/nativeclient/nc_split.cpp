#include "nc_split.h"
#include "nc_splitstats.h"
#include <chrono>
#if defined(NC_WINDOWS)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

namespace nc {

void logf(const char* fmt, ...);

std::atomic<int64_t> testSleptNs{0};

int64_t sleptNs() {
  const int64_t test = testSleptNs.load(std::memory_order_relaxed);
#if defined(NC_WINDOWS)
  ULONGLONG awake = 0;   // 100 ns units, excludes suspend; QueryPerformanceCounter includes it
  QueryUnbiasedInterruptTime(&awake);
  return clockNs() - int64_t(awake) * 100 + test;
#else
  timespec all, awake;
  clock_gettime(CLOCK_BOOTTIME, &all);
  clock_gettime(CLOCK_MONOTONIC, &awake);
  return (int64_t(all.tv_sec) - awake.tv_sec) * 1000000000 + (all.tv_nsec - awake.tv_nsec) + test;
#endif
}

static constexpr int64_t suspendThreshold = 100000000;   // above the jitter between the two clocks (Windows' unbiased time steps by up to 16 ms)

// Sleeps to `at` on clockNs() without spinning.
class DeadlineSleeper {
 public:
#if defined(NC_WINDOWS)
  DeadlineSleeper() : timer_(CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS)) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  }
  ~DeadlineSleeper() { if (timer_) CloseHandle(timer_); }
  void until(int64_t at) {
    const int64_t wait = at - clockNs();
    if (wait <= 0) return;
    LARGE_INTEGER due;
    due.QuadPart = -(wait + 99) / 100;
    if (timer_ && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer_, 100);
    else Sleep(1);
  }
 private:
  HANDLE timer_;
#else
  void until(int64_t at) {
    const int64_t wait = at - clockNs();
    if (wait <= 0) return;
    const timespec t{time_t(wait / 1000000000), long(wait % 1000000000)};
    nanosleep(&t, nullptr);   // relative and monotonic: time asleep does not count
  }
#endif
};

static int64_t splitClock() { return clockNs(); }

bool Split::begin(SplitInput& input) {
  if (on_) return true;
  input_ = &input;
  slept_ = sleptNs();
  if (qc_split_begin(clockNs(), splitClock) != 0) return false;
  on_ = true;
  sentActive_ = sentPause_ = -1;
  sentAspect_ = 0;
  seenSuspends_ = suspends_.load();
  firstId_ = 0;
  input.splitBegan();
  stop_ = false;
  thread_ = std::thread([this] { owner(); });
  return true;
}

void Split::stop() {
  if (!on_ || !thread_.joinable()) return;
  input_->splitEnding();
  stop_ = true;
  thread_.join();
}

void Split::end() {
  if (!on_) return;
  stop();
  qc_split_end();
  on_ = false;
}

int64_t Split::post(int op, const double* in16, const char* text, int len) {
  if (!on_) return QC_E_MODE;
  static const double none[16] = {};
  const int64_t id = qc_cmd_post(op, in16 ? in16 : none, text, len);
  if (id > 0 && !firstId_) firstId_ = id;
  return id;
}

void Split::setPause(int mask) {
  pause_ = mask;
  if (!on_ || sentPause_ == mask) return;
  const double in[16] = {double(mask)};
  if (post(QC_CMD_PAUSE, in) > 0) sentPause_ = mask;
}

void Split::setAspect(double aspect) {
  aspect_ = aspect;
  if (!on_ || aspect <= 0 || sentAspect_ == aspect) return;
  const double in[16] = {aspect};
  if (post(QC_CMD_ASPECT, in) > 0) sentAspect_ = aspect;
}

void Split::setActive(bool active) {
  wantActive_ = active;
  if (!on_) return;
  const uint32_t suspends = suspends_.load();
  if (suspends != seenSuspends_) { seenSuspends_ = suspends; sentActive_ = -1; }   // the rebase deactivated gameplay
  if (sentActive_ == int(active)) return;
  if (active && !input_->heldResent()) return;   // the held keys go in first, then ACTIVE 1 presses them
  // Press held keys again only when nothing was released on the way: after begin and after a suspend.
  const double in[16] = {active ? 1.0 : 0.0, active && sentActive_ < 0 ? 1.0 : 0.0};
  if (post(QC_CMD_ACTIVE, in) > 0) sentActive_ = active;
}

bool Split::acquire(QcViewInfo& info) { return on_ && qc_view_acquire(&info) == 1; }

// OWNER: after a suspend. The releases must be in the ring before the clock is read for the new grid.
void Split::recover() {
  input_->requestSuspendRelease();
  while (!stop_.load() && !input_->suspendReleaseDone()) {
    if (input_->ringFull()) qc_own_rebase(clockNs());   // frees the discarded input; the final rebase follows
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  qc_own_rebase(clockNs());
  suspends_.fetch_add(1);
}

void Split::owner() {
  DeadlineSleeper sleeper;
  QcOwnReport report{};
  int64_t wake = clockNs(), lastTickAt = 0;
  while (!stop_.load()) {
    sleeper.until(wake);
    // The clock is read BEFORE the suspend check, every time: if the machine sleeps after the check, `now` is still from before it.
    const int64_t now = clockNs(), slept = sleptNs();
    const bool suspended = slept - slept_ > suspendThreshold;
    slept_ = slept;
    if (suspended) { recover(); wake = clockNs(); lastTickAt = 0; continue; }
    if (report.next_deadline_ns && wake == report.next_deadline_ns) {
      statAdd(Stat::OwnerLate, now - wake);
      deadlinePhase.store(wake, std::memory_order_relaxed);
    }
    if (const int result = qc_own_run(now, 8, &report); result != 0) { logf("split: qc_own_run failed (%d): physics stopped", result); break; }
    statCoreLate.fetch_add(uint64_t(report.late_events), std::memory_order_relaxed);
    statLostTaps.fetch_add(uint64_t(report.lost_taps), std::memory_order_relaxed);
    statLostRecords.fetch_add(uint64_t(report.lost_records), std::memory_order_relaxed);
    statUnrecordedRuns.fetch_add(uint64_t(report.unrecorded_runs), std::memory_order_relaxed);
    if (report.ticks > 0) {
      if (lastTickAt) statAdd(Stat::TickGap, now - lastTickAt);
      lastTickAt = now;
      if (report.ticks > 1) statTicksCaughtUp.fetch_add(uint64_t(report.ticks - 1), std::memory_order_relaxed);
    }
    // More is due (a freeze): go round again at once. Otherwise sleep to the next deadline.
    wake = report.due_left > 0 ? now : report.next_deadline_ns;
    if (wake <= 0) wake = now + 8000000;
  }
}

}  // namespace nc
