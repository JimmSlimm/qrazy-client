// Native client: parsing of the core's generic GPU records (interface/core_records.h CR_GPU_*, qlrace2 research/FROZEN-CLIENT-PLAN.md step 2).
// No Vulkan and no game knowledge here: each parse* turns one record payload into a plain struct (false = short/malformed payload, the record is skipped).
// nc_gpuexec.cpp builds and runs what these describe. Kept apart so the parsing is testable without a GPU (local/test_gpu_records.cpp).
#pragma once
#include "core_records.h"
#include <cstdint>
#include <cstring>
#include <map>
#include <vector>

namespace nc::gpu {

struct ImageDesc { uint32_t id = 0, format = 0, usage = 0; uint8_t type = 0, samples = 1, mips = 1, sizeMode = 0; uint16_t w = 0, h = 0, layers = 1; };
struct SamplerDesc { uint32_t id = 0; uint8_t mag = 0, min = 0, mipmap = 0, address = 0, compare = 0xFF; float maxLod = 0; };
struct BufferDesc { uint32_t id = 0, usage = 0, size = 0; };
struct UploadDesc { uint8_t kind = 0; uint32_t id = 0, blob = 0, where = 0; };
struct ShaderDesc { uint32_t id = 0, stage = 0, blob = 0; };
struct BindingDesc { uint8_t binding = 0, type = 0, stages = 0; };
struct VertexBindingDesc { uint16_t stride = 0; uint8_t rate = 0; };
struct AttributeDesc { uint8_t location = 0, binding = 0; uint32_t format = 0; uint16_t offset = 0; };
struct PipelineDesc {
  uint32_t id = 0, shader0 = 0, shader1 = 0, depthFormat = 0; uint8_t kind = 0, topology = 3, cull = 0, frontFace = 0, blend = 0, depthCompare = 0xFF, depthWrite = 0, samples = 1, resolve = 0;
  uint16_t pushBytes = 0; std::vector<uint32_t> colourFormats; std::vector<BindingDesc> bindings; std::vector<VertexBindingDesc> vertexBindings; std::vector<AttributeDesc> attributes;
};
struct TargetDesc { uint32_t image = 0; uint8_t load = 0, store = 0; float clear[4] = {0, 0, 0, 0}; };
struct PassDesc { std::vector<TargetDesc> colour; uint32_t depth = 0; uint8_t depthLoad = 2, depthStore = 1; float clearDepth = 1; std::vector<uint32_t> resolve; };
struct BindDesc { uint8_t binding = 0, kind = 0; uint32_t id = 0, sampler = 0; };
struct DrawDesc {
  uint32_t pipeline = 0, indexBuffer = 0, count = 0, instances = 1, first = 0, indirectBuffer = 0, indirectOffset = 0; int32_t vertexOffset = 0; uint8_t indexType = 0, mode = 0;
  std::vector<BindDesc> binds; std::vector<uint32_t> vertexBuffers; uint16_t pushBytes = 0; uint8_t push[256] = {};
};
struct DispatchDesc { uint32_t pipeline = 0, x = 1, y = 1, z = 1; std::vector<BindDesc> binds; uint16_t pushBytes = 0; uint8_t push[256] = {}; };

inline CoreFields fields(const CoreRecord& c) { CoreFields f = {c.payload, c.size, 0, 0}; return f; }
inline bool parseImage(const CoreRecord& c, ImageDesc& d) {
  CoreFields f = fields(c); d.id = core_f32(&f); d.format = core_f32(&f); d.type = core_f8(&f); d.samples = core_f8(&f); d.mips = core_f8(&f); d.usage = core_f32(&f);
  d.w = core_f16(&f); d.h = core_f16(&f); d.layers = core_f16(&f); d.sizeMode = core_f8(&f);
  if (!d.samples) d.samples = 1; if (!d.mips) d.mips = 1; if (!d.layers) d.layers = 1;
  return !f.bad && d.id;
}
inline bool parseSampler(const CoreRecord& c, SamplerDesc& d) {
  CoreFields f = fields(c); d.id = core_f32(&f); d.mag = core_f8(&f); d.min = core_f8(&f); d.mipmap = core_f8(&f); d.address = core_f8(&f); d.compare = core_f8(&f); d.maxLod = core_ffloat(&f);
  return !f.bad && d.id;
}
inline bool parseBuffer(const CoreRecord& c, BufferDesc& d) { CoreFields f = fields(c); d.id = core_f32(&f); d.usage = core_f32(&f); d.size = core_f32(&f); return !f.bad && d.id && d.size; }
inline bool parseUpload(const CoreRecord& c, UploadDesc& d) { CoreFields f = fields(c); d.kind = core_f8(&f); d.id = core_f32(&f); d.blob = core_f32(&f); d.where = core_f32(&f); return !f.bad && d.id; }
inline bool parseShader(const CoreRecord& c, ShaderDesc& d) { CoreFields f = fields(c); d.id = core_f32(&f); d.stage = core_f32(&f); d.blob = core_f32(&f); return !f.bad && d.id; }
inline bool parsePipeline(const CoreRecord& c, PipelineDesc& d) {
  CoreFields f = fields(c);
  d.id = core_f32(&f); d.kind = core_f8(&f); d.shader0 = core_f32(&f); d.shader1 = core_f32(&f); d.topology = core_f8(&f); d.cull = core_f8(&f); d.frontFace = core_f8(&f); d.blend = core_f8(&f);
  d.depthCompare = core_f8(&f); d.depthWrite = core_f8(&f); d.samples = core_f8(&f); d.resolve = core_f8(&f);
  d.colourFormats.resize(core_f8(&f)); for (auto& x : d.colourFormats) x = core_f32(&f);
  d.depthFormat = core_f32(&f); d.pushBytes = core_f16(&f);
  d.bindings.resize(core_f8(&f)); for (auto& b : d.bindings) { b.binding = core_f8(&f); b.type = core_f8(&f); b.stages = core_f8(&f); }
  d.vertexBindings.resize(core_f8(&f)); for (auto& b : d.vertexBindings) { b.stride = core_f16(&f); b.rate = core_f8(&f); }
  d.attributes.resize(core_f8(&f)); for (auto& a : d.attributes) { a.location = core_f8(&f); a.binding = core_f8(&f); a.format = core_f32(&f); a.offset = core_f16(&f); }
  if (!d.samples) d.samples = 1;
  return !f.bad && d.id && d.shader0 && d.pushBytes <= 128;
}
inline bool parsePass(const CoreRecord& c, PassDesc& d) {
  CoreFields f = fields(c);
  d.colour.resize(core_f8(&f)); for (auto& t : d.colour) { t.image = core_f32(&f); t.load = core_f8(&f); t.store = core_f8(&f); for (float& x : t.clear) x = core_ffloat(&f); }
  d.depth = core_f32(&f); d.depthLoad = core_f8(&f); d.depthStore = core_f8(&f); d.clearDepth = core_ffloat(&f);
  d.resolve.resize(core_f8(&f)); for (auto& r : d.resolve) r = core_f32(&f);
  return !f.bad && (d.colour.size() || d.depth) && d.colour.size() <= 8 && (d.resolve.empty() || d.resolve.size() == d.colour.size());
}
inline void parseBinds(CoreFields& f, std::vector<BindDesc>& out) { out.resize(core_f8(&f)); for (auto& b : out) { b.binding = core_f8(&f); b.kind = core_f8(&f); b.id = core_f32(&f); b.sampler = core_f32(&f); } }
inline bool parsePush(CoreFields& f, uint16_t& bytes, uint8_t* push) { bytes = core_f16(&f); const uint8_t* p = core_f_take(&f, bytes); if (!p || bytes > 256) return false; memcpy(push, p, bytes); return true; }
inline bool parseDraw(const CoreRecord& c, DrawDesc& d) {
  CoreFields f = fields(c);
  d.pipeline = core_f32(&f); parseBinds(f, d.binds);
  d.vertexBuffers.resize(core_f8(&f)); for (auto& v : d.vertexBuffers) v = core_f32(&f);
  d.indexBuffer = core_f32(&f); d.indexType = core_f8(&f); d.mode = core_f8(&f);
  d.count = core_f32(&f); d.instances = core_f32(&f); d.first = core_f32(&f); d.vertexOffset = (int32_t)core_f32(&f); d.indirectBuffer = core_f32(&f); d.indirectOffset = core_f32(&f);
  return parsePush(f, d.pushBytes, d.push) && !f.bad && d.pipeline;
}
inline bool parseDispatch(const CoreRecord& c, DispatchDesc& d) {
  CoreFields f = fields(c); d.pipeline = core_f32(&f); parseBinds(f, d.binds); d.x = core_f32(&f); d.y = core_f32(&f); d.z = core_f32(&f);
  return parsePush(f, d.pushBytes, d.push) && !f.bad && d.pipeline;
}

// CR_GPU_BLOB reassembly: a blob is usable once all `total` bytes arrived in order. A chunk at offset 0 restarts the blob.
struct BlobStore {
  struct Blob { uint32_t total = 0; std::vector<uint8_t> bytes; };
  std::map<uint32_t, Blob> blobs;
  bool add(const CoreRecord& c) {
    CoreFields f = fields(c); const uint32_t id = core_f32(&f), total = core_f32(&f), off = core_f32(&f);
    if (f.bad || total > (64u << 20)) return false;
    Blob& b = blobs[id];
    if (off == 0) { b.total = total; b.bytes.clear(); b.bytes.reserve(total); }
    if (off != b.bytes.size() || b.total != total || c.size - 12 > total - off) return false;   // out of order or overlong: wait for a restart at offset 0
    b.bytes.insert(b.bytes.end(), c.payload + 12, c.payload + c.size);
    return true;
  }
  const std::vector<uint8_t>* complete(uint32_t id) const { const auto it = blobs.find(id); return it != blobs.end() && it->second.total && it->second.bytes.size() == it->second.total ? &it->second.bytes : nullptr; }
  void erase(uint32_t id) { blobs.erase(id); }
};

// Step 3: CR_FRAME_VIEW (the core's camera projection, far plane and pass switches for one frame). Fixed sizes: no allocation.
struct FrameViewDesc {
  uint16_t w = 0, h = 0; double fovY = 0, nearZ = 0, farZ = 0, proj[16] = {}; uint32_t planFlags = 0; uint8_t sorted = 0, patches = 0;
  struct Patch { uint16_t offset = 0; float value = 0; } patch[4];
};
inline bool parseFrameView(const CoreRecord& c, FrameViewDesc& d) {
  CoreFields f = fields(c); d.w = core_f16(&f); d.h = core_f16(&f); d.fovY = core_fdouble(&f); d.nearZ = core_fdouble(&f); d.farZ = core_fdouble(&f);
  for (double& v : d.proj) v = core_fdouble(&f);
  d.planFlags = core_f32(&f); d.sorted = core_f8(&f); d.patches = core_f8(&f);
  if (f.bad || d.patches > 4) return false;
  for (uint8_t i = 0; i < d.patches; ++i) { d.patch[i].offset = core_f16(&f); d.patch[i].value = core_ffloat(&f); }
  return !f.bad && d.w && d.h && d.farZ > d.nearZ && d.nearZ > 0;
}

// CR_BULK_RESULT: the answer to one CR_BULK_REQUEST (status 0 ok, 1 unavailable, 2 destination too small).
struct BulkResultDesc { uint8_t what = 0, status = 1; uint64_t bytes = 0, a = 0, b = 0; };
inline uint64_t fieldU64(CoreFields& f) { const uint64_t lo = core_f32(&f); const uint64_t hi = core_f32(&f); return lo | (hi << 32); }
inline bool parseBulkResult(const CoreRecord& c, BulkResultDesc& d) { CoreFields f = fields(c); d.what = core_f8(&f); d.status = core_f8(&f); d.bytes = fieldU64(f); d.a = fieldU64(f); d.b = fieldU64(f); return !f.bad; }
// The CR_BULK_REQUEST payload (what, arg, destination address, capacity) as the core reads it.
inline uint32_t putBulkRequest(uint8_t* buf, uint32_t cap, uint8_t what, uint32_t arg, const void* dst, uint64_t capacity) {
  uint8_t p[25]; CoreWriter w = {p, sizeof p, 0, 0}; const uint64_t a = (uint64_t)(uintptr_t)dst;
  core_w8(&w, what); core_w32(&w, arg); core_w32(&w, (uint32_t)a); core_w32(&w, (uint32_t)(a >> 32)); core_w32(&w, (uint32_t)capacity); core_w32(&w, (uint32_t)(capacity >> 32));
  uint32_t n = 0; core_record_put(buf, cap, &n, CR_BULK_REQUEST, 1, p, w.pos); return n;
}

// CR_SCENE_TABLES: where the core's scene rows are (step 3). Rows are read in place, stepped by the core's stride; a kind whose rows are smaller than this client knows is refused.
struct SceneTables {
  uint8_t op = 0, status = 1;
  struct Table { const uint8_t* p = nullptr; uint32_t count = 0, stride = 0; } t[SC_KINDS];
  uint32_t count(int kind) const { return t[kind].count; }
  template <class R> const R& row(int kind, uint32_t i) const { return *reinterpret_cast<const R*>(t[kind].p + (size_t)i * t[kind].stride); }
  const char* text() const { return reinterpret_cast<const char*>(t[SC_TEXT].p); }
  const ScHead* head() const { return t[SC_HEAD].count ? &row<ScHead>(SC_HEAD, 0) : nullptr; }
};
inline bool parseSceneTables(const CoreRecord& c, SceneTables& d) {
  static const uint16_t need[SC_KINDS] = {0, sizeof(ScHead), 1, sizeof(ScImage), sizeof(ScSampler), sizeof(ScProgram), sizeof(ScAttr), sizeof(ScBinding), sizeof(ScSet), sizeof(ScWrite), sizeof(ScPipeline),
                                          sizeof(ScBuffer), sizeof(ScTarget), sizeof(ScPass), sizeof(ScRow), 1, sizeof(ScQuestion), sizeof(ScSpirv), sizeof(ScObject), sizeof(ScRedo)};
  CoreFields f = fields(c); d = SceneTables(); d.op = core_f8(&f); d.status = core_f8(&f); const uint32_t n = core_f8(&f);
  for (uint32_t i = 0; i < n && !f.bad; ++i) {
    const uint8_t kind = core_f8(&f); const uint32_t stride = core_f16(&f), count = core_f32(&f); const uint64_t at = fieldU64(f);
    if (f.bad || kind == 0 || kind >= SC_KINDS) continue;   // a kind this client does not know
    if (stride < need[kind] || (count && !at)) return false;
    d.t[kind] = {reinterpret_cast<const uint8_t*>((uintptr_t)at), count, stride};
  }
  return !f.bad;
}
// The CR_SCENE_REQUEST record: the op byte, then its input struct's bytes. 0 = does not fit.
inline uint32_t putSceneRequest(uint8_t* buf, uint32_t cap, uint8_t op, const void* in, uint32_t size) {
  uint8_t p[1 + sizeof(ScFrameIn)]; if (size > sizeof p - 1) return 0;
  p[0] = op; if (size) memcpy(p + 1, in, size);
  uint32_t n = 0; core_record_put(buf, cap, &n, CR_SCENE_REQUEST, 1, p, 1 + size); return n;
}

}  // namespace nc::gpu
