// Native client: the generic GPU executor (see nc_gpuexec.h). Mechanics only: barriers, render-pass/framebuffer caches, descriptor writes and readback copies.
// A malformed or unsupported record is logged once and skipped; it never ends the client (no NC_CK on core-described objects).
#include "nc_gpuexec.h"
#include "nc_gpurecords.h"
#include "nc_coreload.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <map>
#include <string>
#include <vector>

namespace nc {
using namespace gpu;

static const uint16_t kExecTypes[] = {CR_LOG, CR_GPU_BLOB, CR_GPU_IMAGE, CR_GPU_SAMPLER, CR_GPU_BUFFER, CR_GPU_UPLOAD, CR_GPU_SHADER, CR_GPU_PIPELINE,
                                      CR_GPU_PASS, CR_GPU_DRAW, CR_GPU_PASS_END, CR_GPU_DISPATCH, CR_GPU_READ, CR_GPU_FREE, CR_GPU_PHASE, CR_FRAME_VIEW, CR_BULK_RESULT, CR_NOTICE, CR_SCENE_TABLES, CR_GPU_SCENE_KEY,   // CR_FRAME_VIEW, CR_BULK_RESULT to CR_SCENE_TABLES are answered to nc_world
                                      CR_HUD_LIST, CR_UI_ACTION,   // answered to nc_hud (step 5)
                                      CR_SOUND_LIST, CR_SOUND_PCM,   // answered to nc_audio (step 6)
                                      CR_HUB_LIST, CR_PAGE_PLAN};   // answered to nc_hub and the hosts' native_match.h (step 7)
void gpuExecutorCaps(uint8_t* out, uint32_t& n, uint32_t cap) {
  for (uint16_t t : kExecTypes) {
    if (cap - n < 4) return;
    out[n++] = (uint8_t)t; out[n++] = (uint8_t)(t >> 8); out[n++] = t == CR_UI_ACTION ? 2 : 1; out[n++] = 0;   // 2: a click with a value, and the core has a replay's pointer
  }
}

// One loud client-log line per CHANGE of state of a core-path feature (never per frame): which record, why it is not running. Allocation-free (stable literals).
void logCoreState(const char* feature, bool core, const char* record, const char* reason) {
  static std::mutex lock; std::lock_guard<std::mutex> guard(lock);   // the page's messages are read on the host's thread
  static struct { const char* feature; int state; } seen[48]; static int n = 0;
  int i = 0; while (i < n && strcmp(seen[i].feature, feature)) ++i;
  if (i == n) { if (n == 48) return; seen[n++] = {feature, -1}; }
  const int now = core ? 1 : 0; if (seen[i].state == now) return; seen[i].state = now;
  if (core) logf("core path: %s: running from the core's records (%s)", feature, record);
  else logf("core path: %s: NOT RUNNING (record %s: %s)", feature, record, reason);
}

namespace {
struct ExImage { ImageDesc d; VkImage img = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; uint32_t w = 0, h = 0; VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; VkImageAspectFlags aspect = 0;
                 bool external = false; VkImageLayout home = VK_IMAGE_LAYOUT_UNDEFINED;
                 VkPipelineStageFlags usedBy = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; VkAccessFlags written = VK_ACCESS_MEMORY_WRITE_BIT; };   // what the last use of the image was: the next barrier waits for exactly that   // external: a client image under a reserved id (never created or freed here)
struct ExBuffer { Buf b; uint32_t usage = 0; };
struct ExPipeline { VkPipeline pipe = VK_NULL_HANDLE; VkPipelineLayout layout = VK_NULL_HANDLE; VkDescriptorSetLayout setLayout = VK_NULL_HANDLE; VkPipelineBindPoint point = VK_PIPELINE_BIND_POINT_GRAPHICS;
                    std::vector<BindingDesc> bindings; uint16_t pushBytes = 0; VkShaderStageFlags pushStages = 0; bool compute = false; };
struct Readback { uint32_t id = 0; uint16_t w = 0, h = 0; };

bool isDepth(uint32_t f) { return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT; }
bool hasStencil(uint32_t f) { return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT; }
// Bytes per texel for uploads; 0 = not uploadable by this client (the upload is skipped and logged).
uint32_t texelBytes(uint32_t f) {
  switch (f) {
    case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_SFLOAT: return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 0;
  }
}
}  // namespace

struct GpuExecutor::Impl {
  const Context* c = nullptr;
  uint32_t frameNo = 0; int screenW = 0, screenH = 0;
  BlobStore blobs;
  std::map<uint32_t, ExImage> images; std::map<uint32_t, ExBuffer> buffers; std::map<uint32_t, VkSampler> samplers; std::map<uint32_t, VkShaderModule> shaders; std::map<uint32_t, ExPipeline> pipelines;
  std::map<std::vector<uint32_t>, VkRenderPass> renderPasses;   // by attachment formats/samples/ops: tracked objects, destroyed with the match
  std::map<std::vector<uint64_t>, VkFramebuffer> framebuffers;  // by views + size; dropped whenever an image is rebuilt or freed
  // per-pass scratch, reused so a pass that runs every frame allocates nothing once warm
  std::vector<uint32_t> rpKey, fmts; std::vector<uint64_t> fbKey; std::vector<VkImageView> views; std::vector<VkClearValue> clears; PassDesc passDesc; DispatchDesc dispatchDesc;
  // step 3: phase-1 records (after the scene) of this frame's output, the client's screen pass, and the scene size image size mode 2 follows
  uint32_t postFrom = 0, postLen = 0, postFrame = UINT32_MAX; VkRenderPass screenPass = VK_NULL_HANDLE; VkFramebuffer screenFb = VK_NULL_HANDLE; int screenPassW = 0, screenPassH = 0;
  const std::function<void(VkCommandBuffer)>* overlay = nullptr; bool screenDrawn = false, phaseFailed = false;   // phaseFailed: a phase-1 pass or draw was skipped
  GpuExecutor::PostInput sent; int sceneW = 0, sceneH = 0;
  FrameViewDesc view; uint32_t viewFrame = UINT32_MAX;   // step 3: the core's CR_FRAME_VIEW of frame viewFrame
  VkDescriptorPool pool = VK_NULL_HANDLE;               // reset each frame (the previous frame's command buffer has finished when frame() runs)
  Buf readBuf; Readback pending; bool readRecorded = false;
  std::vector<uint8_t> in, out; std::vector<DrawDesc> passDraws; std::vector<std::string> warned;
  // step 3: uploads recorded into the frame's command buffer (no queue wait). The staging buffer of an upload is kept until the frame that recorded it has certainly finished.
  struct Retired { Buf b; uint32_t frame; }; std::vector<Retired> retired; static const uint32_t kFramesInFlight = 4;
  // step 3: the in-scene phase (CR_GPU_PHASE 2): draws the client records inside its own scene pass, merged into the world's draw list by (phase, depth key). Sorted at arrival.
  struct SceneDraw { uint8_t phase = 1; double key = 0; DrawDesc d; };
  std::vector<SceneDraw> sceneDraws; uint32_t sceneN = 0; double sceneKeyNow = 0; uint8_t scenePhaseNow = 1; bool sceneKeyed = false;
  VkRenderPass scenePass = VK_NULL_HANDLE; VkSampleCountFlagBits sceneSamples = VK_SAMPLE_COUNT_1_BIT; std::map<uint32_t, PipelineDesc> scenePipes;   // pipelines for the client's scene pass: rebuilt when it changes

  void warn(const char* what, uint32_t id) {
    std::string k = std::string(what) + "#" + std::to_string(id);
    for (const auto& w : warned) if (w == k) return;
    if (warned.size() < 64) warned.push_back(k);
    logf("gpu executor: %s (id %u) skipped", what, id);
  }
  uint32_t memType(uint32_t bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < c->mem.memoryTypeCount; ++i) if ((bits & (1u << i)) && (c->mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
  }
  void dropFramebuffers() { for (auto& f : framebuffers) vkDestroyFramebuffer(c->dev, f.second, nullptr); framebuffers.clear(); }
  void freeImage(ExImage& im) {
    if (im.external) return;   // the client's own image
    if (im.view) vkDestroyImageView(c->dev, im.view, nullptr);
    if (im.img) vkDestroyImage(c->dev, im.img, nullptr);
    if (im.mem) vkFreeMemory(c->dev, im.mem, nullptr);
    im.view = VK_NULL_HANDLE; im.img = VK_NULL_HANDLE; im.mem = VK_NULL_HANDLE; im.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  }
  bool buildImage(ExImage& im) {
    const ImageDesc& d = im.d;
    im.w = d.sizeMode == 1 ? (uint32_t)((uint64_t)screenW * d.w / 256) : d.w; im.h = d.sizeMode == 1 ? (uint32_t)((uint64_t)screenH * d.h / 256) : d.h;
    if (d.sizeMode == 2) { im.w = (uint32_t)(((uint64_t)sceneW * d.w + 255) / 256); im.h = (uint32_t)(((uint64_t)sceneH * d.h + 255) / 256); }   // of the scene (CR_POST_INPUT), rounded up
    if (!im.w) im.w = 1; if (!im.h) im.h = 1;
    const bool cube = d.type == 1; const uint32_t layers = cube ? 6u * (d.layers ? d.layers : 1) : d.layers;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; ci.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0; ci.imageType = VK_IMAGE_TYPE_2D; ci.format = (VkFormat)d.format;
    ci.extent = {im.w, im.h, 1}; ci.mipLevels = d.mips; ci.arrayLayers = layers; ci.samples = (VkSampleCountFlagBits)d.samples; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = d.usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageFormatProperties fp;
    if (vkGetPhysicalDeviceImageFormatProperties(c->pd, ci.format, ci.imageType, ci.tiling, ci.usage, ci.flags, &fp) != VK_SUCCESS || im.w > fp.maxExtent.width || im.h > fp.maxExtent.height ||
        layers > fp.maxArrayLayers || d.mips > fp.maxMipLevels || !(fp.sampleCounts & ci.samples)) { warn("image format/size not supported by this GPU", d.id); return false; }
    if (vkCreateImage(c->dev, &ci, nullptr, &im.img) != VK_SUCCESS) { warn("image creation failed", d.id); return false; }
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(c->dev, im.img, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = mr.size; ai.memoryTypeIndex = memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = memType(mr.memoryTypeBits, 0);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(c->dev, &ai, nullptr, &im.mem) != VK_SUCCESS || vkBindImageMemory(c->dev, im.img, im.mem, 0) != VK_SUCCESS) { warn("image memory", d.id); freeImage(im); return false; }
    im.aspect = isDepth(d.format) ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT : (VkImageAspectFlags)VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; vi.image = im.img; vi.format = ci.format;
    vi.viewType = cube ? (d.layers > 1 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE) : d.type == 2 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vi.subresourceRange = {im.aspect, 0, d.mips, 0, layers};
    if (vkCreateImageView(c->dev, &vi, nullptr, &im.view) != VK_SUCCESS) { warn("image view", d.id); freeImage(im); return false; }
    return true;
  }
  static constexpr VkPipelineStageFlags ANY_SHADER = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
  // Moves an image to the layout of its next use. `shaders`: the shader stages of that use (shader layouts only). Waits only for the image's last use and holds back only the stages of the next one:
  // an all-stages barrier would drain the GPU and keep the HUD's vertex work from overlapping the scene.
  void barrier(VkCommandBuffer cb, ExImage& im, VkImageLayout to, VkPipelineStageFlags shaders = ANY_SHADER) {
    const bool shaderUse = to == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || to == VK_IMAGE_LAYOUT_GENERAL;
    const bool sameLayout = im.layout == to;
    if (sameLayout && (!shaderUse || !(shaders & ~im.usedBy))) return;   // a shader stage the last barrier did not cover still needs one
    VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; VkAccessFlags reads = VK_ACCESS_MEMORY_READ_BIT, writes = VK_ACCESS_MEMORY_WRITE_BIT;
    switch (to) {
      case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; reads = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT; writes = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; break;
      case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL: stages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        reads = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT; writes = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT; break;
      case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: stages = VK_PIPELINE_STAGE_TRANSFER_BIT; reads = 0; writes = VK_ACCESS_TRANSFER_WRITE_BIT; break;
      case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: stages = VK_PIPELINE_STAGE_TRANSFER_BIT; reads = VK_ACCESS_TRANSFER_READ_BIT; writes = 0; break;
      case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: stages = shaders; reads = VK_ACCESS_SHADER_READ_BIT; writes = 0; break;
      case VK_IMAGE_LAYOUT_GENERAL: stages = shaders; reads = VK_ACCESS_SHADER_READ_BIT; writes = VK_ACCESS_SHADER_WRITE_BIT; break;
      default: break;
    }
    const uint32_t layers = im.d.type == 1 ? 6u * im.d.layers : im.d.layers;
    VkImageAspectFlags aspect = im.aspect; if (hasStencil(im.d.format)) aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; b.oldLayout = im.layout; b.newLayout = to; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im.img; b.subresourceRange = {aspect, 0, im.d.mips, 0, layers};
    b.srcAccessMask = sameLayout ? (VkAccessFlags)VK_ACCESS_MEMORY_WRITE_BIT : im.written; b.dstAccessMask = reads | writes;   // same layout: the writer is no longer known (rare), so wait for everything
    vkCmdPipelineBarrier(cb, sameLayout ? (VkPipelineStageFlags)VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : im.usedBy, stages, 0, 0, nullptr, 0, nullptr, 1, &b);
    im.layout = to; im.usedBy = sameLayout ? im.usedBy | stages : stages; im.written = writes;
  }
  void memoryBarrier(VkCommandBuffer cb) {
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER}; b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
  }
  // A render pass for these attachments. Pipelines use the LOAD/STORE variant (render-pass compatibility ignores ops); attachments are moved to their attachment layout
  // by explicit barriers before the pass and stay in it afterwards.
  VkRenderPass renderPass(const std::vector<uint32_t>& colour, uint32_t depth, uint8_t samples, bool resolve, const PassDesc* ops) {
    if (colour.size() == 1 && colour[0] == CR_GPU_FORMAT_SCREEN) return screenPass;   // the client's screen pass (step 3)
    if (colour.size() == 1 && colour[0] == CR_GPU_FORMAT_SCENE) return scenePass;   // the client's scene pass (in-scene phase)
    rpKey.clear(); rpKey.insert(rpKey.end(), colour.begin(), colour.end());
    rpKey.push_back(depth); rpKey.push_back(samples | (resolve ? 0x100u : 0u) | (ops ? 0x200u : 0u));
    if (ops) { for (const auto& t : ops->colour) rpKey.push_back(t.load | (uint32_t)t.store << 8); rpKey.push_back(ops->depthLoad | (uint32_t)ops->depthStore << 8); }
    const auto it = renderPasses.find(rpKey); if (it != renderPasses.end()) return it->second;
    std::vector<VkAttachmentDescription> att; std::vector<VkAttachmentReference> cref, rref; VkAttachmentReference dref = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
    for (size_t i = 0; i < colour.size(); ++i) {
      VkAttachmentDescription a = {}; a.format = (VkFormat)colour[i]; a.samples = (VkSampleCountFlagBits)samples;
      a.loadOp = ops ? (VkAttachmentLoadOp)ops->colour[i].load : VK_ATTACHMENT_LOAD_OP_LOAD; a.storeOp = ops ? (VkAttachmentStoreOp)ops->colour[i].store : VK_ATTACHMENT_STORE_OP_STORE;
      a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      cref.push_back({(uint32_t)att.size(), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}); att.push_back(a);
    }
    if (depth) {
      VkAttachmentDescription a = {}; a.format = (VkFormat)depth; a.samples = (VkSampleCountFlagBits)samples;
      a.loadOp = ops ? (VkAttachmentLoadOp)ops->depthLoad : VK_ATTACHMENT_LOAD_OP_LOAD; a.storeOp = ops ? (VkAttachmentStoreOp)ops->depthStore : VK_ATTACHMENT_STORE_OP_STORE;
      a.stencilLoadOp = a.loadOp; a.stencilStoreOp = a.storeOp; a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      dref = {(uint32_t)att.size(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}; att.push_back(a);
    }
    if (resolve) for (size_t i = 0; i < colour.size(); ++i) {
      VkAttachmentDescription a = {}; a.format = (VkFormat)colour[i]; a.samples = VK_SAMPLE_COUNT_1_BIT; a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      rref.push_back({(uint32_t)att.size(), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}); att.push_back(a);
    }
    VkSubpassDescription sp = {}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = (uint32_t)cref.size(); sp.pColorAttachments = cref.data();
    sp.pResolveAttachments = resolve ? rref.data() : nullptr; sp.pDepthStencilAttachment = depth ? &dref : nullptr;
    VkRenderPassCreateInfo ci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO}; ci.attachmentCount = (uint32_t)att.size(); ci.pAttachments = att.data(); ci.subpassCount = 1; ci.pSubpasses = &sp;
    VkRenderPass rp = VK_NULL_HANDLE;
    if (vkCreateRenderPass(c->dev, &ci, nullptr, &rp) != VK_SUCCESS) return VK_NULL_HANDLE;
    renderPasses[rpKey] = rp;
    return rp;
  }

  // ---- resource records (built as they arrive, before any pass of this frame is recorded)
  void onImage(const CoreRecord& r) {
    ImageDesc d; if (!parseImage(r, d)) return warn("malformed image record", 0);
    if (d.id >= CR_GPU_SCENE_COLOUR && d.id <= CR_GPU_SCREEN) return warn("image record uses a reserved id", d.id);
    auto it = images.find(d.id); if (it != images.end()) { freeImage(it->second); dropFramebuffers(); }
    ExImage& im = images[d.id]; im.d = d;
    if (!buildImage(im)) images.erase(d.id);
  }
  void onSampler(const CoreRecord& r) {
    SamplerDesc d; if (!parseSampler(r, d)) return warn("malformed sampler record", 0);
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO}; ci.magFilter = (VkFilter)d.mag; ci.minFilter = (VkFilter)d.min; ci.mipmapMode = (VkSamplerMipmapMode)d.mipmap;
    ci.addressModeU = ci.addressModeV = ci.addressModeW = (VkSamplerAddressMode)d.address; ci.maxLod = d.maxLod;
    if (d.compare != 0xFF) { ci.compareEnable = VK_TRUE; ci.compareOp = (VkCompareOp)d.compare; }
    VkSampler s = VK_NULL_HANDLE;
    if (vkCreateSampler(c->dev, &ci, nullptr, &s) != VK_SUCCESS) return warn("sampler creation failed", d.id);
    samplers[d.id] = s;   // a replaced sampler is left to the match's teardown (tracked objects have no single destroy)
  }
  void onBuffer(const CoreRecord& r) {
    BufferDesc d; if (!parseBuffer(r, d)) return warn("malformed buffer record", 0);
    auto it = buffers.find(d.id); if (it != buffers.end()) { vkDestroyBuffer(c->dev, it->second.b.buf, nullptr); vkFreeMemory(c->dev, it->second.b.mem, nullptr); buffers.erase(it); }
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; ci.size = d.size; ci.usage = d.usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT; ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ExBuffer eb; eb.usage = d.usage; eb.b.size = d.size;
    if (vkCreateBuffer(c->dev, &ci, nullptr, &eb.b.buf) != VK_SUCCESS) return warn("buffer creation failed", d.id);
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(c->dev, eb.b.buf, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = mr.size; ai.memoryTypeIndex = memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(c->dev, &ai, nullptr, &eb.b.mem) != VK_SUCCESS) { vkDestroyBuffer(c->dev, eb.b.buf, nullptr); return warn("buffer memory", d.id); }
    if (vkBindBufferMemory(c->dev, eb.b.buf, eb.b.mem, 0) != VK_SUCCESS || vkMapMemory(c->dev, eb.b.mem, 0, VK_WHOLE_SIZE, 0, (void**)&eb.b.ptr) != VK_SUCCESS) {
      vkDestroyBuffer(c->dev, eb.b.buf, nullptr); vkFreeMemory(c->dev, eb.b.mem, nullptr); return warn("buffer map", d.id);
    }
    buffers[d.id] = eb;
  }
  void onUpload(VkCommandBuffer cb, const CoreRecord& r) {
    UploadDesc d; if (!parseUpload(r, d)) return warn("malformed upload record", 0);
    const std::vector<uint8_t>* data = blobs.complete(d.blob); if (!data) return warn("upload of an incomplete blob", d.blob);
    if (d.kind == 0) {
      auto it = buffers.find(d.id); if (it == buffers.end() || d.where > it->second.b.size || data->size() > it->second.b.size - d.where) return warn("buffer upload out of range", d.id);
      memcpy(it->second.b.ptr + d.where, data->data(), data->size());
      return;
    }
    auto it = images.find(d.id); if (it == images.end()) return warn("upload to an unknown image", d.id);
    ExImage& im = it->second; const uint32_t mip = d.where & 0xFF, layer = d.where >> 8, tb = texelBytes(im.d.format);
    const uint32_t w = std::max(1u, im.w >> mip), h = std::max(1u, im.h >> mip);
    const uint32_t layers = im.d.type == 1 ? 6u * im.d.layers : im.d.layers;
    if (!tb || mip >= im.d.mips || layer >= layers || im.d.samples != 1 || data->size() < (size_t)w * h * tb) return warn("image upload not possible (format, level or size)", d.id);
    Buf staging = makeBuf(*c, (size_t)w * h * tb, VK_BUFFER_USAGE_TRANSFER_SRC_BIT); memcpy(staging.ptr, data->data(), (size_t)w * h * tb);
    // recorded into this frame's command buffer (outside any render pass): the queue is never waited on during play; the staging buffer is retired kFramesInFlight frames later
    barrier(cb, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy cp = {}; cp.imageSubresource = {im.aspect, mip, layer, 1}; cp.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(cb, staging.buf, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    barrier(cb, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    retired.push_back({staging, frameNo});
  }
  void reapStaging(bool all) {
    size_t keep = 0;
    for (size_t i = 0; i < retired.size(); ++i) {
      if (all || frameNo - retired[i].frame >= kFramesInFlight) { vkDestroyBuffer(c->dev, retired[i].b.buf, nullptr); vkFreeMemory(c->dev, retired[i].b.mem, nullptr); }
      else retired[keep++] = retired[i];
    }
    retired.resize(keep);
  }
  void onShader(const CoreRecord& r) {
    ShaderDesc d; if (!parseShader(r, d)) return warn("malformed shader record", 0);
    const std::vector<uint8_t>* spv = blobs.complete(d.blob); if (!spv || spv->size() < 20 || spv->size() % 4) return warn("shader blob missing or not SPIR-V", d.id);
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; std::vector<uint32_t> words(spv->size() / 4); memcpy(words.data(), spv->data(), spv->size());
    ci.codeSize = spv->size(); ci.pCode = words.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(c->dev, &ci, nullptr, &mod) != VK_SUCCESS) return warn("shader module creation failed", d.id);
    shaders[d.id] = mod;
  }
  void onPipeline(const CoreRecord& r) {
    PipelineDesc d; if (!parsePipeline(r, d)) return warn("malformed pipeline record", 0);
    if (d.kind == 0 && d.colourFormats.size() == 1 && d.colourFormats[0] == CR_GPU_FORMAT_SCENE) scenePipes[d.id] = d;   // kept: rebuilt when the client's scene pass changes
    buildPipeline(d);
  }
  void buildPipeline(const PipelineDesc& d) {
    const auto s0 = shaders.find(d.shader0); const auto s1 = d.shader1 ? shaders.find(d.shader1) : shaders.end();
    if (s0 == shaders.end() || (d.shader1 && s1 == shaders.end())) return warn("pipeline names a missing shader", d.id);
    ExPipeline p; p.compute = d.kind == 1; p.point = p.compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS; p.bindings = d.bindings; p.pushBytes = d.pushBytes;
    p.pushStages = p.compute ? (VkShaderStageFlags)VK_SHADER_STAGE_COMPUTE_BIT : (VkShaderStageFlags)VK_SHADER_STAGE_ALL_GRAPHICS;
    std::vector<VkDescriptorSetLayoutBinding> lb;
    for (const auto& b : d.bindings) { VkDescriptorSetLayoutBinding x = {}; x.binding = b.binding; x.descriptorType = (VkDescriptorType)b.type; x.descriptorCount = 1; x.stageFlags = b.stages; lb.push_back(x); }
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; li.bindingCount = (uint32_t)lb.size(); li.pBindings = lb.data();
    if (vkCreateDescriptorSetLayout(c->dev, &li, nullptr, &p.setLayout) != VK_SUCCESS) return warn("descriptor layout", d.id);
    VkPushConstantRange pr = {p.pushStages, 0, d.pushBytes};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; pl.setLayoutCount = 1; pl.pSetLayouts = &p.setLayout; pl.pushConstantRangeCount = d.pushBytes ? 1 : 0; pl.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(c->dev, &pl, nullptr, &p.layout) != VK_SUCCESS) return warn("pipeline layout", d.id);
    if (p.compute) {
      VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO}; ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}; ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = s0->second; ci.stage.pName = "main"; ci.layout = p.layout;
      if (!vkCreateComputePipelines || vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p.pipe) != VK_SUCCESS) return warn("compute pipeline creation failed", d.id);
    } else {
      const VkRenderPass rp = renderPass(d.colourFormats, d.depthFormat, d.samples, d.resolve != 0, nullptr);
      if (!rp) return warn("render pass for pipeline", d.id);
      VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
      st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = s0->second; st[0].pName = "main";
      if (d.shader1) { st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = s1->second; st[1].pName = "main"; }
      std::vector<VkVertexInputBindingDescription> vb; for (size_t i = 0; i < d.vertexBindings.size(); ++i) vb.push_back({(uint32_t)i, d.vertexBindings[i].stride, (VkVertexInputRate)d.vertexBindings[i].rate});
      std::vector<VkVertexInputAttributeDescription> va; for (const auto& a : d.attributes) va.push_back({a.location, a.binding, (VkFormat)a.format, a.offset});
      VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO}; vi.vertexBindingDescriptionCount = (uint32_t)vb.size(); vi.pVertexBindingDescriptions = vb.data();
      vi.vertexAttributeDescriptionCount = (uint32_t)va.size(); vi.pVertexAttributeDescriptions = va.data();
      VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = (VkPrimitiveTopology)d.topology;
      VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
      VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = d.cull; rs.frontFace = (VkFrontFace)d.frontFace; rs.lineWidth = 1;
      VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = d.colourFormats.size() == 1 && d.colourFormats[0] == CR_GPU_FORMAT_SCENE ? sceneSamples : (VkSampleCountFlagBits)d.samples;
      VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO}; ds.depthTestEnable = d.depthCompare != 0xFF; ds.depthWriteEnable = d.depthWrite != 0;
      ds.depthCompareOp = d.depthCompare != 0xFF ? (VkCompareOp)d.depthCompare : VK_COMPARE_OP_ALWAYS;
      std::vector<VkPipelineColorBlendAttachmentState> ba(d.colourFormats.size());
      for (auto& b : ba) {
        b = {}; b.colorWriteMask = 0xF; b.blendEnable = d.blend != 0; b.colorBlendOp = b.alphaBlendOp = VK_BLEND_OP_ADD;
        b.srcColorBlendFactor = d.blend == 1 ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE; b.dstColorBlendFactor = d.blend == 2 ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        b.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; b.dstAlphaBlendFactor = d.blend == 2 ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      }
      VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = (uint32_t)ba.size(); cb.pAttachments = ba.data();
      const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
      VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}; ci.stageCount = d.shader1 ? 2 : 1; ci.pStages = st; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia;
      ci.pViewportState = &vp; ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &ds; ci.pColorBlendState = &cb; ci.pDynamicState = &dy; ci.layout = p.layout; ci.renderPass = rp;
      if (vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p.pipe) != VK_SUCCESS) return warn("graphics pipeline creation failed", d.id);
    }
    auto old = pipelines.find(d.id); if (old != pipelines.end() && old->second.compute && old->second.pipe) vkDestroyPipeline(c->dev, old->second.pipe, nullptr);
    pipelines[d.id] = p;
  }
  void onFree(const CoreRecord& r) {
    CoreFields f = fields(r); const uint8_t kind = core_f8(&f); const uint32_t id = core_f32(&f); if (f.bad) return;
    if (kind == 0) { auto it = images.find(id); if (it != images.end() && !it->second.external) { freeImage(it->second); images.erase(it); dropFramebuffers(); } }
    else if (kind == 1) { auto it = buffers.find(id); if (it != buffers.end()) { vkDestroyBuffer(c->dev, it->second.b.buf, nullptr); vkFreeMemory(c->dev, it->second.b.mem, nullptr); buffers.erase(it); } }
    else if (kind == 2) samplers.erase(id);   // samplers, shader modules and graphics pipelines are tracked objects: they go with the match's teardown
    else if (kind == 3) shaders.erase(id);
    else if (kind == 4) { auto it = pipelines.find(id); if (it != pipelines.end()) { if (it->second.compute && it->second.pipe) vkDestroyPipeline(c->dev, it->second.pipe, nullptr); pipelines.erase(it); } }
    else if (kind == 5) blobs.erase(id);
  }

  // ---- frame records
  VkDescriptorSet bindSet(VkCommandBuffer cb, const ExPipeline& p, const std::vector<BindDesc>& binds, uint32_t id) {
    if (p.bindings.empty()) return VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; ai.descriptorPool = pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &p.setLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(c->dev, &ai, &set) != VK_SUCCESS) { warn("descriptor pool exhausted this frame", id); return VK_NULL_HANDLE; }
    VkDescriptorImageInfo ii[16]; VkDescriptorBufferInfo bi[16]; VkWriteDescriptorSet w[16]; uint32_t n = 0;
    for (const auto& b : binds) {
      if (n >= 16) break;
      VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM; for (const auto& lb : p.bindings) if (lb.binding == b.binding) type = (VkDescriptorType)lb.type;
      if (type == VK_DESCRIPTOR_TYPE_MAX_ENUM) continue;
      w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; w[n].dstSet = set; w[n].dstBinding = b.binding; w[n].descriptorCount = 1; w[n].descriptorType = type;
      if (b.kind == 1) {
        auto it = buffers.find(b.id); if (it == buffers.end()) { failPass("draw binds a missing buffer", b.id); continue; }
        bi[n] = {it->second.b.buf, 0, VK_WHOLE_SIZE}; w[n].pBufferInfo = &bi[n];
      } else {
        auto it = images.find(b.id); if (it == images.end()) { failPass("draw binds a missing image", b.id); continue; }
        auto s = samplers.find(b.sampler);
        ii[n] = {s != samplers.end() ? s->second : VK_NULL_HANDLE, it->second.view, b.kind == 2 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; w[n].pImageInfo = &ii[n];
        if (type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && !ii[n].sampler) { failPass("draw binds a missing sampler", b.sampler); continue; }
      }
      ++n;
    }
    if (n) vkUpdateDescriptorSets(c->dev, n, w, 0, nullptr);
    vkCmdBindDescriptorSets(cb, p.point, p.layout, 0, 1, &set, 0, nullptr);
    return set;
  }
  // Moves every image a draw/dispatch reads to its shader layout (outside the render pass).
  void prepareBinds(VkCommandBuffer cb, const std::vector<BindDesc>& binds, uint32_t pipeline) {
    const auto pit = pipelines.find(pipeline);
    for (const auto& b : binds) {
      if (b.kind == 1) continue;
      VkPipelineStageFlags shaders = 0;
      if (pit != pipelines.end()) for (const auto& x : pit->second.bindings) if (x.binding == b.binding) {
        if (x.stages & VK_SHADER_STAGE_VERTEX_BIT) shaders |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
        if (x.stages & VK_SHADER_STAGE_FRAGMENT_BIT) shaders |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        if (x.stages & VK_SHADER_STAGE_COMPUTE_BIT) shaders |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      }
      if (!shaders) shaders = ANY_SHADER;
      auto it = images.find(b.id); if (it != images.end()) barrier(cb, it->second, b.kind == 2 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, shaders);
    }
  }
  void failPass(const char* what, uint32_t id) { phaseFailed = true; warn(what, id); }
  // One draw into the render pass that is open (the core's own pass, or the client's scene pass for the in-scene phase).
  void recordDraw(VkCommandBuffer cb, const DrawDesc& d) {
      auto pit = pipelines.find(d.pipeline); if (pit == pipelines.end() || pit->second.compute) { phaseFailed = true; warn("draw names a missing graphics pipeline", d.pipeline); return; }
      const ExPipeline& p = pit->second;
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipe);
      if (!bindSet(cb, p, d.binds, d.pipeline) && !p.bindings.empty()) { phaseFailed = true; return; }
      if (d.pushBytes && p.pushBytes) vkCmdPushConstants(cb, p.layout, p.pushStages, 0, std::min<uint32_t>(d.pushBytes, p.pushBytes), d.push);
      bool ok = true;
      for (size_t v = 0; v < d.vertexBuffers.size() && ok; ++v) { auto b = buffers.find(d.vertexBuffers[v]); if (b == buffers.end()) ok = false; else { const VkDeviceSize off = 0; vkCmdBindVertexBuffers(cb, (uint32_t)v, 1, &b->second.b.buf, &off); } }
      if (!ok) { phaseFailed = true; warn("draw names a missing vertex buffer", d.pipeline); return; }
      const ExBuffer* ib = nullptr; if (d.indexBuffer) { auto b = buffers.find(d.indexBuffer); if (b == buffers.end()) { warn("draw names a missing index buffer", d.indexBuffer); return; } ib = &b->second; }
      if (ib) vkCmdBindIndexBuffer(cb, ib->b.buf, 0, d.indexType ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
      if (d.mode == 1) {
        auto b = buffers.find(d.indirectBuffer); if (b == buffers.end()) { warn("draw names a missing indirect buffer", d.indirectBuffer); return; }
        if (ib) vkCmdDrawIndexedIndirect(cb, b->second.b.buf, d.indirectOffset, d.count, sizeof(VkDrawIndexedIndirectCommand));
        else vkCmdDrawIndirect(cb, b->second.b.buf, d.indirectOffset, d.count, sizeof(VkDrawIndirectCommand));
      } else if (ib) vkCmdDrawIndexed(cb, d.count, d.instances, d.first, d.vertexOffset, 0);
      else vkCmdDraw(cb, d.count, d.instances, d.first, 0);
  }
  void runPass(VkCommandBuffer cb, const PassDesc& pd, size_t drawCount) {
    for (size_t i = 0; i < drawCount; ++i) prepareBinds(cb, passDraws[i].binds, passDraws[i].pipeline);
    const bool screen = pd.colour.size() == 1 && pd.colour[0].image == CR_GPU_SCREEN;   // step 3: the client's screen pass, its HUD after the core's draws
    if (screen && (!screenPass || !screenFb || screenDrawn)) return failPass("screen pass outside the post phase (or twice)", 0);
    fmts.clear(); views.clear(); uint32_t w = 0, h = 0, depthFmt = 0; uint8_t samples = 1;
    VkRenderPass rp = VK_NULL_HANDLE; VkFramebuffer fb = VK_NULL_HANDLE;
    if (screen) { rp = screenPass; fb = screenFb; w = (uint32_t)screenPassW; h = (uint32_t)screenPassH; clears.resize(2); memcpy(clears[0].color.float32, pd.colour[0].clear, sizeof(float) * 4); clears[1].depthStencil = {1.0f, 0}; }
    else {
    for (const auto& t : pd.colour) {
      auto it = images.find(t.image); if (it == images.end()) return failPass("pass targets a missing image", t.image);
      ExImage& im = it->second; if (t.load != VK_ATTACHMENT_LOAD_OP_LOAD) im.layout = VK_IMAGE_LAYOUT_UNDEFINED;   // its old content is not kept
      barrier(cb, im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); fmts.push_back(im.d.format); views.push_back(im.view); w = im.w; h = im.h; samples = im.d.samples;
    }
    if (pd.depth) {
      auto it = images.find(pd.depth); if (it == images.end()) return failPass("pass depth is a missing image", pd.depth);
      ExImage& im = it->second; if (pd.depthLoad != VK_ATTACHMENT_LOAD_OP_LOAD) im.layout = VK_IMAGE_LAYOUT_UNDEFINED;
      barrier(cb, im, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL); depthFmt = im.d.format; views.push_back(im.view); if (!w) { w = im.w; h = im.h; samples = im.d.samples; }
    }
    for (uint32_t rid : pd.resolve) {
      auto it = images.find(rid); if (it == images.end()) return failPass("pass resolves into a missing image", rid);
      it->second.layout = VK_IMAGE_LAYOUT_UNDEFINED; barrier(cb, it->second, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); views.push_back(it->second.view);
    }
    rp = renderPass(fmts, depthFmt, samples, !pd.resolve.empty(), &pd);
    if (!rp) return failPass("render pass creation failed", 0);
    fbKey.clear(); for (VkImageView v : views) fbKey.push_back((uint64_t)(uintptr_t)v); fbKey.push_back((uint64_t)w << 32 | h); fbKey.push_back((uint64_t)(uintptr_t)rp);
    auto fit = framebuffers.find(fbKey);
    if (fit != framebuffers.end()) fb = fit->second;
    else {
      VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO}; fi.renderPass = rp; fi.attachmentCount = (uint32_t)views.size(); fi.pAttachments = views.data(); fi.width = w; fi.height = h; fi.layers = 1;
      if (vkCreateFramebuffer(c->dev, &fi, nullptr, &fb) != VK_SUCCESS) return failPass("framebuffer creation failed", 0);
      framebuffers[fbKey] = fb;
    }
    clears.assign(views.size(), VkClearValue{});
    for (size_t i = 0; i < pd.colour.size(); ++i) memcpy(clears[i].color.float32, pd.colour[i].clear, sizeof(float) * 4);
    if (pd.depth) clears[pd.colour.size()].depthStencil = {pd.clearDepth, 0};
    }
    VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; rb.renderPass = rp; rb.framebuffer = fb; rb.renderArea.extent = {w, h}; rb.clearValueCount = (uint32_t)clears.size(); rb.pClearValues = clears.data();
    vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport vp = {0, 0, (float)w, (float)h, 0, 1}; const VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &sc);
    for (size_t i = 0; i < drawCount; ++i) recordDraw(cb, passDraws[i]);
    if (screen && !phaseFailed) { screenDrawn = true; if (overlay && *overlay) (*overlay)(cb); }   // a skipped draw: no HUD here, the client's own post pass redraws the frame
    vkCmdEndRenderPass(cb);
  }
  void runDispatch(VkCommandBuffer cb, const DispatchDesc& d) {
    auto pit = pipelines.find(d.pipeline); if (pit == pipelines.end() || !pit->second.compute) return warn("dispatch names a missing compute pipeline", d.pipeline);
    prepareBinds(cb, d.binds, d.pipeline); memoryBarrier(cb);
    const ExPipeline& p = pit->second;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipe);
    bindSet(cb, p, d.binds, d.pipeline);
    if (d.pushBytes && p.pushBytes) vkCmdPushConstants(cb, p.layout, p.pushStages, 0, std::min<uint32_t>(d.pushBytes, p.pushBytes), d.push);
    vkCmdDispatch(cb, d.x, d.y, d.z);
    memoryBarrier(cb);
  }
  void requestRead(VkCommandBuffer cb, const CoreRecord& r) {
    CoreFields f = fields(r); const uint32_t id = core_f32(&f); if (f.bad) return;
    auto it = images.find(id);
    if (it == images.end() || it->second.d.samples != 1 || texelBytes(it->second.d.format) != 4 || it->second.w > 64 || it->second.h > 64 || !(it->second.d.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || readRecorded)
      return warn("read of an image this client cannot copy back (RGBA8, one sample, at most 64 x 64, transfer source)", id);
    ExImage& im = it->second;
    barrier(cb, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy cp = {}; cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; cp.imageExtent = {im.w, im.h, 1};
    vkCmdCopyImageToBuffer(cb, im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readBuf.buf, 1, &cp);
    VkBufferMemoryBarrier hb = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER}; hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;   // the fence alone does not make it visible to the host
    hb.srcQueueFamilyIndex = hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; hb.buffer = readBuf.buf; hb.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb, 0, nullptr);
    pending = {id, (uint16_t)im.w, (uint16_t)im.h}; readRecorded = true;
  }
  static bool sceneBefore(const SceneDraw& a, const SceneDraw& b) { return a.phase != b.phase ? a.phase < b.phase : a.phase == 2 && a.key > b.key; }   // phase order; transparent far (larger key) first
  // After the in-scene records arrived (outside any render pass): every image they read moves to its shader layout.
  void sceneReady(VkCommandBuffer cb) { for (uint32_t i = 0; i < sceneN; ++i) prepareBinds(cb, sceneDraws[i].d.binds, sceneDraws[i].d.pipeline); }
  // Runs records from r: phase 0 stops at CR_GPU_PHASE and remembers where phase 1 starts; phase 1 runs to the end.
  void runRecords(VkCommandBuffer cb, CoreRecordReader& r, int phase) {
    CoreRecord rec;
    while (core_record_next(&r, &rec)) {
      if (rec.version != 1) continue;   // a newer version of a known type: skipped by size
      switch (rec.type) {
      case CR_GPU_PHASE:
        if (phase == 0 && rec.size >= 1 && rec.payload[0] == 2) {   // the in-scene phase: its records run now (resources) and its draws are kept for the client's scene pass; then on to phase 1
          CoreRecordReader scan = r; CoreRecord nx; uint32_t end = r.len;
          while (core_record_next(&scan, &nx)) if (nx.type == CR_GPU_PHASE) { end = scan.pos - CORE_RECORD_HEADER - nx.size; break; }
          CoreRecordReader sub = {r.data, end, r.pos}; sceneN = 0; sceneKeyed = false; runRecords(cb, sub, 2); r.pos = end; sceneReady(cb);
          break;
        }
        if (phase == 0 && rec.size >= 1 && rec.payload[0] == 1) { postFrom = r.pos; postLen = r.len; postFrame = frameNo; return; }
        warn("unknown or repeated phase", rec.size ? rec.payload[0] : 0); return;
      case CR_GPU_SCENE_KEY: if (phase == 2 && rec.size >= 9) { CoreFields f = fields(rec); scenePhaseNow = core_f8(&f); sceneKeyNow = core_fdouble(&f); sceneKeyed = !f.bad && scenePhaseNow <= 2; } break;
      case CR_GPU_DRAW:
        if (phase != 2) break;   // outside a pass a draw has nothing to belong to
        if (!sceneKeyed) { warn("in-scene draw without its CR_GPU_SCENE_KEY", 0); break; }
        sceneKeyed = false;
        if (sceneN == sceneDraws.size()) sceneDraws.resize(sceneN ? sceneN * 2 : 8);
        if (!parseDraw(rec, sceneDraws[sceneN].d)) { warn("malformed in-scene draw record", 0); break; }
        sceneDraws[sceneN].phase = scenePhaseNow; sceneDraws[sceneN].key = sceneKeyNow;
        for (uint32_t i = sceneN; i > 0 && sceneBefore(sceneDraws[i], sceneDraws[i - 1]); --i) std::swap(sceneDraws[i], sceneDraws[i - 1]);   // insertion sort: stable, allocation-free (the lists are small)
        ++sceneN; break;

      case CR_FRAME_VIEW: if (parseFrameView(rec, view)) viewFrame = frameNo; else warn("malformed frame view", 0); break;
      case CR_LOG: logf("core: %.*s", (int)strnlen((const char*)rec.payload, rec.size), (const char*)rec.payload); break;
      case CR_GPU_BLOB: if (!blobs.add(rec)) warn("blob chunk out of order", 0); break;
      case CR_GPU_IMAGE: onImage(rec); break;
      case CR_GPU_SAMPLER: onSampler(rec); break;
      case CR_GPU_BUFFER: onBuffer(rec); break;
      case CR_GPU_UPLOAD: onUpload(cb, rec); break;
      case CR_GPU_SHADER: onShader(rec); break;
      case CR_GPU_PIPELINE: onPipeline(rec); break;
      case CR_GPU_FREE: onFree(rec); break;
      case CR_GPU_READ: requestRead(cb, rec); break;
      case CR_GPU_DISPATCH: if (parseDispatch(rec, dispatchDesc)) runDispatch(cb, dispatchDesc); else warn("malformed dispatch record", 0); break;
      case CR_GPU_PASS: {
        PassDesc& pd = passDesc; const bool ok = parsePass(rec, pd);
        size_t draws = 0; CoreRecord dr; bool ended = false;
        while (core_record_next(&r, &dr)) {   // the pass's draws, up to its end marker
          if (dr.type == CR_GPU_PASS_END && dr.version == 1) { ended = true; break; }
          if (dr.type != CR_GPU_DRAW || dr.version != 1) continue;
          if (draws == passDraws.size()) passDraws.resize(draws * 2);
          if (parseDraw(dr, passDraws[draws])) ++draws; else warn("malformed draw record", 0);
        }
        if (!ended) failPass("pass without its end marker in this frame's records (not run)", 0);
        else if (ok) runPass(cb, pd, draws); else failPass("malformed pass record", 0);
        break;
      }
      default: break;   // a type this client does not run (it never announced it): skipped by size
    }
  }
  }
};

GpuExecutor::GpuExecutor() : m(std::make_unique<Impl>()) {}
GpuExecutor::~GpuExecutor() = default;

void GpuExecutor::init(const Context& c) {
  m->c = &c; m->frameNo = 0;
  VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 512}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 256}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 128},
                                  {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 128}, {VK_DESCRIPTOR_TYPE_SAMPLER, 64}};
  VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; pi.maxSets = 256; pi.poolSizeCount = (uint32_t)(sizeof sizes / sizeof sizes[0]); pi.pPoolSizes = sizes;
  if (vkCreateDescriptorPool(c.dev, &pi, nullptr, &m->pool) != VK_SUCCESS) m->pool = VK_NULL_HANDLE;
  m->readBuf = makeBuf(c, 64 * 64 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  m->in.resize(CORE_RECORD_HEADER * 4 + 8 + 8 + 64 * 64 * 4 + 16 + 128);   // frame marker, readback, post input, view input
  m->out.resize(64 * 1024); m->passDraws.resize(8);
}

void GpuExecutor::frame(VkCommandBuffer cb, int screenW, int screenH, const PostInput* post, const ViewInput* view) {
  Impl& w = *m;
  w.viewFrame = UINT32_MAX;
  w.postFrame = UINT32_MAX;   // last frame's phase-1 records never run again
  w.sceneN = 0;   // and last frame's in-scene draws
  if (w.c) w.reapStaging(false);
  if (!w.c || !w.pool || !vkResetDescriptorPool) return;
  if (post && post->on && (post->w != w.sceneW || post->h != w.sceneH)) {   // scene-relative images (size mode 2) follow the new scene size
    w.sceneW = post->w; w.sceneH = post->h;
    for (auto& im : w.images) if (im.second.d.sizeMode == 2 && !im.second.external) { w.freeImage(im.second); w.buildImage(im.second); }
    w.dropFramebuffers();
  }
  if ((screenW != w.screenW || screenH != w.screenH) && w.frameNo) {   // screen-relative images follow the new size
    w.screenW = screenW; w.screenH = screenH;
    for (auto& im : w.images) if (im.second.d.sizeMode == 1) { w.freeImage(im.second); w.buildImage(im.second); }
    w.dropFramebuffers();
  }
  w.screenW = screenW; w.screenH = screenH;
  // this frame's events: the frame marker, then last frame's readback (its command buffer has finished: frame() runs after the client reset it)
  uint32_t n = 0; uint8_t marker[8]; CoreWriter mw = {marker, sizeof marker, 0, 0};
  core_w32(&mw, w.frameNo); core_w16(&mw, (uint16_t)std::min(screenW, 65535)); core_w16(&mw, (uint16_t)std::min(screenH, 65535));
  core_record_put(w.in.data(), (uint32_t)w.in.size(), &n, CR_GPU_FRAME, 1, marker, sizeof marker);
  if (w.readRecorded) {
    uint8_t* h = w.in.data() + n; const uint32_t px = (uint32_t)w.pending.w * w.pending.h * 4, size = 8 + px;
    if (n + CORE_RECORD_HEADER + size <= w.in.size()) {
      h[0] = CR_GPU_READBACK; h[1] = 0; h[2] = 1; h[3] = 0; h[4] = (uint8_t)size; h[5] = (uint8_t)(size >> 8); h[6] = (uint8_t)(size >> 16); h[7] = (uint8_t)(size >> 24);
      CoreWriter rw = {h + CORE_RECORD_HEADER, size, 0, 0}; core_w32(&rw, w.pending.id); core_w16(&rw, w.pending.w); core_w16(&rw, w.pending.h); core_w_bytes(&rw, w.readBuf.ptr, px);
      n += CORE_RECORD_HEADER + size;
    }
    w.readRecorded = false;
  }
  w.sent = post && post->on ? *post : PostInput();
  if (w.sent.on) {   // step 3: the raw post settings; the core answers with phase-1 records
    uint8_t pi[16]; CoreWriter pw = {pi, sizeof pi, 0, 0};
    core_w16(&pw, w.sent.w); core_w16(&pw, w.sent.h); core_wfloat(&pw, w.sent.gamma); core_wfloat(&pw, w.sent.contrast); core_w8(&pw, w.sent.ao); core_w8(&pw, w.sent.high); core_w8(&pw, w.sent.depth);
    core_record_put(w.in.data(), (uint32_t)w.in.size(), &n, CR_POST_INPUT, 1, pi, pw.pos);
  }
  if (view && view->on) {   // step 3: raw switches + camera clips; the core answers CR_FRAME_VIEW in this same output
    uint8_t vi[80]; CoreWriter vw = {vi, sizeof vi, 0, 0};
    core_w8(&vw, view->switches); core_w16(&vw, view->w); core_w16(&vw, view->h); core_wdouble(&vw, view->fovY); core_wdouble(&vw, view->nearZ); core_wdouble(&vw, view->farZ);
    for (double b : view->bounds) core_wdouble(&vw, b);
    if (!vw.bad) core_record_put(w.in.data(), (uint32_t)w.in.size(), &n, CR_VIEW_INPUT, 1, vi, vw.pos);
  }
  uint32_t got = 0;
  if (!coreFrameExchange(w.in.data(), n, w.out.data(), (uint32_t)w.out.size(), got)) return;
  ++w.frameNo;
  if (!got) return;
  vkResetDescriptorPool(w.c->dev, w.pool, 0);
  CoreRecordReader r = {w.out.data(), got, 0};
  w.runRecords(cb, r, 0);
}

void GpuExecutor::setScreenPass(VkRenderPass rp) { m->screenPass = rp; }

uint32_t GpuExecutor::sceneCount() const { return m->sceneN; }
bool GpuExecutor::sceneFlush(VkCommandBuffer cb, uint32_t& cursor, int entryPhase, double entryKey) {
  Impl& w = *m; bool drew = false;
  while (cursor < w.sceneN) {
    const Impl::SceneDraw& s = w.sceneDraws[cursor];
    if (!(s.phase < entryPhase || (s.phase == entryPhase && entryPhase == 2 && s.key >= entryKey))) break;   // not before this entry yet
    w.recordDraw(cb, s.d); ++cursor; drew = true;
  }
  return drew;
}
void GpuExecutor::setScenePass(VkRenderPass rp, VkSampleCountFlagBits samples) {
  Impl& w = *m;
  if (w.scenePass == rp && w.sceneSamples == samples) return;
  w.scenePass = rp; w.sceneSamples = samples;
  if (w.c && rp) for (const auto& p : w.scenePipes) w.buildPipeline(p.second);   // load-time / settings-change cost only, never mid-frame
}
const gpu::FrameViewDesc* GpuExecutor::view() const { return m->viewFrame == m->frameNo ? &m->view : nullptr; }

bool GpuExecutor::post(VkCommandBuffer cb, VkFramebuffer screenFb, int screenW, int screenH, const PostInput& now, const SceneImage& colour, const SceneImage& depth,
                       const std::function<void(VkCommandBuffer)>& overlay) {
  Impl& w = *m;
  if (!w.c || w.postFrame != w.frameNo || !w.screenPass || !screenFb || !colour.img) return false;
  w.postFrame = UINT32_MAX;
  const PostInput& s = w.sent;   // the records were made for these values
  if (!now.on || now.w != s.w || now.h != s.h || now.ao != s.ao || now.depth != s.depth || now.high != s.high || colour.w != s.w || colour.h != s.h || (s.ao && !depth.img)) return false;
  const auto external = [&](uint32_t id, const SceneImage& si) {
    ExImage& im = w.images[id]; im.external = true; im.img = si.img; im.view = si.view; im.mem = VK_NULL_HANDLE; im.w = (uint32_t)si.w; im.h = (uint32_t)si.h;
    im.d = ImageDesc(); im.d.id = id; im.d.format = (uint32_t)si.format; im.d.samples = si.samples ? si.samples : 1; im.d.w = (uint16_t)si.w; im.d.h = (uint16_t)si.h;
    im.aspect = isDepth(si.format) ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT : (VkImageAspectFlags)VK_IMAGE_ASPECT_COLOR_BIT; im.layout = si.now; im.home = si.home;
    // the client's scene pass wrote it as an attachment; one it hands over ready to read was already made visible to the fragment stage
    const bool ready = si.now == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, depthImage = isDepth(si.format);
    im.usedBy = ready ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : depthImage ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    im.written = ready ? 0 : depthImage ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  };
  external(CR_GPU_SCENE_COLOUR, colour);
  if (depth.img) external(CR_GPU_SCENE_DEPTH, depth); else w.images.erase(CR_GPU_SCENE_DEPTH);
  w.screenFb = screenFb; w.screenPassW = screenW; w.screenPassH = screenH; w.overlay = &overlay; w.screenDrawn = false; w.phaseFailed = false;
  CoreRecordReader r = {w.out.data(), w.postLen, w.postFrom};
  w.runRecords(cb, r, 1);
  w.screenFb = VK_NULL_HANDLE; w.overlay = nullptr;
  for (uint32_t id : {CR_GPU_SCENE_COLOUR, CR_GPU_SCENE_DEPTH}) {   // depth goes back to the layout the client's next scene pass expects
    auto it = w.images.find(id); if (it == w.images.end()) continue;
    if (it->second.home != VK_IMAGE_LAYOUT_UNDEFINED) w.barrier(cb, it->second, it->second.home);
  }
  const bool ran = w.screenDrawn && !w.phaseFailed;
  return ran;   // false: the screen pass did not run (malformed or missing records)
}

void GpuExecutor::destroy() {
  if (!m->c) return;
  m->reapStaging(true); m->sceneN = 0; m->scenePipes.clear(); m->scenePass = VK_NULL_HANDLE;
  for (auto& p : m->pipelines) if (p.second.compute && p.second.pipe) vkDestroyPipeline(m->c->dev, p.second.pipe, nullptr);   // compute pipelines are not tracked objects
  m->postFrame = UINT32_MAX; m->sceneW = m->sceneH = 0;
  m->pipelines.clear(); m->images.clear(); m->buffers.clear(); m->samplers.clear(); m->shaders.clear(); m->renderPasses.clear(); m->framebuffers.clear(); m->blobs.blobs.clear();
  m->c = nullptr; m->pool = VK_NULL_HANDLE; m->readRecorded = false;   // every tracked object (images, buffers, pool, passes ...) is destroyed with the match's device objects
}
}  // namespace nc
