#pragma once

#include "nc_gpuexec.h"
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
  bool open(const Context& context, VkRenderPass pass, VkRenderPass postPass, const FileSource& files,
            const ReplayOpen& run, const std::string& fonts, const std::string& hudAssets,
            float pixelDensity, std::string& error);
  bool playable() const;   // prepared, and the page's clock came
  // This frame's simulation, effects, sound and HUD, and the core's records for the scene that follows (outside any render pass; post: what the scene's target was set up for). False = nothing to draw.
  bool update(VkCommandBuffer command, uint32_t width, uint32_t height,
              ReplayClock::Clock::time_point now, const GpuExecutor::PostInput& post, double& time);
  GpuExecutor& executor() { return *executor_; }
  ResourceSet& executorResources() { return executorResources_; }   // what the executor makes outside update()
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
  int prepare();
  void close();
  void setBackground(bool background);   // unfocused: muted when the setting says so
  void log(const J& message);   // the page's log view operations, as the match's "log" field
  ReplaySession& session() { return replay_; }
  void pointer(int kind, int button, double x, double y, unsigned mods, double wheel) { hud_.pointer(kind, button, x, y, mods, wheel); }   // as Hud::pointer: the core says what it means
  bool pointerOver() const { return hud_.over(); }

private:
  ReplaySession replay_;
  void applyClient(const std::string& json);
  CameraIn camera_{};
  double frameTime_ = 0;
  uint32_t height_ = 0, viewPixels_ = 0;
  int poseCount_ = 0;
  FileSource files_;
  Audio audio_;
  bool audioReady_ = false, asked_ = false, preloaded_ = false;
  ResourceSet hudResources_, executorResources_;
  std::unique_ptr<GpuExecutor> executor_;   // of the replay's core; null while none is open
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
