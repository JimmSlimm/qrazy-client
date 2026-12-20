// One blocking GET from the hosted HTTPS origin, or localhost HTTP in staging mode.
// Bodies larger than maxBytes are rejected. Redirects are refused, except for core library files
// from the release origin (coreFile): one manual hop to the pinned R2 or legacy Filebase destination.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nc {
std::size_t httpReceived();   // bytes of the body being downloaded, for a progress bar
bool httpGet(const std::string& path, bool staging, std::vector<uint8_t>& body, size_t maxBytes, std::string& error, int timeoutMs = 20000, bool coreFile = false);
}
