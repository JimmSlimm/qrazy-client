#pragma once
#include <atomic>
inline std::atomic<int> qrazyImageStrength{0};
inline std::atomic<int> qrazyOcclusion{0};
inline std::atomic<bool> qrazyOcclusionAvailable{false};   // the page has window.qrazyAmbientOcclusion
inline thread_local int frameOcclusion = 0;
