// Opt-in local timing log (profile file split-stats.on or QRAZY_SPLIT_STATS): median / p99 / max to native.log. Nothing is sent anywhere.
// Lock-free: any thread adds, the render thread dumps.
#pragma once
#include <atomic>
#include <cstdint>

namespace nc {
enum class Stat { Frame, InputDelay, TickGap, OwnerLate, KeyDelay, ReadWait, Count };   // InputDelay: mouse motion (microsecond stamps); KeyDelay: keys and buttons (millisecond stamps)
struct StatHist {
  static constexpr int buckets = 10000;   // 10 us each, the last one holds everything from 100 ms up
  std::atomic<uint32_t> count[buckets]{};
  std::atomic<int64_t> max{0};
};
inline std::atomic<bool> statsOn{false};
inline StatHist statHists[int(Stat::Count)];
inline void statAdd(Stat s, int64_t ns) {
  if (!statsOn.load(std::memory_order_relaxed)) return;
  StatHist& h = statHists[int(s)];
  const int64_t v = ns < 0 ? 0 : ns, b = v / 10000;
  h.count[b < StatHist::buckets ? b : StatHist::buckets - 1].fetch_add(1, std::memory_order_relaxed);
  int64_t m = h.max.load(std::memory_order_relaxed);
  while (v > m && !h.max.compare_exchange_weak(m, v, std::memory_order_relaxed)) {}
}

// Input that became available after a deadline it was captured before; with `cef`, while the Linux host's main thread (the INPUT thread) was inside CEF.
inline std::atomic<uint64_t> statLateInput{0}, statLateInputCef{0}, statInputs{0}, statTicksCaughtUp{0};
inline std::atomic<uint64_t> statCoreLate{0}, statLostTaps{0}, statLostRecords{0}, statUnrecordedRuns{0};   // the core's own counts (QcOwnReport)
inline std::atomic<bool> statPlaying{false};   // the pass mark applies to input during play only
inline std::atomic<int64_t> deadlinePhase{0};                        // one deadline of the running grid (ns); 0 = none
inline std::atomic<int64_t> statCefStart{0}, statCefEnd{0};          // the last CEF work span on the INPUT thread

inline void statInput(int64_t atNs, int64_t doneNs, bool motion) {
  statAdd(motion ? Stat::InputDelay : Stat::KeyDelay, doneNs - atNs);
  if (!statsOn.load(std::memory_order_relaxed) || !statPlaying.load(std::memory_order_relaxed)) return;
  statInputs.fetch_add(1, std::memory_order_relaxed);
  const int64_t phase = deadlinePhase.load(std::memory_order_relaxed), tick = 8000000;
  if (!phase) return;
  int64_t d = (atNs - phase) % tick;
  if (d < 0) d += tick;
  if (doneNs <= atNs + (d ? tick - d : 0)) return;
  statLateInput.fetch_add(1, std::memory_order_relaxed);
  if (statCefStart.load(std::memory_order_relaxed) < doneNs && statCefEnd.load(std::memory_order_relaxed) > atNs)
    statLateInputCef.fetch_add(1, std::memory_order_relaxed);
}

// log(format, ...) as printf. Takes and clears what was counted.
template <class Log> void statsDump(Log log, const char* why) {
  if (!statsOn.load()) return;
  static const char* const names[] = {"frame", "input-delay", "tick-gap", "owner-late", "key-delay", "read-wait"};
  for (int i = 0; i < int(Stat::Count); ++i) {
    StatHist& h = statHists[i];
    static uint32_t c[StatHist::buckets];
    uint64_t n = 0;
    for (int b = 0; b < StatHist::buckets; ++b) n += c[b] = h.count[b].exchange(0, std::memory_order_relaxed);
    const int64_t max = h.max.exchange(0);
    if (!n) continue;
    const auto at = [&](double q) {
      uint64_t need = uint64_t(q * double(n - 1)), seen = 0;
      for (int b = 0; b < StatHist::buckets; ++b) if ((seen += c[b]) > need) return (b + 1) / 100.0;   // the bucket's upper edge, ms
      return 0.0;
    };
    log("split-stats %s %s: n=%llu median=%.2f p99=%.2f max=%.3f ms", why, names[i], (unsigned long long)n, at(.5), at(.99), double(max) / 1e6);
  }
  const uint64_t in = statInputs.exchange(0), late = statLateInput.exchange(0), cef = statLateInputCef.exchange(0), caught = statTicksCaughtUp.exchange(0);
  const uint64_t cl = statCoreLate.exchange(0), lt = statLostTaps.exchange(0), lr = statLostRecords.exchange(0), ur = statUnrecordedRuns.exchange(0);
  log("split-stats %s core: late-events=%llu lost-taps=%llu lost-records=%llu unrecorded-runs=%llu", why, (unsigned long long)cl, (unsigned long long)lt, (unsigned long long)lr, (unsigned long long)ur);
  if (in || caught) log("split-stats %s inputs=%llu missed-deadline=%llu missed-during-cef=%llu extra-ticks-caught-up=%llu", why,
                        (unsigned long long)in, (unsigned long long)late, (unsigned long long)cef, (unsigned long long)caught);
}
}  // namespace nc
