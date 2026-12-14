#pragma once
#include "nc_platform.h"
#if defined(NC_WINDOWS)
#include "qrazy_core_api.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <vector>

namespace nc {
// Render-thread only. Use an existing diagnostic directory in a development
// process. No file IO during play, no input codes or other binds recorded.
class JumpTrace;
inline thread_local JumpTrace* jumpTrace = nullptr;

class JumpTrace {
  struct Span { const char* name; int64_t start, end; };
  struct Trial {
    int64_t capture, drain, keyStart, keyEnd, release, boundary, advance, returned, observed;
    int64_t firstEnd, lastEnd;
    int mouse, eligible, jumps, ticks, mode, jumpedLast;
    double cap;
    const char* status;
  };
  Span history_[256]{};
  size_t cursor_ = 0;
  struct Row { Trial trial; size_t begin, end; };
  std::vector<Row> rows_;
  std::vector<Span> spans_;
  std::filesystem::path file_;
  int64_t freq_ = 0;
  Trial trial_{};
  int before_ = 0;
  bool full_ = false;

  void finish(const char* status) {
    if (!trial_.capture) return;
    trial_.status = status;
    const size_t begin = spans_.size();
    if (rows_.size() == rows_.capacity() || begin + 256 > spans_.capacity()) {
      full_ = true;
    } else {
      if (cursor_ >= 256 && history_[cursor_ % 256].start > trial_.capture)
        trial_.status = "history_lost";
      for (size_t i = cursor_ > 256 ? cursor_ - 256 : 0; i < cursor_; ++i) {
        const auto& s = history_[i % 256];
        if (s.end > trial_.capture) spans_.push_back(s);
      }
      rows_.push_back({trial_, begin, spans_.size()});
    }
    trial_ = {};
  }
public:
  int64_t cutoff = 0;
  void start(int64_t epoch, int64_t frequency) {
    const auto dir = _wgetenv(L"QRAZY_JUMP_TRACE");
    std::error_code ec;
    if (!dir || !*dir || !std::filesystem::is_directory(dir, ec)) return;
    file_ = std::filesystem::path(dir) / ("jump-" + std::to_string(epoch) + ".csv");
    freq_ = frequency;
    rows_.reserve(8192);
    spans_.reserve(524288);
    jumpTrace = this;
  }
  ~JumpTrace() {
    if (jumpTrace != this) return;
    jumpTrace = nullptr;
    finish("incomplete");
    FILE* f = nullptr;
    if (_wfopen_s(&f, file_.c_str(), L"wx") || !f) return;
    fprintf(f, "frequency,cap,mode,mouse,status,eligible,capture,drain,keyStart,keyEnd,release,boundary,advance,returned,observed,firstEnd,lastEnd,ticks,jumps,jumpedLast,spans\n");
    for (const auto& row : rows_) {
      const auto& t = row.trial;
      fprintf(f, "%lld,%g,%d,%d,%s,%d,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%d,%d,%d,",
        freq_, t.cap,t.mode,t.mouse,t.status,t.eligible,t.capture,t.drain,t.keyStart,t.keyEnd,t.release,
        t.boundary,t.advance,t.returned,t.observed,t.firstEnd,t.lastEnd,t.ticks,t.jumps,t.jumpedLast);
      for (size_t i = row.begin; i < row.end; ++i) {
        const auto& s = spans_[i];
        fprintf(f, "%s:%lld:%lld ", s.name,s.start,s.end);
      }
      fputc('\n', f);
    }
    if (full_) fputs("# truncated\n", f);
    fclose(f);
  }
  void span(const char* name, int64_t start) {
    history_[cursor_++ % 256] = {name,start,qpcNow()};
  }
  void invalidate() { finish("interrupted"); }
  void edge(int64_t at, bool mouse, bool down, int64_t start) {
    const auto end = qpcNow();
    if (!down) {
      if (trial_.capture) trial_.release = at;
      return;
    }
    finish("overlap");
    trial_.capture = at;
    trial_.mouse = mouse;
    trial_.drain = cutoff;
    trial_.keyStart = start;
    trial_.keyEnd = end;
  }
  void begin(bool valid, double cap, int mode) {
    if (!trial_.capture) return;
    trial_.cap = cap;
    trial_.mode = mode;
    if (!valid) { invalidate(); return; }
    const double* out = qc_sim_out();
    if (!trial_.boundary) trial_.eligible = out && out[6] && !out[7] && !out[9];
    before_ = qc_sim_event_count();
    trial_.advance = qpcNow();
  }
  void end(double now, int ticks) {
    if (!trial_.capture) return;
    trial_.returned = qpcNow();
    if (!ticks) return;
    for (int i = before_, n = qc_sim_event_count(); i < n; ++i) {
      QcEvent e{};
      if (qc_sim_event(i,&e) && e.type == QC_EV_JUMP) {
        trial_.observed = qpcNow();
        ++trial_.jumps;
      }
    }
    QcInputView view{};
    qc_ses_view_input(now,&view);
    const double last = now - view.remainder;
    trial_.ticks = ticks;
    trial_.jumpedLast = qc_sim_out()[10] != 0;
    trial_.lastEnd = std::llround(last * freq_);
    trial_.firstEnd = std::llround((last - (ticks-1)*.008) * freq_);
    // Walk the actual batch backwards. Do not subdivide advances for tracing.
    if (!trial_.boundary && trial_.lastEnd >= trial_.capture) {
      trial_.boundary = trial_.lastEnd;
      for (int i = 1; i < ticks; ++i) {
        const auto at = std::llround((last - i*.008) * freq_);
        if (at < trial_.capture) break;
        trial_.boundary = at;
      }
    }
    if (trial_.jumps) finish(trial_.boundary ? "event" : "unmatched");
    else if (trial_.boundary && trial_.lastEnd - trial_.boundary >= freq_/20) finish("no_event");
  }
};
}
#define NC_JUMP_START(name) const auto name = nc::jumpTrace ? nc::qpcNow() : 0
#define NC_JUMP_END(name) do { if (nc::jumpTrace) nc::jumpTrace->span(#name, name); } while (0)
#else
#define NC_JUMP_START(name) ((void)0)
#define NC_JUMP_END(name) ((void)0)
#endif
