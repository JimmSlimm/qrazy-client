// One blocking GET from the hosted HTTPS origin, or localhost HTTP in staging mode.
// Bodies larger than maxBytes are rejected. Redirects are refused, except for core library files
// from the release origin (coreFile): one manual hop to https://s3.filebase.io/ only.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace nc {
bool httpGet(const std::string& path, bool staging, std::vector<uint8_t>& body, size_t maxBytes, std::string& error, int timeoutMs = 20000, bool coreFile = false);
}
