#include "image_strength.h"
#define _USE_MATH_DEFINES
#include "nc_sha256.h"
#include "nc_world.h"
#include "nc_shader_stages.h"
#include "nc_shader.h"
#include "nc_json.h"
#include "nc_coreload.h"
#include "nc_gpurecords.h"
#include "nc_gpuexec.h"
#include <thread>
#include <set>
#include <deque>
#include <future>
#include <string_view>
#include "render_core.h"
#include "qrazy_core_api.h"
#include "frame_packet.hpp"
#include "object_state.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <climits>
#include <future>
#include <map>
#include <stdexcept>
#include <tuple>
#include <vector>

using namespace rc::fp;
using rc::os::ObjectState;

namespace nc {

constexpr uint32_t PLAN_MIRRORS = 2;   // ScFrameIn::planFlags
static std::string lower(std::string s) { return lowerStr(std::move(s)); }
static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static const uint8_t* putCore(std::string_view bytes) {
  if (bytes.size() >= INT_MAX) fatal("core input too large");
  auto* p = static_cast<uint8_t*>(rc_alloc(static_cast<int>(bytes.size()) + 1));
  if (!p) fatal("could not allocate core input");
  if (!bytes.empty()) memcpy(p, bytes.data(), bytes.size());
  p[bytes.size()] = 0;
  return p;
}
static const uint8_t* putCore(const std::vector<uint8_t>& bytes) {
  return putCore(bytes.empty() ? std::string_view{} : std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}
#define RC(call) do { int r_ = (call); if (r_ != 0) fatal("core call failed: %s -> %d (%s)", #call, r_, rc_vulkan_error()); } while (0)

typedef std::array<double, 16> M4;
static M4 ident() { M4 m = {}; m[0] = m[5] = m[10] = m[15] = 1; return m; }

CameraIn makeCamera(const double eye[3], double yawDeg, double pitchDeg) {
  const double yaw = yawDeg * M_PI / 180, pit = pitchDeg * M_PI / 180;
  const double f[3] = {cos(yaw) * cos(pit), sin(pit), -sin(yaw) * cos(pit)};
  double up0[3] = {0, 1, 0};
  double r[3] = {f[1] * up0[2] - f[2] * up0[1], f[2] * up0[0] - f[0] * up0[2], f[0] * up0[1] - f[1] * up0[0]}; const double rl = sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]); for (double& x : r) x /= rl;
  double u[3] = {r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]};
  CameraIn c = {}; M4 v = ident();
  for (int i = 0; i < 3; ++i) { v[i * 4 + 0] = r[i]; v[i * 4 + 1] = u[i]; v[i * 4 + 2] = -f[i]; }
  v[12] = -(r[0] * eye[0] + r[1] * eye[1] + r[2] * eye[2]); v[13] = -(u[0] * eye[0] + u[1] * eye[1] + u[2] * eye[2]); v[14] = f[0] * eye[0] + f[1] * eye[1] + f[2] * eye[2];
  memcpy(c.view, v.data(), 128); memcpy(c.pos, eye, 24); return c;
}
CameraIn makeCameraView(const double eye[3], const double quat[4]) {
  CameraIn c = {}; if (rc_camera_view(eye, quat, c.view) != 0) fatal("rc_camera_view failed");
  memcpy(c.pos, eye, 24); return c;
}

// the inverse of a rigid view matrix
static void invertRigid(const double v[16], double out[16]) {
  for (int c = 0; c < 3; ++c) for (int r = 0; r < 3; ++r) out[c * 4 + r] = v[r * 4 + c];
  for (int r = 0; r < 3; ++r) out[12 + r] = -(out[r] * v[12] + out[4 + r] * v[13] + out[8 + r] * v[14]);
  out[3] = out[7] = out[11] = 0; out[15] = 1;
}

static const int MAX_PASS_SLOTS = 9, MINIMAP_SLOT = MAX_PASS_SLOTS - 1, GUN_SLOT = MINIMAP_SLOT - 1, PASS_SLOT = 16384, LIGHT_SLOT = 512, DRAW_STRIDE = 256, DRAW_CAP = 16384;

// The map load's textures, read and decoded on other cores ahead of the thread that uploads them. Only as many
// images as there are workers are held at once. A name it does not have is simply loaded where it is asked for.
class TexturePrefetch {
 public:
  struct Decoded { std::vector<uint8_t> rgba; int w = 0, h = 0; bool ok = false; };
  TexturePrefetch(const FileSource& fs, std::vector<std::string> names) : fs_(fs), waiting_(names.begin(), names.end()) { fill(); }
  bool take(const std::string& name, Decoded& out) {
    const auto found = running_.find(name);
    if (found == running_.end()) {
      const auto queued = std::find(waiting_.begin(), waiting_.end(), name);
      if (queued != waiting_.end()) waiting_.erase(queued);
      return false;
    }
    out = found->second.get();
    running_.erase(found);
    fill();
    return true;
  }

 private:
  void fill() {
    const size_t limit = std::max(2u, std::min(8u, std::thread::hardware_concurrency()));
    while (running_.size() < limit && !waiting_.empty()) {
      std::string name = std::move(waiting_.front());
      waiting_.pop_front();
      running_.emplace(name, std::async(std::launch::async, [this, name] {
        Decoded d; d.ok = loadImage(fs_, name, d.rgba, d.w, d.h); return d;
      }));
    }
  }
  const FileSource& fs_;
  std::deque<std::string> waiting_;
  std::map<std::string, std::future<Decoded>> running_;   // last member: joined before the others go
};

struct TexturePixels {
  std::string name;
  std::vector<uint8_t> rgba;
  int32_t size[2] = {};
  Image replacement;

  bool load(const FileSource& fs, bool mip, int level, TexturePrefetch* prefetch = nullptr) {
    int w = 0, h = 0;
    TexturePrefetch::Decoded ready;
    bool taken = false;
    if (prefetch) { const AddTime timer(textureTimes.decode); taken = prefetch->take(name, ready); }   // the wait only
    if (taken) {
      if (!ready.ok) return false;
      rgba = std::move(ready.rgba); w = ready.w; h = ready.h;
    } else if (!loadImage(fs, name, rgba, w, h)) return false;
    size[0] = w;
    size[1] = h;
    ++textureTimes.images;
    const AddTime timer(textureTimes.picmip);
    if (mip && (rgba.size() > INT_MAX || rc_picmip_rgba(rgba.data(), static_cast<int>(rgba.size()), size, level) != 0))
      throw std::runtime_error("core picmip failed for " + name);
    return true;
  }

  Image upload(const Context& c, bool lightmap = false, TextureUploadBatch* batch = nullptr) const {   // lightmap: external lm_NNNN images are linear light and top-down rows (the lightmap uv is not v-flipped), like the BSP pages
    const AddTime timer(textureTimes.upload);
    return makeTexture(c, rgba.data(), size[0], size[1], !lightmap, !lightmap, __func__, batch);
  }
};

struct World::Impl {
  ResourceSet owned;   // every GPU object the world's calls created (unload)
  Context c; const FileSource* fs = nullptr; VkRenderPass rpScreen = VK_NULL_HANDLE;
  WorldStats st; int picmip = 0; bool mapFx = true; bool worldless = false; bool vql = true;   // worldless: no map, objects only (the runway)
  std::string entities;
  double mapBounds[6] = {-1000, 0, -1000, 1000, 200, 1000};
  double mapFar = 0;
  gpu::FrameViewDesc view; uint64_t viewStamp = 0; int sorted = -1;   // the core's frame view (CR_FRAME_VIEW) for the record whose frameStamp == viewStamp
  // GPU
  Buf vbuf, ibuf, passBuf, lightBuf, drawBuf;
  VkDescriptorSetLayout set0Layout = VK_NULL_HANDLE, set1Layout = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE;
  VkDescriptorSet set0[MAX_PASS_SLOTS], set1 = VK_NULL_HANDLE;
  Image grey; std::map<std::pair<std::string, bool>, Image> texCache;
  VkRenderPass rpScene = VK_NULL_HANDLE; VkSampleCountFlagBits sceneSamples = VK_SAMPLE_COUNT_1_BIT, passSamples = VK_SAMPLE_COUNT_1_BIT;   // the screen pass's anti-aliasing; passSamples: of the pass being recorded
  uint32_t frameStamp = 0;
  GpuExecutor* exec = nullptr;   // the in-scene phase's draws (step 3)
  int wantedPicmip = 0;
  size_t refreshCacheSize = 0;
  std::atomic<bool> cancelPicmip{false};
  std::future<std::vector<TexturePixels>> picmipJob;
  std::vector<TexturePixels> picmipUploads;
  size_t uploadedPicmip = 0;
  TexturePrefetch* prefetch = nullptr;   // set only while the map loads

  struct Scene;   // the drawing from the core's scene tables (nc_scene.inl)
  std::unique_ptr<Scene> scene;
  std::set<std::string> linearTextures;   // map images uploaded as linear light (lightmaps a shader names as a stage image)
  bool buildScene(TextureUploadBatch& uploads, const std::function<void(const char*, double)>& progress);
  void stopSceneGroups();
  void refreshScene();

  std::string noticeText; bool noticeWaiting = false;   // the core's words for the player (CR_NOTICE)
  void setNotice(int event);
  int graphicsLevel = 0;
  void readGraphicsLevel();
  const Image& texNamed(const std::string& name, bool mip, bool linear, TextureUploadBatch* batch) {   // name: lowercase. mip: r_picmip applies (not to baked lightmaps)
    const auto key = std::make_pair(name, mip);
    auto it = texCache.find(key); if (it != texCache.end()) return it->second;
    TexturePixels pixels{key.first};
    if (pixels.load(*fs, mip, picmip, prefetch)) {
      if (activeRouteTrace) activeRouteTrace->add("map-texture", 1, "%s", key.first.c_str());
      ++st.texturesLoaded;
      if (linear) linearTextures.insert(name);
      return texCache[key] = pixels.upload(c, linear, batch);
    }
    ++st.texturesMissing; if (st.texturesMissing <= 12) logf("missing texture: %s", key.first.c_str());
    return texCache[key] = grey;
  }
  bool texFileExists(const std::string& stem) const { for (const char* e : {".tga", ".jpg", ".jpeg", ".png"}) if (fs->exists(stem + e)) return true; return false; }
};

// The packed world mesh from the core (CR_BULK_REQUEST -> the core writes into our mapped buffers, CR_BULK_RESULT). One call per piece, in a core_frame call without
// CR_GPU_FRAME (drains nothing). false = the core cannot: the map is not drawn (World::load fails).
static bool bulkPull(uint8_t what, void* dst, uint64_t cap, gpu::BulkResultDesc& r, const char** why) {
  uint8_t in[64], out[64]; uint32_t got = 0; const uint32_t n = gpu::putBulkRequest(in, sizeof in, what, 0, dst, cap);
  if (!n || !coreFrameExchange(in, n, out, sizeof out, got)) { *why = "the live core has no record interface"; return false; }
  CoreRecordReader rd = {out, got, 0}; CoreRecord c;
  while (core_record_next(&rd, &c)) if (c.type == CR_BULK_RESULT && c.version == 1 && gpu::parseBulkResult(c, r) && r.what == what) {
    if (r.status == 0) return true;
    *why = r.status == 2 ? "the destination is too small" : "the core's library has no bulk hook or no world"; return false;
  }
  *why = "the core did not answer"; return false;
}

// One graphics pipeline: dynamic viewport, scissor, depth bias and blend constants. stride 0 = no vertex buffer.
struct PipeSpec {
  VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE; VkPipelineLayout layout = VK_NULL_HANDLE; VkRenderPass pass = VK_NULL_HANDLE; VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  const VkVertexInputAttributeDescription* attrs = nullptr; uint32_t attrCount = 0, stride = 0; VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; VkCullModeFlags cull = 0; VkFrontFace front = VK_FRONT_FACE_COUNTER_CLOCKWISE; bool bias = false;
  VkPipelineDepthStencilStateCreateInfo depth = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO}; VkPipelineColorBlendAttachmentState blend = {};
};
static VkPipeline makePipeline(const Context& c, const PipeSpec& s) {
  VkPipelineShaderStageCreateInfo st2[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
  st2[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st2[0].module = s.vs; st2[0].pName = "main"; st2[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st2[1].module = s.fs; st2[1].pName = "main";
  VkVertexInputBindingDescription vb = {0, s.stride, VK_VERTEX_INPUT_RATE_VERTEX};
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO}; vi.vertexBindingDescriptionCount = s.stride ? 1 : 0; vi.pVertexBindingDescriptions = &vb; vi.vertexAttributeDescriptionCount = s.attrCount; vi.pVertexAttributeDescriptions = s.attrs;
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = s.topology;
  VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1; rs.cullMode = s.cull; rs.frontFace = s.front; rs.depthBiasEnable = s.bias;
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = s.samples;
  VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = 1; cb.pAttachments = &s.blend;
  VkDynamicState dyn[4] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS}; VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dy.dynamicStateCount = 4; dy.pDynamicStates = dyn;
  VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}; gi.stageCount = 2; gi.pStages = st2; gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs;
  gi.pMultisampleState = &ms; gi.pDepthStencilState = &s.depth; gi.pColorBlendState = &cb; gi.pDynamicState = &dy; gi.layout = s.layout; gi.renderPass = s.pass;
  VkPipeline pipe; NC_CK(vkCreateGraphicsPipelines(c.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &pipe)); return pipe;
}

static void sceneSamplesChanged(World::Impl& w);
void World::setSceneSamples(VkRenderPass scenePass, VkSampleCountFlagBits samples) { ResourceScope own(&m->owned);
  Impl& w = *m;
  if (samples == w.sceneSamples) { if (samples != VK_SAMPLE_COUNT_1_BIT) w.rpScene = scenePass; return; }   // the AO variant of the pass is compatible
  w.rpScene = scenePass; w.sceneSamples = samples; w.passSamples = VK_SAMPLE_COUNT_1_BIT;
  sceneSamplesChanged(w);
}

// The core's pass switches for this frame (CR_FRAME_VIEW): values it wants in the pass blocks, and the plan's flags.
static ScPatches passPatches(const World::Impl& w) {
  ScPatches p = {}; if (w.viewStamp != w.frameStamp) return p;
  for (uint8_t i = 0; i < w.view.patches && p.count < 4; ++i) { p.offset[p.count] = w.view.patch[i].offset; p.value[p.count++] = w.view.patch[i].value; }
  return p;
}
static uint32_t planFlags(const World::Impl& w) { return w.viewStamp == w.frameStamp ? w.view.planFlags : PLAN_MIRRORS; }

#include "nc_post.inl"

static VkRenderPass worldTargetPass(const Context& ctx, bool sampleDepth) {
    VkAttachmentDescription at[2] = {};
    at[0].format = VK_FORMAT_B8G8R8A8_UNORM; at[0].samples = VK_SAMPLE_COUNT_1_BIT; at[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE; at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; at[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    at[1].format = VK_FORMAT_D32_SFLOAT; at[1].samples = VK_SAMPLE_COUNT_1_BIT; at[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; at[1].storeOp = sampleDepth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE; at[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cr = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, dr = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pDepthStencilAttachment = &dr;
    VkSubpassDependency dep[2] = {{VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0},
                                  {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 0}};
    VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO}; rpi.attachmentCount = 2; rpi.pAttachments = at; rpi.subpassCount = 1; rpi.pSubpasses = &sp; rpi.dependencyCount = 2; rpi.pDependencies = dep;
    VkRenderPass pass{};
    NC_CK(vkCreateRenderPass(ctx.dev, &rpi, nullptr, &pass));
    return pass;
  }

#include "nc_upload.inl"
static void recordScene(World::Impl& w, VkCommandBuffer cb, VkFramebuffer mainFb, int sw, int sh, const CameraIn& cam, double time, const uint8_t* poses, int nPoses, const std::function<void(VkCommandBuffer)>& overlay, int framebufferHeight);
static const ScPass* sceneMinimap(World::Impl& w, const QcMinimapOut& view, double playerY, double minY, double time, const uint8_t* poses, int nPoses);
static void recordSceneMinimap(World::Impl& w, VkCommandBuffer cb, const ScPass& pass);
// nc_scene_objects.inl: the core owns every object; the World:: methods below forward to it. Nothing happens in a world that is not loaded.
static bool startObjects(World::Impl& w);
static bool startRunway(World::Impl& w);
static ScObjectIn objectIn(uint32_t what, int handle = -1);
static int objectCall(World::Impl& w, ScObjectIn& in, ScObject* out = nullptr);
static void placeObject(World::Impl& w, int handle, const double pos[3], double yaw, bool visible, double haloY);
static void warmObjects(World::Impl& w, bool replay);
static int gunCall(World::Impl& w, ScObjectIn& in, ScObject* answer = nullptr);
static bool coreGunFires(const World::Impl& w, int handle);
static void playClips(World::Impl& w, int handle, int action, double dt = 0, bool attacking = false);
static uint64_t addressOf(const void* p) { return (uint64_t)(uintptr_t)p; }
static void put3(double* to, const double* from) { if (from) for (int k = 0; k < 3; ++k) to[k] = from[k]; }
void World::setExecutor(GpuExecutor* e) { m->exec = e; }
void World::syncScenePass() { Impl& w = *m; if (w.exec && !w.worldless && w.rpScreen) w.exec->setScenePass(w.sceneSamples == VK_SAMPLE_COUNT_1_BIT ? w.rpScreen : w.rpScene, w.sceneSamples); }
bool World::highGraphics() const { return m->graphicsLevel >= 3; }
World::World() : m(new Impl()) {}
void World::setPhysics(bool vql) {
  m->vql = vql;
  if (!m->entities.empty()) rc_set_physics_visible(vql ? 2 : 1);   // a loaded map: shown from the next frame
}
static void releaseScene(World::Impl& w);
void World::unload() {
  releaseScene(*m);
  m->cancelPicmip = true;
  if (m->picmipJob.valid()) m->picmipJob.wait();
  if (m->c.dev) { NC_CK(vkDeviceWaitIdle(m->c.dev)); m->owned.release(m->c.dev); }
  m = std::make_unique<Impl>();
}
World::~World() {
  m->stopSceneGroups();
  m->cancelPicmip = true;
  if (m->picmipJob.valid()) m->picmipJob.wait();
}
const WorldStats& World::stats() const { return m->st; }
const double* World::mapBounds() const { return m->mapBounds; }
void World::viewInput(GpuExecutor::ViewInput& in, const QcSettings& s, int width, int height, double fovY) const {
  in.on = true; in.w = (uint16_t)std::min(width, 65535); in.h = (uint16_t)std::min(height, 65535); in.fovY = fovY;
  in.switches = (uint8_t)((s.fastSky ? 1 : 0) | (s.volumeFog ? 2 : 0) | (s.sortTranslucent ? 4 : 0) | (s.mirrors ? 8 : 0));
  in.nearZ = rc_camera_clips()[0]; in.farZ = rc_camera_clips()[1];
  for (int i = 0; i < 6; ++i) in.bounds[i] = m->mapFar > 0 ? m->mapBounds[i] : 0.0;   // (none: the core keeps the camera's far clip)
}
bool World::useFrameView(const gpu::FrameViewDesc* view, CameraIn& cam) {
  Impl& w = *m; logCoreState("camera and pass switches", view != nullptr, "CR_FRAME_VIEW", "the core sent no frame view");
  if (!view) return false;
  const gpu::FrameViewDesc& v = *view;
  memcpy(cam.proj, v.proj, sizeof v.proj); cam.nearZ = v.nearZ; cam.farZ = v.farZ; cam.fovY = v.fovY;
  w.view = v; w.viewStamp = w.frameStamp + 1;   // World::record increments frameStamp first
  if (!w.worldless && v.sorted != w.sorted) { w.sorted = v.sorted; rc_world_set_sorted(v.sorted); }   // (the runway has no map surfaces to sort)
  return true;
}

void World::prepareReplayEffects() { ResourceScope own(&m->owned); warmObjects(*m, true); }
void World::warmPipelines() { ResourceScope own(&m->owned); warmObjects(*m, false); }


bool World::spawn(double eye[3], double& yaw) const {
  const std::string& ents = m->entities; size_t p = 0;
  auto val = [](const std::string& b, const char* key, std::string& out) {
    const std::string k = std::string("\"") + key + "\""; size_t q = b.find(k); if (q == std::string::npos) return false; q = b.find('"', q + k.size()); if (q == std::string::npos) return false; const size_t e = b.find('"', q + 1); out = b.substr(q + 1, e - q - 1); return true;
  };
  while ((p = ents.find('{', p)) != std::string::npos) {
    const size_t e = ents.find('}', p); const std::string b = ents.substr(p, e - p); p = e; std::string cn, org, ang;
    if (!val(b, "classname", cn) || (cn != "info_player_start" && cn != "info_player_deathmatch") || !val(b, "origin", org)) continue;
    double x, y, z; sscanf(org.c_str(), "%lf %lf %lf", &x, &y, &z); eye[0] = x; eye[1] = z + 8; eye[2] = -y; yaw = val(b, "angle", ang) ? atof(ang.c_str()) : 0; return true;
  }
  return false;
}

static std::string mapBaseName(const std::string& rel) {
  const size_t slash = rel.find_last_of("/\\");
  const std::string name = rel.substr(slash == std::string::npos ? 0 : slash + 1);
  return name.substr(0, name.find_last_of('.'));
}

// The GPU state every pass needs, with or without a map: descriptor layouts and pool, the pass / light / draw blocks and their sets, the grey texel.
static void gpuBase(World::Impl& w, const Context& ctx) {
  // ---- descriptor layouts and pool: set 0 = pass + lights (per pass slot), set 1 = draw block (dynamic offset), set 2 = material (nc_scene.inl)
  VkDescriptorSetLayoutBinding b0[2] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr}, {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr}};
  VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; li.bindingCount = 2; li.pBindings = b0; NC_CK(vkCreateDescriptorSetLayout(ctx.dev, &li, nullptr, &w.set0Layout));
  VkDescriptorSetLayoutBinding b1 = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr}; li.bindingCount = 1; li.pBindings = &b1; NC_CK(vkCreateDescriptorSetLayout(ctx.dev, &li, nullptr, &w.set1Layout));
  VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * MAX_PASS_SLOTS}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}};
  VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; dpi.maxSets = MAX_PASS_SLOTS + 1; dpi.poolSizeCount = 2; dpi.pPoolSizes = ps; NC_CK(vkCreateDescriptorPool(ctx.dev, &dpi, nullptr, &w.pool));

  w.passBuf = makeBuf(ctx, (size_t)MAX_PASS_SLOTS * PASS_SLOT, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT); w.lightBuf = makeBuf(ctx, (size_t)MAX_PASS_SLOTS * LIGHT_SLOT, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
  memset(w.passBuf.ptr, 0, size_t(MAX_PASS_SLOTS) * PASS_SLOT);
  w.drawBuf = makeBuf(ctx, (size_t)2 * DRAW_CAP * DRAW_STRIDE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT); memset(w.lightBuf.ptr, 0, w.lightBuf.size);
  {
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; ai.descriptorPool = w.pool; ai.descriptorSetCount = 1;
    for (int i = 0; i < MAX_PASS_SLOTS; ++i) {
      ai.pSetLayouts = &w.set0Layout; NC_CK(vkAllocateDescriptorSets(ctx.dev, &ai, &w.set0[i]));
      VkDescriptorBufferInfo bi[2] = {{w.passBuf.buf, (VkDeviceSize)i * PASS_SLOT, PASS_SLOT}, {w.lightBuf.buf, (VkDeviceSize)i * LIGHT_SLOT, LIGHT_SLOT}}; VkWriteDescriptorSet wr[2] = {};
      for (int k = 0; k < 2; ++k) { wr[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[k].dstSet = w.set0[i]; wr[k].dstBinding = k; wr[k].descriptorCount = 1; wr[k].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; wr[k].pBufferInfo = &bi[k]; }
      vkUpdateDescriptorSets(ctx.dev, 2, wr, 0, nullptr);
    }
    ai.pSetLayouts = &w.set1Layout; NC_CK(vkAllocateDescriptorSets(ctx.dev, &ai, &w.set1));
    VkDescriptorBufferInfo bi = {w.drawBuf.buf, 0, 192}; VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; wr.dstSet = w.set1; wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; wr.pBufferInfo = &bi;
    vkUpdateDescriptorSets(ctx.dev, 1, &wr, 0, nullptr);
  }
  const uint8_t greyPx[4] = {128, 128, 128, 255}; w.grey = makeTexture(ctx, greyPx, 1, 1, false);
}

bool World::load(const Context& ctx, const FileSource& fsrc, const std::string& bspRel, const std::string& scriptsFile, const std::string& filesList, VkRenderPass screenPass, const std::string& fixesJson, std::vector<uint8_t>* retainedBsp, int* mapArchive) { ResourceScope own(&m->owned);
  Impl& w = *m; const auto t0 = std::chrono::steady_clock::now(); w.c = ctx; w.fs = &fsrc; w.rpScreen = screenPass;
  const auto prog = [&](const char* stage, double f) { if (onProgress) { ResourceScope hosts(nullptr); onProgress(stage, f); } };
  prog("geometry", 0.02);
  // QRAZY_TRACE_MAP_LOAD: split the geometry stage; each line is the time since the previous one.
  const bool trace = getenv("QRAZY_TRACE_MAP_LOAD") != nullptr;
  auto lapStart = t0;
  const auto lap = [&](const char* part) {
    if (!trace) return;
    const auto now = std::chrono::steady_clock::now();
    logf("map-load part=%s ms=%.1f", part, std::chrono::duration<double, std::milli>(now - lapStart).count());
    lapStart = now;
  };
  std::vector<uint8_t> bsp, scripts, files;
  int selectedArchive = -1;
  std::string actualBsp;
  if (!fsrc.read(bspRel, bsp, &selectedArchive, &actualBsp) || bsp.size() < 8 + 17 * 8) {
    logf("cannot read %s under %s", bspRel.c_str(), fsrc.root.c_str()); return false;
  }
  const uint32_t modelOff = rd32(bsp.data() + 8 + 7 * 8), modelLen = rd32(bsp.data() + 12 + 7 * 8);
  if (modelLen >= 40 && (size_t)modelOff + 40 <= bsp.size()) {
    float b[6]; memcpy(b, bsp.data() + modelOff, sizeof b);
    const double bounds[6] = {b[0], b[2], -b[4], b[3], b[5], -b[1]};
    memcpy(w.mapBounds, bounds, sizeof bounds);
    // Match map-view.js using BSP model 0, before any renderer-specific bounds changes.
    w.mapFar = 1.1 * std::hypot(bounds[3] - bounds[0], bounds[4] - bounds[1], bounds[5] - bounds[2]);
  }
  const std::string mapName = mapBaseName(actualBsp);
  std::vector<FileSource::ShaderSource> shaderSources;
  if (scriptsFile.empty()) {
    if (!fsrc.readShaderSources(selectedArchive, shaderSources)) {
      logf("could not read the map's shader scripts"); return false;
    }
    // Like the browser: only the entry names of the map's own pk3 (the one holding the BSP), never other packs or the filesystem.
    for (const std::string& name : fsrc.listArchiveEntries(selectedArchive)) {
      // The core's file index expects lowercase paths, like the browser's archive index.
      const std::string key = lower(name);
      files.insert(files.end(), key.begin(), key.end());
      files.push_back('\n');
    }
  }
  else {
    { FILE* f = fopen(scriptsFile.c_str(), "rb"); if (!f) { logf("cannot read %s", scriptsFile.c_str()); return false; } fseek(f, 0, SEEK_END); scripts.resize((size_t)ftell(f)); fseek(f, 0, SEEK_SET); if (fread(scripts.data(), 1, scripts.size(), f) != scripts.size()) {} fclose(f); }
    { FILE* f = fopen(filesList.c_str(), "rb"); if (!f) { logf("cannot read %s", filesList.c_str()); return false; } fseek(f, 0, SEEK_END); files.resize((size_t)ftell(f)); fseek(f, 0, SEEK_SET); if (fread(files.data(), 1, files.size(), f) != files.size()) {} fclose(f); }
  }
  lap("read");
  if (rc_version() != 4) { logf("render core version %d, this client needs 4", rc_version()); return false; }
  const unsigned lumpOff = rd32(&bsp[8]), lumpLen = rd32(&bsp[12]); w.entities.assign((const char*)&bsp[lumpOff], lumpLen);
  const std::vector<uint8_t> entBytes(w.entities.begin(), w.entities.end());
  {
    // Like the browser, settle which stage images exist before the core reads the scripts.
    std::set<std::string> used;
    const size_t at = rd32(&bsp[16]), len = rd32(&bsp[20]);
    for (size_t i = at; i + 72 <= at + len && i + 72 <= bsp.size(); i += 72) {
      const char* shaderName = (const char*)&bsp[i];
      used.insert(lower(std::string(shaderName, strnlen(shaderName, 64))));
    }
    for (auto& source : shaderSources) dropMissingStages(source.bytes, used, [&](const std::string& name) {
      const size_t dot = name.find_last_of('.'), slash = name.find_last_of('/');
      const bool ext = dot != std::string::npos && (slash == std::string::npos || dot > slash);
      return fsrc.exists(name) || w.texFileExists(ext ? name.substr(0, dot) : name);
    });
  }

  // ---- the core: map -> batches -> world scene in the Vulkan dialect. The core refuses a world with 10 or more fog volumes: retry with fewer.
  const std::vector<int> caps = getenv("QRAZY_NC_NOFOG") ? std::vector<int>{0} : std::vector<int>{8, 4, 2, 1, 0};   // QRAZY_NC_NOFOG: no map fog volumes (a diagnostic)
  for (int cap : caps) {
    rc_reset();
    RC(rc_bsp_load(putCore(bsp), (int)bsp.size()));
    if (scriptsFile.empty()) {
      for (const auto& source : shaderSources) {
        const char* text = reinterpret_cast<const char*>(putCore(source.bytes));
        RC(rc_map_shader_source(text, (int)source.bytes.size(), source.tier));
      }
    } else {
      RC(rc_parse_scripts(reinterpret_cast<const char*>(putCore(scripts)), (int)scripts.size()));
    }
    const char* fixes = reinterpret_cast<const char*>(putCore(fixesJson));
    const char* bspName = reinterpret_cast<const char*>(putCore(mapName));
    RC(rc_map_shader_fixes(fixes, (int)fixesJson.size(), bspName, (int)mapName.size()));
    RC(rc_tessellate());
    rc_set_physics_mode(3);   // stays set for the batching and the scene below
    const char* fl = (const char*)putCore(files); RC(rc_build_batches_auto(fl, (int)files.size(), w.mapFx ? 1 : 0, (const char*)putCore(entBytes), (int)entBytes.size())); RC(rc_merge_batches());
    w.readGraphicsLevel();
    RC(rc_world_set_vulkan(1));
    const int nf = rc_map_fog(cap);
    if (nf < 0) fatal("core could not build map fog for %s", mapName.c_str());
    RC(rc_world_set_fog(rc_out_ptr(), rc_out_len(), nf));
    const int prep = rc_world_scene_prepare(fl, (int)files.size(), w.mapFx ? 1 : 0, nullptr, 0); if (prep != 0 && cap > 0) { logf("world scene refused (%d) with %d fog volumes, retrying with fewer", prep, nf); continue; } RC(prep);
    logf("fog volumes: %d", nf); break;
  }
  rc_set_physics_visible(w.vql ? 2 : 1);   // rc_reset put PQL back
  rc_stage_prepare(); rc_mark();
  lap("core");
  prog("geometry", 0.1);
  gpuBase(w, ctx);
  lap("gpu-base");
  // ---- geometry: packed by the core straight into the GPU's buffers
  gpu::BulkResultDesc mesh, piece; const char* why = ""; bool packed = bulkPull(0, nullptr, 0, mesh, &why);
  if (packed) {
    w.vbuf = makeBuf(ctx, (size_t)mesh.bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT); w.ibuf = makeBuf(ctx, (size_t)mesh.a, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    packed = bulkPull(1, w.vbuf.ptr, mesh.bytes, piece, &why) && bulkPull(2, w.ibuf.ptr, mesh.a, piece, &why);
  }
  logCoreState("world mesh packing", packed, "CR_BULK_REQUEST/CR_BULK_RESULT", why); if (!packed) return false;
  w.st.batches = (int)mesh.b; logf("map: %d batches, %.1f MB of vertices, %.1f MB of indices", w.st.batches, (double)mesh.bytes / 1048576.0, (double)mesh.a / 1048576.0);
  TextureUploadBatch uploads(ctx);
  lap("buffers");
  textureTimes = {};
  if (!w.buildScene(uploads, prog)) return false;
  { const AddTime timer(textureTimes.upload); uploads.flush(); }
  if (trace) logf("map-load textures images=%d read_ms=%.1f decode_ms=%.1f picmip_ms=%.1f upload_ms=%.1f", textureTimes.images,
                  textureTimes.read, textureTimes.decode, textureTimes.picmip, textureTimes.upload);
  prog("objects", 0.95);
  if (!startObjects(w)) return false;
  if (retainedBsp) retainedBsp->swap(bsp);
  if (mapArchive) *mapArchive = selectedArchive;
  w.st.loadSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  logf("world ready in %.1f s: %d programs, %d pipelines, %d textures (%d missing)", w.st.loadSeconds, w.st.programs, w.st.pipelines, w.st.texturesLoaded, w.st.texturesMissing);
  return true;
}

bool World::loadObjectsOnly(const Context& ctx, const FileSource& fsrc, VkRenderPass screenPass) { ResourceScope own(&m->owned);
  Impl& w = *m; w.c = ctx; w.fs = &fsrc; w.rpScreen = screenPass; w.worldless = true;
  if (rc_version() != 4) { logf("render core version %d, this client needs 4", rc_version()); return false; }
  rc_reset(); rc_mark();
  gpuBase(w, ctx);
  if (!startRunway(w)) return false;
  logf("objects-only scene ready (no map)");
  return true;
}

int World::addBoard(const uint8_t* rgba, int w, int h, double z, double yCentre, double halfW, double halfH, double yaw) { ResourceScope own(&m->owned);
  ScObjectIn in = objectIn(SC_OBJ_BOARD); in.i[0] = w; in.i[1] = h; in.a[0] = addressOf(rgba); in.n[0] = (uint32_t)w * (uint32_t)h * 4; const double d[5] = {z, yCentre, halfW, halfH, yaw}; memcpy(in.d, d, sizeof d); return objectCall(*m, in);
}

void World::setLoadOptions(int picmip, bool mapFx) { ResourceScope own(&m->owned); m->wantedPicmip = m->picmip = std::clamp(picmip, 0, 10); m->mapFx = mapFx; }

void World::setPicmip(int level) { ResourceScope own(&m->owned);
  level = std::clamp(level, 0, 10);
  if (level == m->wantedPicmip) return;
  m->wantedPicmip = level;
  m->cancelPicmip = true;
}

static void sceneImagesChanged(World::Impl& w);
void World::refreshPicmip() { ResourceScope own(&m->owned);
  Impl& w = *m;
  if (w.scene) w.refreshScene();
  if (w.picmipJob.valid()) {
    if (w.picmipJob.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    try {
      w.picmipUploads = w.picmipJob.get();
    } catch (const std::exception& e) {
      if (!w.cancelPicmip) {
        logf("picmip %d refresh failed: %s", w.wantedPicmip, e.what());
        w.wantedPicmip = w.picmip;
      }
    }
  }
  if (!w.picmipUploads.empty()) {
    // A material prepared during the refresh can have added a texture at the old level.
    if (!w.cancelPicmip && w.refreshCacheSize == w.texCache.size()) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
      do {
        auto& pixels = w.picmipUploads[w.uploadedPicmip++];
        pixels.replacement = pixels.upload(w.c, w.linearTextures.count(pixels.name) != 0);
        std::vector<uint8_t>().swap(pixels.rgba);
      } while (w.uploadedPicmip < w.picmipUploads.size() && std::chrono::steady_clock::now() < deadline);
      if (w.uploadedPicmip < w.picmipUploads.size()) return;

      for (auto& pixels : w.picmipUploads) {
        Image& current = w.texCache.at({pixels.name, true});
        std::swap(current, pixels.replacement);
      }
      w.picmip = w.wantedPicmip;
      sceneImagesChanged(w);
      logf("picmip %d applied to %zu map textures", w.picmip, w.picmipUploads.size());
    }
    for (size_t i = 0; i < w.uploadedPicmip; ++i) {
      const Image& image = w.picmipUploads[i].replacement;
      vkDestroyImageView(w.c.dev, image.view, nullptr);
      vkDestroyImage(w.c.dev, image.img, nullptr);
      vkFreeMemory(w.c.dev, image.mem, nullptr);
    }
    w.uploadedPicmip = 0;
    w.picmipUploads.clear();
  }
  if (w.wantedPicmip == w.picmip) return;

  std::vector<TexturePixels> textures;
  for (const auto& [key, image] : w.texCache)
    if (key.second && image.img != w.grey.img) textures.push_back(TexturePixels{key.first});
  if (textures.empty()) {
    w.picmip = w.wantedPicmip;
    return;
  }
  w.refreshCacheSize = w.texCache.size();
  w.cancelPicmip = false;
  w.picmipJob = std::async(std::launch::async, [&cancel = w.cancelPicmip, fs = w.fs->snapshot(),
                                            level = w.wantedPicmip, textures = std::move(textures)]() mutable {
    for (auto& pixels : textures) {
      if (cancel) break;
      if (!pixels.load(fs, true, level)) throw std::runtime_error("could not reload " + pixels.name);
      // Picmip compacts the pixels in place. Keep only the resulting image while decoding the rest.
      const size_t size = static_cast<size_t>(pixels.size[0]) * pixels.size[1] * 4;
      if (size < pixels.rgba.size()) {
        std::vector<uint8_t> reduced(pixels.rgba.data(), pixels.rgba.data() + size);
        pixels.rgba.swap(reduced);
      }
    }
    return std::move(textures);
  });
}
void World::buildGhostPath(const double* rows, int n) { ResourceScope own(&m->owned);
  NC_CK(vkDeviceWaitIdle(m->c.dev)); ScObjectIn in = objectIn(SC_OBJ_PATH); in.a[0] = addressOf(rows); in.n[0] = (uint32_t)std::max(0, n); const int count = objectCall(*m, in); if (count > 0) logf("ghost path: %d segments", count);
}
void World::drawGhostPath(bool on, int k, double width, double opacity, const double rgb[3], double resW, double resH) { ResourceScope own(&m->owned);
  ScObjectIn in = objectIn(SC_OBJ_DRAW_PATH); in.i[0] = on; in.i[1] = k; const double d[7] = {width, opacity, rgb[0], rgb[1], rgb[2], resW, resH}; memcpy(in.d, d, sizeof d); objectCall(*m, in);
}
bool World::spray(const SprayIn& s) { ResourceScope own(&m->owned);
  if (!m->scene) return false; NC_CK(vkDeviceWaitIdle(m->c.dev));   // a reused slot's image and vertices go
  ScObjectIn in = objectIn(SC_OBJ_SPRAY); in.i[0] = s.id; in.i[1] = s.mover; in.i[2] = s.w; in.i[3] = s.h; put3(in.d, s.pos); put3(in.d + 3, s.normal); put3(in.d + 6, s.right); put3(in.d + 9, s.up); in.d[12] = s.size;
  in.a[0] = addressOf(s.rgba.data()); in.n[0] = (uint32_t)s.rgba.size(); in.a[1] = addressOf(s.verts.data()); in.n[1] = (uint32_t)s.verts.size(); return objectCall(*m, in) >= 0;
}
void World::removeSpray(int id) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_UNSPRAY); in.i[0] = id; objectCall(*m, in); }
void World::fxMark(int style, const double pos[3], const double normal[3], double radius, bool runway) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_MARK); in.i[0] = style; in.i[1] = runway; put3(in.d, pos); put3(in.d + 3, normal); in.d[6] = radius; objectCall(*m, in); }
void World::fxSparks(const double pos[3], const double normal[3]) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_SPARKS); put3(in.d, pos); put3(in.d + 3, normal); objectCall(*m, in); }
void World::fxBlast(int weapon, const double pos[3], double radius, const double* normal, bool ghost) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_BLAST); in.i[0] = weapon; in.i[1] = normal != nullptr; in.i[2] = ghost; put3(in.d, pos); put3(in.d + 3, normal); in.d[6] = radius; objectCall(*m, in); }
void World::fxProjectile(int id, int weapon, const double pos[3], const double vel[3], bool spawn) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_PROJECTILE); in.i[0] = id; in.i[1] = weapon; in.i[2] = spawn; put3(in.d, pos); put3(in.d + 3, vel); objectCall(*m, in); }
void World::fxProjectileEnd(int id) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_PROJECTILE_END); in.i[0] = id; objectCall(*m, in); }
void World::fxClearOwnProjectiles() { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_CLEAR_OWN); objectCall(*m, in); }
void World::clearReplayMarks() { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_CLEAR_MARKS); objectCall(*m, in); }
void World::fxBeam(const double from[3], const double to[3]) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_BEAM); put3(in.d, from); put3(in.d + 3, to); objectCall(*m, in); }
void World::fxHook(const double from[3], const double to[3], double time, bool attached, int slot) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_HOOK); in.i[0] = attached; in.i[1] = slot; put3(in.d, from); put3(in.d + 3, to); in.d[6] = time; objectCall(*m, in); }
void World::fxHookEnd(int slot) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_HOOK_END); in.i[0] = slot; objectCall(*m, in); }
void World::fxUpdate(double dt, const CameraIn& cam) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_FX_UPDATE); in.d[0] = dt; for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) in.d[1 + r * 3 + c] = cam.view[r * 4 + c]; objectCall(*m, in); }
void World::fxSetMarkTime(double seconds) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_MARK_TIME); in.d[0] = seconds; objectCall(*m, in); }

void World::updateShadows(const QcShadow* shadows, int count) { ScObjectIn in = objectIn(SC_OBJ_SHADOWS); in.a[0] = addressOf(shadows); in.n[0] = (uint32_t)std::clamp(count, 0, int(SHADOWS)); objectCall(*m, in); }

int World::addAvatarBody(const float rgb[3], int uniqueId) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_BODY); in.i[0] = uniqueId; for (int k = 0; k < 3; ++k) in.d[k] = rgb[k]; return objectCall(*m, in); }
int World::addAvatarGun(int weapon, int uniqueId) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_PEER_GUN); in.i[0] = weapon; in.i[1] = uniqueId; return objectCall(*m, in); }
int World::addAvatarAccessory(const float rgb[3], int uniqueId) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_ACCESSORY); in.i[0] = uniqueId; for (int k = 0; k < 3; ++k) in.d[k] = rgb[k]; return objectCall(*m, in); }
int World::addPlate(const uint8_t* rgba, int tw, int th) { ResourceScope own(&m->owned);
  ScObjectIn in = objectIn(SC_OBJ_PLATE); in.i[0] = tw; in.i[1] = th; in.a[0] = addressOf(rgba); in.n[0] = (uint32_t)tw * (uint32_t)th * 4; return objectCall(*m, in);
}
void World::setNodePose(int handle, const double pos[3], const double quat[4], const double scale[3], bool visible) { ResourceScope own(&m->owned);
  ScObjectIn in = objectIn(SC_OBJ_POSE, handle); in.i[0] = visible; put3(in.d, pos); memcpy(in.d + 3, quat, 4 * sizeof(double)); put3(in.d + 7, scale); objectCall(*m, in);
}
void World::updateAvatarPoses(const QcPeerNode* parts, const int* handles, int count) {
  if (count <= 0) return; ScObjectIn in = objectIn(SC_OBJ_AVATARS); in.a[0] = addressOf(parts); in.a[1] = addressOf(handles); in.n[0] = (uint32_t)count; objectCall(*m, in);
}
int World::addRaceFlag() { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_FLAG); return objectCall(*m, in); }
void World::setRaceFlag(int handle, const double pos[3], int kind, bool taken, bool expected, double markerScale) { ResourceScope own(&m->owned);
  ScObjectIn in = objectIn(SC_OBJ_SET_FLAG, handle); in.i[0] = kind; in.i[1] = expected; put3(in.d, pos); in.d[3] = markerScale; objectCall(*m, in);
}
World::Given World::give(const PageObject& object, const double feet[3], double yaw) { ResourceScope own(&m->owned);
  std::vector<ScFile> files; for (const auto& f : object.files) files.push_back({addressOf(f.bytes.data()), (uint32_t)f.bytes.size(), f.w, f.h, 0});
  ScObjectIn in = objectIn(SC_OBJ_GIVEN); in.i[0] = object.type; in.i[1] = (int32_t)std::min(object.numbers.size(), PageObject::NUMBERS); for (int k = 0; k < in.i[1]; ++k) in.d[k] = object.numbers[k];
  in.a[0] = addressOf(files.data()); in.n[0] = (uint32_t)files.size(); in.a[1] = addressOf(object.text.data()); in.n[1] = (uint32_t)object.text.size(); put3(in.d + 8, feet); in.d[11] = yaw;
  ScObject out; Given given; given.handle = gunCall(*m, in, &out);
  if (given.handle == SC_OBJ_NEEDS_IMAGE) { given.image = (int)out.value[0]; given.at = out.value[1]; given.bytes = out.value[2]; }
  else if (given.handle >= 0 && (out.flags & SC_OBJ_HOLD)) { given.weapon = (int)out.value[0]; given.own = out.value[1] == 0; }
  return given;
}

int World::addViewWeaponFile(const std::string& glbRel, int fitKind) { ResourceScope own(&m->owned);
  std::vector<uint8_t> bytes; if (!m->scene || !m->fs->read(glbRel, bytes)) return -1;
  ScObjectIn in = objectIn(SC_OBJ_GUN_FILE); in.i[0] = fitKind; in.a[0] = addressOf(bytes.data()); in.n[0] = (uint32_t)bytes.size(); return gunCall(*m, in);
}
bool World::viewGunAnimatesFire(int handle) const { return coreGunFires(*m, handle); }
void World::viewGunUpdate(int handle, double dt, bool attacking) { ResourceScope own(&m->owned); playClips(*m, handle, SC_CLIPS_UPDATE, dt, attacking); }
void World::resetViewGunAnimation(int handle) { ResourceScope own(&m->owned); playClips(*m, handle, SC_CLIPS_RESTART); }
void World::viewGunFired(int handle) { ResourceScope own(&m->owned); playClips(*m, handle, SC_CLIPS_FIRED); }
void World::viewGunEmptied(int handle) { ResourceScope own(&m->owned); playClips(*m, handle, SC_CLIPS_EMPTIED); }
int World::addViewWeapon(int kind) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_GUN); in.i[0] = kind; return objectCall(*m, in); }
void World::spinViewRotors(double dt, int weapon, bool firing, int attackHeld) { ResourceScope own(&m->owned);
  rc_gun_rotors(dt, weapon, firing ? 1 : 0, attackHeld);
  setViewRotors(rc_gun_rotor_angle(0), rc_gun_rotor_angle(1));
}

void World::setViewRotors(double machinegun, double gauntlet) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_ROTORS); in.d[0] = machinegun; in.d[1] = gauntlet; objectCall(*m, in); }
void World::hookOrigin(const CameraIn& cam, const double* gunPose, double out[3]) { ResourceScope own(&m->owned);
  double* b = rc_hook_origin_buffer(); invertRigid(cam.view, b);   // the camera's world matrix
  rc_hook_origin_rig(gunPose); for (int k = 0; k < 3; ++k) out[k] = b[32 + k];
}
void World::setViewGunLook(double drawGun) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_GUN_LOOK); in.d[0] = drawGun; objectCall(*m, in); }
void World::placeViewGun(int heldHandle, const double* p) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_GUN_PLACE, heldHandle); memcpy(in.d, p, 7 * sizeof(double)); objectCall(*m, in); }

int World::addCoreModel(int kind, double radius) { ResourceScope own(&m->owned);
  ScObjectIn in = objectIn(SC_OBJ_MODEL); in.i[0] = kind; in.d[0] = radius; ScObject out; const int h = objectCall(*m, in, &out); if (h >= 0 && kind == 16) memcpy(m->mapBounds, out.value, sizeof m->mapBounds); return h;
}

void World::setGunGlow(uint32_t mask, double time) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_GUN_GLOW); in.i[0] = (int32_t)mask; in.d[0] = time; objectCall(*m, in); }

void World::record(VkCommandBuffer cb, VkFramebuffer mainFb, int sw, int sh, const CameraIn& cam, double time, const uint8_t* poses, int nPoses, const std::function<void(VkCommandBuffer)>& overlay, int framebufferHeight) { ResourceScope own(&m->owned);
  Impl& w = *m; ++w.frameStamp; w.st.worldDraws = 0; w.st.objectDraws = 0;
  recordScene(w, cb, mainFb, sw, sh, cam, time, poses, nPoses, overlay, std::max(sh, framebufferHeight));
}

bool World::recordMinimap(VkCommandBuffer cb, int wPixels, int hPixels, const float box[4],
                          const QcMinimapOut& view, double playerY, double minY,
                          double time, const uint8_t* poses, int nPoses, VkQueryPool timestamps) { ResourceScope own(&m->owned);
  const int x = (int)std::lround(box[0]), y = (int)std::lround(box[1]);
  const int bw = (int)std::lround(box[2]), bh = (int)std::lround(box[3]);
  const int left = std::max(0, x), top = std::max(0, y);
  const int right = std::min(wPixels, x + bw), bottom = std::min(hPixels, y + bh);
  if (bw < 8 || bh < 8 || right <= left || bottom <= top) return false;

  Impl& w = *m; w.passSamples = VK_SAMPLE_COUNT_1_BIT;   // drawn with the HUD, in a single-sample pass
  const ScPass* pass = w.scene ? sceneMinimap(w, view, playerY, minY, time, poses, nPoses) : nullptr; if (!pass) return false;

  if (timestamps) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps, 2);
  VkRect2D scissor = {{left, top}, {(uint32_t)(right - left), (uint32_t)(bottom - top)}};
  VkClearAttachment clear[2] = {};
  clear[0].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  memcpy(clear[0].clearValue.color.float32, pass->clear, sizeof pass->clear);
  clear[1].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
  clear[1].clearValue.depthStencil = {1.f, 0};
  VkClearRect rect = {scissor, 0, 1};
  vkCmdClearAttachments(cb, 2, clear, 1, &rect);
  VkViewport viewport = {(float)x, (float)y, (float)bw, (float)bh, 0, 1};
  vkCmdSetViewport(cb, 0, 1, &viewport);
  vkCmdSetScissor(cb, 0, 1, &scissor);
  const float blend[4] = {};
  vkCmdSetBlendConstants(cb, blend);
  vkCmdSetDepthBias(cb, 0, 0, 0);
  recordSceneMinimap(w, cb, *pass);
  if (timestamps) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps, 3);
  return true;
}

// The !showtriggers overlay: the core makes its meshes and label images. Built hidden; nothing in it moves.
bool World::buildTriggerOverlay(const std::string& fixes, const std::string& name, bool vql, bool runway) { ResourceScope own(&m->owned);
  if (!m->scene) return false; NC_CK(vkDeviceWaitIdle(m->c.dev));   // the previous overlay's meshes and images go
  ScObjectIn in = objectIn(SC_OBJ_TRIGGERS); in.i[0] = vql; in.i[1] = runway; in.a[0] = addressOf(fixes.data()); in.n[0] = (uint32_t)fixes.size(); in.a[1] = addressOf(name.data()); in.n[1] = (uint32_t)name.size(); ScObject out;
  if (objectCall(*m, in, &out) < 0) return false; logf("trigger overlay: %d fill meshes, %d edge meshes", (int)out.value[0], (int)out.value[1]); return true;
}
void World::showTriggerOverlay(bool on) { ResourceScope own(&m->owned); ScObjectIn in = objectIn(SC_OBJ_SHOW_TRIGGERS); in.i[0] = on; objectCall(*m, in); }

// The core keeps what it made of a file: the bytes are only read when it asks for them.
int World::addPickup(uint32_t weapon, const std::string& glbRel, const char* icons, double size,
                     uint32_t marker, uint32_t glow, double radius, double stretch, int iconCell) { ResourceScope own(&m->owned);
  Impl& w = *m; ScObjectIn in = objectIn(SC_OBJ_PICKUP); in.i[0] = (int32_t)weapon; in.i[1] = (int32_t)marker; in.i[2] = (int32_t)glow; in.i[3] = iconCell; in.d[0] = size; in.d[1] = radius; in.d[2] = stretch;
  in.a[1] = addressOf(icons); in.n[1] = icons ? (uint32_t)strlen(icons) : 0; in.a[2] = addressOf(glbRel.data()); in.n[2] = (uint32_t)glbRel.size(); int h = objectCall(w, in);
  if (h == SC_OBJ_NEEDS_FILE) { std::vector<uint8_t> bytes; if (w.fs->read(glbRel, bytes) && !bytes.empty()) { in.a[0] = addressOf(bytes.data()); in.n[0] = (uint32_t)bytes.size(); } else { logf("model not found: %s", glbRel.c_str()); in.i[4] = 1; } h = objectCall(w, in); }
  return h;
}
void World::setObject(int handle, const double pos[3], double yaw, bool visible, double glowOffsetY) { ResourceScope own(&m->owned); placeObject(*m, handle, pos, yaw, visible, glowOffsetY); }

#include "nc_scene.inl"
}  // namespace nc
