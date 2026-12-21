#include "image_strength.h"
#define _USE_MATH_DEFINES
#include "nc_sha256.h"
#include "nc_world.h"
#include "nc_shader_stages.h"
#include "nc_shader.h"
#include "nc_json.h"
#include "nc_coreload.h"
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

// ---- the core's plan records. frame_plan.hpp is internal to the core build, so the layouts are repeated here and checked against rc_plan_sizeof() at load.
struct PlanIn { Camera main, view; double mainWorld[16]; double timeMs; int32_t mainCluster; uint32_t flags; uint32_t mainMask, mirrorMask, portalMask, viewMask; };
struct PlanPass { Camera camera; double textureMatrix[16]; double cullViewProj[16]; uint32_t kind; int32_t surface; uint32_t flags, layerMask; int32_t pvsCluster, skipInstance; uint32_t visOffset, targetSize; };
static_assert(sizeof(PlanIn) == 1040, "PlanIn"); static_assert(sizeof(PlanPass) == 728, "Pass");
enum { PI_VIEW = 1, PI_MIRRORS = 2 };
enum { PF_WORLD = 1, PF_CLEAR_COLOR = 2, PF_CLEAR_DEPTH = 4, PF_LINEAR_TARGET = 8, PF_APERTURE = 16 };
struct FrameEntry { uint32_t kind, index, phase, reserved; double depthKey; };
static_assert(sizeof(FrameEntry) == 24, "FrameEntry");
constexpr int FROM_CAMERA = -2;
constexpr uint32_t MINIMAP_LAYER = 8u;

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

// the projection (from the camera's clips), position and fov
static void finishCamera(CameraIn& c, const double eye[3], double aspect, double fovY) {
  const double nz = c.nearZ, fz = c.farZ, t = 1 / tan(fovY * M_PI / 360); M4 p = {}; p[0] = t / aspect; p[5] = t; p[10] = (fz + nz) / (nz - fz); p[11] = -1; p[14] = 2 * fz * nz / (nz - fz);
  memcpy(c.proj, p.data(), 128); memcpy(c.pos, eye, 24); c.fovY = fovY;
}

CameraIn makeCamera(const double eye[3], double yawDeg, double pitchDeg, double aspect, double fovY, double farZ) {
  const double yaw = yawDeg * M_PI / 180, pit = pitchDeg * M_PI / 180;
  const double f[3] = {cos(yaw) * cos(pit), sin(pit), -sin(yaw) * cos(pit)};
  double up0[3] = {0, 1, 0};
  double r[3] = {f[1] * up0[2] - f[2] * up0[1], f[2] * up0[0] - f[0] * up0[2], f[0] * up0[1] - f[1] * up0[0]}; const double rl = sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]); for (double& x : r) x /= rl;
  double u[3] = {r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]};
  CameraIn c; c.farZ = farZ; M4 v = ident();
  for (int i = 0; i < 3; ++i) { v[i * 4 + 0] = r[i]; v[i * 4 + 1] = u[i]; v[i * 4 + 2] = -f[i]; }
  v[12] = -(r[0] * eye[0] + r[1] * eye[1] + r[2] * eye[2]); v[13] = -(u[0] * eye[0] + u[1] * eye[1] + u[2] * eye[2]); v[14] = f[0] * eye[0] + f[1] * eye[1] + f[2] * eye[2];
  memcpy(c.view, v.data(), 128); finishCamera(c, eye, aspect, fovY); return c;
}
CameraIn makeCameraView(const double eye[3], const double quat[4], double aspect, double fovY, double farZ) {
  CameraIn c; if (rc_camera_view(eye, quat, c.view) != 0) fatal("rc_camera_view failed");
  c.nearZ = rc_camera_clips()[0]; c.farZ = farZ;
  finishCamera(c, eye, aspect, fovY); return c;
}

// the inverse of a rigid view matrix
static void invertRigid(const double v[16], double out[16]) {
  for (int c = 0; c < 3; ++c) for (int r = 0; r < 3; ++r) out[c * 4 + r] = v[r * 4 + c];
  for (int r = 0; r < 3; ++r) out[12 + r] = -(out[r] * v[12] + out[4 + r] * v[13] + out[8 + r] * v[14]);
  out[3] = out[7] = out[11] = 0; out[15] = 1;
}

// ---- programs
struct Attr { int loc; VkFormat format; uint32_t offset; };
// Optional emission passes reuse the original vertex and descriptor layouts.
struct Prog {
  // Non-owning shortcut into Impl::pipes, whose entries live for the whole world.
  struct { uint32_t key = 0, samples = 0; VkPipeline pipe = VK_NULL_HANDLE; } lastPipeline;
  VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE; VkDescriptorSetLayout set2 = VK_NULL_HANDLE; VkPipelineLayout layout = VK_NULL_HANDLE;
  std::vector<Attr> attrs; std::vector<UniformSlot> slots; uint32_t stageVec4 = 0; bool ok = false, blackMask = false; uint32_t stride = 56; const char* names = nullptr; std::vector<std::pair<std::string, int>> inputs;
};
struct MatGpu {
  VkDescriptorSet set = VK_NULL_HANDLE;
  uint32_t programId = NO_PROGRAM, stamp = 0;
  int surface = -1;
  uint32_t stageStart = 0, stageLength = 0;
  size_t matOff = 0, stageOff = 0;
  std::string diffuse;
  bool needsUpdate() const { return surface >= 0 || stageLength != 0; }
};
struct SurfaceTarget { Image color, depth; VkFramebuffer fb = VK_NULL_HANDLE; int size = 0; };
// The core already packed transforms into draw blocks and sorted the list.
struct SurfaceDraw {
  uint32_t materialId, bufferId, firstIndex, indexCount;
  SurfaceDraw() = default;
  explicit SurfaceDraw(const DrawItem& d)
      : materialId(d.materialId), bufferId(d.bufferId), firstIndex(d.firstIndex), indexCount(d.indexCount) {}
};
// Keep the Vulkan pipeline inputs and dynamic depth bias after the core reuses its frame list.
struct DrawState {
  uint32_t flags, cull, frontFace, topology, blendMode;
  uint32_t blendEq, blendEqAlpha, blendSrc, blendDst, blendSrcAlpha, blendDstAlpha;
  uint32_t depthFunc, colorMask, pipelineKey;
  double polygonFactor, polygonUnits;

  bool gunFade = false;
  uint32_t sampleKey(uint32_t samples) const { return samples | (gunFade ? 0x100u : 0u); }
  DrawState() = default;
  DrawState(const ObjectState& s)
      : flags(s.flags), cull(s.cull), frontFace(s.frontFace), topology(s.topology), blendMode(s.blendMode),
        blendEq(s.blendEq), blendEqAlpha(s.blendEqAlpha), blendSrc(s.blendSrc), blendDst(s.blendDst),
        blendSrcAlpha(s.blendSrcAlpha), blendDstAlpha(s.blendDstAlpha), depthFunc(s.depthFunc),
        colorMask(s.colorMask), pipelineKey(s.pipelineKey), polygonFactor(s.polygonFactor), polygonUnits(s.polygonUnits) {}
};
struct Grabbed { std::vector<FrameEntry> ent; std::vector<DrawState> states; std::vector<SurfaceDraw> draws; };

static const int MAX_PASS_SLOTS = 9, MINIMAP_SLOT = MAX_PASS_SLOTS - 1, GUN_SLOT = MINIMAP_SLOT - 1, PASS_SLOT = 16384, LIGHT_SLOT = 512, DRAW_STRIDE = 256, DRAW_CAP = 16384;

struct GunPass { Grabbed list; uint32_t drawBase = 0; bool on = false; };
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
    return makeTexture(c, rgba.data(), size[0], size[1], !lightmap, !lightmap && !getenv("QRAZY_NC_LINEARTEX"), __func__, batch);
  }
};

struct World::Impl {
  ResourceSet owned;   // every GPU object the world's calls created (unload)
  std::vector<PlanPass> passes;
  bool replayScratch = false;
  Grabbed lists[MAX_PASS_SLOTS], objectList;
  std::vector<const PlanPass*> portalPasses;
  GunPass gun;
  float gunOpacity = 1.f;

  Context c; const FileSource* fs = nullptr; VkRenderPass rpScreen = VK_NULL_HANDLE, rpTarget = VK_NULL_HANDLE; std::shared_ptr<void> fxp;   // the weapon effects (nc_world_fx.inl)
  WorldStats st; int picmip = 0; bool mapFx = true, volumeFog = true, fastSky = false; bool mirrors = true; bool worldless = false; bool vql = true; bool gunShown = false; int fogMode = 0; float fogColor[3] = {0, 0, 0}, fogDensity = 0, clearColor[3] = {0, 0, 0};   // worldless: no map, objects only (the runway)
  std::string entities;
  // core tables copied out of the first packet
  double mapBounds[6] = {-1000, 0, -1000, 1000, 200, 1000};
  double mapFar = 0;
  std::string blob; std::vector<Material> mats; std::vector<Stage> stages; std::vector<Prog> progs; std::vector<MatGpu> matGpu;
  struct Batch { int32_t vertexOffset; uint32_t firstIndex; int32_t lightmapPage; int32_t spriteOffset = -1; };
  std::vector<Batch> batches;
  std::vector<uint32_t> stageOffsets; bool stageOk = false;
  // rc_stage_prepare allocates this table before rc_mark, so the minimap's
  // rc_frame_begin resets scratch memory without invalidating the main view's values.
  const double* mainStages = nullptr;
  double mainStageTime = 0;
  const double* stagesForView(double time, bool minimap) {
    if (!stageOk || worldless) return nullptr;
    if (minimap && mainStages && mainStageTime == time) return mainStages;
    const double* values = rc_stage_frames(time);
    // A different-time minimap overwrites the same core table.
    mainStages = minimap ? nullptr : values;
    mainStageTime = time;
    return values;
  }
  // GPU
  Buf vbuf, ibuf, passBuf, lightBuf, drawBuf, matBuf; size_t matBump = 0;
  VkDescriptorSetLayout set0Layout = VK_NULL_HANDLE, set1Layout = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE; VkSampler samp = VK_NULL_HANDLE, sampClamp = VK_NULL_HANDLE, sampFlat = VK_NULL_HANDLE;   // sampFlat: repeat, linear, level 0 only (a record material with wrapS 10497: the trigger overlay labels)
  size_t passUsed[MAX_PASS_SLOTS] = {};
  VkDescriptorSet set0[MAX_PASS_SLOTS], set1 = VK_NULL_HANDLE;
  Image white, grey; std::vector<Image> lmPages; std::map<std::pair<std::string, bool>, Image> texCache; std::vector<SurfaceTarget> targets;
  struct CachedPipe { VkPipeline pipe; DrawState state; };
  std::map<std::tuple<uint32_t, uint32_t, uint32_t>, CachedPipe> pipes;   // program, state key, sample count
  VkRenderPass rpScene = VK_NULL_HANDLE; VkSampleCountFlagBits sceneSamples = VK_SAMPLE_COUNT_1_BIT, passSamples = VK_SAMPLE_COUNT_1_BIT;   // the screen pass's anti-aliasing; passSamples: of the pass being recorded
  uint32_t frameStamp = 0; int nSurfaces = 0; bool loggedObjects = false;
  struct Obj; std::unique_ptr<Obj> obj;
  int wantedPicmip = 0;
  size_t refreshCacheSize = 0;
  std::atomic<bool> cancelPicmip{false};
  std::future<std::vector<TexturePixels>> picmipJob;
  std::vector<TexturePixels> picmipUploads;
  size_t uploadedPicmip = 0;
  TexturePrefetch* prefetch = nullptr;   // set only while the map loads

  // The names writeMaterialDescriptors will ask for, in its order. One missed here only loads without the head start.
  std::vector<std::string> textureNames() const {
    std::vector<std::string> names;
    std::set<std::string> seen;
    const auto add = [&](const std::string& name) { std::string key = lower(name); if (!key.empty() && seen.insert(key).second) names.push_back(std::move(key)); };
    for (const Material& m : mats) {
      if (m.programId == NO_PROGRAM || m.programId >= progs.size() || (m.flags & MF_HIDDEN) || !progs[m.programId].ok) continue;
      for (const auto& u : progs[m.programId].slots) {
        if (u.block != BLK_SAMPLER) continue;
        if (u.source == US_DIFFUSE) add(diffuseNameOf(m));
        else if (u.source == US_LIGHTMAP && m.lightmapMode == LM_BAKED && m.bakedLightmapLen) add(blobStr(m.bakedLightmapOffset, m.bakedLightmapLen));
        else if (u.source == US_ENV_IMAGE && m.envLen) add(blobStr(m.envOffset, m.envLen));
        else if (u.source == US_SKY_FACE && m.diffuseLen) { static const char* faces[6] = {"_rt", "_bk", "_lf", "_ft", "_up", "_dn"}; add(blobStr(m.diffuseOffset, m.diffuseLen) + faces[u.arg % 6]); }
        else if (u.source == US_STAGE_FRAMES && u.arg < m.stageCount && m.firstStage + u.arg < stages.size()) {
          const Stage& s = stages[m.firstStage + u.arg];
          if (s.frameCount > 1) {
            size_t at = s.frameOffset;
            for (uint32_t f = 0; f < s.frameCount && at + 4 <= blob.size(); ++f) { uint32_t len; memcpy(&len, blob.data() + at, 4); at += 4; if (at + len > blob.size()) break; add(blobStr((uint32_t)at, len)); at += len; }
          } else if (s.imageLen) add(blobStr(s.imageOffset, s.imageLen));
        }
      }
    }
    return names;
  }

  struct Bloom;
  std::unique_ptr<Bloom> bloom;
  bool bloomFailed = false;
  void refreshBloom(int sw,int sh);
  void stopBloom();
  struct LiveRelief;
  std::unique_ptr<LiveRelief> live;
  const char* reliefNotice = nullptr;
  int wantRelief = 0;
  bool reliefFailed = false;
  void refreshRelief();
  void stopRelief();
  void requestRelief();
  const Image& texByName(const std::string& nameIn, bool mip = true, TextureUploadBatch* batch = nullptr) {   // mip: r_picmip applies (not to baked lightmaps)
    const auto key = std::make_pair(lower(nameIn), mip);
    auto it = texCache.find(key); if (it != texCache.end()) return it->second;
    TexturePixels pixels{key.first};
    if (pixels.load(*fs, mip, picmip, prefetch)) {
      if (activeRouteTrace) activeRouteTrace->add("map-texture", 1, "%s", key.first.c_str());
      ++st.texturesLoaded;
      return texCache[key] = pixels.upload(c, !mip || key.first.find("/lm_") != std::string::npos, batch);   // external lightmaps (maps/<map>/lm_NNNN) are linear light, also when a shader names them as a plain stage image
    }
    ++st.texturesMissing; if (st.texturesMissing <= 12) logf("missing texture: %s", key.first.c_str());
    return texCache[key] = grey;
  }
  std::string blobStr(uint32_t off, uint32_t len) const { return std::string(blob.data() + off, len); }
  bool texFileExists(const std::string& stem) const { for (const char* e : {".tga", ".jpg", ".jpeg", ".png"}) if (fs->exists(stem + e)) return true; return false; }
  std::string diffuseNameOf(const Material& m) const {
    std::string d = blobStr(m.diffuseOffset, m.diffuseLen); if (!d.empty() || m.stageCount != 0) return d;
    const std::string n = lower(blobStr(m.nameOffset, m.nameLen)); return texFileExists(n) ? n : d;
  }

  void buildProgram(Prog& P, const Program& p, const UniformSlot* slots, const uint8_t* b, int idx, bool isWorld = true);
  void prepareMaterial(uint32_t id, TextureUploadBatch* batch);
  void writeMaterialDescriptors(uint32_t id, TextureUploadBatch* batch = nullptr);
  void writeMaterialBlock(uint32_t id, const PlanPass* portalPass);
  void fillMaterial(uint32_t id, const double* stageFrames, const PlanPass* portalPass);
  VkPipeline lookupPipeline(uint32_t progId, const DrawState& s);
  VkPipeline pipelineFor(uint32_t progId, const DrawState& s) {
    auto& last = progs[progId].lastPipeline;
    const uint32_t key = uint32_t(s.pipelineKey), samples = s.sampleKey(passSamples);
    if (last.pipe && last.key == key && last.samples == samples) return last.pipe;
    last = {key, samples, lookupPipeline(progId, s)};
    return last.pipe;
  }
  void grab(Grabbed& list, bool packet, int drawBase);
  void createTargets();
};

static void putSlot(uint8_t* base, const UniformSlot& u, const double* v, int n) {
  uint8_t* d = base + u.offset;
  switch (u.type) {
    case UT_BOOL: *(uint32_t*)d = v[0] != 0; break;
    case UT_MAT3: for (int c = 0; c < 3; ++c) for (int r = 0; r < 3; ++r) ((float*)d)[c * 4 + r] = (float)v[c * 3 + r]; break;
    default: for (int i = 0; i < n && (uint32_t)(i * 4) < (u.size ? u.size : 4); ++i) ((float*)d)[i] = (float)v[i]; break;
  }
}

// The world's interleaved vertex (the batcher's 14 doubles narrowed to float): position 0, uv 12, uv1 20, normal 28, shaderVertexColor 40, stride 56.
static bool worldAttribute(const std::string& name, VkFormat& fmt, uint32_t& off) {
  if (name == "position") { fmt = VK_FORMAT_R32G32B32_SFLOAT; off = 0; } else if (name == "uv") { fmt = VK_FORMAT_R32G32_SFLOAT; off = 12; } else if (name == "uv1") { fmt = VK_FORMAT_R32G32_SFLOAT; off = 20; }
  else if (name == "normal") { fmt = VK_FORMAT_R32G32B32_SFLOAT; off = 28; } else if (name == "shaderVertexColor") { fmt = VK_FORMAT_R32G32B32A32_SFLOAT; off = 40; }
  else if (name == "shaderCenter") { fmt = VK_FORMAT_R32G32B32_SFLOAT; off = 56; }
  else if (name == "shaderAxis") { fmt = VK_FORMAT_R32G32B32_SFLOAT; off = 68; }
  else if (name == "shaderCorner") { fmt = VK_FORMAT_R32G32_SFLOAT; off = 80; }
  else return false;
  return true;
}

void World::Impl::buildProgram(Prog& P, const Program& p, const UniformSlot* slots, const uint8_t* b, int idx, bool isWorld) {
  P.names = (const char*)b;
  const std::string vs((const char*)b + p.vertexOffset, p.vertexLen), fs_((const char*)b + p.fragmentOffset, p.fragmentLen);
  std::vector<uint32_t> sv, sf; std::string log;
  if (const char* dd = getenv("QRAZY_NC_DUMPGLSL")) { for (int k = 0; k < 2; ++k) { FILE* f = fopen((std::string(dd) + "/prog" + std::to_string(idx) + (k ? ".frag" : ".vert")).c_str(), "wb"); if (f) { const std::string& t = k ? fs_ : vs; fwrite(t.data(), 1, t.size(), f); fclose(f); } } }   // diagnostic: the core's GLSL of every program
  if (!compileGlsl(ShaderStage::Vertex, vs, sv, log)) { logf("program %d vertex shader failed:\n%s", idx, log.c_str()); return; }
  if (!compileGlsl(ShaderStage::Fragment, fs_, sf, log)) { logf("program %d fragment shader failed:\n%s", idx, log.c_str()); return; }
  VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; ci.codeSize = sv.size() * 4; ci.pCode = sv.data(); NC_CK(vkCreateShaderModule(c.dev, &ci, nullptr, &P.vs));
  ci.codeSize = sf.size() * 4; ci.pCode = sf.data(); NC_CK(vkCreateShaderModule(c.dev, &ci, nullptr, &P.fs));
  // vertex inputs: the location of an input = the sum of the locations of the lower set bits of the program's attribute mask, in the core's table order (NATIVE-CLIENT.md 8.2)
  int loc = 0; uint32_t floats = 0;
  for (int i = 0, n = rc_vulkan_attribute_count(); i < n; ++i) {
    if (!(p.attributes & (uint32_t)rc_vulkan_attribute(i, 0))) continue;
    const std::string nm = rc_vulkan_attribute_name(i);
    if (isWorld) {
      VkFormat f; uint32_t o;
      if (!worldAttribute(nm, f, o)) { logf("program %d reads vertex input '%s', which the world path has no data for", idx, nm.c_str()); return; }
      if (o >= 56) P.stride = 88;
      P.attrs.push_back({loc, f, o});
    } else {   // an object program: its inputs interleaved as floats in the core's table order; a mat4 (instancing) is not supported yet
      int nf = rc_vulkan_attribute(i, 1); if (nm == "color" && (p.flags & 32u)) nf = 4;
      if (rc_vulkan_attribute(i, 2) != 1) { logf("object program %d reads '%s' (%d locations): not supported yet", idx, nm.c_str(), rc_vulkan_attribute(i, 2)); return; }
      const VkFormat f = nf == 1 ? VK_FORMAT_R32_SFLOAT : nf == 2 ? VK_FORMAT_R32G32_SFLOAT : nf == 3 ? VK_FORMAT_R32G32B32_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT;
      P.attrs.push_back({loc, f, floats * 4}); P.inputs.push_back({nm, nf}); floats += (uint32_t)nf;
    }
    loc += rc_vulkan_attribute(i, 2);
  }
  if (!isWorld) P.stride = floats * 4;
  P.stageVec4 = p.stageDataVec4; std::vector<std::pair<uint32_t, uint32_t>> samplers;
  for (uint32_t k = 0; k < p.uniformCount; ++k) { const UniformSlot& u = slots[p.uniformFirst + k]; P.slots.push_back(u); if (u.block == BLK_SAMPLER) samplers.push_back({u.binding, u.count ? u.count : 1}); }
  std::vector<VkDescriptorSetLayoutBinding> bs; for (uint32_t k = 0; k < 2; ++k) bs.push_back({k, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr});
  for (auto& s : samplers) bs.push_back({s.first, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, s.second, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr});
  VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; li.bindingCount = (uint32_t)bs.size(); li.pBindings = bs.data(); NC_CK(vkCreateDescriptorSetLayout(c.dev, &li, nullptr, &P.set2));
  VkDescriptorSetLayout sets[3] = {set0Layout, set1Layout, P.set2}; VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; pl.setLayoutCount = 3; pl.pSetLayouts = sets;
  NC_CK(vkCreatePipelineLayout(c.dev, &pl, nullptr, &P.layout)); P.ok = true;
}

void World::Impl::prepareMaterial(uint32_t id, TextureUploadBatch* batch) {
  MatGpu& g = matGpu[id]; const Material& m = mats[id]; if (m.programId == NO_PROGRAM || !progs[m.programId].ok) return; const Prog& P = progs[m.programId];
  g.programId = m.programId;
  g.diffuse = diffuseNameOf(m);
  { const std::string nm = lower(blobStr(m.nameOffset, m.nameLen));   // diagnostic: stages of the licht shaders (white-plane bug on qsnrun)
    if (nm.find("licht") != std::string::npos) {
      logf("diag material %s: stageCount %u lightmapMode %u diffuse '%s' alphaTestRef %.2f", nm.c_str(), (unsigned)m.stageCount, (unsigned)m.lightmapMode, g.diffuse.c_str(), (double)m.alphaTestRef);
      for (uint32_t k = 0; k < m.stageCount && m.firstStage + k < stages.size(); ++k) { const Stage& s = stages[m.firstStage + k];
        logf("diag   stage %u: image '%s' frameCount %u flags 0x%x alphaFunc %u tcGen %u", (unsigned)k, s.imageLen ? blobStr(s.imageOffset, s.imageLen).c_str() : "", (unsigned)s.frameCount, (unsigned)s.flags, (unsigned)s.alphaFunc, (unsigned)s.tcGen); } } }
  const size_t stageBytes = ((std::max<size_t>(P.stageVec4 * 16, 16) + 255) / 256) * 256;
  g.matOff = matBump; matBump += 512; g.stageOff = matBump; matBump += stageBytes; if (matBump > matBuf.size) fatal("material buffer full (%zu of %zu)", matBump, matBuf.size);
  // Stage layout is fixed for this map. Clear padding once, then overwrite just the live floats.
  memset(matBuf.ptr + g.stageOff, 0, std::max<size_t>(P.stageVec4 * 16, 16));
  if (P.stageVec4 && stageOk && m.stageCount && size_t(m.firstStage) + m.stageCount < stageOffsets.size()) {
    g.stageStart = stageOffsets[m.firstStage];
    const uint32_t end = stageOffsets[m.firstStage + m.stageCount];
    if (end > g.stageStart) g.stageLength = std::min(end - g.stageStart, P.stageVec4 * 4u);
  }
  VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; ai.descriptorPool = pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &P.set2; NC_CK(vkAllocateDescriptorSets(c.dev, &ai, &g.set));
  // Only portals have a camera-dependent matrix. Other material values
  // stay fixed for the lifetime of this allocation, including picmip changes.
  if (g.surface < 0) writeMaterialBlock(id, nullptr);
  writeMaterialDescriptors(id, batch);
}

void World::Impl::writeMaterialDescriptors(uint32_t id, TextureUploadBatch* batch) {
  const MatGpu& g = matGpu[id]; const Material& m = mats[id]; const Prog& P = progs[m.programId];
  std::vector<VkWriteDescriptorSet> ws; VkDescriptorBufferInfo bi[2] = {{matBuf.buf, g.matOff, 512}, {matBuf.buf, g.stageOff, std::max<size_t>(P.stageVec4 * 16, 16)}}; std::vector<std::vector<VkDescriptorImageInfo>> ii; ii.reserve(P.slots.size() + 1);
  for (uint32_t b = 0; b < 2; ++b) { VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; w.dstSet = g.set; w.dstBinding = b; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; w.pBufferInfo = &bi[b]; ws.push_back(w); }
  for (auto& u : P.slots) {
    if (u.block != BLK_SAMPLER) continue;
    const Image* img = &white; VkSampler smp = samp; std::vector<const Image*> frames;
    if (u.source == US_LIGHTMAP || u.source == US_SKY_FACE) smp = sampClamp;
    switch (u.source) {
      case US_DIFFUSE:
        if (!g.diffuse.empty()) img = &texByName(g.diffuse, true, batch);
        break;
      case US_LIGHTMAP:
        if (getenv("QRAZY_NC_NOLM")) break;   // diagnostic: every lightmap is white
        if (m.lightmapMode == LM_PAGE) { const int page = batches[id].lightmapPage; if (page >= 0 && page < (int)lmPages.size()) img = &lmPages[page]; }
        else if (m.lightmapMode == LM_BAKED && m.bakedLightmapLen) img = &texByName(blobStr(m.bakedLightmapOffset, m.bakedLightmapLen), false, batch);
        break;
      case US_STAGE_FRAMES: {
        const uint32_t si = m.firstStage + u.arg; if (u.arg >= m.stageCount || si >= stages.size()) break; const Stage& s = stages[si];
        if (s.flags & SF_CLAMP) smp = sampClamp;
        if (s.frameCount > 1) {   // animmap: frameCount names of (uint32 length, bytes); the shader picks the frame from the stage table
          size_t at = s.frameOffset;
          for (uint32_t f = 0; f < s.frameCount && at + 4 <= blob.size(); ++f) { uint32_t len; memcpy(&len, blob.data() + at, 4); at += 4; if (at + len > blob.size()) break; frames.push_back(&texByName(blobStr((uint32_t)at, len), true, batch)); at += len; }
        } else if (s.imageLen) img = &texByName(blobStr(s.imageOffset, s.imageLen), true, batch);
        break; }
      case US_PORTAL_TARGET: if (g.surface >= 0 && g.surface < (int)targets.size()) img = &targets[g.surface].color; smp = sampClamp; break;
      case US_ENV_IMAGE: if (m.envLen) img = &texByName(blobStr(m.envOffset, m.envLen), true, batch); break;
      case US_SKY_FACE: { static const char* fx[6] = {"_rt", "_bk", "_lf", "_ft", "_up", "_dn"}; if (m.diffuseLen) img = &texByName(blobStr(m.diffuseOffset, m.diffuseLen) + fx[u.arg % 6], true, batch); break; }
      default: img = &grey; break;
    }
    ii.emplace_back(); for (uint32_t k = 0; k < (u.count ? u.count : 1); ++k) { const Image* im = frames.empty() ? img : frames[std::min<size_t>(k, frames.size() - 1)]; ii.back().push_back({smp, im->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}); }
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; w.dstSet = g.set; w.dstBinding = u.binding; w.descriptorCount = u.count ? u.count : 1; w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = ii.back().data(); ws.push_back(w);
  }
  vkUpdateDescriptorSets(c.dev, (uint32_t)ws.size(), ws.data(), 0, nullptr);
}

void World::Impl::writeMaterialBlock(uint32_t id, const PlanPass* portalPass) {
  MatGpu& g = matGpu[id]; const Material& m = mats[id]; const Prog& P = progs[m.programId];
  uint8_t* mb = matBuf.ptr + g.matOff; memset(mb, 0, 512);
  for (auto& u : P.slots) {
    if (u.block != BLK_MATERIAL) continue; double v[4] = {0, 0, 0, 0}; int n = 1;
    switch (u.source) {
      case US_LIGHTMAP_SCALE: case US_LIGHTMAP_INTENSITY: v[0] = m.lightmapScale; break;
      case US_ALPHA_REF: v[0] = m.alphaTestRef; break;
      case US_ENV_SCALE: v[0] = m.envScale[0]; v[1] = m.envScale[1]; n = 2; break;
      case US_PORTAL_MATRIX: if (portalPass) {   // the core's texture matrix is in the browser's convention (v = 0 at the bottom of the target); the vertex wrapper flips y in every pass, targets included, so the target's row 0 is the top of the view: sample with v' = 1 - v, i.e. row 1 := row 3 - row 1 (column-major)
        double tm[16]; memcpy(tm, portalPass->textureMatrix, sizeof tm); for (int c = 0; c < 4; ++c) tm[c * 4 + 1] = portalPass->textureMatrix[c * 4 + 3] - portalPass->textureMatrix[c * 4 + 1];
        putSlot(mb, u, tm, 16); } continue;
      case US_HAS_DIFFUSE: v[0] = !g.diffuse.empty(); break;
      case US_HAS_LIGHTMAP: v[0] = m.lightmapMode != LM_NONE; break;
      case US_SKY_HAS_BOX: v[0] = (m.flags & MF_SKY_BOX) != 0; break;
      default: continue;
    }
    putSlot(mb, u, v, n);
  }
}

void World::Impl::fillMaterial(uint32_t id, const double* stageFrames, const PlanPass* portalPass) {
  const MatGpu& g = matGpu[id];
  // Rewrite even when the portal is absent to clear its previous matrix.
  if (g.surface >= 0) writeMaterialBlock(id, portalPass);
  if (stageFrames && g.stageLength) {
    const double* src = stageFrames + g.stageStart;
    float* dst = reinterpret_cast<float*>(matBuf.ptr + g.stageOff);
    for (uint32_t i = 0; i < g.stageLength; ++i) dst[i] = float(src[i]);
  }
}

VkPipeline World::Impl::lookupPipeline(uint32_t progId, const DrawState& s) {
  const auto key = std::make_tuple(progId, (uint32_t)s.pipelineKey, s.sampleKey(passSamples)); auto it = pipes.find(key); if (it != pipes.end()) return it->second.pipe;
  const Prog& P = progs[progId];
  if (getenv("QRAZY_NC_DUMPGLSL")) logf("pipeline: program %u flags 0x%x blendMode %u blend %s src %u dst %u eq %u | alpha src %u dst %u | depth test %d write %d func %u | cull %u mask 0x%x", progId, (unsigned)s.flags, s.blendMode, (s.flags & rc::os::OS_BLEND_ENABLED) ? "on" : "off", s.blendSrc, s.blendDst, s.blendEq, s.blendSrcAlpha, s.blendDstAlpha, (s.flags & rc::os::OS_DEPTH_TEST) != 0, (s.flags & rc::os::OS_DEPTH_WRITE) != 0, s.depthFunc, s.cull, s.colorMask);
  VkPipelineShaderStageCreateInfo st2[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
  st2[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st2[0].module = P.vs; st2[0].pName = "main"; st2[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st2[1].module = P.fs; st2[1].pName = "main";
  VkVertexInputBindingDescription vb = {0, P.stride, VK_VERTEX_INPUT_RATE_VERTEX}; std::vector<VkVertexInputAttributeDescription> va; for (auto& a : P.attrs) va.push_back({(uint32_t)a.loc, 0, a.format, a.offset});
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO}; vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &vb; vi.vertexAttributeDescriptionCount = (uint32_t)va.size(); vi.pVertexAttributeDescriptions = va.data();
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = s.topology == 0 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : s.topology == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
  VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1;
  static const bool noCull = getenv("QRAZY_NC_NOCULL") != nullptr;   // diagnostic: draw both faces everywhere
  rs.cullMode = (noCull || s.cull == 2) ? VK_CULL_MODE_NONE : s.cull == 1 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
  // Verified on a real GPU with hangtime-df: frontFace 0 is COUNTER_CLOCKWISE (NATIVE-CLIENT.md section 7). Section 8.7 says CLOCKWISE; with that most world faces are culled. QRAZY_NC_CW selects it, for diagnosis.
  static const bool cw = getenv("QRAZY_NC_CW") != nullptr;
  rs.frontFace = (s.frontFace == 0) == cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;   // NATIVE-CLIENT.md 8.7: the vertex wrapper flips y, so the packet's winding is clockwise on screen
  rs.depthBiasEnable = (s.flags & rc::os::OS_POLYGON_OFFSET) != 0;
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = passSamples;
  VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO}; ds.depthTestEnable = (s.flags & rc::os::OS_DEPTH_TEST) != 0; ds.depthWriteEnable = (s.flags & rc::os::OS_DEPTH_WRITE) != 0; ds.depthCompareOp = (VkCompareOp)s.depthFunc;
  VkPipelineColorBlendAttachmentState ba = {}; ba.blendEnable = (s.flags & rc::os::OS_BLEND_ENABLED) != 0; ba.srcColorBlendFactor = (VkBlendFactor)s.blendSrc; ba.dstColorBlendFactor = (VkBlendFactor)s.blendDst; ba.colorBlendOp = (VkBlendOp)s.blendEq;
  ba.srcAlphaBlendFactor = (VkBlendFactor)s.blendSrcAlpha; ba.dstAlphaBlendFactor = (VkBlendFactor)s.blendDstAlpha; ba.alphaBlendOp = (VkBlendOp)s.blendEqAlpha; ba.colorWriteMask = s.colorMask;
  if (P.blackMask) {
    ba = {};
    ba.colorWriteMask = 15;
    ba.blendEnable = VK_TRUE;  // ZERO + ZERO preserves depth and alpha tests, writes black.
  }
  if (s.gunFade) {
    ba.blendEnable = VK_TRUE;
    ba.colorBlendOp = ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
    ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
  }
  VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = 1; cb.pAttachments = &ba;
  VkDynamicState dyn[4] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS}; VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dy.dynamicStateCount = 4; dy.pDynamicStates = dyn;
  VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}; gi.stageCount = 2; gi.pStages = st2; gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs;
  gi.pMultisampleState = &ms; gi.pDepthStencilState = &ds; gi.pColorBlendState = &cb; gi.pDynamicState = &dy; gi.layout = P.layout; gi.renderPass = passSamples == VK_SAMPLE_COUNT_1_BIT ? rpScreen : rpScene;
  VkPipeline pipe; NC_CK(vkCreateGraphicsPipelines(c.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &pipe)); ++st.pipelines;
  if (activeRouteTrace) activeRouteTrace->add("world-pipeline", 1,
    "program=%u key=%u samples=%u flags=%u blendMode=%u src=%u dst=%u depthFunc=%u",
    progId, (unsigned)s.pipelineKey, (unsigned)passSamples, (unsigned)s.flags,
    (unsigned)s.blendMode, (unsigned)s.blendSrc, (unsigned)s.blendDst, (unsigned)s.depthFunc);
  pipes.emplace(key, CachedPipe{pipe, s}); return pipe;
}

void World::setSceneSamples(VkRenderPass scenePass, VkSampleCountFlagBits samples) { ResourceScope own(&m->owned);
  Impl& w = *m;
  if (samples == w.sceneSamples) { if (samples != VK_SAMPLE_COUNT_1_BIT) w.rpScene = scenePass; return; }   // the AO variant of the pass is compatible
  std::vector<std::pair<uint32_t, DrawState>> used;
  for (const auto& p : w.pipes) if (std::get<2>(p.first) == (uint32_t)w.sceneSamples) used.push_back({std::get<0>(p.first), p.second.state});
  w.rpScene = scenePass; w.sceneSamples = w.passSamples = samples;
  for (const auto& u : used) w.pipelineFor(u.first, u.second);   // now, not one at a time as they come into view
  w.passSamples = VK_SAMPLE_COUNT_1_BIT;
}

// The core's lists are overwritten by the next pass: keep a copy of this pass's.
void World::Impl::grab(Grabbed& L, bool packet, int drawBase) {
  int n = rc_frame_entry_count();
  if (n > DRAW_CAP - drawBase) { logf("draw block buffer full"); n = DRAW_CAP - drawBase; }
  if (!replayScratch) {
    // Leave room for changes in visibility without reserving the maximum for every portal.
    const auto grow = [](auto& v, size_t count) {
      if (count > v.capacity()) v.reserve(std::min(size_t(DRAW_CAP), std::max(count, v.capacity() * 2)));
    };
    grow(L.ent, n);
    grow(L.states, n);
    if (packet) grow(L.draws, n);
  }
  const FrameEntry* e = (const FrameEntry*)rc_frame_entries(); L.ent.assign(e, e + n);
  const uint8_t* b = rc_frame_draw_blocks();
  // Copy directly into this pass's final slots before the next core call reuses the blocks.
  for (int k = 0; k < n; ++k)
    memcpy(drawBuf.ptr + size_t(drawBase + k) * DRAW_STRIDE, b + size_t(k) * 192, 192);
  const ObjectState* s = (const ObjectState*)rc_frame_states();
  // Size known-length lists once so the copy loops need no per-entry capacity checks.
  L.states.resize(n);
  for (int k = 0; k < n; ++k) L.states[k] = DrawState(s[k]);
  if (packet) {
    const auto* bytes = rc_packet_ptr();
    const auto& section = reinterpret_cast<const Header*>(bytes)->sec[SEC_DRAWS];
    const auto* items = reinterpret_cast<const DrawItem*>(bytes + section.offset);
    if (!replayScratch && section.count <= L.ent.size()) {
      L.draws.resize(section.count);
      for (uint32_t i = 0; i < section.count; ++i) L.draws[i] = SurfaceDraw(items[i]);
    } else {
      L.draws.clear();
      // The core's packet grows and shrinks with visibility. Retain the draws
      // referenced by the bounded frame list rather than copying the whole table.
      for (auto& entry : L.ent) if (entry.kind == 0) {
        const auto index = uint32_t(L.draws.size());
        L.draws.emplace_back(items[entry.index]);
        entry.index = index;
      }
    }
  }
}

// Slots start zeroed. Clear only bytes left behind by a longer previous block.
// Client overrides through volumeFogOn can extend beyond a short core block.
static uint8_t* writePass(World::Impl& w, int index, const uint8_t* camera) {
  const int bytes = rc_pass_block(camera);
  const size_t size = bytes > 0 && bytes <= PASS_SLOT ? size_t(bytes) : 0;
  uint8_t* slot = w.passBuf.ptr + size_t(index) * PASS_SLOT;
  if (size) memcpy(slot, rc_pass_block_ptr(), size);
  size_t& used = w.passUsed[index];
  if (size < used) memset(slot + size, 0, used - size);
  used = std::max(size, 224 + sizeof(float));
  return slot;
}

static void passSwitches(const World::Impl& w, uint8_t* slot) {   // the PassBlock's "fast" (r_fastSky, offset 192) and "volumeFogOn" (r_volumeFog, 224; the core set it to 1 where the map has fog)
  *(float*)(slot + 192) = w.fastSky ? 1.f : 0.f; if (!w.volumeFog) *(float*)(slot + 224) = 0.f;
}

// QRAZY_TRACE_MAP_LOAD: logs how long its scope took.
namespace {
struct LoadTimer {
  const char* part;
  const std::string& name;
  const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  LoadTimer(const char* p, const std::string& n) : part(p), name(n) {}
  ~LoadTimer() {
    static const bool on = getenv("QRAZY_TRACE_MAP_LOAD") != nullptr;
    if (on) logf("map-load model=%s ms=%.1f name=%s", part, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), name.c_str());
  }
};
}
#include "nc_world_objects.inl"
#include "nc_world_fx.inl"
#include "nc_post.inl"

#include "nc_bloom.inl"
#include "nc_relief.inl"
bool World::highGraphics() const { return m->wantRelief == 3; }
World::World() : m(new Impl()) {}
void World::setPhysics(bool vql) {
  m->vql = vql;
  if (!m->entities.empty()) setRenderPhysicsVisible(vql);   // a loaded map: shown from the next frame
}
bool World::physicsMatters() const {   // an entity with a non-zero notcpm / notvq3: PQL and VQL draw different worlds
  const std::string& e = m->entities;
  for (const char* key : {"\"notcpm\"", "\"notvq3\""})
    for (size_t p = e.find(key); p != std::string::npos; p = e.find(key, p + 1)) {
      const size_t value = e.find('"', p + strlen(key));
      if (value != std::string::npos && atoi(e.c_str() + value + 1) != 0) return true;
    }
  return false;
}
void World::unload() {
  m->stopBloom();
  m->stopRelief();
  m->cancelPicmip = true;
  if (m->picmipJob.valid()) m->picmipJob.wait();
  if (m->c.dev) { NC_CK(vkDeviceWaitIdle(m->c.dev)); m->owned.release(m->c.dev); }
  m = std::make_unique<Impl>();
}
World::~World() {
  m->stopBloom();
  m->stopRelief();
  m->cancelPicmip = true;
  if (m->picmipJob.valid()) m->picmipJob.wait();
}
const WorldStats& World::stats() const { return m->st; }
const double* World::mapBounds() const { return m->mapBounds; }
double World::farPlane() const { return std::max(rc_camera_clips()[1], m->mapFar); }

void World::prepareReplayEffects() {
  ResourceScope own(&m->owned);
  auto& world = *m;
  auto& effects = fxOf(world);
  world.replayScratch = true;
  world.passes.reserve(MAX_PASS_SLOTS);
  world.portalPasses.reserve(size_t(std::max(1, world.nSurfaces)));
  const auto reserve = [](Grabbed& list, bool worldDraws = false) {
    list.ent.reserve(DRAW_CAP);
    list.states.reserve(DRAW_CAP);
    if (worldDraws) list.draws.reserve(DRAW_CAP);
  };
  if (world.worldless) reserve(world.objectList);
  else {
    for (auto& list : world.lists) reserve(list, true);
  }
  reserve(world.gun.list);
  effects.projs.reserve(QC_RP_SHOTS);
  const double origin[3]{}, direction[3]{0, 0, 1};
  for (int weapon : {4, 5, 8, 9}) {
    effects.freeProj[weapon].reserve(QC_RP_SHOTS);
    for (int id = 0; id < QC_RP_SHOTS; ++id)
      fxProjectileImpl(world, id, weapon, origin, direction, true);
    for (int id = 0; id < QC_RP_SHOTS; ++id) fxProjectileEndImpl(world, id);
  }
  // warmPipelines builds the reusable mark, blast, cable and beam slots.
  warmPipelines();
  effects.replayPools = true;
}

void World::warmPipelines() { ResourceScope own(&m->owned);
  Impl& w = *m; w.passSamples = VK_SAMPLE_COUNT_1_BIT;   // the minimap's
  if (w.obj) {
    prepareWeaponEffects(w);
  }
  WarmLap lap{w};
  if (w.obj) {
    const int32_t* materials = (const int32_t*)rc_scene_array(A_MATERIAL);
    for (const auto& inst : w.obj->insts) {
      if (inst.model < 0 || inst.node < 0) continue;
      ObjectState state;
      const auto* materialState = rc_scene_material_state(materials[inst.node]);
      if (!materialState) continue;
      memcpy(&state, materialState, sizeof state);
      const auto& model = w.obj->models[inst.model];
      const auto gun = std::find_if(w.obj->gunNodes.begin(), w.obj->gunNodes.end(),
          [&](const auto& entry) { return entry.first == inst.node; });
      if (gun != w.obj->gunNodes.end()) {
        if (const auto* original = rc_scene_material_state(gun->second)) memcpy(&state, original, sizeof state);
      }
      for (const auto& part : model.parts) {
        const auto program = (uint32_t)(part.prog < 0 ? model.prog : part.prog);
        w.pipelineFor(program, state);
        if (gun != w.obj->gunNodes.end()) {
          DrawState faded(state); faded.gunFade = true;
          w.pipelineFor(program, faded);
        }
      }
    }
  }
  if (w.obj && w.obj->ghostClass >= 0 && w.obj->ghostProg >= 0) {   // the view weapon look's pipeline: compiled with the others, not on the first frame it shows
    if (const auto* materialState = rc_scene_material_state(w.obj->ghostClass)) { ObjectState state; memcpy(&state, materialState, sizeof state); w.pipelineFor((uint32_t)w.obj->ghostProg, state); }
  }
  lap("object-pipelines");
  Camera cam{};
  cam.view[0] = cam.view[5] = cam.view[10] = cam.view[15] = 1;
  cam.proj[0] = cam.proj[5] = cam.proj[10] = 1e-9;
  cam.proj[15] = 1;
  cam.nearZ = 1; cam.farZ = 1e9;
  cam.flags = PASS_WORLD | CAM_NO_PVS;
  rc_frame_begin();
  const auto* camera = reinterpret_cast<const uint8_t*>(&cam);
  const int result = w.worldless ? rc_scene_frame(camera, MINIMAP_LAYER, -1)
                                 : rc_frame_objects(camera, 0, nullptr, 0, 0, MINIMAP_LAYER, -1);
  if (result < 0) { logf("minimap pipeline warmup: core returned %d", result); return; }
  const auto* entries = reinterpret_cast<const FrameEntry*>(rc_frame_entries());
  const auto* states = reinterpret_cast<const ObjectState*>(rc_frame_states());
  const DrawItem* draws = nullptr;
  if (!w.worldless) {
    const uint8_t* packet = rc_packet_ptr();
    const auto* header = reinterpret_cast<const Header*>(packet);
    draws = reinterpret_cast<const DrawItem*>(packet + header->sec[SEC_DRAWS].offset);
  }
  for (int i = 0; i < rc_frame_entry_count(); ++i) {
    if (entries[i].kind == 0) {
      const uint32_t id = draws[entries[i].index].materialId;
      if (w.matGpu[id].set) w.pipelineFor(w.mats[id].programId, states[i]);
    } else {
      const auto* ids = static_cast<const int32_t*>(rc_scene_array(A_OBJECT_ID));
      const int handle = ids[entries[i].index] - 100;
      if (handle >= 0 && handle < (int)w.obj->insts.size() && w.obj->insts[handle].model >= 0) {
        const ObjModel& om = w.obj->models[w.obj->insts[handle].model]; w.pipelineFor((uint32_t)om.prog, states[i]);
        for (const GeoPart& part : om.parts) if (part.prog >= 0) w.pipelineFor((uint32_t)part.prog, states[i]); }
    }
  }
  lap("frame-pipelines");
}

std::string World::entityClass(int index) const {   // the classname of the BSP entity with this index (the order of the entity lump); empty when there is none
  const std::string& ents = m->entities; size_t p = 0; int k = 0;
  while ((p = ents.find('{', p)) != std::string::npos) {
    const size_t e = ents.find('}', p); if (e == std::string::npos) break; if (k++ != index) { p = e; continue; }
    const std::string b = ents.substr(p, e - p); const size_t q = b.find("\"classname\""); if (q == std::string::npos) return ""; const size_t a = b.find('"', q + 11); if (a == std::string::npos) return ""; const size_t z = b.find('"', a + 1); return z == std::string::npos ? "" : b.substr(a + 1, z - a - 1);
  }
  return "";
}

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

// The GPU state every pass needs, with or without a map: descriptor layouts and pools, samplers, the pass / light / draw blocks and their sets, the white and grey texels.
static void gpuBase(World::Impl& w, const Context& ctx) {
  // ---- descriptor layouts and pools: set 0 = pass + lights (per pass slot), set 1 = draw block (dynamic offset), set 2 = material (per program)
  VkDescriptorSetLayoutBinding b0[2] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr}, {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr}};
  VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; li.bindingCount = 2; li.pBindings = b0; NC_CK(vkCreateDescriptorSetLayout(ctx.dev, &li, nullptr, &w.set0Layout));
  VkDescriptorSetLayoutBinding b1 = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr}; li.bindingCount = 1; li.pBindings = &b1; NC_CK(vkCreateDescriptorSetLayout(ctx.dev, &li, nullptr, &w.set1Layout));
  VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16384}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 65536}};
  VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; dpi.maxSets = 8192; dpi.poolSizeCount = 3; dpi.pPoolSizes = ps; NC_CK(vkCreateDescriptorPool(ctx.dev, &dpi, nullptr, &w.pool));
  VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO}; si.magFilter = si.minFilter = VK_FILTER_LINEAR; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT; si.maxLod = VK_LOD_CLAMP_NONE;
  if (ctx.props.limits.maxSamplerAnisotropy >= 8.f) { si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = 8.f; }
  NC_CK(vkCreateSampler(ctx.dev, &si, nullptr, &w.samp)); si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; NC_CK(vkCreateSampler(ctx.dev, &si, nullptr, &w.sampClamp));
  si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST; si.maxLod = 0.25f; si.anisotropyEnable = VK_FALSE; si.maxAnisotropy = 1.f; NC_CK(vkCreateSampler(ctx.dev, &si, nullptr, &w.sampFlat));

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
  const uint8_t whitePx[4] = {255, 255, 255, 255}, greyPx[4] = {128, 128, 128, 255}; w.white = makeTexture(ctx, whitePx, 1, 1, false); w.grey = makeTexture(ctx, greyPx, 1, 1, false);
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
  { const struct { int what; size_t size; const char* name; } chk[] = {{0, 160, "SurfaceIn"},{1, sizeof(PlanPass), "Pass"}, {2, sizeof(PlanIn), "PlanIn"}};
    for (auto& k : chk) if (rc_plan_sizeof(k.what) != (int)k.size) { logf("core and client disagree on the size of %s (%d vs %zu)", k.name, rc_plan_sizeof(k.what), k.size); return false; } }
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
    setRenderPhysicsMode(w.vql);   // stays set for the batching and the scene below
    const char* fl = (const char*)putCore(files); RC(rc_build_batches_auto(fl, (int)files.size(), w.mapFx ? 1 : 0, (const char*)putCore(entBytes), (int)entBytes.size())); RC(rc_merge_batches());
    // Keep the original program and descriptors intact for instant rollback.
    w.requestRelief();
    RC(rc_world_set_vulkan(1));
    const int nf = rc_map_fog(cap);
    if (nf < 0) fatal("core could not build map fog for %s", mapName.c_str());
    RC(rc_world_set_fog(rc_out_ptr(), rc_out_len(), nf));
    const int prep = rc_world_scene_prepare(fl, (int)files.size(), w.mapFx ? 1 : 0, nullptr, 0); if (prep != 0 && cap > 0) { logf("world scene refused (%d) with %d fog volumes, retrying with fewer", prep, nf); continue; } RC(prep);
    logf("fog volumes: %d", nf); break;
  }
  setRenderPhysicsVisible(w.vql);   // rc_reset put PQL back
  w.mainStages = nullptr;
  const int stageFloats = rc_stage_prepare(); rc_mark();
  w.nSurfaces = rc_plan_surface_count();
  const int nb = rc_batch_count(), nv = rc_batch_sizes(1), ni = rc_batch_sizes(2);
  // Keep only the batch fields used by drawing and texture refresh.
  const int width = rc_batch_sizes(0);
  const int32_t* records = rc_batch_records();
  w.batches.clear();
  w.batches.reserve(nb);
  for (int i = 0; i < nb; ++i) {
    const int32_t* row = records + size_t(i) * width;
    w.batches.push_back({row[7], uint32_t(row[9]), row[14]});
  }
  w.st.batches = nb; w.st.vertices = nv; w.st.indices = ni; w.st.surfaces = w.nSurfaces;
  logf("map: %d batches, %d vertices, %d indices, %d lightmap pages, %d mirror/portal surfaces", nb, nv, ni, rc_page_count(), w.nSurfaces);

  lap("core");
  prog("geometry", 0.1);
  gpuBase(w, ctx);
  lap("gpu-base");
  // ---- geometry: the core's 14 doubles per vertex narrowed to floats (pos3 uv2 lm2 normal3 rgba4), indices as uint32
  // Append only billboards at an 88-byte boundary. Both layouts use the
  // same Vulkan binding, including split draws with batch-relative indices.
  const auto spriteData = batchSpriteReader();
  size_t spriteEnd = ((size_t)nv * 56 + 87) / 88;
  size_t vertexBytes = (size_t)nv * 56;
  if (spriteData) for (int i = 0; i < nb; ++i) {
    if (!spriteData(i)) continue;
    w.batches[i].spriteOffset = (int32_t)spriteEnd;
    spriteEnd += records[size_t(i) * width + 8];
    vertexBytes = spriteEnd * 88;
  }
  w.vbuf = makeBuf(ctx, vertexBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT); w.ibuf = makeBuf(ctx, (size_t)ni * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
  { const double* v = rc_batch_vertices(); float* o = (float*)w.vbuf.ptr; for (size_t i = 0; i < (size_t)nv * 14; ++i) o[i] = (float)v[i];
    // far maps: batches are stored relative to a floating origin (the draw blocks' model matrix carries it), so positions come from the local array
    if (const double* lp = rc_batch_positions_local()) for (size_t i = 0; i < (size_t)nv; ++i) { o[i * 14] = (float)lp[i * 3]; o[i * 14 + 1] = (float)lp[i * 3 + 1]; o[i * 14 + 2] = (float)lp[i * 3 + 2]; }
    for (int i = 0; i < nb; ++i) {
      const auto& batch = w.batches[i];
      if (batch.spriteOffset < 0) continue;
      const float* extra = spriteData(i) + 1; // skip bounds radius
      float* dst = o + size_t(batch.spriteOffset) * 22;
      const float* in = o + size_t(batch.vertexOffset) * 14;
      const int count = records[size_t(i) * width + 8];
      for (int j = 0; j < count; ++j, dst += 22, in += 14, extra += 8) {
        memcpy(dst, in, 14 * sizeof(float));
        memcpy(dst + 14, extra, 8 * sizeof(float));
      }
    }
    memcpy(w.ibuf.ptr, rc_batch_indices(), (size_t)ni * 4); }
  TextureUploadBatch uploads(ctx);
  for (int i = 0; i < rc_page_count(); ++i) w.lmPages.push_back(makeTexture(ctx, rc_page_data(i), rc_page_width(i), rc_page_height(i), false, false, __func__, &uploads));

  // ---- mirror / portal targets: one square image per registered surface, in the layout a sampler expects until the first pass renders into it
  {
    VkAttachmentDescription at[2] = {};
    at[0].format = VK_FORMAT_B8G8R8A8_UNORM; at[0].samples = VK_SAMPLE_COUNT_1_BIT; at[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE; at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; at[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    at[1].format = VK_FORMAT_D32_SFLOAT; at[1].samples = VK_SAMPLE_COUNT_1_BIT; at[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; at[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; at[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cr = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, dr = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pDepthStencilAttachment = &dr;
    VkSubpassDependency dep[2] = {{VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0},
                                  {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 0}};
    VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO}; rpi.attachmentCount = 2; rpi.pAttachments = at; rpi.subpassCount = 1; rpi.pSubpasses = &sp; rpi.dependencyCount = 2; rpi.pDependencies = dep;
    NC_CK(vkCreateRenderPass(ctx.dev, &rpi, nullptr, &w.rpTarget));
  }
  lap("buffers");
  w.targets.resize((size_t)w.nSurfaces);
  for (int s = 0; s < w.nSurfaces; ++s) {
    const double ts = *(const double*)(rc_plan_surface_in(s) + 136); const int size = std::max(16, std::min(2048, (int)ts)); SurfaceTarget& t = w.targets[s]; t.size = size;
    t.color = makeImage(ctx, size, size, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 1, VK_IMAGE_ASPECT_COLOR_BIT);
    t.depth = makeImage(ctx, size, size, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 1, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView v[2] = {t.color.view, t.depth.view}; VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO}; fi.renderPass = w.rpTarget; fi.attachmentCount = 2; fi.pAttachments = v; fi.width = fi.height = size; fi.layers = 1;
    NC_CK(vkCreateFramebuffer(ctx.dev, &fi, nullptr, &t.fb));
    oneShot(ctx, [&](VkCommandBuffer cb) { imageBarrier(cb, t.color.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT); });
  }

  lap("surface-targets");
  // ---- the first frame carries the load tables (programs, materials, stages): read them from a priming frame at the spawn point
  double eye[3] = {0, 100, 0}, yaw = 0; spawn(eye, yaw);
  { const CameraIn ci = makeCamera(eye, yaw, 0, 16.0 / 9.0, 100, farPlane()); Camera cam = {}; memcpy(cam.view, ci.view, 128); memcpy(cam.proj, ci.proj, 128); memcpy(cam.position, ci.pos, 24); cam.nearZ = ci.nearZ; cam.farZ = ci.farZ; cam.fovY = ci.fovY; cam.flags = PASS_WORLD;
    rc_frame_begin(); uint8_t* cp = (uint8_t*)rc_alloc(sizeof cam); memcpy(cp, &cam, sizeof cam); RC(rc_frame_objects(cp, 0, nullptr, 0, 1, 1, -1));
    const uint8_t* pk = rc_packet_ptr(); const Header* h = (const Header*)pk;
    w.blob.assign((const char*)pk + h->sec[SEC_BLOB].offset, h->sec[SEC_BLOB].count);
    const Material* mm = (const Material*)(pk + h->sec[SEC_MATERIALS].offset); w.mats.assign(mm, mm + h->sec[SEC_MATERIALS].count);
    const Stage* ss = (const Stage*)(pk + h->sec[SEC_STAGES].offset); w.stages.assign(ss, ss + h->sec[SEC_STAGES].count);
    const Program* pr = (const Program*)(pk + h->sec[SEC_PROGRAMS].offset); const UniformSlot* sl = (const UniformSlot*)(pk + h->sec[SEC_UNIFORMS].offset);
    lap("priming-frame");
    w.progs.resize(h->sec[SEC_PROGRAMS].count); for (size_t i = 0; i < w.progs.size(); ++i) { prog("shaders", 0.1 + 0.3 * (double)i / (double)std::max<size_t>(1, w.progs.size())); w.buildProgram(w.progs[i], pr[i], sl, (const uint8_t*)w.blob.data(), (int)i); }
    int bad = 0; for (auto& p : w.progs) if (!p.ok) ++bad; w.st.programs = (int)w.progs.size(); if (bad) logf("%d of %zu programs did not compile", bad, w.progs.size());
  }
  if (stageFloats >= 0) { w.stageOk = true; const uint32_t* so = rc_stage_offsets(); w.stageOffsets.assign(so, so + rc_stage_count() + 1); } else logf("rc_stage_prepare -> %d (animated stages off)", stageFloats);
  w.matGpu.assign(w.mats.size(), MatGpu()); w.st.materials = (int)w.mats.size();
  // which material is a surface's live portal material: the surface's own batch (material id = batch)
  for (int s = 0; s < w.nSurfaces; ++s) { const int b = rc_plan_surface_batch(s); if (b >= 0 && (size_t)b < w.matGpu.size()) w.matGpu[b].surface = s; }
  size_t need = 0; for (auto& mt : w.mats) { if (mt.programId == NO_PROGRAM || mt.programId >= w.progs.size()) continue; need += 512 + ((std::max<size_t>(w.progs[mt.programId].stageVec4 * 16, 16) + 255) / 256) * 256; }
  w.matBuf = makeBuf(ctx, need + (1u << 20), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
  // every material's descriptors and textures at load, so nothing is read from disk while playing
  textureTimes = {};
  {
    TexturePrefetch prefetch(fsrc, w.textureNames());
    struct Use { TexturePrefetch*& slot; ~Use() { slot = nullptr; } } use{w.prefetch};
    w.prefetch = &prefetch;
    for (uint32_t i = 0; i < w.mats.size(); ++i) if (w.mats[i].programId != NO_PROGRAM && w.mats[i].programId < w.progs.size() && !(w.mats[i].flags & MF_HIDDEN)) { prog("textures", 0.4 + 0.55 * (double)i / (double)std::max<size_t>(1, w.mats.size())); w.prepareMaterial(i, &uploads); }
  }
  { const AddTime timer(textureTimes.upload); uploads.flush(); }
  if (trace) logf("map-load textures images=%d read_ms=%.1f decode_ms=%.1f picmip_ms=%.1f upload_ms=%.1f", textureTimes.images,
                  textureTimes.read, textureTimes.decode, textureTimes.picmip, textureTimes.upload);
  prog("objects", 0.95);
  objInit(w);
  if (retainedBsp) retainedBsp->swap(bsp);
  if (mapArchive) *mapArchive = selectedArchive;
  w.st.loadSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  logf("world ready in %.1f s: %d programs, %d materials, %d textures (%d missing)", w.st.loadSeconds, w.st.programs, w.st.materials, w.st.texturesLoaded, w.st.texturesMissing);
  return true;
}

// One object entry of a frame list: its pipeline, vertex / index buffers, the pass's set 0, the entry's draw block (dynamic offset into the draw buffer) and each part's material set.
// ---- the view weapon: a second scene with its own camera (the gun camera: identity view, the main camera's fov and aspect, the core's weapon clips), drawn after the world with the depth cleared
static void prepareGun(World::Impl& w, const CameraIn& cam, int slot, uint32_t drawBase, double time, GunPass& g) {
  g.on = false; if (!w.obj || !w.gunShown || w.gunOpacity == 0.f) return;
  const double aspect = cam.proj[0] != 0 ? cam.proj[5] / cam.proj[0] : 16.0 / 9.0, t = 1.0 / tan(cam.fovY * M_PI / 360.0), nz = rc_camera_clips()[2], fz = rc_camera_clips()[3];
  Camera c = {}; for (int i = 0; i < 4; ++i) c.view[i * 5] = 1.0;
  c.proj[0] = t / aspect; c.proj[5] = t; c.proj[10] = (fz + nz) / (nz - fz); c.proj[11] = -1; c.proj[14] = 2 * fz * nz / (nz - fz); c.nearZ = nz; c.farZ = fz; c.fovY = cam.fovY; c.flags = PASS_VIEWMODEL | (1u << 8);   // bit 8: clear depth
  uint8_t* cp = (uint8_t*)rc_alloc(sizeof c); memcpy(cp, &c, sizeof c);
  if (rc_scene_frame(cp, 2, -1) < 0) return;
  w.grab(g.list, false, int(drawBase)); if (g.list.ent.empty()) return;
  if (w.gunOpacity < 1.f) for (auto& state : g.list.states) state.gunFade = true;
  uint8_t* sl = writePass(w, slot, cp);
  *(float*)(sl + 140) = 1.f; *(float*)(sl + 184) = (float)time; *(float*)(sl + 188) = (float)time;
  const auto& obj = *w.obj;
  if (obj.gunGlowOffset != PASS_SLOT) {
    const float bands[] = {
      (obj.gunGlowMask & 1) ? 1.f : 0.f,
      (obj.gunGlowMask & 2) ? 1.f : 0.f,
      (obj.gunGlowMask & 4) ? 1.f : 0.f,
    };
    memcpy(sl + obj.gunGlowOffset, bands, sizeof bands);
    w.passUsed[slot] = std::max(w.passUsed[slot], obj.gunGlowOffset + sizeof bands);
  }
  if (obj.gunGlowTimeOffset != PASS_SLOT) {
    memcpy(sl + obj.gunGlowTimeOffset, &obj.gunGlowTime, sizeof obj.gunGlowTime);
    w.passUsed[slot] = std::max(w.passUsed[slot], obj.gunGlowTimeOffset + sizeof obj.gunGlowTime);
  }
  memcpy(rc_lights_view(), cam.view, sizeof cam.view);
  const float* gunLights = rc_viewgun_lights(cam.pos[0], cam.pos[1], cam.pos[2], w.worldless ? 0 : 1);
  memcpy(w.lightBuf.ptr + (size_t)slot * LIGHT_SLOT, gunLights, 480);
  g.drawBase = drawBase; g.on = true;
}
// Scoped to one pass. Adjacent objects can share geometry and a pipeline,
// but each still needs its own draw offset and material descriptors.
struct ObjectBindings {
  const int32_t* ids = nullptr;
  VkBuffer vertex = VK_NULL_HANDLE, index = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
};

static void recordObject(World::Impl& w, VkCommandBuffer cb, ObjectBindings& bindings, int passSlot,
                         uint32_t drawSlot, const FrameEntry& e, const DrawState& s, uint32_t& objSkipped) {
  if (!bindings.ids) bindings.ids = static_cast<const int32_t*>(rc_scene_array(A_OBJECT_ID));
  const int h = bindings.ids[e.index] - 100;
  if (!w.obj || h < 0 || h >= (int)w.obj->modelOfObjectId.size() || w.obj->modelOfObjectId[h] < 0) { ++objSkipped; return; }
  const ObjModel& om = w.obj->models[w.obj->modelOfObjectId[h]];
  if (w.obj->ghostOn && passSlot == GUN_SLOT && om.ghostVb.buf && w.obj->ghostProg >= 0) {   // the view weapon look override (rc_viewgun_look): every object of the pass with the core's material, all parts in one draw
    if (bindings.index != om.ib.buf) { bindings.index = om.ib.buf; vkCmdBindIndexBuffer(cb, bindings.index, 0, VK_INDEX_TYPE_UINT32); }
    if (s.flags & rc::os::OS_POLYGON_OFFSET) vkCmdSetDepthBias(cb, (float)s.polygonUnits, 0.f, (float)s.polygonFactor);
    const Prog& G = w.progs[w.obj->ghostProg]; const VkDeviceSize zero = 0; const uint32_t dyn = drawSlot * DRAW_STRIDE;
    if (bindings.vertex != om.ghostVb.buf) { bindings.vertex = om.ghostVb.buf; vkCmdBindVertexBuffers(cb, 0, 1, &bindings.vertex, &zero); }
    const VkPipeline pipeline = w.pipelineFor((uint32_t)w.obj->ghostProg, s); if (bindings.pipeline != pipeline) { bindings.pipeline = pipeline; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline); }
    const VkDescriptorSet sets[] = {w.set0[passSlot], w.set1, w.obj->ghostSet}; vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, G.layout, 0, 3, sets, 1, &dyn);
    vkCmdDrawIndexed(cb, om.ghostCount, 1, 0, 0, 0); ++w.st.objectDraws; return;
  }
  if (bindings.index != om.ib.buf) {
    bindings.index = om.ib.buf;
    vkCmdBindIndexBuffer(cb, bindings.index, 0, VK_INDEX_TYPE_UINT32);
  }
  if (s.flags & rc::os::OS_POLYGON_OFFSET) vkCmdSetDepthBias(cb, (float)s.polygonUnits, 0.f, (float)s.polygonFactor);
  const uint32_t dyn = drawSlot * DRAW_STRIDE;
  const VkDeviceSize zero = 0;
  int bound = -1;
  for (size_t q = 0; q < om.parts.size(); ++q) {
    const GeoPart& part = om.parts[q];
    const int program = part.prog < 0 ? om.prog : part.prog;
    const Prog& Pr = w.progs[program];
    if (program != bound) {
      bound = program;
      const VkBuffer vertex = part.vb ? om.altVb[part.vb - 1].buf : om.vb.buf;
      if (bindings.vertex != vertex) {
        bindings.vertex = vertex;
        vkCmdBindVertexBuffers(cb, 0, 1, &vertex, &zero);
      }
      const VkPipeline pipeline = w.pipelineFor((uint32_t)program, s);
      if (bindings.pipeline != pipeline) {
        bindings.pipeline = pipeline;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      }
      const VkDescriptorSet sets[] = {w.set0[passSlot], w.set1, om.sets[q]};
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, Pr.layout, 0, 3, sets, 1, &dyn);
    } else {
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, Pr.layout, 2, 1, &om.sets[q], 0, nullptr);
    }
    vkCmdDrawIndexed(cb, part.count, 1, part.first, 0, 0);
  }
  ++w.st.objectDraws;
}

static void recordGun(World::Impl& w, VkCommandBuffer cb, int sw, int sh, int slot, const GunPass& g) {
  if (!g.on) return; VkClearAttachment ca = {}; ca.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT; ca.clearValue.depthStencil = {1.0f, 0}; VkClearRect cr = {{{0, 0}, {(uint32_t)sw, (uint32_t)sh}}, 0, 1}; if(frameOcclusion){VkViewport v={0,0,(float)sw,(float)sh,0,0.001f};vkCmdSetViewport(cb,0,1,&v);}else vkCmdClearAttachments(cb, 1, &ca, 1, &cr);
  if (w.gunOpacity < 1.f) {
    const float blend[4] = {0, 0, 0, w.gunOpacity};
    vkCmdSetBlendConstants(cb, blend);
  }
  ObjectBindings bindings;
  uint32_t skipped = 0; for (size_t k = 0; k < g.list.ent.size(); ++k) if (g.list.ent[k].kind != 0) recordObject(w, cb, bindings, slot, g.drawBase + (uint32_t)k, g.list.ent[k], g.list.states[k], skipped);
}

bool World::loadObjectsOnly(const Context& ctx, const FileSource& fsrc, VkRenderPass screenPass) { ResourceScope own(&m->owned);
  Impl& w = *m; w.c = ctx; w.fs = &fsrc; w.rpScreen = screenPass; w.worldless = true;
  if (rc_version() != 4) { logf("render core version %d, this client needs 4", rc_version()); return false; }
  rc_reset(); rc_mark();
  gpuBase(w, ctx);
  w.matBuf = makeBuf(ctx, 8u << 20, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);   // the objects' material blocks (no world materials)
  objInit(w);
  logf("objects-only scene ready (no map)");
  return true;
}

// A frame with no map: the resident scene's nodes only (rc_scene_frame), one pass to the screen. The programs and pipeline state of objects come from the core's variant calls, not from a world packet.
static void recordWorldless(World::Impl& w, VkCommandBuffer cb, VkFramebuffer mainFb, int sw, int sh, const CameraIn& cam, double time, const std::function<void(VkCommandBuffer)>& overlay, int framebufferHeight) {
  const auto t0 = std::chrono::steady_clock::now(); ++w.frameStamp; w.st.worldDraws = 0; w.st.objectDraws = 0; w.st.passes = 1;
  rc_frame_begin();
  Camera c = {}; memcpy(c.view, cam.view, 128); memcpy(c.proj, cam.proj, 128); memcpy(c.position, cam.pos, 24); c.nearZ = cam.nearZ; c.farZ = cam.farZ; c.fovY = cam.fovY; c.flags = PASS_WORLD;
  uint8_t* cp = (uint8_t*)rc_alloc(sizeof c); memcpy(cp, &c, sizeof c);
  const int rc = rc_scene_frame(cp, 1 | 4, -1); if (rc < 0) fatal("rc_scene_frame -> %d", rc);
  Grabbed& L = w.objectList; w.grab(L, false, 0);
  uint8_t* slot = writePass(w, 0, cp);
  *(float*)(slot + 140) = 1.f; *(float*)(slot + 184) = (float)time; *(float*)(slot + 188) = (float)time;   // outputSRGB (the screen encodes), shaderTime, time
  passSwitches(w, slot);
  if (w.fogMode) { memcpy(slot + 160, w.fogColor, 12); *(float*)(slot + 172) = w.fogDensity; }   // the scene fog: colour (linear) and density (FogExp2)
  objPackLights(cam.view); memcpy(w.lightBuf.ptr, rc_lights_block(), 480);
  GunPass& gun = w.gun; gun.on = false; prepareGun(w, cam, GUN_SLOT, (uint32_t)L.ent.size(), time, gun);
  const auto t1 = std::chrono::steady_clock::now();
  VkClearValue cv[2]; cv[0].color = {{w.clearColor[0], w.clearColor[1], w.clearColor[2], 1.f}}; cv[1].depthStencil = {1.0f, 0};
  VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; w.passSamples = w.sceneSamples; rb.renderPass = w.passSamples == VK_SAMPLE_COUNT_1_BIT ? w.rpScreen : w.rpScene; rb.framebuffer = mainFb; rb.renderArea = {{0, 0}, {(uint32_t)sw, (uint32_t)framebufferHeight}}; rb.clearValueCount = 2; rb.pClearValues = cv;
  vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp = {0, 0, (float)sw, (float)sh, 0, 1}; VkRect2D sc = {{0, 0}, {(uint32_t)sw, (uint32_t)sh}}; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &sc);
  const float bc0[4] = {0, 0, 0, 0}; vkCmdSetBlendConstants(cb, bc0); vkCmdSetDepthBias(cb, 0.f, 0.f, 0.f);
  ObjectBindings bindings;
  uint32_t objSkipped = 0;
  for (size_t k = 0; k < L.ent.size(); ++k) if (L.ent[k].kind != 0) recordObject(w, cb, bindings, 0, (uint32_t)k, L.ent[k], L.states[k], objSkipped);
  recordGun(w, cb, sw, sh, GUN_SLOT, gun);
  if (overlay) overlay(cb);
  vkCmdEndRenderPass(cb);
  w.st.objectEntriesSkipped = (int)objSkipped;
  w.st.planMs = std::chrono::duration<double, std::milli>(t1 - t0).count(); w.st.recordMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
}

void World::setFog(int mode, const float linearRgb[3], float density, const float clearSrgb[3]) { ResourceScope own(&m->owned);
  Impl& w = *m; w.fogMode = mode; w.fogDensity = density; for (int k = 0; k < 3; ++k) { w.fogColor[k] = linearRgb[k]; w.clearColor[k] = clearSrgb[k]; }
}

int World::addBoard(const uint8_t* rgba, int w, int h, double z, double yCentre, double halfW, double halfH, double yaw) { ResourceScope own(&m->owned);
  Impl& im = *m; if (!im.obj) return -1; return objAddBoard(im, rgba, w, h, z, yCentre, halfW, halfH, yaw);
}

void World::setMirrors(bool on) { ResourceScope own(&m->owned); m->mirrors = on; }
void World::setLoadOptions(int picmip, bool mapFx) { ResourceScope own(&m->owned); m->wantedPicmip = m->picmip = std::clamp(picmip, 0, 10); m->mapFx = mapFx; }

void World::setPicmip(int level) { ResourceScope own(&m->owned);
  level = std::clamp(level, 0, 10);
  if (level == m->wantedPicmip) return;
  m->wantedPicmip = level;
  m->cancelPicmip = true;
}

void World::refreshPicmip() { ResourceScope own(&m->owned);
  Impl& w = *m;
  if (w.wantRelief || w.live) w.refreshRelief();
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
        pixels.replacement = pixels.upload(w.c);
        std::vector<uint8_t>().swap(pixels.rgba);
      } while (w.uploadedPicmip < w.picmipUploads.size() && std::chrono::steady_clock::now() < deadline);
      if (w.uploadedPicmip < w.picmipUploads.size()) return;

      for (auto& pixels : w.picmipUploads) {
        Image& current = w.texCache.at({pixels.name, true});
        std::swap(current, pixels.replacement);
      }
      w.picmip = w.wantedPicmip;
      for (uint32_t i = 0; i < w.matGpu.size(); ++i)
        if (w.matGpu[i].set) w.writeMaterialDescriptors(i);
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
void World::setRender(bool sortTranslucent, bool volumeFog, bool fastSky) { ResourceScope own(&m->owned); Impl& w = *m; w.volumeFog = volumeFog; w.fastSky = fastSky; if (!w.worldless) rc_world_set_sorted(sortTranslucent ? 1 : 0); }
void World::buildGhostPath(const double* rows, int n) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj || w.obj->path[1].model < 0) return; World::Impl::Obj& o = *w.obj; o.pathCount = 0; if (n < 2) return;
  std::vector<double> s((size_t)n * 5); for (int i = 0; i < n; ++i) { const double* r = rows + (size_t)i * 14; for (int k = 0; k < 4; ++k) s[(size_t)i * 5 + k] = r[k]; s[(size_t)i * 5 + 4] = r[13] == r[13] ? r[13] : 0.0; }
  double* in = (double*)rc_alloc((int)(s.size() * 8)); if (!in) return; memcpy(in, s.data(), s.size() * 8);
  const int count = rc_ghost_path(in, n); if (count <= 0) return;
  const float* seg[2] = {rc_ghost_path_fwd(), rc_ghost_path_rev()}; const int* before = rc_ghost_path_before(); o.pathBefore.assign(before, before + n);
  NC_CK(vkDeviceWaitIdle(w.c.dev));
  static const float quad[8][3] = {{-1, 2, 0}, {1, 2, 0}, {-1, 1, 0}, {1, 1, 0}, {-1, -1, 0}, {1, -1, 0}, {-1, -2, 0}, {1, -2, 0}}; static const uint32_t qi[18] = {0, 2, 1, 2, 3, 1, 2, 4, 3, 4, 5, 3, 4, 6, 5, 6, 7, 5};
  for (int l = 0; l < 2; ++l) {
    ObjModel& om = o.models[(size_t)o.path[l].model]; const Prog& P = w.progs[om.prog]; const size_t floats = P.stride / 4;
    for (Buf* b : {&om.vb, &om.ib}) if (b->buf) { vkDestroyBuffer(w.c.dev, b->buf, nullptr); vkFreeMemory(w.c.dev, b->mem, nullptr); *b = Buf(); }
    om.vb = makeBuf(w.c, (size_t)count * 8 * floats * 4, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT); om.ib = makeBuf(w.c, (size_t)count * 18 * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    float* vb = (float*)om.vb.ptr; uint32_t* ib = (uint32_t*)om.ib.ptr;
    for (int i = 0; i < count; ++i) { for (int v = 0; v < 8; ++v) { size_t at = ((size_t)i * 8 + v) * floats; for (auto& a : P.inputs) { for (int c = 0; c < a.second; ++c) vb[at + c] = a.first == "position" ? quad[v][c] : a.first == "instanceStart" ? seg[l][i * 6 + c] : a.first == "instanceEnd" ? seg[l][i * 6 + 3 + c] : 0.f; at += (size_t)a.second; } }
      for (int k = 0; k < 18; ++k) ib[(size_t)i * 18 + k] = (uint32_t)(i * 8) + qi[k]; }
  }
  o.pathCount = count; logf("ghost path: %d segments", count);
}
void World::drawGhostPath(bool on, int k, double width, double opacity, const double rgb[3], double resW, double resH) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj || w.obj->path[1].node < 0) return; World::Impl::Obj& o = *w.obj; uint32_t* flags = (uint32_t*)rc_scene_array(A_FLAGS);
  on = on && o.pathCount > 0; const int done = on ? o.pathBefore[(size_t)std::max(0, std::min(k, (int)o.pathBefore.size() - 1))] : 0;
  for (int l = 0; l < 2; ++l) { const World::Impl::Obj::PathLine& L = o.path[l]; const int segs = !on ? 0 : l == 0 ? done : o.pathCount - done;
    if (segs <= 0) { flags[L.node] &= ~2u; continue; }
    L.res[0] = (float)resW; L.res[1] = (float)resH; *L.width = (float)width; *L.opacity = (float)opacity; for (int c = 0; c < 3; ++c) L.diffuse[c] = (float)rgb[c];
    o.models[(size_t)L.model].parts[0].count = (uint32_t)segs * 18; flags[L.node] |= 2u; }
}
bool World::spray(const SprayIn& in) { ResourceScope own(&m->owned); return m->obj && sprayImpl(*m, in); }
void World::removeSpray(int id) { ResourceScope own(&m->owned); if (m->obj) sprayRemoveImpl(*m, id); }
void World::fxMark(int style, const double pos[3], const double normal[3], double radius, bool runway) { ResourceScope own(&m->owned); if (m->obj) fxMarkImpl(*m, style, pos, normal, radius, runway); }
void World::fxSparks(const double pos[3], const double normal[3]) { ResourceScope own(&m->owned); if (m->obj) fxSparksImpl(*m, pos, normal); }
void World::fxBlast(int weapon, const double pos[3], double radius, const double* normal, bool ghost) { ResourceScope own(&m->owned); if (m->obj) fxBlastImpl(*m, weapon, pos, radius, normal, ghost); }
void World::fxProjectile(int id, int weapon, const double pos[3], const double vel[3], bool spawn) { ResourceScope own(&m->owned); if (m->obj) fxProjectileImpl(*m, id, weapon, pos, vel, spawn); }
void World::fxProjectileEnd(int id) { ResourceScope own(&m->owned); if (m->obj) fxProjectileEndImpl(*m, id); }
void World::fxClearOwnProjectiles() { ResourceScope own(&m->owned);
  if (!m->obj || !m->fxp) return;
  auto& projs = fxOf(*m).projs;
  while (!projs.empty() && projs.begin()->first < PEER_PROJECTILE_BASE)
    fxProjectileEndImpl(*m, projs.begin()->first);
}
void World::clearReplayMarks() {
  ResourceScope own(&m->owned);
  if (!m->fxp || !m->obj) return;
  auto& effects = fxOf(*m);
  const double away[3] = {0, -1e5, 0};
  for (auto& ring : effects.marks) for (auto& mark : ring) if (mark.on) {
    mark.on = false;
    fxNode(*m, mark.node, away, nullptr, 1, 1, 1, false);
  }
  for (auto& beam : effects.beams) if (beam.on) fxBeamEnd(*m, beam);
}
void World::fxBeam(const double from[3], const double to[3]) { ResourceScope own(&m->owned); if (m->obj) fxBeamImpl(*m, from, to); }
void World::fxHook(const double from[3], const double to[3], double time, bool attached, int slot) { ResourceScope own(&m->owned); if (m->obj) fxHookImpl(*m, from, to, time, attached, slot); }
void World::fxHookEnd(int slot) { ResourceScope own(&m->owned); if (m->obj) fxHookEndImpl(*m, slot); }
void World::fxUpdate(double dt, const CameraIn& cam) { ResourceScope own(&m->owned); if (m->obj) fxUpdateImpl(*m, dt, cam); }
void World::fxSetMarkTime(double seconds) { ResourceScope own(&m->owned); if (m->obj) fxOf(*m).markTime = seconds; }

void World::updateShadows(const QcShadow* shadows, int count) {
  Impl& w = *m;
  if (!w.obj || w.obj->shadows[0].node < 0) return;
  auto* flags = static_cast<uint32_t*>(rc_scene_array(A_FLAGS));
  count = std::clamp(count, 0, int(SHADOWS));
  for (int i = count; i < SHADOWS; ++i) {
    const int node = w.obj->shadows[i].node;
    if (node >= 0) flags[node] &= ~2u;
  }
  if (!count) return;
  auto* positions = static_cast<double*>(rc_scene_array(A_POS));
  auto* rotations = static_cast<double*>(rc_scene_array(A_QUAT));
  auto* scales = static_cast<double*>(rc_scene_array(A_SCALE));
  for (int i = 0; i < count; ++i) {
    const auto& slot = w.obj->shadows[i];
    const int node = slot.node;
    if (node < 0) continue;
    const QcShadow& q = shadows[i];
    memcpy(positions + node * 3, q.position, sizeof q.position);
    memcpy(rotations + node * 4, q.quat, sizeof q.quat);
    scales[node * 3] = scales[node * 3 + 1] = q.size;
    scales[node * 3 + 2] = 1;
    const double values[] = {q.fade, q.ext, q.R, q.y0, q.y1, q.rw};
    for (int k = 0; k < 6; ++k) *slot.u[k] = float(values[k]);
    flags[node] |= 2u;
  }
}

int World::addAvatarBody(const float rgb[3], int uniqueId) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj) return -1; const double tint[3] = {rgb[0], rgb[1], rgb[2]};
  const int bm = objAddCoreModel(w, 13, false, 0, nullptr, nullptr, "ghost-body", tint, uniqueId); if (bm < 0) return -1; return objAddNode(w, bm, 160.0, w.obj->models[bm].transparent ? 6 : 1);   // front side only, like the page (QC_PS_* has no two-sided): double sided shows the eyes through the back
}
int World::addAvatarGun(int weapon, int uniqueId) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj) return -1; const std::string name = std::to_string(weapon);
  QcPartSpec ps; if (!qc_peer_part_spec(QC_PART_GUN, weapon, &ps)) return -1;
  const int gm = objAddCoreModel(w, 14, false, 0, nullptr, nullptr, name.c_str(), nullptr, uniqueId + 1, ps.flags); if (gm < 0) return -1; return objAddNode(w, gm, 160.0, (ps.flags & QC_PS_TWO_SIDED) ? ((ps.flags & QC_PS_SINGLE_PASS) ? 7 : 2) : 6);
}
int World::addAvatarAccessory(const float rgb[3], int uniqueId) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj || rc_model_avatar_surface() < 0) return -1; QcPartSpec ps; if (!qc_peer_part_spec(QC_PART_ACCESSORY, uniqueId % 64, &ps)) return -1; const double tint[3] = {rgb[0], rgb[1], rgb[2]}; const std::string id = "avatar-surface-" + std::to_string(uniqueId);
  const auto f = w.obj->modelByFile.find(id); const int am = f != w.obj->modelByFile.end() ? f->second : objModelFromRecord(w, id, id, 1.0, false, false, nullptr, 0, nullptr, nullptr, nullptr, tint, -1, nullptr, {}, ps.flags, true, true);
  if (am < 0) return -1; return objAddNode(w, am, 160.0, (ps.flags & QC_PS_TWO_SIDED) ? ((ps.flags & QC_PS_SINGLE_PASS) ? 7 : 2) : 6);
}
int World::addPlate(const uint8_t* rgba, int tw, int th) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj) return -1; const std::vector<float> pos = {-.5f, .5f, 0, .5f, .5f, 0, -.5f, -.5f, 0, .5f, -.5f, 0}, uv = {0, 0, 1, 0, 0, 1, 1, 1}; const std::vector<uint32_t> idx = {0, 2, 1, 1, 2, 3}; const double white[3] = {1, 1, 1};
  const int model = objBasicModel(w, pos, uv, idx, rgba, tw, th, white, 1.0, true); return objAddNode(w, model, 400.0, 2);
}
void World::setNodePose(int handle, const double pos[3], const double quat[4], const double scale[3], bool visible) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj || handle < 0 || handle >= (int)w.obj->insts.size()) return; const int node = w.obj->insts[handle].node;
  double* p = (double*)rc_scene_array(A_POS); double* q = (double*)rc_scene_array(A_QUAT); double* s = (double*)rc_scene_array(A_SCALE); uint32_t* flags = (uint32_t*)rc_scene_array(A_FLAGS);
  for (int k = 0; k < 3; ++k) { p[node * 3 + k] = pos[k]; s[node * 3 + k] = scale[k]; } for (int k = 0; k < 4; ++k) q[node * 4 + k] = quat[k]; if (visible) flags[node] |= 2u; else flags[node] &= ~2u;
}
void World::updateAvatarPoses(const QcPeerNode* parts, const int* handles, int count) {
  auto* objects = m->obj.get();
  if (!objects || count <= 0) return;
  // Resolve arrays after all new models are registered. Never retain core pointers across batches.
  auto* positions = static_cast<double*>(rc_scene_array(A_POS));
  auto* rotations = static_cast<double*>(rc_scene_array(A_QUAT));
  auto* scales = static_cast<double*>(rc_scene_array(A_SCALE));
  auto* flags = static_cast<uint32_t*>(rc_scene_array(A_FLAGS));
  for (int i = 0; i < count; ++i) {
    const int handle = handles[i];
    if (handle < 0 || size_t(handle) >= objects->insts.size()) continue;
    const auto& inst = objects->insts[handle];
    const auto& part = parts[i];
    if (part.part != QC_PART_PLATE) {
      const auto& model = objects->models[inst.model];
      if (!model.opacityPtrs.empty()) {
        for (float* value : model.opacityPtrs) *value = part.tint[3];
      } else if (model.opacityPtr) *model.opacityPtr = part.tint[3];
    }
    const int node = inst.node;
    memcpy(positions + node * 3, part.pos, sizeof part.pos);
    memcpy(rotations + node * 4, part.quat, sizeof part.quat);
    memcpy(scales + node * 3, part.scale, sizeof part.scale);
    flags[node] |= 2u;
  }
}
int World::addRaceFlag() { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj) return -1; auto& o = *w.obj;
  if (o.raceModels[0] < 0) {
    std::vector<float> pos; std::vector<uint32_t> idx;
    const auto tri = [&](float ax, float ay, float az, float bx, float by, float bz, float cx, float cy, float cz) {
      const uint32_t n = (uint32_t)(pos.size() / 3); pos.insert(pos.end(), {ax, ay, az, bx, by, bz, cx, cy, cz}); idx.insert(idx.end(), {n, n + 1, n + 2});
    };
    for (int i = 0; i < 8; ++i) { const double a = i * M_PI / 4, b = (i + 1) * M_PI / 4; const float x = (float)(3 * cos(a)), z = (float)(3 * sin(a)), X = (float)(3 * cos(b)), Z = (float)(3 * sin(b)); tri(x,-15,z,X,-15,Z,X,128,Z); tri(x,-15,z,X,128,Z,x,128,z); }
    for (int i = 0; i < 4; ++i) { const double a = i * M_PI / 2, b = (i + 1) * M_PI / 2; tri((float)(14*cos(a)),94,(float)(14*sin(a)),(float)(14*cos(b)),94,(float)(14*sin(b)),0,122,0); }
    const uint32_t colors[] = {0x33ff33, 0x3399ff, 0xff3333, 0x888888};
    for (int i = 0; i < 4; ++i) { double rgb[3]; for (int k = 0; k < 3; ++k) rgb[k] = srgbToLinear(((colors[i] >> (16 - 8*k)) & 255) / 255.0); o.raceModels[i] = objBasicModel(w, pos, {}, idx, nullptr, 0, 0, rgb, .85, true); }
    pos.clear(); idx.clear();
    for (int i = 0; i < 4; ++i) { const double a = i*M_PI/2, b = (i+1)*M_PI/2; const float x=(float)(18*cos(a)), z=(float)(18*sin(a)), X=(float)(18*cos(b)), Z=(float)(18*sin(b)); tri(x,150,z,X,150,Z,0,168,0); tri(X,150,Z,x,150,z,0,132,0); }
    const double yellow[3] = {1, srgbToLinear(238.0/255.0), 0}; o.raceModels[4] = objBasicModel(w, pos, {}, idx, nullptr, 0, 0, yellow, .85, true);
  }
  const int h = objAddNode(w, o.raceModels[0], 180, 10); if (h < 0) return h;
  const int marker = objAddNode(w, o.raceModels[4], 180, 11); if (marker >= 0) { o.raceWaypoints[h] = marker; ((int32_t*)rc_scene_array(A_RENDER_ORDER))[o.insts[marker].node] = 999; }
  return h;
}
void World::setRaceFlag(int handle, const double pos[3], int kind, bool taken, bool expected, double markerScale) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj || handle < 0 || handle >= (int)w.obj->insts.size()) return; auto& o = *w.obj; (void)taken;
  const int k = std::clamp(kind, 0, 2);   // start green, finish red; a checkpoint is blue only while it is the expected one, gray otherwise
  const int model = o.raceModels[k == 1 ? (expected ? 1 : 3) : k]; o.insts[handle].model = model; o.modelOfObjectId[handle] = model;
  const double quat[4] = {0, 0, 0, 1}, scale[3] = {1, 1, 1}, mscale[3] = {markerScale, markerScale, markerScale}; setNodePose(handle, pos, quat, scale, true);
  auto it = o.raceWaypoints.find(handle); if (it != o.raceWaypoints.end()) { const double mp[3] = {pos[0], pos[1] + 150 * (1 - markerScale), pos[2]}; setNodePose(it->second, mp, quat, mscale, expected); }
}
static bool objParseGlb(const std::vector<uint8_t>& glb) { if (glb.empty()) return false; rc_frame_begin(); const uint8_t* cp = putCore(glb); if (rc_model_parse_glb(cp, (int)glb.size()) < 0) { logf("custom model: %s", rc_model_error()); return false; } return true; }
int World::addViewWeaponGlb(const std::vector<uint8_t>& glb, double scale) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj) return -1; const double* f = rc_fit_standard(scale); if (!f) return -1; const double xf[5] = {f[4], f[0], f[1], f[2], f[3]}; if (!objParseGlb(glb)) return -1;
  return objAddGunNodes(w, "custom-gun-" + std::to_string(w.obj->models.size()), xf);
}
static int addPickupNode(World::Impl& w, int model, double radius, uint32_t color, bool hasModel) {
  auto& o = *w.obj;
  const int handle = objAddNode(w, model, radius, o.models[model].transparent ? 2 : 1);
  if (handle < 0) return handle;
  const bool emissive = o.models[model].hasEmission;
  const double size = emissive ? 60 : hasModel ? 44 : 36;
  const auto [it, inserted] = o.pickupGlowModels.try_emplace(std::make_pair(color, emissive), -1);
  if (inserted) {
    if (!o.pickupGlowTexture.img) {
      const auto rgba = radialTexture({{0, {255, 255, 255, .9f}}, {.4f, {255, 255, 255, .3f}}, {1, {255, 255, 255, 0}}}, 64);
      o.pickupGlowTexture = makeTexture(w.c, rgba.data(), 64, 64, false);
    }
    const double rgb[] = {srgbToLinear(((color >> 16) & 255) / 255.0),
                          srgbToLinear(((color >> 8) & 255) / 255.0),
                          srgbToLinear((color & 255) / 255.0)};
    it->second = objBasicModel(w, {-.5f, .5f, 0, .5f, .5f, 0, -.5f, -.5f, 0, .5f, -.5f, 0},
      {0, 0, 1, 0, 0, 1, 1, 1}, {0, 2, 1, 2, 3, 1}, nullptr, 0, 0, rgb,
      emissive ? .6 : .35, true, &o.pickupGlowTexture);
    ObjectState state;
    memcpy(&state, rc_scene_material_state(PICKUP_GLOW_MATERIAL), sizeof state);
    w.pipelineFor((uint32_t)o.models[it->second].prog, state);
  }
  const int halo = objAddNode(w, it->second, 1, PICKUP_GLOW_MATERIAL);
  if (halo >= 0) {
    const int node = o.insts[halo].node;
    o.insts[handle].glowNode = node;
    static_cast<uint32_t*>(rc_scene_array(A_FLAGS))[node] |= NODE_SPRITE;
    // The child halo inherits the pickup's position and visibility on collection and respawn.
    static_cast<int32_t*>(rc_scene_array(A_PARENT))[node] = o.insts[handle].node;
    double* scale = static_cast<double*>(rc_scene_array(A_SCALE)) + 3 * node;
    scale[0] = scale[1] = scale[2] = size;
  }
  return handle;
}

int World::addObjectGlb(const std::vector<uint8_t>& glb, double size, uint32_t glow) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj || !objParseGlb(glb)) return -1; const std::string id = "custom-object-" + std::to_string(w.obj->models.size()); const int model = objModelFromRecord(w, id, id, size, true); if (model < 0) return -1;
  return addPickupNode(w, model, size * 0.9, glow, true);
}

int World::addViewWeaponFile(const std::string& glbRel, int fitKind) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj) return -1; return objAddFittedWeapon(w, glbRel, fitKind);
}
// the poses the player core handed back, onto the bound nodes
static void applyClipPoses(const World::Impl::Obj::Clips& clips, const double* v, int n) {
  double* arrays[3] = {(double*)rc_scene_array(A_POS), (double*)rc_scene_array(A_QUAT), (double*)rc_scene_array(A_SCALE)};
  for (int i = 0; i < n; ++i, v += 5) { const int b = (int)v[0]; if (b < 0 || b >= (int)clips.bindings.size()) continue; const int node = clips.bindings[(size_t)b].first, path = clips.bindings[(size_t)b].second;
    const int size = path == 1 ? 4 : 3; for (int c = 0; c < size; ++c) arrays[path][node * size + c] = v[1 + c]; }
}
// the held weapon changed: its clips go into the player core (an instance of its own, so nothing else's rc_reset touches them) and start from idle
static void selectClips(World::Impl::Obj& o, int handle) {
  if (handle == o.clipHandle) return;
  o.clipHandle = handle; o.clipLoaded = nullptr; const auto f = o.clips.find(handle); const nc::ClipCore* core = nc::clipCore(); if (f == o.clips.end() || !core) return;
  const std::vector<double>& s = f->second.stream; core->reset(); double* in = (double*)core->alloc((int)(s.size() * 8)); if (!in) return;
  memcpy(in, s.data(), s.size() * 8); if (!(core->load(in, (int)s.size()) & 1)) { logf("view weapon clips refused by the core"); return; }
  o.clipLoaded = &f->second; const int n = core->restart(); applyClipPoses(f->second, core->out(), n);
}
bool World::viewGunAnimatesFire(int handle) const { if (!m->obj) return false; const auto f = m->obj->clips.find(handle); return f != m->obj->clips.end() && f->second.hasFire; }
void World::viewGunUpdate(int handle, double dt, bool attacking) { ResourceScope own(&m->owned);
  if (!m->obj) return; Impl::Obj& o = *m->obj; selectClips(o, handle); if (!o.clipLoaded) return;
  const nc::ClipCore* core = nc::clipCore(); const int n = core->update(dt, attacking ? 1 : 0); applyClipPoses(*o.clipLoaded, core->out(), n);
}
void World::resetViewGunAnimation(int handle) {
  ResourceScope own(&m->owned);
  if (!m->obj) return;
  auto& objects = *m->obj;
  if (objects.clipHandle != handle) selectClips(objects, handle);
  else if (objects.clipLoaded) {
    const auto* core = nc::clipCore();
    const int count = core->restart();
    applyClipPoses(*objects.clipLoaded, core->out(), count);
  }
}
void World::viewGunFired(int handle) { ResourceScope own(&m->owned); if (m->obj && m->obj->clipHandle == handle && m->obj->clipLoaded) nc::clipCore()->fired(); }
void World::viewGunEmptied(int handle) { ResourceScope own(&m->owned); if (m->obj && m->obj->clipHandle == handle && m->obj->clipLoaded) nc::clipCore()->emptied(); }
int World::addViewWeapon(int kind) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj) return -1;
  const char* rotorName = kind == 1 ? "machinegun-rotor" : kind == 5 ? "gauntlet-rotor" : nullptr;   // the barrel / rotor spins (rc_mg_spin / rc_gauntlet_spin)
  const int model = objAddCoreModel(w, kind, true, rotorName ? 1 : 0, rotorName); if (model < 0) return -1;
  const int h = objAddNode(w, model, 90.0, 1, 2u); w.obj->gunHandles.push_back(h);
  if (kind == 6) w.obj->gunLocal[h] = {0, 0, rc_hook_model_z()};   // the grapple sits back in the rig
  if (rotorName) {
    double pivot[3] = {0, 0, 0}; const int rm = objAddCoreModel(w, kind, true, 2, rotorName, pivot);
    if (rm >= 0) { const int rh = objAddNode(w, rm, 90.0, 1, 2u); const int rnode = w.obj->insts[rh].node, gnode = w.obj->insts[h].node;
      int32_t* parent = (int32_t*)rc_scene_array(A_PARENT); double* pos = (double*)rc_scene_array(A_POS); uint32_t* flags = (uint32_t*)rc_scene_array(A_FLAGS);
      parent[rnode] = gnode; for (int c = 0; c < 3; ++c) pos[rnode * 3 + c] = pivot[c]; flags[rnode] |= 2u; w.obj->rotors.push_back({rnode, kind == 1, w.obj->models[rm].rotorAxis}); }
  }
  return h;
}
void World::spinViewRotors(double dt, int weapon, bool firing, int attackHeld) { ResourceScope own(&m->owned);
  if (!m->obj) return;
  rc_gun_rotors(dt, weapon, firing ? 1 : 0, attackHeld);
  setViewRotors(rc_gun_rotor_angle(0), rc_gun_rotor_angle(1));
}

void World::setViewRotors(double machinegun, double gauntlet) {
  ResourceScope own(&m->owned);
  if (!m->obj) return;
  auto* quat = reinterpret_cast<double*>(rc_scene_array(A_QUAT));
  for (const auto& r : m->obj->rotors) {
    const double a = r.machinegun ? machinegun : gauntlet, s = sin(a / 2), c = cos(a / 2);
    for (int k = 0; k < 3; ++k) quat[r.node * 4 + k] = r.axis[k] * s;
    quat[r.node * 4 + 3] = c;
  }
}
// the rig: rc_viewgun_place (the core's numbers) -> every weapon node; only the held weapon is visible
static void eulerXYZToQuat(double x, double y, double z, double q[4]) {
  const double c1 = cos(x / 2), c2 = cos(y / 2), c3 = cos(z / 2), s1 = sin(x / 2), s2 = sin(y / 2), s3 = sin(z / 2);
  q[0] = s1 * c2 * c3 + c1 * s2 * s3; q[1] = c1 * s2 * c3 - s1 * c2 * s3; q[2] = c1 * c2 * s3 + s1 * s2 * c3; q[3] = c1 * c2 * c3 - s1 * s2 * s3;
}
void World::hookOrigin(const CameraIn& cam, const double* gunPose, double out[3]) { ResourceScope own(&m->owned);
  double* b = rc_hook_origin_buffer(); invertRigid(cam.view, b);   // the camera's world matrix
  rc_hook_origin_rig(gunPose); for (int k = 0; k < 3; ++k) out[k] = b[32 + k];
}
// Each frame, with the settings' cg_drawGun: the core's look for it (cached by value, it only changes with the setting). Override on: every view weapon object switches to the look's class and colour / opacity; off: back to its own.
void World::setViewGunLook(double drawGun) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj || w.obj->ghostClass < 0 || w.obj->ghostProg < 0) return; auto& o = *w.obj;
  const double* look = viewGunLook(drawGun); const bool on = look && look[0] != 0;
  // The core can change opacity without changing the model mode. Ghost alpha is in its material.
  w.gunOpacity = look && !on && look[6] ? float(look[5]) : 1.f;
  if (drawGun == o.ghostLookFor && (!on || o.ghostLook[5] == look[5])) return;
  o.ghostLookFor = drawGun;
  if (on) { memcpy(o.ghostLook, look, sizeof o.ghostLook);
    if (o.ghostDiffuse) for (int k = 0; k < 3; ++k) o.ghostDiffuse[k] = (float)look[2 + k];
    if (o.ghostOpacity) *o.ghostOpacity = (float)look[5];
    if (look[1] != 1) logf("view weapon look: shading %g is not lambert; drawn lambert", look[1]); }
  if (on != o.ghostOn) { o.ghostOn = on; int32_t* material = (int32_t*)rc_scene_array(A_MATERIAL); for (const auto& [node, orig] : o.gunNodes) material[node] = on ? o.ghostClass : orig; }
}
void World::placeViewGun(int heldHandle, const double* p) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj) return; const bool visible = p[0] != 0 && heldHandle >= 0;
  double q[4]; eulerXYZToQuat(p[4], p[5], p[6], q); w.gunShown = visible;
  double* pos = (double*)rc_scene_array(A_POS); double* quat = (double*)rc_scene_array(A_QUAT); uint32_t* flags = (uint32_t*)rc_scene_array(A_FLAGS);
  for (int h : w.obj->gunHandles) { const int node = w.obj->insts[h].node; double off[3] = {0, 0, 0}; const auto lo = w.obj->gunLocal.find(h); if (lo != w.obj->gunLocal.end()) { const double* v = lo->second.data(); const double tx = 2 * (q[1] * v[2] - q[2] * v[1]), ty = 2 * (q[2] * v[0] - q[0] * v[2]), tz = 2 * (q[0] * v[1] - q[1] * v[0]); off[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty); off[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz); off[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx); }   // the offset turned by the rig
    for (int k = 0; k < 3; ++k) pos[node * 3 + k] = p[1 + k] + off[k]; for (int k = 0; k < 4; ++k) quat[node * 4 + k] = q[k]; if (visible && h == heldHandle) flags[node] |= 2u; else flags[node] &= ~2u; }
}

int World::addCoreModel(int kind, double radius) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj) return -1; const int model = objAddCoreModel(w, kind); if (model < 0) return -1;
  return objAddNode(w, model, radius, 1, 1u | (kind == 16 ? MINIMAP_LAYER : 0u));
}

void World::setGunGlow(uint32_t mask, double time) { ResourceScope own(&m->owned);
  if (!m->obj) return;
  m->obj->gunGlowMask = mask;
  m->obj->gunGlowTime = (float)fmod(time, 1.0 / 0.35);   // the shader's bands repeat every 1 / 0.35 s
}

// The minimap consumes core DrawItems directly. Other passes retain compact SurfaceDraws.
template <typename Draw, typename State>
static void recordDraws(World::Impl& w, VkCommandBuffer cb, int i, uint32_t base, size_t count,
                        const FrameEntry* entries, const State* states, const Draw* draws, const double* stageFrames, uint32_t& objSkipped, bool emission = false) {
  VkDeviceSize zero = 0;
  VkPipeline cur = VK_NULL_HANDLE; VkDescriptorSet curSet = VK_NULL_HANDLE;
  ObjectBindings bindings;
  bool worldBound = false;
  for (size_t k = 0; k < count; ++k) {
    const FrameEntry& e = entries[k];
    if (emission && e.kind != 0) continue;
    if (e.kind != 0) {   // an object: a scene-store node. Its model is found through the node's object id.
      recordObject(w, cb, bindings, i, base + (uint32_t)k, e, states[k], objSkipped); worldBound = false; cur = VK_NULL_HANDLE; curSet = VK_NULL_HANDLE; continue;
    }
    if (!worldBound) {
      vkCmdBindVertexBuffers(cb, 0, 1, &w.vbuf.buf, &zero);
      vkCmdBindIndexBuffer(cb, w.ibuf.buf, 0, VK_INDEX_TYPE_UINT32);
      bindings.vertex = bindings.index = VK_NULL_HANDLE;
      bindings.pipeline = VK_NULL_HANDLE;
      worldBound = true;
    }
    const Draw& d = draws[e.index];
    MatGpu& material = w.matGpu[d.materialId];
    if (!material.set) continue;  // Hidden or invalid materials never receive a set during load.
    // Update mapped uniforms once per frame while walking the existing draw list.
    if (material.needsUpdate() && material.stamp != w.frameStamp) {
      material.stamp = w.frameStamp;
      w.fillMaterial(d.materialId, stageFrames, material.surface >= 0 ? w.portalPasses[material.surface] : nullptr);
    }
    const DrawState& s = states[k];
    auto& executor = emission ? w.bloom->gpu : w;
    const auto id = emission ? w.bloom->programs[d.materialId] : material.programId;
    if (emission && (id == NO_PROGRAM || (id < w.bloom->originals && !(s.flags & rc::os::OS_DEPTH_WRITE)))) continue;
    const LiveBinding* low = !emission && w.live ? w.live->binding(d.materialId, s, w.passSamples) : nullptr;
    const Prog& Pr = low ? w.live->gpu.progs[0] : executor.progs[id];
    const VkPipeline pipe = low ? low->pipe : executor.pipelineFor(id, s);
    const bool pipelineChanged = pipe != cur;
    if (pipelineChanged) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); cur = pipe; }
    if (s.flags & rc::os::OS_POLYGON_OFFSET) vkCmdSetDepthBias(cb, (float)s.polygonUnits, 0.f, (float)s.polygonFactor);
    // Set 1 always needs a new dynamic offset. Include adjacent sets only when needed.
    const uint32_t dyn = (base + (uint32_t)k) * DRAW_STRIDE;
    const VkDescriptorSet sets[] = {w.set0[i], w.set1, low ? low->set : material.set};
    const uint32_t first = pipelineChanged ? 0 : 1;
    const uint32_t end = pipelineChanged || sets[2] != curSet ? 3 : 2;
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, Pr.layout, first, end - first, sets + first, 1, &dyn);
    curSet = sets[2];
    const auto& batch = w.batches[d.bufferId];
    const int32_t offset = Pr.stride == 88 ? batch.spriteOffset : batch.vertexOffset;
    if (offset < 0) continue; // older replay core without sprite records
    vkCmdDrawIndexed(cb, d.indexCount, 1, batch.firstIndex + d.firstIndex, offset, 0); ++w.st.worldDraws;
  }
}

void World::record(VkCommandBuffer cb, VkFramebuffer mainFb, int sw, int sh, const CameraIn& cam, double time, const uint8_t* poses, int nPoses, const std::function<void(VkCommandBuffer)>& overlay, int framebufferHeight) { ResourceScope own(&m->owned);
  framebufferHeight = std::max(sh, framebufferHeight);
  if (m->worldless) { recordWorldless(*m, cb, mainFb, sw, sh, cam, time, overlay, framebufferHeight); return; }
  Impl& w = *m; const auto t0 = std::chrono::steady_clock::now(); ++w.frameStamp; w.st.worldDraws = 0; w.st.objectDraws = 0;
  if (w.wantRelief >= 2 || w.bloom) w.refreshBloom(sw,sh);
  if (w.obj) sprayPoses(w, poses, nPoses);
  // ---- plan
  rc_frame_begin();
  PlanIn* in = (PlanIn*)rc_plan_in(); memset(in, 0, sizeof *in);
  Camera& mc = in->main; memcpy(mc.view, cam.view, 128); memcpy(mc.proj, cam.proj, 128); memcpy(mc.position, cam.pos, 24); mc.nearZ = cam.nearZ; mc.farZ = cam.farZ; mc.fovY = cam.fovY; mc.flags = PASS_WORLD;
  invertRigid(cam.view, in->mainWorld); in->timeMs = time * 1000.0; in->mainCluster = FROM_CAMERA; in->flags = w.mirrors ? PI_MIRRORS : 0; in->mainMask = 1 | 4; in->mirrorMask = 1; in->portalMask = 1; in->viewMask = 2;
  uint8_t* live = rc_plan_live(); for (int s = 0; s < w.nSurfaces; ++s) live[s] = 1;
  // the core reads the pose bytes while it plans and while it builds each pass's list: copy them into its memory once for the frame
  const uint8_t* corePoses = nullptr; if (poses && nPoses > 0) { uint8_t* p = (uint8_t*)rc_alloc(nPoses * 64); memcpy(p, poses, (size_t)nPoses * 64); corePoses = p; rc_plan_poses(corePoses, nPoses); } else rc_plan_poses(nullptr, 0);
  const int nPass = rc_plan_run(nullptr, nullptr); w.st.passes = nPass; if (nPass < 0) fatal("rc_plan_run -> %d", nPass);
  if (w.live && w.live->active) w.live->updateShadow();
  const PlanPass* passes = (const PlanPass*)rc_plan_passes(); const uint8_t* drawn = rc_plan_drawn();
  static const bool visDiag = getenv("QRAZY_NC_VISDIAG") != nullptr;
  if (visDiag) {   // diagnostic: per pass cluster + visible instance count, about once a second
    static int frameNo = 0;
    if (++frameNo % 60 == 1) {
      const int nInst = rc_world_instance_count(); const uint8_t* vis = rc_plan_vis();
      logf("visdiag: cam %.3f %.3f %.3f rc_point_cluster=%d farZ=%.0f nearZ=%.2f instances=%d passes=%d", cam.pos[0], cam.pos[1], cam.pos[2], rc_point_cluster(cam.pos[0], cam.pos[1], cam.pos[2]), cam.farZ, cam.nearZ, nInst, nPass);
      if (const char* pr = getenv("QRAZY_NC_PROBE")) { double px, py, pz; if (sscanf(pr, "%lf %lf %lf", &px, &py, &pz) == 3) {   // a point the user sees but should not: its cluster, whether the core says it is visible from the camera's, and the PVS cluster list
        const int pc = rc_point_cluster(px, py, pz), cc = rc_point_cluster(cam.pos[0], cam.pos[1], cam.pos[2]);
        logf("visdiag: probe %.1f %.1f %.1f cluster %d, camera cluster %d, rc_cluster_visible(camera->probe) = %d, (probe->camera) = %d, clusters %d", px, py, pz, pc, cc, pc >= 0 ? rc_cluster_visible(cc, pc) : -9, pc >= 0 ? rc_cluster_visible(pc, cc) : -9, rc_vis_clusters());
        { const float* vb = (const float*)w.vbuf.ptr; const uint32_t* ib = (const uint32_t*)w.ibuf.ptr; const Grabbed& L0 = w.lists[0]; double best = 1e30; size_t bk = 0; unsigned bmat = 0, bbatch = 0, bidx = 0; float mn[3] = {1e30f,1e30f,1e30f}, mx[3] = {-1e30f,-1e30f,-1e30f};
          for (size_t k = 0; k < L0.ent.size(); ++k) { const auto& e = L0.ent[k]; if (e.kind != 0) continue; const auto& dd = L0.draws[e.index]; const auto& bt = w.batches[dd.bufferId];
            for (uint32_t t = 0; t < dd.indexCount; ++t) { const uint32_t vi = (uint32_t)bt.vertexOffset + ib[bt.firstIndex + dd.firstIndex + t]; const float* v = vb + (size_t)vi * 14; const double d = std::hypot(v[0] - px, v[1] - py, v[2] - pz); if (d < best) { best = d; bk = k; bmat = dd.materialId; bbatch = dd.bufferId; bidx = dd.indexCount; } } }
          logf("visdiag: probe nearest drawn vertex %.1f units away: draw %zu mat %u batch %u tris %u", best, bk, bmat, bbatch, bidx / 3); (void)mn; (void)mx;
          for (size_t k = 0; k < L0.ent.size(); ++k) { const auto& e = L0.ent[k]; if (e.kind != 0) continue; const auto& dd = L0.draws[e.index]; const auto& bt = w.batches[dd.bufferId]; float lo[3] = {1e30f,1e30f,1e30f}, hi[3] = {-1e30f,-1e30f,-1e30f};
            for (uint32_t t = 0; t < dd.indexCount; ++t) { const float* v = vb + ((size_t)bt.vertexOffset + ib[bt.firstIndex + dd.firstIndex + t]) * 14; for (int a = 0; a < 3; ++a) { lo[a] = std::min(lo[a], v[a]); hi[a] = std::max(hi[a], v[a]); } }
            const bool in = px >= lo[0] - 8 && px <= hi[0] + 8 && py >= lo[1] - 8 && py <= hi[1] + 8 && pz >= lo[2] - 8 && pz <= hi[2] + 8;
            if (in || k == 31) logf("visdiag: probe draw %zu mat %u batch %u instance %d tris %u box %.0f %.0f %.0f .. %.0f %.0f %.0f %s", k, (unsigned)dd.materialId, (unsigned)dd.bufferId, rc_world_batch_instance((int)dd.bufferId), (unsigned)dd.indexCount / 3, lo[0], lo[1], lo[2], hi[0], hi[1], hi[2], in ? "CONTAINS PROBE" : ""); } }
        } }
      for (int i = 0; i < nPass; ++i) { int n = 0; if (vis && (passes[i].flags & PF_WORLD)) for (int k = 0; k < nInst; ++k) n += vis[passes[i].visOffset + k] != 0;
        logf("visdiag: pass %d kind %u surface %d flags 0x%x pvsCluster %d skip %d visOffset %u visible %d", i, passes[i].kind, passes[i].surface, passes[i].flags, passes[i].pvsCluster, passes[i].skipInstance, passes[i].visOffset, n); }
    }
  }

  // ---- every pass's list and draw blocks are written first (the core's buffers are overwritten by the next pass), then all passes are recorded
  auto& pp = w.passes; pp.assign(passes, passes + (w.replayScratch ? std::min(nPass, GUN_SLOT) : nPass));
  auto& lists = w.lists;
  uint32_t drawBase[MAX_PASS_SLOTS] = {}, drawNext = 0;
  auto& portalPassOf = w.portalPasses; portalPassOf.assign((size_t)std::max(1, w.nSurfaces), nullptr); for (auto& p : pp) if (p.surface >= 0 && p.surface < w.nSurfaces) portalPassOf[p.surface] = &p;
  for (int i = 0; i < nPass && i < GUN_SLOT; ++i) {
    if (rc_plan_pass_frame(i, time, corePoses, corePoses ? nPoses : 0, 0, -1) < 0) fatal("rc_plan_pass_frame(%d) failed", i);
    w.grab(lists[i], (pp[i].flags & PF_WORLD) != 0, int(drawNext));
    uint8_t* slot = writePass(w, i, (const uint8_t*)&pp[i].camera);
    *(float*)(slot + 140) = ((pp[i].flags & PF_LINEAR_TARGET) || getenv("QRAZY_NC_LINEAR")) ? 0.f : 1.f;   // outputSRGB: the screen encodes, a linear target does not
    *(float*)(slot + 184) = (float)time; *(float*)(slot + 188) = (float)time;   // shaderTime, time
    passSwitches(w, slot);
    objPackLights(pp[i].camera.view); memcpy(w.lightBuf.ptr + (size_t)i * LIGHT_SLOT, rc_lights_block(), 480);   // the lit objects' LIGHT block for this pass's view
    drawBase[i] = drawNext;
    if (visDiag) { static int fn = 0; if (i == 0 && ++fn % 60 == 1) { size_t wd = 0; for (auto& e : lists[i].ent) wd += e.kind == 0; uint64_t idx = 0; for (auto& e : lists[i].ent) if (e.kind == 0) idx += lists[i].draws[e.index].indexCount; logf("visdiag: pass %d draw list entries %zu world draws %zu triangles %llu", i, lists[i].ent.size(), wd, (unsigned long long)(idx / 3));  for (size_t k = 0; k < lists[i].ent.size(); ++k) { const auto& e = lists[i].ent[k]; if (e.kind != 0) continue; const auto& st = lists[i].states[k]; { const auto& dd = lists[i].draws[e.index]; const int inst = rc_world_batch_instance((int)dd.bufferId); const uint8_t* vv = rc_plan_vis(); logf("visdiag: draw %zu batch %u instance %d visible %d tris %u", k, (unsigned)dd.bufferId, inst, inst < 0 ? -1 : (int)(vv[pp[i].visOffset + inst] != 0), (unsigned)dd.indexCount / 3); } logf("visdiag: draw %zu mat %u tris %u depthTest %d write %d func %u flags 0x%x", k, (unsigned)lists[i].draws[e.index].materialId, (unsigned)lists[i].draws[e.index].indexCount / 3, (st.flags & rc::os::OS_DEPTH_TEST) != 0, (st.flags & rc::os::OS_DEPTH_WRITE) != 0, (unsigned)st.depthFunc, (unsigned)st.flags); }} }
    drawNext += (uint32_t)lists[i].ent.size();
  }
  GunPass& gun = w.gun; gun.on = false; prepareGun(w, cam, GUN_SLOT, drawNext, time, gun);
  const double* stageFrames = w.stagesForView(time, false);
  const auto t1 = std::chrono::steady_clock::now();

  // ---- record
  uint32_t objSkipped = 0;
  for (int i = 0; i < nPass && i < GUN_SLOT; ++i) {
    const PlanPass& P = pp[i]; const bool toScreen = P.surface < 0; const int size = toScreen ? 0 : w.targets[P.surface].size; const int rw = toScreen ? sw : size, rh = toScreen ? sh : size;
    const bool glow = toScreen && w.bloom && w.bloom->visible(lists[i]);
    if (glow) {
      const auto& mask = lists[i];
      w.bloom->begin(cb,0);
      recordDraws(w,cb,i,drawBase[i],mask.ent.size(),mask.ent.data(),mask.states.data(),mask.draws.data(),stageFrames,objSkipped,true);
      vkCmdEndRenderPass(cb);
      w.bloom->begin(cb,1);
      w.bloom->filter(cb,0);
      vkCmdEndRenderPass(cb);
    }
    VkClearValue cv[2]; cv[0].color = {{0.f, 0.f, 0.f, 1.f}}; cv[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; w.passSamples = toScreen ? w.sceneSamples : VK_SAMPLE_COUNT_1_BIT; rb.renderPass = !toScreen ? w.rpTarget : w.passSamples == VK_SAMPLE_COUNT_1_BIT ? w.rpScreen : w.rpScene; rb.framebuffer = toScreen ? mainFb : w.targets[P.surface].fb;
    rb.renderArea = {{0, 0}, {(uint32_t)rw, (uint32_t)(toScreen ? framebufferHeight : rh)}}; rb.clearValueCount = 2; rb.pClearValues = cv; vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp = {0, 0, (float)rw, (float)rh, 0, 1}; VkRect2D sc = {{0, 0}, {(uint32_t)rw, (uint32_t)rh}}; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &sc);
    const float bc0[4] = {0, 0, 0, 0}; vkCmdSetBlendConstants(cb, bc0); vkCmdSetDepthBias(cb, 0.f, 0.f, 0.f);
    const Grabbed& L = lists[i];
    recordDraws(w, cb, i, drawBase[i], L.ent.size(), L.ent.data(), L.states.data(), L.draws.data(), stageFrames, objSkipped);
    if (glow) w.bloom->filter(cb,1);
    if (toScreen) recordGun(w, cb, sw, sh, GUN_SLOT, gun);
    if (toScreen && overlay) overlay(cb);
    vkCmdEndRenderPass(cb);
  }
  (void)drawn;
  if (objSkipped && !w.loggedObjects) { w.loggedObjects = true; logf("note: %u object entries in the frame list have no model and are skipped", objSkipped); }
  w.st.objectEntriesSkipped = (int)objSkipped;
  w.st.planMs = std::chrono::duration<double, std::milli>(t1 - t0).count(); w.st.recordMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
}

bool World::recordMinimap(VkCommandBuffer cb, int wPixels, int hPixels, const float box[4],
                          const QcMinimapOut& view, double playerY, double minY,
                          double time, const uint8_t* poses, int nPoses, VkQueryPool timestamps) { ResourceScope own(&m->owned);
  const int x = (int)std::lround(box[0]), y = (int)std::lround(box[1]);
  const int bw = (int)std::lround(box[2]), bh = (int)std::lround(box[3]);
  const int left = std::max(0, x), top = std::max(0, y);
  const int right = std::min(wPixels, x + bw), bottom = std::min(hPixels, y + bh);
  if (bw < 8 || bh < 8 || right <= left || bottom <= top) return false;

  // The core supplies OpenGL clip coordinates. World shaders convert them to Vulkan.
  static_assert(sizeof(Camera) == 440);
  alignas(8) Camera cam{};
  auto* camera = reinterpret_cast<uint8_t*>(&cam);
  if (rc_minimap_live_camera(&view, playerY, minY, camera) != sizeof(cam)) return false;
  Impl& w = *m; w.passSamples = VK_SAMPLE_COUNT_1_BIT;   // drawn with the HUD, in a single-sample pass
  rc_frame_begin();
  const int result = w.worldless ? rc_scene_frame(camera, MINIMAP_LAYER, -1)
                                 : rc_frame_objects(camera, time, poses, nPoses, 0, MINIMAP_LAYER, -1);
  if (result < 0) return false;
  const int count = rc_frame_entry_count();
  const uint8_t* blocks = rc_frame_draw_blocks();
  for (int i = 0; i < count; ++i)
    memcpy(w.drawBuf.ptr + (size_t)(DRAW_CAP + i) * DRAW_STRIDE, blocks + (size_t)i * 192, 192);
  uint8_t* slot = writePass(w, MINIMAP_SLOT, camera);
  *(float*)(slot + 140) = getenv("QRAZY_NC_LINEAR") ? 0.f : 1.f;
  *(float*)(slot + 184) = *(float*)(slot + 188) = (float)time;
  passSwitches(w, slot);
  objPackLights(cam.view);
  memcpy(w.lightBuf.ptr + MINIMAP_SLOT * LIGHT_SLOT, rc_lights_block(), 480);

  const DrawItem* draws = nullptr;
  if (!w.worldless) {
    const uint8_t* packet = rc_packet_ptr();
    const Header* header = reinterpret_cast<const Header*>(packet);
    draws = reinterpret_cast<const DrawItem*>(packet + header->sec[SEC_DRAWS].offset);
  }
  const double* stageFrames = w.stagesForView(time, true);

  if (timestamps) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps, 2);
  VkRect2D scissor = {{left, top}, {(uint32_t)(right - left), (uint32_t)(bottom - top)}};
  VkClearAttachment clear[2] = {};
  clear[0].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  clear[0].clearValue.color = {{10.f / 255, 18.f / 255, 22.f / 255, 1.f}};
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
  uint32_t skipped = 0;
  recordDraws(w, cb, MINIMAP_SLOT, DRAW_CAP, count, reinterpret_cast<const FrameEntry*>(rc_frame_entries()),
              reinterpret_cast<const ObjectState*>(rc_frame_states()), draws, stageFrames, skipped);
  if (timestamps) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps, 3);
  return true;
}

// ---- the !showtriggers overlay (interface 8): rc_trigger_overlay's model record as scene nodes, one per mesh, on the transparent single-sided class 6; fills and edges (line segments) at the core's render orders (rc_trigger_order),
// so the core's sort draws them after the world's translucent surfaces. Built hidden; nothing in it moves.
bool World::buildTriggerOverlay(const std::string& fixes, const std::string& name, bool vql, bool runway) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj) return false; Impl::Obj& o = *w.obj;
  if (!o.trig.empty()) {   // the previous overlay (a mode change): its nodes, buffers and label images go; descriptor sets and material blocks are kept for the next one
    vkDeviceWaitIdle(w.c.dev);
    for (int h : o.trig) { Impl::Obj::Inst& in = o.insts[(size_t)h]; rc_scene_destroy(in.node); objReleaseModel(w, in.model); o.modelOfObjectId[(size_t)h] = -1; }
    o.trig.clear();
  }
  const std::string fx = fixes.empty() ? "{}" : fixes, nm = name.empty() ? "map" : name;   // (the page's defaults, trigger-overlay.js readTriggerRecord)
  char* fp = (char*)rc_alloc((int)fx.size() + 1); memcpy(fp, fx.data(), fx.size()); fp[fx.size()] = 0; char* np = (char*)rc_alloc((int)nm.size() + 1); memcpy(np, nm.data(), nm.size()); np[nm.size()] = 0;
  const int len = runway ? rc_trigger_overlay("", 0, "", 0, 0, 1) : rc_trigger_overlay(fp, (int)fx.size(), np, (int)nm.size(), vql ? 1 : 0, 0);
  if (len < 0) { logf("trigger overlay: %s", rc_model_error()); return false; }
  const std::vector<uint8_t> rec(rc_model_ptr(), rc_model_ptr() + len);   // copied out at once: the next model call replaces it
  const uint8_t* r = rec.data(); const uint32_t nNodes = rd32(r + 12), nMeshes = rd32(r + 16); const uint8_t* mshs = r + 40 + 280 * nNodes; const uint8_t* mats = mshs + 48 * nMeshes; const uint32_t matStride = rd32(r + 4) >= 2 ? 104 : 88;
  int fills = 0, edges = 0; size_t texBytes = 0; static int generation = 0; ++generation;
  for (uint32_t k = 0; k < nMeshes; ++k) {
    const uint8_t* mk = mshs + 48 * k; if (rd32(mk + 16) == 0) continue; const bool line = rd32(mats + matStride * rd32(mk + 12) + 40) == 4;
    const int model = objModelFromRecord(w, "trigger-overlay-" + std::to_string(generation) + "-" + std::to_string(k), "trigger overlay", 1.0, false, false, nullptr, 0, nullptr, nullptr, nullptr, nullptr, (int)k, r); if (model < 0) continue;
    const int h = objAddNode(w, model, 1.0e7, 6); if (h < 0) { objReleaseModel(w, model); break; } const int node = o.insts[(size_t)h].node;   // one sphere round everything: never culled, and every node sorts at the origin as the page's do
    int32_t* order = (int32_t*)rc_scene_array(A_RENDER_ORDER); uint32_t* flags = (uint32_t*)rc_scene_array(A_FLAGS);
    order[node] = rc_trigger_order(line ? 1 : 0); if (line) flags[node] |= NODE_LINES; if (!o.trigShown) flags[node] &= ~2u;
    o.trig.push_back(h); if (line) ++edges; else ++fills; for (const GeoPart& g : o.models[(size_t)model].parts) if (g.hasTex) texBytes += (size_t)g.tex.w * g.tex.h * 4;
  }
  logf("trigger overlay: %d fill meshes, %d edge meshes, %.1f MB of label images (%s)", fills, edges, (double)texBytes / 1048576.0, o.trigShown ? "shown" : "hidden");
  return true;
}
void World::showTriggerOverlay(bool on) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj || w.obj->trigShown == on) return; w.obj->trigShown = on; uint32_t* flags = (uint32_t*)rc_scene_array(A_FLAGS);
  for (int h : w.obj->trig) { const int node = w.obj->insts[(size_t)h].node; if (on) flags[node] |= 2u; else flags[node] &= ~2u; }
}

int World::addPickup(uint32_t weapon, const std::string& glbRel, const char* icons, double size,
                     uint32_t marker, uint32_t glow, double radius, double stretch, int iconCell) { ResourceScope own(&m->owned);
  Impl& w = *m;
  if (!w.obj) return -1;
  g_iconCell = iconCell;
  auto& cache = w.obj->modelByFile;
  if (weapon || !glbRel.empty()) {
    const std::string name = std::to_string(weapon);
    const std::string id = (weapon ? "pickup-weapon:" + name : "pickup-file:" + glbRel + ":" + icons + ":" + std::to_string(iconCell))
                           + "@" + std::to_string(size);
    auto found = cache.find(id);
    int model = found == cache.end() ? -1 : found->second;
    if (found == cache.end()) {
      if (weapon) {
        rc_frame_begin();
        if (rc_model_build(14) >= 0)
          model = objModelFromRecord(w, id, id, size, true, false, nullptr, 0, nullptr, nullptr, name.c_str());
      } else {
        model = objAddPickupFile(w, id, glbRel, size, icons);
      }
      cache[id] = model;
    }
    if (model >= 0) return addPickupNode(w, model, size * 0.9, glow, true);
  }

  const std::string id = "pickup-marker:" + std::to_string(marker) + ":" +
                         std::to_string(radius) + ":" + std::to_string(stretch);
  auto found = cache.find(id);
  int model;
  if (found != cache.end()) {
    model = found->second;
  } else {
    const float r = (float)radius, y = (float)(radius * stretch);
    const std::vector<float> pos = {r, 0, 0, 0, 0, r, -r, 0, 0, 0, 0, -r, 0, y, 0, 0, -y, 0};
    const std::vector<uint32_t> idx = {4, 1, 0, 4, 2, 1, 4, 3, 2, 4, 0, 3,
                                       5, 0, 1, 5, 1, 2, 5, 2, 3, 5, 3, 0};
    double rgb[3];
    for (int c = 0; c < 3; ++c) rgb[c] = srgbToLinear(((marker >> (16 - 8 * c)) & 255) / 255.0);
    model = objBasicModel(w, pos, {}, idx, nullptr, 0, 0, rgb, 1.0, false);
    cache.emplace(id, model);
    logf("pickup marker: #%06x, radius %.1f, Y stretch %.2f", marker, radius, stretch);
  }
  return addPickupNode(w, model, radius * std::max(1.0, stretch), glow, false);
}
void World::setObject(int handle, const double pos[3], double yaw, bool visible, double glowOffsetY) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.obj || handle < 0 || handle >= (int)w.obj->insts.size()) return; const auto& inst = w.obj->insts[handle]; const int node = inst.node;
  double* p = (double*)rc_scene_array(A_POS); double* q = (double*)rc_scene_array(A_QUAT); uint32_t* flags = (uint32_t*)rc_scene_array(A_FLAGS);
  for (int k = 0; k < 3; ++k) p[node * 3 + k] = pos[k];
  if (inst.glowNode >= 0) p[inst.glowNode * 3 + 1] = glowOffsetY;
  q[node * 4] = 0; q[node * 4 + 1] = sin(yaw * 0.5); q[node * 4 + 2] = 0; q[node * 4 + 3] = cos(yaw * 0.5);   // about +y
  if (visible) flags[node] |= 2u; else flags[node] &= ~2u;   // F_VISIBLE
}

}  // namespace nc
