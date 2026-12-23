// Native client: the generic GPU executor (qlrace2 research/FROZEN-CLIENT-PLAN.md step 2, render-core/NATIVE-CLIENT.md 12.3 items 1-3).
// It builds images, samplers, buffers, shaders and pipelines by core-chosen ids and records the core's pass list, all from CR_GPU_* records (interface/core_records.h).
// It decides nothing: which resources exist, every format, state, pass and draw come from the core. One per core instance: the match has one, an open replay (its own copy of the core) another.
#pragma once
#include "nc_vk.h"
#include "nc_gpurecords.h"
#include <functional>
#include <memory>

namespace nc {
class GpuExecutor {
 public:
  GpuExecutor();
  ~GpuExecutor();
  void init(const Context& c);
  // Once per frame, on the render thread, with cb recording and outside any render pass: exchanges this frame's records with the core (no-op with a core that lacks
  // the record interface or the executor), builds the resources that arrived and records the core's passes into cb.
  // Step 3 (post passes): raw post settings of a frame that draws its scene offscreen; sent to the core in frame() as CR_POST_INPUT (on = false: nothing sent).
  struct PostInput { bool on = false; uint16_t w = 0, h = 0; float gamma = 1, contrast = 1; uint8_t ao = 0, high = 0, depth = 0; };
  // Step 3 (frame view): raw pass switches (bit0 fast sky, bit1 volume fog, bit2 sort translucent, bit3 mirrors) and this frame's camera clips / fov / size / map bounds,
  // sent as CR_VIEW_INPUT; the core's CR_FRAME_VIEW answer is read back with view() (on = false: nothing sent).
  struct ViewInput { bool on = false; uint8_t switches = 0; uint16_t w = 0, h = 0; double fovY = 0, nearZ = 0, farZ = 0, bounds[6] = {}; };
  void frame(VkCommandBuffer cb, int screenW, int screenH, const PostInput* post = nullptr, const ViewInput* view = nullptr);
  // The core's frame view for this frame (CR_FRAME_VIEW), or null (no ViewInput sent, malformed). Valid until the next frame().
  const gpu::FrameViewDesc* view() const;
  // The client's images the core's phase-1 passes read (CR_GPU_SCENE_COLOUR / CR_GPU_SCENE_DEPTH): their current layout, and the layout depth must be back in afterwards.
  struct SceneImage { VkImage img = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkFormat format = VK_FORMAT_UNDEFINED; uint8_t samples = 1; int w = 0, h = 0; VkImageLayout now = VK_IMAGE_LAYOUT_UNDEFINED, home = VK_IMAGE_LAYOUT_UNDEFINED; };
  // The client's screen pass (swapchain colour + depth) the core's CR_GPU_SCREEN passes and CR_GPU_FORMAT_SCREEN pipelines use. Set once after init.
  void setScreenPass(VkRenderPass rp);

  // After the scene, outside any render pass: runs this frame's phase-1 records (the core's post passes) with the client's images, drawing the screen pass into screenFb and
  // calling overlay inside it. False = nothing ran (no phase-1 records this frame, or they were made for another scene size / depth / AO setting).
  bool post(VkCommandBuffer cb, VkFramebuffer screenFb, int screenW, int screenH, const PostInput& now, const SceneImage& colour, const SceneImage& depth, const std::function<void(VkCommandBuffer)>& overlay);
  // Step 3 (in-scene phase, CR_GPU_PHASE 2): the core's draws that belong INSIDE the client's main scene pass. setScenePass: that pass and its sample count (pipelines of colour format
  // CR_GPU_FORMAT_SCENE are built against it, now and again when it changes; load / settings-change time). sceneCount: draws this frame. sceneFlush: inside the pass, before the frame-list
  // entry of (phase 0 sky / 1 opaque / 2 transparent, depth key) - or with entryPhase 3 at the end of the list - records every pending draw that sorts before it (cursor starts at 0 for the pass);
  // true = something was recorded, so the caller must rebind its own pipeline / sets (the draws bind their own).
  void setScenePass(VkRenderPass rp, VkSampleCountFlagBits samples);
  uint32_t sceneCount() const;
  bool sceneFlush(VkCommandBuffer cb, uint32_t& cursor, int entryPhase, double entryKey);
  // Device idle, before the match's device objects are destroyed.
  void destroy();
  struct Impl;
 private:
  std::unique_ptr<Impl> m;
};
// The record types/versions the executor runs, appended to the client's capability list (nc_coreload.cpp).
void gpuExecutorCaps(uint8_t* out, uint32_t& n, uint32_t cap);
// One log line per change of state of a core-path feature: core = the core's records run it; false = the feature does not run, naming the record and the reason (there is no other path).
void logCoreState(const char* feature, bool core, const char* record, const char* reason);
}  // namespace nc
