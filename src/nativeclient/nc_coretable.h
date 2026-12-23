#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace nc {

struct CoreDispatch {
  void* module = nullptr;
  uint32_t (*frame)(const uint8_t*, uint32_t, uint8_t*, uint32_t) = nullptr;   // a replay core's core_frame, after it was told what this client runs
  std::vector<void*> functions;
};

const CoreDispatch& currentCoreDispatch();
bool loadCoreDispatch(void* library, std::string& missing, CoreDispatch& out);
bool bindCoreTable(void* library, std::string& missing, bool bind = true);

// The render thread can draw a replay with the usual native renderer calls
// while other threads continue to use the live core.
class CoreDispatchScope {
public:
  explicit CoreDispatchScope(const CoreDispatch& dispatch);
  ~CoreDispatchScope();
  CoreDispatchScope(const CoreDispatchScope&) = delete;
  CoreDispatchScope& operator=(const CoreDispatchScope&) = delete;

private:
  const CoreDispatch* previous_;
};

}  // namespace nc
