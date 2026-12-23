// Audio: samples read or generated, converted to the device's rate and mixed on a low-latency device thread (WASAPI shared mode, event driven; SDL on Linux). Which sound plays, which file it is, how loud on each
// side, the limits and what stops it are the core's (render-core/NATIVE-CLIENT.md 12.11).
#pragma once
#include "nc_assets.h"
#include <cstdint>
#include <functional>
#include <string>

namespace nc {
struct J;

struct AudioStats { int rate = 0, channels = 0; double periodMs = 0; int voices = 0; uint64_t underruns = 0, played = 0, missing = 0; bool lowLatency = false; };

class Audio {
 public:
  Audio();
  ~Audio();
  struct Impl;
  bool init(const FileSource* files, int mapArchive);   // opens the default output device; files stays the caller's (filesChanged after a mount)
  void shutdown();
  void onLateSample(std::function<void()> mount);   // called on the game thread before a sample is read whose archive may have been downloaded since the start
  void filesChanged();   // an archive was added: samples that were not found are looked up again
  // Game thread, whenever new sounds may be due: says who still plays and starts, stops and moves what the core wants.
  void service();
  // What the client knows and the rules need. The listener: eye position (game axes) and view yaw in radians (the sim's convention).
  void setListener(const double pos[3], double yaw);
  void setBackground(bool background);              // unfocused or minimized
  bool loaded() const;                              // every sample asked for so far is decoded or missing
  void setHost(const J* host);                      // the page's "host" settings
  void fact(const J& fact);                         // {op:'soundfact'}
  void watched(const std::string& text, int followed, double receivedAt);   // a watched player's sound message
  void watchedDue(double poseTime, int followed);   // the shown pose has reached this time
  void watchedClear();
  void test(const std::string& name);               // --sound
  AudioStats stats() const;
 private:
  Impl* m;
};

}  // namespace nc
