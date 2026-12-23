#include "nc_replay_view.h"
#include "nc_apply.h"
#include "nc_assets.h"
#include "nc_json.h"
#include "nc_shotfx.h"
#include "nc_sim.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <optional>

namespace nc {

ReplayView::~ReplayView() {
  close();
  if (context_.dev) hudResources_.release(context_.dev);
}

bool ReplayView::open(const Context& context, VkRenderPass pass, VkRenderPass postPass, const FileSource& files,
                      const ReplayOpen& run, const std::string& fonts,
                      const std::string& hudAssets, float pixelDensity, std::string& error) {
  close();
  std::vector<uint8_t> bsp;
  if (!run.runway && !files.read(run.map, bsp)) {
    error = "The replay map is missing from the asset store.";
    return false;
  }
  if (!replay_.begin(run, bsp, error)) return false;
  // The text engine retains the fork's fonts between runs. Its GPU resources
  // are kept with the view until the host's swapchain device is destroyed.
  CoreDispatchScope dispatch(replay_.core().dispatch());
  context_ = context;
  {
    ResourceScope resources(&executorResources_);
    executor_ = std::make_unique<GpuExecutor>();
    executor_->init(context_);
    executor_->setScreenPass(postPass);
  }
  world_.setExecutor(executor_.get());
  runway_ = run.runway;
  settings_ = qc_ses_settings_values();
  world_.setLoadOptions(int(settings_->picmip), settings_->mapFx != 0);
  world_.setPhysics(run.vql);
  files_ = files.snapshot();
  int mapArchive = -1;
  const bool loaded = runway_ ? world_.loadObjectsOnly(context, files_, pass)
                              : world_.load(context, files_, run.map, {}, {}, pass, run.fixes, nullptr, &mapArchive);
  if (!loaded) {
    error = "Could not load the replay world.";
    close();
    return false;
  }
  if (runway_) {
    const int model = world_.addCoreModel(16, 20000);
    if (model < 0) {
      error = "Could not build the replay runway.";
      close();
      return false;
    }
    const double origin[3]{};
    world_.setObject(model, origin, 0, true);
  }
  traceFx_ = std::getenv("QRAZY_TRACE_REPLAY_FX") != nullptr;
  guns_.fill(-1);
  customFireMask_ = 0;
  for (int weapon = 0; weapon < int(guns_.size()); ++weapon) {
    RcViewGunChoice choice{};
    if (!rc_view_gun(weapon, 0, &choice)) continue;
    int handle = -1;
    if (choice.useFile) {
      if (files.exists(choice.path)) handle = world_.addViewWeaponFile(choice.path, choice.kind);
      if (handle < 0 && !rc_view_gun(weapon, 1, &choice)) continue;
    }
    if (handle < 0) handle = world_.addViewWeapon(choice.kind);
    guns_[weapon] = handle;
    if (handle >= 0 && world_.viewGunAnimatesFire(handle)) customFireMask_ |= 1 << weapon;
  }
  world_.prepareReplayEffects();
  const int count = qc_sim_pose_count();
  poses_.resize(size_t(std::max(count, 0)) * 64);
  if (!hudReady_) {
    ResourceScope resources(&hudResources_);
    hudReady_ = hud_.init(context, pass, fonts, hudAssets, pixelDensity, true);
  } else hud_.restart();
  if (!hudReady_) {
    error = "Could not initialize the replay HUD.";
    close();
    return false;
  }
  tf::reset();
  audioReady_ = audio_.init(&files_, mapArchive);
  {
    std::string stem = run.map.substr(run.map.find_last_of('/') == std::string::npos ? 0 : run.map.find_last_of('/') + 1);
    stem = stem.substr(0, stem.find_last_of('.'));
    world_.buildTriggerOverlay(run.fixes, stem, run.vql, runway_);
  }
  applyClient(run.settings);
  return true;
}

// The same helpers as the live match's settings message. The replay HUD, world and sound live in the replay core.
void ReplayView::applyClient(const std::string& json) {
  J parsed;
  const J* host = nullptr;
  if (parseJson(json, parsed)) host = parsed.get("host");
  applyPageHost(host, audioReady_ ? &audio_ : nullptr, &hud_);
  const J* triggers = host ? host->get("showTriggers") : nullptr;
  world_.showTriggerOverlay(triggers && triggers->t == J::Bool && triggers->b);
  applyValues(*settings_, &world_, &hud_);
}

void ReplayView::applySettings(const std::string& json) {
  if (!settings_) return;
  CoreDispatchScope dispatch(replay_.core().dispatch());
  const int picmip = int(settings_->picmip);
  if (!replay_.settings(json)) { logf("replay: settings rejected by the core"); return; }
  world_.updateGraphics();
  if (int(settings_->picmip) != picmip) world_.setPicmip(int(settings_->picmip));
  applyClient(json);
}

void ReplayView::prepareWorld(VkRenderPass scenePass, VkSampleCountFlagBits samples) {
  CoreDispatchScope dispatch(replay_.core().dispatch());
  world_.warmPipelines();
  if (settings_ && settings_->antialias != 0 && scenePass) world_.setSceneSamples(scenePass, samples);
}

void ReplayView::refreshPicmip() {
  CoreDispatchScope dispatch(replay_.core().dispatch());
  world_.refreshPicmip();
}

void ReplayView::setPixelDensity(float density) {
  if (!hudReady_) return;
  CoreDispatchScope dispatch(replay_.core().dispatch());
  ResourceScope resources(&hudResources_);
  hud_.setPixelDensity(density);
}

int ReplayView::hit(double x, double y, double& fraction) const {
  const double scale = hudReady_ ? hud_.uiScale() : 1.0;
  CoreDispatchScope dispatch(replay_.core().dispatch());
  return replay_.hit(x / scale, y / scale, fraction);
}

int ReplayView::prepare() {
  const int remaining = replay_.prepare();
  if (remaining || !audioReady_ || preloaded_) return remaining;
  // The core now knows every sound of the run: this pass asks for them, and the clock starts once they are decoded.
  if (!asked_) {
    CoreDispatchScope dispatch(replay_.core().dispatch());
    audio_.service();
    asked_ = true;
  }
  if (!audio_.loaded()) { sleepMs(1); return 1; }
  preloaded_ = true;
  return 0;
}

void ReplayView::setBackground(bool background) {
  if (audioReady_) audio_.setBackground(background);
}

void ReplayView::prepareLoading(VkCommandBuffer command, uint32_t width, uint32_t height, double fraction) {
  if (!hudReady_) return;
  CoreDispatchScope dispatch(replay_.core().dispatch());
  ResourceScope resources(&hudResources_);
  hud_.prepareLoading(command, width, height, "Preparing replay", fraction);
  wasLoading_ = true;
}

bool ReplayView::playable() const {
  double t;
  int flags;
  return settings_ && hudReady_ && replay_.time(ReplayClock::Clock::now(), t, flags);
}

bool ReplayView::update(VkCommandBuffer command, uint32_t width, uint32_t height,
                        ReplayClock::Clock::time_point now, const GpuExecutor::PostInput& post, double& time) {
  if (!settings_ || !hudReady_) return false;
  // The bar and the HUD are laid out in layout pixels (the page's CSS pixels), as the live HUD is.
  const double scale = hud_.uiScale();
  const uint32_t layoutWidth = uint32_t(std::max(1L, std::lround(width / scale)));
  const uint32_t layoutHeight = uint32_t(std::max(1L, std::lround(height / scale)));
  {
    CoreDispatchScope dispatch(replay_.core().dispatch());
    replay_.resize(layoutWidth, layoutHeight);
  }
  if (!width || !replay_.viewHeight()) return false;
  const uint32_t strip = uint32_t(std::lround((layoutHeight - replay_.viewHeight()) * scale));
  if (strip >= height) return false;
  height_ = height;
  viewPixels_ = height - strip;
  double t = 0;
  int flags = 0;
  if (!replay_.time(now, t, flags)) return false;

  CoreDispatchScope dispatch(replay_.core().dispatch());
  ResourceScope resources(&hudResources_);
  if (wasLoading_) { hud_.endLoading(); wasLoading_ = false; }

  ++fpsFrames_;
  if (const double window = std::chrono::duration<double>(now - fpsSince_).count(); window >= 0.5) {
    if (window < 2) fps_ = int(std::lround(fpsFrames_ / window));
    fpsFrames_ = 0;
    fpsSince_ = now;
  }
  QcReplayDraw draw{};
  draw.width = int(layoutWidth);
  draw.viewHeight = int(replay_.viewHeight());
  draw.customFireMask = customFireMask_;
  draw.runway = runway_;
  draw.keysOn = (replay_.pageClock().flags & TEXT_REPLAY_F_KEYS_ON) != 0;
  draw.fps = settings_->showFps != 0 ? fps_ : -1;
  draw.clockMs = int32_t(int64_t(Hud::nowMs()) & 0x3FFFFFFF);
  const auto& api = replay_.core().api();
  if (api.apply(t, flags, &draw, &apply_) != 1) return false;
  const auto& frame = apply_.frame;
  time = frame.t;

  CameraIn camera = makeCamera(apply_.eye, apply_.yaw - 90, apply_.pitch);   // the sim's yaw 0 faces +Z, makeCamera's +X
  {
    ResourceScope own(&executorResources_);
    GpuExecutor::ViewInput view;
    world_.viewInput(view, *settings_, int(width), int(viewPixels_), apply_.fovY);
    world_.syncScenePass();
    executor_->frame(command, int(width), int(height), &post, &view);
    world_.useFrameView(executor_->view(), camera);
  }
  const int gun = frame.weapon >= 0 && size_t(frame.weapon) < guns_.size() ? guns_[frame.weapon] : -1;
  world_.placeViewGun(gun, apply_.gun);
  world_.setViewGunLook(settings_ ? settings_->drawGun : 0);
  world_.setViewRotors(apply_.mgAngle, apply_.gauntletAngle);
  world_.setGunGlow(frame.glow, frame.t);
  if (gun >= 0) {
    if (apply_.resetClip) world_.resetViewGunAnimation(gun);
    if (apply_.gun[0] != 0) {
      for (int i = 0; i < apply_.fired; ++i) world_.viewGunFired(gun);
      world_.viewGunUpdate(gun, apply_.dt, apply_.attacking != 0);
    }
  }
  if (frame.hookState) {
    double from[3];
    world_.hookOrigin(camera, apply_.gun, from);
    world_.fxHook(from, frame.hook, frame.t, frame.hookState == 2);
  } else world_.fxHookEnd();

  if (traceFx_ && apply_.nFx)
    logf("replay FX: t=%.3f commands=%d marks=%d", frame.t, apply_.nFx, settings_->marks != 0);
  applyReplayFx(world_, api.fx_commands(), apply_.nFx, runway_, traceFx_);

  if (audioReady_) {
    audio_.setListener(apply_.eye, frame.yaw);
    audio_.service();   // the sounds of the instant qc_rp_apply was just given
  }

  for (int i = 0; i < apply_.nEnded; ++i) world_.fxProjectileEnd(apply_.ended[i]);
  const auto* shots = api.shots();
  for (int i = 0; i < apply_.nShots; ++i) {
    const auto& shot = shots[i];
    const int weapon = shot.reserved1 >> 1;
    if (shot.kind == QC_FX_MISSILE) {
      world_.fxProjectile(shot.id, weapon, shot.pos, shot.dir, apply_.shotNew[i] != 0);
    } else if (shot.kind == QC_FX_BLAST && apply_.shotNew[i]) {
      const auto* normal = (shot.flags & QC_FXF_HAS_NORMAL) ? shot.dir : nullptr;
      world_.fxBlast(weapon, shot.pos, apply_.shotSplash[i], normal);
    }
  }
  world_.fxUpdate(apply_.dt, camera);
  hud_.prepareReplay(command, width, height, replay_, frame.speed);

  poseCount_ = poses_.empty() ? 0 : std::max(qc_sim_poses(poses_.data(), int(poses_.size())), 0);
  camera_ = camera;
  frameTime_ = frame.t;
  return true;
}

void ReplayView::record(VkCommandBuffer command, VkFramebuffer target, int targetWidth, int targetHeight,
                        const std::function<void(VkCommandBuffer)>& overlay) {
  CoreDispatchScope dispatch(replay_.core().dispatch());
  ResourceScope resources(&hudResources_);
  const int viewHeight = std::max(1, int(std::lround(double(viewPixels_) * targetHeight / height_)));
  world_.record(command, target, targetWidth, viewHeight, camera_, frameTime_, poses_.data(), poseCount_,
                overlay, targetHeight);
}

void ReplayView::log(const J& message) {
  const J* ops = message.get("log");
  if (!ops || ops->t != J::Arr || !hudReady_) return;
  CoreDispatchScope dispatch(replay_.core().dispatch());
  for (const J& op : ops->a) {   // [view, op, ...args]
    if (op.t != J::Arr || op.a.size() < 2 || op.a[0].t != J::Num || op.a[1].t != J::Str || op.a[1].s.size() != 1) continue;
    const auto number = [&op](size_t i) { return op.a.size() > i && op.a[i].t == J::Num ? op.a[i].n : 0.0; };
    const int view = int(op.a[0].n);
    const char kind = op.a[1].s[0];
    if (kind == 'a') hud_.logOp(view, kind, op.a.size() > 2 && op.a[2].t == J::Str ? op.a[2].s : std::string(),
                               uint32_t(int64_t(number(3))), uint32_t(number(4)), uint32_t(number(5)), 0);
    else if (kind == 'g') hud_.logOp(view, kind, std::string(), 0, 0, uint32_t(number(2)), uint32_t(number(3)));
    else hud_.logOp(view, kind, std::string(), 0, 0, 0, uint32_t(number(2)));
  }
}

void ReplayView::close() {
  // What the replay lets go of is told to its own copy of the core: told to the live one, the match behind the replay would lose its world.
  std::optional<CoreDispatchScope> dispatch;
  if (replay_.core().dispatch().module) dispatch.emplace(replay_.core().dispatch());
  if (audioReady_) {
    audio_.shutdown();
  }
  audioReady_ = false;
  preloaded_ = asked_ = false;
  if (context_.dev) world_.unload();   // (the device is idle after it)
  if (executor_) {
    executor_->destroy();
    executor_.reset();
    executorResources_.release(context_.dev);
  }
  files_ = FileSource{};
  replay_.close();
  settings_ = nullptr;
  fps_ = -1;
  fpsFrames_ = 0;
  wasLoading_ = false;
}

}  // namespace nc
