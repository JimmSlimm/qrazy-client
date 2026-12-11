#pragma once

#include "nc_hud.h"
#include "nc_audio.h"
#include "nc_json.h"
#include "nc_replay.h"
#include "nc_world.h"
#include <array>
#include <functional>

namespace nc {

// Render-thread resources for one replay. The live World and Hud stay resident.
class ReplayView {
public:
  ~ReplayView();
  bool open(const Context& context, VkRenderPass pass, const FileSource& files,
            const ReplayOpen& run, const std::string& fonts, const std::string& hudAssets,
            float pixelDensity, std::string& error);
  // This frame's simulation, effects, sound and HUD (outside any render pass). False before the first clock.
  bool update(VkCommandBuffer command, uint32_t width, uint32_t height,
              ReplayClock::Clock::time_point now, double& time);
  // The scene of the last update() into the shared frame's target of targetWidth x targetHeight; overlay is null when the HUD goes in a later pass.
  void record(VkCommandBuffer command, VkFramebuffer target, int targetWidth, int targetHeight,
              const std::function<void(VkCommandBuffer)>& overlay);
  void setChat(const std::string& lines, bool history) { hud_.setChat(lines); hud_.setChatHistory(history); }   // the match's chat feed
  void drawHud(VkCommandBuffer command, int width, int height) { hud_.record(command, width, height); }
  void prepareLoading(VkCommandBuffer command, uint32_t width, uint32_t height, double fraction);
  void applySettings(const std::string& json);   // the page's settings changed while open
  const QcSettings* settings() const { return settings_; }
  World& world() { return world_; }
  void prepareWorld(VkRenderPass scenePass, VkSampleCountFlagBits samples);
  void refreshPicmip();
  void setPixelDensity(float density);
  int hit(double x, double y, double& fraction) const;   // framebuffer pixels
  int prepare();
  void close();
  void setBackground(bool background);   // unfocused: muted when the setting says so
  void log(const J& message);   // the page's log view operations, as the match's "log" field
  ReplaySession& session() { return replay_; }

private:
  ReplaySession replay_;
  void playCue(const QcCue& cue);
  void applyClient(const std::string& json);
  CameraIn camera_{};
  double frameTime_ = 0, speedMax_ = 1200;
  uint32_t height_ = 0, viewPixels_ = 0;
  int poseCount_ = 0;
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
