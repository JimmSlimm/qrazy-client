#pragma once

#include "nc_hud.h"
#include "nc_audio.h"
#include "nc_json.h"
#include "nc_replay.h"
#include "nc_world.h"
#include <array>

namespace nc {

// Render-thread resources for one replay. The live World and Hud stay resident.
class ReplayView {
public:
  ~ReplayView();
  bool open(const Context& context, VkRenderPass pass, const FileSource& files,
            const ReplayOpen& run, const std::string& fonts, const std::string& hudAssets,
            std::string& error);
  bool record(VkCommandBuffer command, VkFramebuffer framebuffer, uint32_t width,
              uint32_t height, ReplayClock::Clock::time_point now, double& time);
  int prepare();
  void close();
  void recordLoading(VkCommandBuffer command, uint32_t width, uint32_t height, double fraction);
  void setMuted(bool muted);
  void log(const J& message);   // the page's log view operations, as the match's "log" field
  void drawHud(VkCommandBuffer command, int width, int height) { hud_.record(command, width, height); }
  ReplaySession& session() { return replay_; }

private:
  ReplaySession replay_;
  void playCue(const QcCue& cue);
  FileSource files_;
  Audio audio_;
  std::vector<QcCue> cues_;
  bool audioReady_ = false, preloaded_ = false;
  ResourceSet hudResources_;
  World world_;
  Hud hud_;
  Context context_{};
  const QcSettings* settings_ = nullptr;
  std::array<int, 16> guns_{};
  std::vector<uint8_t> poses_;
  QcReplayApply apply_{};
  bool hudReady_ = false, runway_ = false;
  int customFireMask_ = 0, fps_ = -1, fpsFrames_ = 0;
  ReplayClock::Clock::time_point fpsSince_{};
  bool traceFx_ = false;
  bool wasLoading_ = false;
};

}  // namespace nc
