#pragma once
#include "qrazy_core_api.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>
#include <utility>

static_assert(sizeof(QcHud) == 288);
static_assert(sizeof(QcHudFrame) == 952);
static_assert(offsetof(QcHudFrame, chatFirst) == 56);
static_assert(offsetof(QcHudFrame, boardRevision) == 80);
static_assert(offsetof(QcHudFrame, startOrEnd) == 92);
static_assert(offsetof(QcHudFrame, now) == 96);
static_assert(offsetof(QcHudFrame, boardSpeed) == 160);
static_assert(offsetof(QcHudFrame, jumps) == 184);
static_assert(offsetof(QcHudFrame, loadingText) == 248);
static_assert(offsetof(QcHudFrame, boardCarried) == 504);
static_assert(offsetof(QcHudFrame, noticeEntities) == 508);
static_assert(offsetof(QcHudFrame, numbers) == 664);

namespace nc {

struct MatchChat {
  // A power of two keeps slots aligned when the core's uint32_t indices wrap.
  std::array<std::string, 64> lines;
  uint32_t end = 0;

  void reset() {
    end = 0;
    for (auto& line : lines) line.clear();
  }
  void append(std::string text) { lines[end++ % lines.size()] = std::move(text); }
  void join(const QcHudFrame& frame, std::string& out) const {
    out.clear();
    for (uint32_t i = frame.chatFirst; i != frame.chatEnd; ++i) {
      if (i != frame.chatFirst) out += '\n';
      out += lines[i % lines.size()];
    }
  }
};

}  // namespace nc
