#pragma once

#include <algorithm>
#include <cstdint>

namespace QrazyRender {
inline constexpr int kDefaultBackgroundFps = 0;
inline constexpr int kMaxBackgroundFps = 10000;

constexpr bool ValidBackgroundFps(int value) {
  return value >= 0 && value <= kMaxBackgroundFps;
}

constexpr bool ValidMaxFps(int value) {
  return value >= 30 && value <= 10000;
}

constexpr int BackgroundFps(int configured, int maxFps) {
  return std::min(configured, maxFps);
}

constexpr bool FrameDue(bool foreground, int backgroundFps, int64_t elapsed, int64_t frequency) {
  return foreground || backgroundFps == 0 ||
         elapsed >= (frequency + backgroundFps - 1) / backgroundFps;
}
}
