#pragma once
#include <atomic>
#include <cstdint>
#include <string>

inline std::atomic<int64_t> qrazyCommandContext{-1};   // the page's text_cmd_call(TEXT_CMD_CONTEXT) flags; -1 = none sent yet

// qrazyNativeCommandContext's payload: the flags in decimal. Anything else is ignored.
inline void qrazySetCommandContext(const std::string& text) {
  if (text.empty() || text.size() > 10 || text.find_first_not_of("0123456789") != std::string::npos) return;
  const unsigned long long flags = std::stoull(text);
  if (flags <= UINT32_MAX) qrazyCommandContext.store(static_cast<int64_t>(flags));
}
