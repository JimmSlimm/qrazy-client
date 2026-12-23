#pragma once

#include "nc_json.h"
#include "qrazy_core_api.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>

namespace nc {

static_assert(sizeof(QcCue) == 144);

inline int soundEvent(int kind, const QcCue& cue = {}) {
  return qc_ses_event(kind, reinterpret_cast<const char*>(&cue), sizeof cue);
}

inline int soundInt(double value, int fallback = 0) {
  return value >= INT32_MIN && value <= INT32_MAX && std::trunc(value) == value ? static_cast<int>(value) : fallback;
}


inline bool soundPosition(QcCue& cue, const J* pos) {
  if (!pos || pos->t != J::Arr || pos->a.size() != 3) return false;
  for (const J& axis : pos->a) if (axis.t != J::Num || !std::isfinite(axis.n)) return false;
  for (int i = 0; i < 3; ++i) cue.pos[i] = pos->a[i].n;
  return true;
}

} // namespace nc
