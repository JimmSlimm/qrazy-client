// Step 3 (qlrace2 research/FROZEN-CLIENT-PLAN.md): the map, bloom and relief drawn from the core's scene tables (CR_SCENE_REQUEST / CR_SCENE_TABLES, interface/core_records.h "Scene tables").
// Mechanics only: this file creates what the rows name (images, samplers, programs, pipelines, buffers, targets, sets), then every frame binds and draws the core's passes and rows. Which images,
// states, passes, draws and groups exist is decided in the core (qlrace2 render-core/native_world.hpp). A group is one unit of resources: the map (0), bloom (1), relief (2), objects (3, nc_scene_objects.inl).
// There is no other drawing: a map whose tables cannot be made is not loaded; a frame the core refuses shows the HUD only (recordEmpty). Both are logged with the record and the reason.

// One request to the core. False = no answer. Allocates nothing; also used by a group's worker for SC_OP_DERIVE.
static bool sceneCall(uint8_t op, const void* in, uint32_t size, gpu::SceneTables& t) {
  uint8_t msg[CORE_RECORD_HEADER + 1 + sizeof(ScFrameIn)], out[512]; uint32_t got = 0; const uint32_t n = gpu::putSceneRequest(msg, sizeof msg, op, in, size);
  t = gpu::SceneTables(); if (!n || !coreFrameExchange(msg, n, out, sizeof out, got)) return false;
  CoreRecordReader r = {out, got, 0}; CoreRecord c;
  while (core_record_next(&r, &c)) if (c.type == CR_SCENE_TABLES && c.version == 1) return gpu::parseSceneTables(c, t) && t.op == op;
  return false;
}
static std::string sceneReason(const gpu::SceneTables& t) {
  const ScHead* h = t.head(); if (t.status == 2 && h && t.text() && (uint64_t)h->reasonOffset + h->reasonLen <= t.count(SC_TEXT) && h->reasonLen) return std::string(t.text() + h->reasonOffset, h->reasonLen);
  return t.status == 1 ? "the core's library has no scene hook, or no world" : "the core did not answer";
}
static uint32_t sceneIndex(uint32_t id) { return (id & 0xFFFFFFu) - 1u; }   // 0 (none) becomes out of range

struct World::Impl::Scene {
  enum Kind { MAIN, SINGLE, COLOUR };   // the kinds of pass a pipeline is made for (SC_IN_*)
  struct Prog { VkDescriptorSetLayout set = VK_NULL_HANDLE; VkPipelineLayout layout = VK_NULL_HANDLE; VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE; };
  struct Pipe { VkPipeline single = VK_NULL_HANDLE, colour = VK_NULL_HANDLE, main[7] = {}; VkPipelineLayout layout = VK_NULL_HANDLE; bool own = false, bias = false; };   // main: by log2 of the sample count
  struct Target { VkFramebuffer fb = VK_NULL_HANDLE; VkRenderPass pass = VK_NULL_HANDLE; uint32_t w = 0, h = 0; bool depth = false; VkImage readDepth = VK_NULL_HANDLE; };
  struct StagedImage { uint32_t index; Image image; Buf staging; uint32_t mips; };
  struct Group : UploadLane {
    enum State { BUILDING, WRITING, ACTIVE } state = BUILDING;
    uint32_t index = 0;
    ResourceSet res;
    std::vector<char> text; std::vector<ScImage> images; std::vector<ScSampler> samplers; std::vector<ScProgram> programs; std::vector<ScAttr> attrs; std::vector<ScBinding> bindings;
    std::vector<ScSet> sets; std::vector<ScWrite> writes; std::vector<ScPipeline> pipelines; std::vector<ScBuffer> buffers; std::vector<ScTarget> targets; std::vector<ScSpirv> spirv;
    // what the rows became, same order
    std::deque<Image> own; /* never moves an entry */ std::vector<const Image*> image; std::vector<uint8_t> accepted; std::vector<VkSampler> sampler; std::vector<Prog> prog; std::vector<Pipe> pipe; std::vector<Buf> buffer; std::vector<Target> target;
    std::vector<VkDescriptorSet> set; VkDescriptorPool pool = VK_NULL_HANDLE; uint32_t poolSets = 0, poolUniforms = 0, poolImages = 0; /* left in the pool */ size_t written = 0;
    std::map<std::string, VkShaderModule> modules;   // by stage + text
    std::map<uint64_t, VkShaderModule> built;        // by the address of the core's SPIR-V words
    int compiled = 0;                                // shaders the core had no SPIR-V for
    std::vector<StagedImage> staged; size_t stagedBytes = 0; std::vector<Buf> spent;   // objects: uploads waiting for the next frame's commands (or the end of the load), and the staging memory that frame reads
    DerivedImages derived;
    std::vector<VkImageMemoryBarrier> fresh;          // sampled targets no pass has drawn yet: moved to the layout samplers expect before the next frame
    // the screen passes as they were when the build started (a worker must not read the world's while the render thread changes them)
    VkRenderPass screenPass = VK_NULL_HANDLE, scenePass = VK_NULL_HANDLE; VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT; VkDescriptorSetLayout set0 = VK_NULL_HANDLE, set1 = VK_NULL_HANDLE;
    std::future<void> job; const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    bool hasDerived() const { for (const ScImage& i : images) if (i.source == SC_IMAGE_DERIVED) return true; return false; }
  };
  std::unique_ptr<Group> groups[SC_GROUPS];
  ScHead head = {};
  int w = 0, h = 0;                       // the scene's size, for the groups that depend on it
  bool told = false; std::string failed;                     // why the core's frames can no longer be drawn; empty = they can
  // the objects (nc_scene_objects.inl)
  bool objects = false, warmed = false; uint32_t revision = 0; std::vector<ScPlace> places;
  std::vector<int> fireClips;   // the view weapons with a "fire" clip
  gpu::SceneTables frame, mini;

  template <class R> static void copy(const gpu::SceneTables& t, int kind, std::vector<R>& v) { v.clear(); v.reserve(t.count(kind)); for (uint32_t i = 0; i < t.count(kind); ++i) v.push_back(t.row<R>(kind, i)); }
  // Tables that only grow: the rows past the ones already here.
  template <class R> static void append(const gpu::SceneTables& t, int kind, std::vector<R>& v) { for (uint32_t i = (uint32_t)v.size(); i < t.count(kind); ++i) v.push_back(t.row<R>(kind, i)); }
  static void appendRows(Group& g, const gpu::SceneTables& t) {
    if (t.count(SC_TEXT) > g.text.size()) g.text.insert(g.text.end(), t.text() + g.text.size(), t.text() + t.count(SC_TEXT));
    append(t, SC_IMAGE, g.images); append(t, SC_SAMPLER, g.samplers); append(t, SC_PROGRAM, g.programs); append(t, SC_ATTR, g.attrs); append(t, SC_BINDING, g.bindings); append(t, SC_SET, g.sets); append(t, SC_WRITE, g.writes);
    append(t, SC_PIPELINE, g.pipelines); append(t, SC_BUFFER, g.buffers); append(t, SC_TARGET, g.targets); append(t, SC_SPIRV, g.spirv);
  }
  static void copyRows(Group& g, const gpu::SceneTables& t) {
    g.text.assign(t.text(), t.text() + t.count(SC_TEXT)); copy(t, SC_IMAGE, g.images); copy(t, SC_SAMPLER, g.samplers); copy(t, SC_PROGRAM, g.programs); copy(t, SC_ATTR, g.attrs); copy(t, SC_BINDING, g.bindings);
    copy(t, SC_SET, g.sets); copy(t, SC_WRITE, g.writes); copy(t, SC_PIPELINE, g.pipelines); copy(t, SC_BUFFER, g.buffers); copy(t, SC_TARGET, g.targets);
  }
  static std::string str(const Group& g, uint32_t offset, uint32_t len) { if ((uint64_t)offset + len > g.text.size()) throw std::runtime_error("SC_TEXT: a text is out of range"); return std::string(g.text.data() + offset, len); }
  // ids
  const Group* groupOf(uint32_t id) const { const uint32_t g = id >> 24; return g < SC_GROUPS ? groups[g].get() : nullptr; }
  const Image* imageOf(uint32_t id) const { const Group* g = groupOf(id); const uint32_t i = sceneIndex(id); return g && i < g->image.size() ? g->image[i] : nullptr; }
  VkSampler samplerOf(uint32_t id) const { const Group* g = groupOf(id); const uint32_t i = sceneIndex(id); return g && i < g->sampler.size() ? g->sampler[i] : VK_NULL_HANDLE; }
  const Buf* bufferOf(uint32_t id) const { const Group* g = groupOf(id); const uint32_t i = sceneIndex(id); return g && i < g->buffer.size() ? &g->buffer[i] : nullptr; }
  const Pipe* pipeOf(uint32_t id) const { const Group* g = groupOf(id); const uint32_t i = sceneIndex(id); return g && i < g->pipe.size() ? &g->pipe[i] : nullptr; }
  VkDescriptorSet setOf(uint32_t id) const { const Group* g = groupOf(id); const uint32_t i = sceneIndex(id); return g && i < g->set.size() ? g->set[i] : VK_NULL_HANDLE; }
  const Target* targetOf(uint32_t id) const { const Group* g = groupOf(id); const uint32_t i = sceneIndex(id); return g && i < g->target.size() ? &g->target[i] : nullptr; }
  static int sampleSlot(VkSampleCountFlagBits s) { int n = 0; while ((1 << n) < (int)s && n < 6) ++n; return n; }

  VkShaderModule module(Group& g, ShaderStage stage, const std::string& text) {
    const std::string key = (stage == ShaderStage::Vertex ? "v" : "f") + text;
    if (g.index && groups[0]) { const auto f = groups[0]->modules.find(key); if (f != groups[0]->modules.end()) return f->second; }   // the map's, complete since load
    const auto f = g.modules.find(key); if (f != g.modules.end()) return f->second;
    std::vector<uint32_t> words; std::string error; if (!compileGlsl(stage, text, words, error)) throw std::runtime_error("SC_PROGRAM: a shader failed: " + error);
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; ci.codeSize = words.size() * 4; ci.pCode = words.data(); VkShaderModule m; NC_CK(vkCreateShaderModule(g.context.dev, &ci, nullptr, &m));
    return g.modules[key] = m;
  }
  VkShaderModule builtModule(Group& g, uint64_t at, uint32_t words) {
    VkShaderModule& m = g.built[at]; if (m) return m;
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; ci.codeSize = (size_t)words * 4; ci.pCode = (const uint32_t*)(uintptr_t)at; NC_CK(vkCreateShaderModule(g.context.dev, &ci, nullptr, &m)); return m;
  }
  static VkRenderPass passFor(const Context& c, std::map<int, VkRenderPass>& made, const Image& colour, const Image* depth, bool readDepth) {
    if (depth && (colour.fmt != VK_FORMAT_B8G8R8A8_UNORM || depth->fmt != VK_FORMAT_D32_SFLOAT)) throw std::runtime_error("SC_TARGET: unsupported formats");
    VkRenderPass& p = made[depth ? (readDepth ? -2 : -1) : (int)colour.fmt]; if (!p) p = depth ? worldTargetPass(c, readDepth) : makeSampledColorPass(c, colour.fmt); return p;
  }
  // The objects' images: the core's own pixels, or the PNG / JPEG inside a model file (decoded on up to eight threads). Render thread; their uploads wait for the next frame's commands, or for flushStaged while loading.
  struct Decoded { bool ok = false; std::vector<uint8_t> rgba; int w = 0, h = 0; };
  static Decoded decodeRow(const ScImage& r) { Decoded d; d.ok = r.address && r.recipe && decodeEncodedImage((const uint8_t*)(uintptr_t)r.address, r.recipe, d.rgba, d.w, d.h) && d.w > 0 && d.h > 0; return d; }
  void stageImage(Group& g, size_t i, const Decoded* decoded) {
    const ScImage& r = g.images[i]; const uint8_t fill[4] = {(uint8_t)r.fill, (uint8_t)(r.fill >> 8), (uint8_t)(r.fill >> 16), (uint8_t)(r.fill >> 24)}; const uint8_t* px = fill; int iw = 1, ih = 1;
    if (r.source == SC_IMAGE_PIXELS) { if (!r.address || !r.w || !r.h) throw std::runtime_error("SC_IMAGE: no pixels"); px = (const uint8_t*)(uintptr_t)r.address; iw = (int)r.w; ih = (int)r.h; }
    else if (r.source == SC_IMAGE_ENCODED) { if (decoded && decoded->ok) { px = decoded->rgba.data(); iw = decoded->w; ih = decoded->h; } }
    else if (r.source != SC_IMAGE_SOLID) throw std::runtime_error("SC_IMAGE: not an image kind of objects");
    if ((uint32_t)std::max(iw, ih) > g.context.props.limits.maxImageDimension2D) throw std::runtime_error("SC_IMAGE: too large for this graphics card");
    StagedImage up = {(uint32_t)i, {}, {}, 1}; up.image = g.own[i] = stageTexture(g.context, px, iw, ih, (r.flags & SC_IMAGE_FLIP) != 0, (r.flags & SC_IMAGE_SRGB) != 0, up.staging, up.mips);
    g.image[i] = &g.own[i]; g.accepted[i] = 1; g.staged.push_back(up); g.stagedBytes += up.staging.size; if (!warmed && (g.stagedBytes > (16u << 20) || g.staged.size() >= 32)) flushStaged(g);
  }
  void stageImages(Group& g, const std::vector<uint32_t>& rows) {
    for (size_t at = 0; at < rows.size();) {
      std::vector<std::future<Decoded>> jobs; const size_t end = std::min(rows.size(), at + 8);
      for (size_t k = at; k < end; ++k) { const ScImage& r = g.images[rows[k]]; jobs.push_back(r.source == SC_IMAGE_ENCODED ? std::async(end - at > 1 ? std::launch::async : std::launch::deferred, decodeRow, r) : std::future<Decoded>()); }
      for (size_t k = at; k < end; ++k) { Decoded d; if (jobs[k - at].valid()) { d = jobs[k - at].get(); if (!d.ok) logf("objects: a model's image could not be decoded; drawn plain"); } stageImage(g, rows[k], &d); }
      at = end;
    }
  }
  static void drop(const Context& c, Buf& b) { if (b.buf) { vkDestroyBuffer(c.dev, b.buf, nullptr); vkFreeMemory(c.dev, b.mem, nullptr); } b = Buf(); }
  void flushStaged(Group& g) {   // while loading: now, and wait for it
    if (g.staged.empty()) return; oneShot(g.context, [&](VkCommandBuffer cb) { for (const StagedImage& u : g.staged) recordTextureUpload(cb, u.image, u.staging, u.mips); });
    for (StagedImage& u : g.staged) drop(g.context, u.staging); g.staged.clear(); g.stagedBytes = 0;
  }
  void recordStaged(Group& g, VkCommandBuffer cb) {   // in play: with the frame that draws them; the staging memory goes one frame later
    for (Buf& b : g.spent) drop(g.context, b); g.spent.clear();
    for (StagedImage& u : g.staged) { recordTextureUpload(cb, u.image, u.staging, u.mips); g.spent.push_back(u.staging); } g.staged.clear(); g.stagedBytes = 0;
  }
  void dropImage(Group& g, size_t i) {   // replaced by another: nothing on the GPU reads it (between frames)
    for (size_t k = 0; k < g.staged.size();) if (g.staged[k].index == i) { g.stagedBytes -= g.staged[k].staging.size; drop(g.context, g.staged[k].staging); g.staged.erase(g.staged.begin() + (ptrdiff_t)k); } else ++k;
    Image& im = g.own[i]; if (im.img) { vkDestroyImageView(g.context.dev, im.view, nullptr); vkDestroyImage(g.context.dev, im.img, nullptr); vkFreeMemory(g.context.dev, im.mem, nullptr); } im = Image(); g.image[i] = nullptr;
  }
  // Everything of a group but its derived images and sets. World group: on the load thread, with the shared texture cache. Throws.
  void create(World::Impl& w, Group& g, TextureUploadBatch* uploads, const std::function<void(const char*, double)>* progress) {
    const Context& c = g.context;
    const size_t firstImage = g.image.size(); g.own.resize(g.images.size()); g.image.resize(g.images.size(), nullptr); g.accepted.resize(g.images.size(), 0);   // rows already made stay: the objects' tables grow
    VkDeviceSize bytes = 0;
    for (const ScImage& i : g.images) if (i.source == SC_IMAGE_TARGET) bytes += VkDeviceSize(i.w) * i.h * 4;
    for (const ScBuffer& b : g.buffers) bytes += b.size;
    if (g.index && g.index != SC_OBJECTS && reliefBudget(c) < bytes + (g.hasDerived() ? 4u << 20 : 0u)) throw std::runtime_error("insufficient graphics memory");
    if (g.index == SC_OBJECTS) { std::vector<uint32_t> rows; for (size_t i = firstImage; i < g.images.size(); ++i) rows.push_back((uint32_t)i); stageImages(g, rows); }
    else for (size_t i = firstImage; i < g.images.size(); ++i) {
      const ScImage& r = g.images[i]; const bool srgb = r.flags & SC_IMAGE_SRGB, flip = r.flags & SC_IMAGE_FLIP; g.image[i] = &g.own[i];
      if (progress) (*progress)("textures", 0.4 + 0.55 * (double)i / (double)std::max<size_t>(1, g.images.size()));
      if (r.source == SC_IMAGE_TARGET) {
        const bool depth = r.format == VK_FORMAT_D32_SFLOAT; if (!r.w || !r.h || std::max(r.w, r.h) > c.props.limits.maxImageDimension2D) throw std::runtime_error("SC_IMAGE: bad target size");
        g.own[i] = makeImage(c, (int)r.w, (int)r.h, (VkFormat)r.format, r.usage, 1, depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
        if (r.usage & VK_IMAGE_USAGE_SAMPLED_BIT) { VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT; b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
          b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = g.own[i].img; b.subresourceRange = {(VkImageAspectFlags)(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1}; g.fresh.push_back(b); }
      } else if (r.source == SC_IMAGE_DERIVED) continue;
      else if (!uploads) throw std::runtime_error("SC_IMAGE: this image kind needs the load thread");
      else if (r.source == SC_IMAGE_SOLID) { const uint8_t px[4] = {(uint8_t)r.fill, (uint8_t)(r.fill >> 8), (uint8_t)(r.fill >> 16), (uint8_t)(r.fill >> 24)}; g.own[i] = makeTexture(c, px, 1, 1, false, srgb, __func__, uploads); }
      else if (r.source == SC_IMAGE_PIXELS) { if (!r.address || !r.w || !r.h) throw std::runtime_error("SC_IMAGE: no pixels"); g.own[i] = makeTexture(c, (const uint8_t*)(uintptr_t)r.address, (int)r.w, (int)r.h, flip, srgb, __func__, uploads); }
      else if (r.source == SC_IMAGE_FILE) {
        if (srgb != flip || r.fill != 0xFF808080u) throw std::runtime_error("SC_IMAGE: unsupported file image flags");
        ResourceScope shared(&w.owned); g.image[i] = &w.texNamed(str(g, r.nameOffset, r.nameLen), (r.flags & SC_IMAGE_PICMIP) != 0, !srgb, uploads);   // shared with the picmip refresh; a map entry never moves
      } else throw std::runtime_error("SC_IMAGE: unknown source");
      g.accepted[i] = 1;
    }
    for (size_t i = g.sampler.size(); i < g.samplers.size(); ++i) {
      const ScSampler& r = g.samplers[i]; VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO}; si.magFilter = (VkFilter)r.mag; si.minFilter = (VkFilter)r.min; si.mipmapMode = (VkSamplerMipmapMode)r.mipmap; si.addressModeU = si.addressModeV = si.addressModeW = (VkSamplerAddressMode)r.address; si.maxLod = r.maxLod;
      if (r.anisotropy > 0) { si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = r.anisotropy; }
      VkSampler s; NC_CK(vkCreateSampler(c.dev, &si, nullptr, &s)); g.sampler.push_back(s);
    }
    for (size_t i = g.buffer.size(); i < g.buffers.size(); ++i) { const ScBuffer& r = g.buffers[i]; if (!r.size) throw std::runtime_error("SC_BUFFER: empty"); g.buffer.push_back(makeBuf(c, r.size, r.usage)); memset(g.buffer.back().ptr, 0, r.size); }
    std::map<int, VkRenderPass> passes;
    for (size_t i = g.target.size(); i < g.targets.size(); ++i) {
      const ScTarget& r = g.targets[i]; const Image* colour = localImage(g, r.colour); const Image* depth = r.depth ? localImage(g, r.depth) : nullptr; if (!colour || (r.depth && !depth)) throw std::runtime_error("SC_TARGET: no such image");
      Target t; t.w = r.w; t.h = r.h; t.depth = depth != nullptr; if (depth && (r.flags & SC_TARGET_READ_DEPTH)) t.readDepth = depth->img; t.pass = passFor(c, passes, *colour, depth, t.readDepth != VK_NULL_HANDLE);
      VkImageView v[2] = {colour->view, depth ? depth->view : VK_NULL_HANDLE}; VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO}; fi.renderPass = t.pass; fi.attachmentCount = depth ? 2 : 1; fi.pAttachments = v; fi.width = r.w; fi.height = r.h; fi.layers = 1;
      NC_CK(vkCreateFramebuffer(c.dev, &fi, nullptr, &t.fb)); g.target.push_back(t);
    }
    for (size_t i = g.prog.size(); i < g.programs.size(); ++i) {
      const ScProgram& r = g.programs[i]; if (g.cancel) return; if (progress) (*progress)("shaders", 0.1 + 0.3 * (double)i / (double)g.programs.size());
      if ((uint64_t)r.attrFirst + r.attrCount > g.attrs.size() || (uint64_t)r.bindingFirst + r.bindingCount > g.bindings.size()) throw std::runtime_error("SC_PROGRAM: rows out of range");
      Prog p; for (const ScSpirv& x : g.spirv) if (x.program == r.id && x.vertex && x.fragment && x.vertexWords && x.fragmentWords) { p.vs = builtModule(g, x.vertex, x.vertexWords); p.fs = builtModule(g, x.fragment, x.fragmentWords); }
      if (!p.vs) { p.vs = module(g, ShaderStage::Vertex, str(g, r.vertexOffset, r.vertexLen)); p.fs = module(g, ShaderStage::Fragment, str(g, r.fragmentOffset, r.fragmentLen)); ++g.compiled; }
      std::vector<VkDescriptorSetLayoutBinding> bs; for (uint32_t k = 0; k < r.bindingCount; ++k) { const ScBinding& b = g.bindings[r.bindingFirst + k]; bs.push_back({b.binding, (VkDescriptorType)b.type, b.count, b.stages, nullptr}); }
      VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; li.bindingCount = (uint32_t)bs.size(); li.pBindings = bs.data(); NC_CK(vkCreateDescriptorSetLayout(c.dev, &li, nullptr, &p.set));
      const bool own = r.layout == SC_LAYOUT_OWN; VkDescriptorSetLayout sets[3] = {own ? p.set : g.set0, g.set1, p.set}; VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; pl.setLayoutCount = own ? 1 : 3; pl.pSetLayouts = sets;
      NC_CK(vkCreatePipelineLayout(c.dev, &pl, nullptr, &p.layout)); g.prog.push_back(p);
    }
    createPipelines(g, g.pipe.size());
  }
  static const Image* localImage(const Group& g, uint32_t id) { const uint32_t i = sceneIndex(id); return id >> 24 == g.index && i < g.image.size() ? g.image[i] : nullptr; }
  // The pipelines the group misses for its current screen passes: all of them at load, the main pass's again when anti-aliasing changes.
  void createPipelines(Group& g, size_t first = 0) {
    g.pipe.resize(g.pipelines.size());
    for (size_t i = first; i < g.pipelines.size(); ++i) {
      if (g.cancel) return;
      const ScPipeline& r = g.pipelines[i]; Pipe& p = g.pipe[i]; const uint32_t program = sceneIndex(r.program); if (r.program >> 24 != g.index || program >= g.prog.size()) throw std::runtime_error("SC_PIPELINE: no such program");
      const ScProgram& row = g.programs[program]; const Prog& made = g.prog[program]; p.layout = made.layout; p.own = row.layout == SC_LAYOUT_OWN; p.bias = (r.flags & SC_PIPE_DEPTH_BIAS) != 0;
      PipeSpec s; s.vs = made.vs; s.fs = made.fs; s.layout = made.layout; s.stride = row.stride;
      std::vector<VkVertexInputAttributeDescription> va; for (uint32_t k = 0; k < row.attrCount; ++k) { const ScAttr& a = g.attrs[row.attrFirst + k]; va.push_back({a.location, 0, (VkFormat)a.format, a.offset}); } s.attrs = va.data(); s.attrCount = (uint32_t)va.size();
      s.topology = (VkPrimitiveTopology)r.topology; s.cull = r.cull; s.front = (VkFrontFace)r.frontFace; s.bias = p.bias;
      s.depth.depthTestEnable = (r.flags & SC_PIPE_DEPTH_TEST) != 0; s.depth.depthWriteEnable = (r.flags & SC_PIPE_DEPTH_WRITE) != 0; s.depth.depthCompareOp = (VkCompareOp)r.depthCompare;
      s.blend.blendEnable = (r.flags & SC_PIPE_BLEND) != 0; s.blend.srcColorBlendFactor = (VkBlendFactor)r.blendSrc; s.blend.dstColorBlendFactor = (VkBlendFactor)r.blendDst; s.blend.colorBlendOp = (VkBlendOp)r.blendOp;
      s.blend.srcAlphaBlendFactor = (VkBlendFactor)r.blendSrcAlpha; s.blend.dstAlphaBlendFactor = (VkBlendFactor)r.blendDstAlpha; s.blend.alphaBlendOp = (VkBlendOp)r.blendOpAlpha; s.blend.colorWriteMask = r.colourMask;
      if ((r.passes & SC_IN_SINGLE) && !p.single) { s.pass = g.screenPass; p.single = makePipeline(g.context, s); }
      if ((r.passes & SC_IN_COLOUR) && !p.colour) { VkRenderPass pass = VK_NULL_HANDLE; for (const Target& t : g.target) if (!t.depth) pass = t.pass; if (!pass) throw std::runtime_error("SC_PIPELINE: no colour-only target"); s.pass = pass; p.colour = makePipeline(g.context, s); }
      VkPipeline& main = p.main[sampleSlot(g.samples)];
      if ((r.passes & SC_IN_MAIN) && !main) {
        if (g.samples == VK_SAMPLE_COUNT_1_BIT && p.single) main = p.single;
        else { s.samples = g.samples; s.pass = g.samples == VK_SAMPLE_COUNT_1_BIT ? g.screenPass : g.scenePass; main = makePipeline(g.context, s); }
      }
    }
  }
  // A worker's part: the images computed from the map's files.
  void derive(Group& g, const FileSource& fs, int picmip) {
    const VkDeviceSize budget = reliefBudget(g.context); VkDeviceSize allocated = 0; int32_t usage[2] = {}; const Group& map = *groups[0];
    for (const ScImage& i : g.images) if (i.source == SC_IMAGE_TARGET) allocated += VkDeviceSize(i.w) * i.h * 4;
    for (const ScBuffer& b : g.buffers) allocated += b.size;
    for (size_t i = 0; i < g.images.size() && !g.cancel; ++i) {
      const ScImage& r = g.images[i]; if (r.source != SC_IMAGE_DERIVED) continue; const uint32_t from = sceneIndex(r.from); if (r.from >> 24 || from >= map.images.size()) throw std::runtime_error("SC_IMAGE: no source image");
      const ScImage& base = map.images[from];
      const int made = g.derived.make(g, fs, str(map, base.nameOffset, base.nameLen), (int)r.recipe, picmip, (r.flags & SC_IMAGE_FLIP) != 0, (r.flags & SC_IMAGE_SRGB) != 0, budget, allocated, g.own[i],
        [&](uint8_t* pixels, int len, int iw, int ih) { ScDeriveIn in = {}; in.pixels = (uint64_t)(uintptr_t)pixels; in.usage = (uint64_t)(uintptr_t)usage; in.image = r.id; in.length = (uint32_t)len; in.w = iw; in.h = ih; gpu::SceneTables t; return sceneCall(SC_OP_DERIVE, &in, sizeof in, t) && t.status == 0; });
      if (made == DerivedImages::FULL) break;
      if (made == DerivedImages::OK) g.accepted[i] = 1;
    }
    g.flush();
  }
  // Room in the group's descriptor pool for one more set: the first pool holds every set of the tables; the objects' tables grow, so theirs has room for later ones and is followed by another when full.
  static void reserveSet(Group& g, const ScSet& next) {
    uint32_t uniforms = 0, images = 0; for (uint32_t k = 0; k < next.writeCount; ++k) ++(g.writes[next.writeFirst + k].image ? images : uniforms);
    if (!g.pool || !g.poolSets || g.poolUniforms < uniforms || g.poolImages < images) {
      const bool grows = g.index == SC_OBJECTS; g.poolSets = (uint32_t)(g.sets.size() - g.written) + (grows ? 256 : 0); g.poolUniforms = g.poolImages = grows ? 512 : 0;
      for (size_t i = g.written; i < g.sets.size(); ++i) { const ScSet& s = g.sets[i]; if ((uint64_t)s.writeFirst + s.writeCount > g.writes.size()) throw std::runtime_error("SC_SET: rows out of range"); for (uint32_t k = 0; k < s.writeCount; ++k) ++(g.writes[s.writeFirst + k].image ? g.poolImages : g.poolUniforms); }
      VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, std::max(1u, g.poolUniforms)}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, std::max(1u, g.poolImages)}};
      VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; pi.maxSets = g.poolSets; pi.poolSizeCount = 2; pi.pPoolSizes = ps; NC_CK(vkCreateDescriptorPool(g.context.dev, &pi, nullptr, &g.pool));
    }
    --g.poolSets; g.poolUniforms -= uniforms; g.poolImages -= images;
  }
  // Sets are allocated and written in order, until `until` when one is given. True = all done. Again from 0 (rewrite) after the picmip refresh swapped images.
  bool writeSets(Group& g, const std::chrono::steady_clock::time_point* until) {
    g.set.resize(g.sets.size(), VK_NULL_HANDLE);
    for (; g.written < g.sets.size(); ++g.written) {
      if (until && std::chrono::steady_clock::now() >= *until) return false;
      writeSet(g, g.written);
    }
    return true;
  }
  std::vector<VkWriteDescriptorSet> ws; std::vector<VkDescriptorBufferInfo> bi; std::vector<VkDescriptorImageInfo> ii;   // writeSet's scratch
  void writeSet(Group& g, size_t at) {
      const Context& c = g.context; const ScSet& r = g.sets[at]; VkDescriptorSet& set = g.set[at]; const uint32_t program = sceneIndex(r.program);
      if (r.program >> 24 != g.index || program >= g.prog.size() || (uint64_t)r.writeFirst + r.writeCount > g.writes.size()) throw std::runtime_error("SC_SET: rows out of range");
      if (!set) { reserveSet(g, r); VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; ai.descriptorPool = g.pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &g.prog[program].set; NC_CK(vkAllocateDescriptorSets(c.dev, &ai, &set)); }
      ws.clear(); bi.clear(); ii.clear(); bi.reserve(r.writeCount); ii.reserve(r.writeCount);
      for (uint32_t k = 0; k < r.writeCount; ++k) {
        const ScWrite& x = g.writes[r.writeFirst + k]; VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; wr.dstSet = set; wr.dstBinding = x.binding; wr.dstArrayElement = x.element; wr.descriptorCount = 1;
        if (x.image) { const Image* im = imageOf(x.image); const VkSampler sm = samplerOf(x.sampler); if (!im || !im->view || !sm) throw std::runtime_error("SC_WRITE: no such image or sampler"); ii.push_back({sm, im->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}); wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &ii.back(); }
        else { const Buf* b = bufferOf(x.buffer); if (!b || (uint64_t)x.offset + x.range > b->size) throw std::runtime_error("SC_WRITE: no such buffer"); bi.push_back({b->buf, x.offset, x.range}); wr.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; wr.pBufferInfo = &bi.back(); }
        ws.push_back(wr);
      }
      vkUpdateDescriptorSets(c.dev, (uint32_t)ws.size(), ws.data(), 0, nullptr);
  }
  std::vector<ScMap> maps(const World::Impl& w, const Group& g) const {
    std::vector<ScMap> m; const auto add = [&](uint32_t id, const Buf& b) { m.push_back({id, 0, (uint64_t)(uintptr_t)b.ptr}); };
    if (!g.index) { add(SC_HOST_PASS_BLOCKS, w.passBuf); add(SC_HOST_LIGHT_BLOCKS, w.lightBuf); add(SC_HOST_DRAW_BLOCKS, w.drawBuf); }
    for (size_t i = 0; i < g.buffer.size(); ++i) add(g.buffers[i].id, g.buffer[i]);
    return m;
  }
  // The group's state to the core; its answer's head is this scene's from then on.
  bool tell(World::Impl& w, uint32_t group, uint32_t status, gpu::SceneTables& t) {
    ScReadyIn in = {}; in.group = group; in.status = status; std::vector<ScMap> m; const Group* g = groups[group].get();
    if (status == SC_BUILT && g) { m = maps(w, *g); in.maps = (uint64_t)(uintptr_t)m.data(); in.mapCount = (uint32_t)m.size(); in.accepted = (uint64_t)(uintptr_t)g->accepted.data(); in.acceptCount = (uint32_t)g->accepted.size(); }
    const bool ok = sceneCall(SC_OP_READY, &in, sizeof in, t); takeHead(w, t); return ok && t.status == 0;
  }
  void takeHead(World::Impl& w, const gpu::SceneTables& t) {
    if (const ScHead* h = t.head()) { head = *h; if (h->notice) w.setNotice((int)h->notice); }
  }
  // Blocks until the group's worker ended; the device is idle afterwards if the group could have been drawn.
  void release(uint32_t index) {
    Group* g = groups[index].get(); if (!g) return;
    g->cancel = true; if (g->job.valid()) g->job.wait();
    vkDeviceWaitIdle(g->context.dev); g->releaseLane(); g->res.release(g->context.dev); groups[index].reset();
  }
  void start(World::Impl& w, uint32_t index) {
    groups[index] = std::make_unique<Group>(); Group& g = *groups[index]; g.index = index; g.context = w.c; g.screenPass = w.rpScreen; g.scenePass = w.rpScene; g.samples = w.sceneSamples; g.set0 = w.set0Layout; g.set1 = w.set1Layout;
  }
};

namespace {
struct Recoverable { const bool prior = recoverableGraphics; Recoverable() { recoverableGraphics = true; } ~Recoverable() { recoverableGraphics = prior; } };
const char* const GROUP_NAME[SC_GROUPS] = {"world drawing", "bloom", "relief", "objects"};
}
// A group that cannot be built: the core is told (it stops asking until the setting changes, and chooses the notice), its objects go.
static void failGroup(World::Impl& w, uint32_t group, uint32_t status, const char* why) {
  auto& s = *w.scene; logCoreState(GROUP_NAME[group], false, "CR_SCENE_TABLES", why); logf("%s unavailable: %s", GROUP_NAME[group], why);
  gpu::SceneTables t; s.release(group); s.tell(w, group, status, t);
}
// Builds what the core wants. now: on this thread (load time: no compile is left for play); else on a worker. Derived images always come from a worker.
static void startGroup(World::Impl& w, uint32_t group, bool now) {
  auto& s = *w.scene; ScGroupIn in = {}; in.group = group; in.w = (uint32_t)s.w; in.h = (uint32_t)s.h; gpu::SceneTables t;
  if (!sceneCall(SC_OP_GROUP, &in, sizeof in, t)) { s.failed = "SC_OP_GROUP: the core did not answer"; return; }
  s.takeHead(w, t); if (t.status) { s.head.wanted &= ~(1u << group); logf("%s off, says the core: %s", GROUP_NAME[group], sceneReason(t).c_str()); return; }
  s.start(w, group); auto& g = *s.groups[group]; World::Impl::Scene::copyRows(g, t);
  logf("%s preparing: %zu programs, %zu pipelines, %zu images", GROUP_NAME[group], g.programs.size(), g.pipelines.size(), g.images.size());
  if (now) {
    try { Recoverable guard; ResourceScope scope(&g.res); s.create(w, g, nullptr, nullptr); } catch (const std::exception& e) { failGroup(w, group, SC_FAILED, e.what()); return; }
    if (!g.hasDerived()) return;
  }
  g.job = std::async(std::launch::async, [&s, &g, &w, now, picmip = w.picmip, dispatch = currentCoreDispatch(), files = w.fs->snapshot()] {
    CoreDispatchScope core(dispatch); ResourceScope scope(&g.res);
    struct Restore { bool prior = optionalGraphics; ~Restore() { optionalGraphics = prior; } } restore; optionalGraphics = true;   // this thread never touches the shared pipeline cache
    if (!now) s.create(w, g, nullptr, nullptr);
    s.derive(g, files, picmip);
  });
}
// One step of a group that is being built, on the render thread: uploads, then its sets and blocks a little per frame (all at once at load), then the core may use it.
static void stepGroup(World::Impl& w, uint32_t group, bool now) {
  auto& s = *w.scene; auto& g = *s.groups[group]; typedef World::Impl::Scene::Group Group;
  try {
    Recoverable guard; ResourceScope scope(&g.res);
    if (g.state == Group::BUILDING) {
      if (!g.uploadReady()) return;
      if (g.job.valid()) { if (g.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return; g.job.get(); }
      gpu::SceneTables t;
      if (!s.tell(w, group, SC_BUILT, t)) throw std::runtime_error("SC_OP_READY: " + sceneReason(t));
      if (t.count(SC_SET)) { World::Impl::Scene::copy(t, SC_SET, g.sets); World::Impl::Scene::copy(t, SC_WRITE, g.writes); }
      g.state = Group::WRITING; if (!now) return;
    }
    if (g.state != Group::WRITING) return;
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(400);
    if (!s.writeSets(g, now ? nullptr : &until)) return;
    do {
      ScGroupIn in = {}; in.group = group; gpu::SceneTables t; if (!sceneCall(SC_OP_STEP, &in, sizeof in, t) || t.status) throw std::runtime_error("SC_OP_STEP: the core did not answer");
      s.takeHead(w, t); if (s.head.more && !now && std::chrono::steady_clock::now() >= until) return;
    } while (s.head.more);
    gpu::SceneTables t; if (!s.tell(w, group, SC_ACTIVE, t)) throw std::runtime_error("SC_OP_READY: " + sceneReason(t));
    g.state = Group::ACTIVE; logCoreState(GROUP_NAME[group], true, "CR_SCENE_TABLES", "");
    logf("%s active in %.1f ms: %zu images, %zu sets", GROUP_NAME[group], std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g.started).count(), g.images.size(), g.sets.size());
  } catch (const std::exception& e) { failGroup(w, group, SC_FAILED, e.what()); }
}
// Between frames, after the previous one's fence: retire what the core no longer wants, build what it wants.
void World::Impl::refreshScene() {
  auto& s = *scene; if (!s.failed.empty() || !s.w || !s.h) return;   // no size before the first frame of a view that was not warmed
  const bool changing = wantedPicmip != picmip || picmipJob.valid() || !picmipUploads.empty();
  for (uint32_t i = 1; i < SC_OBJECTS; ++i) {
    if (auto* g = s.groups[i].get()) {
      if (g->cancel || ((s.head.stale >> i) & 1) || g->samples != sceneSamples || (changing && g->hasDerived())) {
        g->cancel = true;   // the worker ends on its own; never waited for in play
        if (g->job.valid() && g->job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) continue;
        gpu::SceneTables t; s.release(i); s.tell(*this, i, SC_RETIRED, t); logf("%s retired", GROUP_NAME[i]);
      } else if (g->state != Scene::Group::ACTIVE) stepGroup(*this, i, false);
    } else if (((s.head.wanted >> i) & 1) && !changing) startGroup(*this, i, false);
  }
}
// The end of the load, when the scene's size and anti-aliasing are known: the groups the settings want, their programs and pipelines made here.
void World::warmGraphics(int width, int height) { ResourceScope own(&m->owned);
  Impl& w = *m; if (!w.scene) return; auto& s = *w.scene; s.w = width; s.h = height;
  ScGroupIn in = {}; in.w = (uint32_t)width; in.h = (uint32_t)height; gpu::SceneTables t; if (!sceneCall(SC_OP_STEP, &in, sizeof in, t) || t.status) return;
  s.takeHead(w, t);
  for (uint32_t i = 1; i < SC_OBJECTS; ++i) if (((s.head.wanted >> i) & 1) && !s.groups[i]) { startGroup(w, i, true); if (s.groups[i] && !s.groups[i]->hasDerived()) stepGroup(w, i, true); }
}
void World::Impl::stopSceneGroups() {
  if (!scene) return;
  for (uint32_t i = SC_OBJECTS; i-- > 1;) if (scene->groups[i]) { gpu::SceneTables t; scene->release(i); scene->tell(*this, i, SC_RETIRED, t); }
}
static void releaseScene(World::Impl& w) {
  if (!w.scene) return;
  w.stopSceneGroups(); gpu::SceneTables t; w.scene->objects = false; if (w.scene->groups[SC_OBJECTS]) { w.scene->release(SC_OBJECTS); w.scene->tell(w, SC_OBJECTS, SC_RETIRED, t); } w.scene->release(0); w.scene->tell(w, 0, SC_RETIRED, t); w.scene.reset();
}
static void sceneSamplesChanged(World::Impl& w) {   // settings-change time: the map's main pass pipelines now, the other groups are retired and built again (refreshScene)
  if (!w.scene) return; auto& g = *w.scene->groups[0]; g.scenePass = w.rpScene; g.samples = w.sceneSamples;
  // This frame's list is asked for after this: a drawable group without pipelines for the new sample count must be gone by then. One still being built is not drawn; refreshScene retires it.
  for (uint32_t i = 1; i < SC_OBJECTS; ++i) if (auto* other = w.scene->groups[i].get()) {
    if (other->state != World::Impl::Scene::Group::ACTIVE) { other->cancel = true; continue; }
    gpu::SceneTables t; w.scene->release(i); w.scene->tell(w, i, SC_RETIRED, t); logf("%s retired", GROUP_NAME[i]);
  }
  try {
    Recoverable guard; ResourceScope scope(&g.res); w.scene->createPipelines(g);
    if (auto* objects = w.scene->groups[SC_OBJECTS].get()) { ResourceScope theirs(&objects->res); objects->scenePass = w.rpScene; objects->samples = w.sceneSamples; w.scene->createPipelines(*objects); }
  } catch (const std::exception& e) { w.scene->failed = e.what(); }
}
static void sceneImagesChanged(World::Impl& w) {
  if (!w.scene) return; auto& g = *w.scene->groups[0]; g.written = 0;
  try { Recoverable guard; w.scene->writeSets(g, nullptr); } catch (const std::exception& e) { w.scene->failed = e.what(); }
}

// What the core must know of this client's device and block buffers (SC_OP_WORLD / SC_OP_RUNWAY).
static ScWorldIn worldIn(const Context& c) {
  const auto& limits = c.props.limits; VkImageFormatProperties support = {}; ScWorldIn in = {};
  in.anisotropy = limits.maxSamplerAnisotropy; in.maxImages = limits.maxPerStageDescriptorSampledImages; in.maxSamplers = limits.maxPerStageDescriptorSamplers;
  in.uniformAlign = (uint32_t)limits.minUniformBufferOffsetAlignment; in.depthSampled = vkGetPhysicalDeviceImageFormatProperties(c.pd, VK_FORMAT_D32_SFLOAT, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &support) == VK_SUCCESS;
  in.passSlot = PASS_SLOT; in.lightSlot = LIGHT_SLOT; in.drawStride = DRAW_STRIDE; in.drawCap = DRAW_CAP; in.minimapSlot = MINIMAP_SLOT; in.lastPassSlot = GUN_SLOT - 1; return in;
}

bool World::Impl::buildScene(TextureUploadBatch& uploads, const std::function<void(const char*, double)>& progress) {
  const char* record = "SC_OP_QUESTIONS";
  try {
    Recoverable guard; gpu::SceneTables t;
    if (!sceneCall(SC_OP_QUESTIONS, nullptr, 0, t) || t.status) throw std::runtime_error(sceneReason(t));
    std::vector<uint8_t> answers;
    for (uint32_t i = 0; i < t.count(SC_QUESTION); ++i) { const ScQuestion& q = t.row<ScQuestion>(SC_QUESTION, i); if ((uint64_t)q.nameOffset + q.nameLen > t.count(SC_TEXT)) throw std::runtime_error("a name is out of range"); answers.push_back(q.kind == SC_ASK_IMAGE && texFileExists(lower(std::string(t.text() + q.nameOffset, q.nameLen)))); }
    record = "SC_OP_WORLD"; ScWorldIn in = worldIn(c); in.answers = (uint64_t)(uintptr_t)answers.data(); in.answerCount = (uint32_t)answers.size();
    if (!sceneCall(SC_OP_WORLD, &in, sizeof in, t) || t.status) throw std::runtime_error(sceneReason(t));
    record = "CR_SCENE_TABLES"; scene = std::make_unique<Scene>(); scene->start(*this, 0); Scene::Group& g = *scene->groups[0]; Scene::copyRows(g, t);
    ResourceScope scope(&g.res);
    {
      std::vector<std::string> names; for (const ScImage& i : g.images) if (i.source == SC_IMAGE_FILE) names.push_back(Scene::str(g, i.nameOffset, i.nameLen));
      TexturePrefetch ahead(*fs, std::move(names)); struct Use { TexturePrefetch*& slot; ~Use() { slot = nullptr; } } use{prefetch}; prefetch = &ahead;
      scene->create(*this, g, &uploads, &progress);
    }
    scene->writeSets(g, nullptr);
    record = "SC_OP_READY"; if (!scene->tell(*this, 0, SC_BUILT, t)) throw std::runtime_error(sceneReason(t)); g.state = Scene::Group::ACTIVE;
    st.programs = (int)g.programs.size(); st.pipelines = (int)g.pipelines.size();
    logCoreState(GROUP_NAME[0], true, "CR_SCENE_TABLES", ""); logf("world drawing: %zu materials, %zu programs, %zu pipelines, %zu images", g.sets.size(), g.programs.size(), g.pipelines.size(), g.images.size());
    return true;
  } catch (const std::exception& e) {
    logCoreState(GROUP_NAME[0], false, record, "see the next line"); logf("world drawing: %s: %s", record, e.what());
    uploads.flush(); releaseScene(*this); return false;
  }
}

// ---- a frame
static void fillFrameIn(const World::Impl& w, const CameraIn& cam, double time, const uint8_t* poses, int nPoses, int sw, int sh, ScFrameIn& in) {
  memcpy(in.view, cam.view, sizeof in.view); memcpy(in.proj, cam.proj, sizeof in.proj); memcpy(in.position, cam.pos, sizeof in.position); in.nearZ = cam.nearZ; in.farZ = cam.farZ; in.fovY = cam.fovY; in.time = time;
  in.poses = (uint64_t)(uintptr_t)poses; in.poseCount = poses && nPoses > 0 ? (uint32_t)nPoses : 0; in.planFlags = planFlags(w); in.w = (uint32_t)sw; in.h = (uint32_t)sh; in.patches = passPatches(w);
}
// The rows of one pass, inside its render pass. The core's in-scene phase (CR_GPU_PHASE 2) is merged in the core's order.
static void recordSceneRows(World::Impl& w, VkCommandBuffer cb, const gpu::SceneTables& t, const ScPass& pass, World::Impl::Scene::Kind kind, int sw, int sh) {
  auto& s = *w.scene; const int main = World::Impl::Scene::sampleSlot(w.passSamples); const VkDeviceSize zero = 0;
  VkPipeline cur = VK_NULL_HANDLE; VkDescriptorSet curSet = VK_NULL_HANDLE; uint32_t curVertex = 0, curIndex = 0;
  const auto forget = [&] { cur = VK_NULL_HANDLE; curSet = VK_NULL_HANDLE; curVertex = curIndex = 0; };
  uint32_t slot = pass.slot; bool viewed = false;   // the pass blocks in use, and whether a view row changed the viewport and blend constant
  GpuExecutor* const inScene = kind == World::Impl::Scene::MAIN && !w.worldless && w.exec && w.exec->sceneCount() ? w.exec : nullptr; uint32_t sceneAt = 0;
  const auto buffer = [&](uint32_t id) { if (id == SC_HOST_WORLD_VERTICES) return w.vbuf.buf; if (id == SC_HOST_WORLD_INDICES) return w.ibuf.buf; const Buf* b = s.bufferOf(id); return b ? b->buf : (VkBuffer)VK_NULL_HANDLE; };
  const uint32_t end = std::min(t.count(SC_ROW), pass.rowFirst + pass.rowCount);
  for (uint32_t i = pass.rowFirst; i < end; ++i) {
    const ScRow& r = t.row<ScRow>(SC_ROW, i);
    if (inScene && inScene->sceneFlush(cb, sceneAt, (int)r.phase, r.depthKey)) forget();
    if (r.kind == SC_ROW_VIEW) {   // another camera over everything drawn so far (the view weapon)
      if (r.object >= (uint32_t)MAX_PASS_SLOTS) { if (s.failed.empty()) s.failed = "CR_SCENE_TABLES: a view row names no pass slot"; break; }
      slot = r.object; forget();
      if ((r.state & 1) && frameOcclusion) { const VkViewport near_ = {0, 0, (float)sw, (float)sh, 0, 0.001f}; vkCmdSetViewport(cb, 0, 1, &near_); }   // ambient occlusion reads the world's depth afterwards: the weapon goes in front of it instead
      else if (r.state & 1) { VkClearAttachment ca = {}; ca.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT; ca.clearValue.depthStencil = {1.f, 0}; const VkClearRect cr = {{{0, 0}, {(uint32_t)sw, (uint32_t)sh}}, 0, 1}; vkCmdClearAttachments(cb, 1, &ca, 1, &cr); }
      const float blend[4] = {0, 0, 0, r.biasConstant}; vkCmdSetBlendConstants(cb, blend); viewed = true; continue;
    }
    if (r.kind != SC_ROW_DRAW && r.kind != SC_ROW_FULLSCREEN) continue;
    const auto* p = s.pipeOf(r.pipeline); const VkDescriptorSet set = s.setOf(r.set); const VkPipeline pipe = !p ? (VkPipeline)VK_NULL_HANDLE : kind == World::Impl::Scene::MAIN ? p->main[main] : kind == World::Impl::Scene::SINGLE ? p->single : p->colour;
    if (!pipe || !set) { if (s.failed.empty()) s.failed = "CR_SCENE_TABLES: a row names a pipeline or set that was not made"; continue; }
    const bool changed = pipe != cur; if (changed) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); cur = pipe; }
    if (p->bias) vkCmdSetDepthBias(cb, r.biasConstant, 0.f, r.biasSlope);
    if (p->own) { vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, 1, &set, 0, nullptr); curSet = VK_NULL_HANDLE; }
    else {   // set 1 always needs its dynamic offset; the neighbours only when they changed
      const uint32_t dyn = r.drawSlot * DRAW_STRIDE; const VkDescriptorSet sets[] = {w.set0[slot], w.set1, set}; const uint32_t first = changed ? 0 : 1, last = changed || set != curSet ? 3 : 2;
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, first, last - first, sets + first, 1, &dyn); curSet = set;
    }
    if (r.kind == SC_ROW_FULLSCREEN) { vkCmdDraw(cb, 3, 1, 0, 0); cur = VK_NULL_HANDLE; continue; }
    if (r.vertexBuffer != curVertex) { const VkBuffer b = buffer(r.vertexBuffer); if (!b) continue; vkCmdBindVertexBuffers(cb, 0, 1, &b, &zero); curVertex = r.vertexBuffer; }
    if (r.indexBuffer != curIndex) { const VkBuffer b = buffer(r.indexBuffer); if (!b) continue; vkCmdBindIndexBuffer(cb, b, 0, VK_INDEX_TYPE_UINT32); curIndex = r.indexBuffer; }
    vkCmdDrawIndexed(cb, r.indexCount, 1, r.firstIndex, r.vertexOffset, 0); ++(r.pipeline >> 24 == SC_OBJECTS ? w.st.objectDraws : w.st.worldDraws);
  }
  if (viewed) { const VkViewport vp = {0, 0, (float)sw, (float)sh, 0, 1}; vkCmdSetViewport(cb, 0, 1, &vp); const float zero4[4] = {}; vkCmdSetBlendConstants(cb, zero4); }
  if (inScene) inScene->sceneFlush(cb, sceneAt, 3, 0);
}
// The frames after a failure in play (logged loudly, once): nothing but the HUD, until the next map.
static void recordEmpty(World::Impl& w, VkCommandBuffer cb, VkFramebuffer mainFb, int sw, int sh, const std::function<void(VkCommandBuffer)>& overlay, int framebufferHeight) {
  VkClearValue cv[2] = {}; cv[0].color = {{0.f, 0.f, 0.f, 1.f}}; cv[1].depthStencil = {1.f, 0}; w.passSamples = w.sceneSamples;
  VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; rb.renderPass = w.passSamples == VK_SAMPLE_COUNT_1_BIT ? w.rpScreen : w.rpScene; rb.framebuffer = mainFb; rb.renderArea = {{0, 0}, {(uint32_t)sw, (uint32_t)framebufferHeight}}; rb.clearValueCount = 2; rb.pClearValues = cv;
  vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE); const VkViewport vp = {0, 0, (float)sw, (float)sh, 0, 1}; const VkRect2D sc = {{0, 0}, {(uint32_t)sw, (uint32_t)sh}}; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &sc);
  if (overlay) overlay(cb); vkCmdEndRenderPass(cb);
}
static void placeObjects(World::Impl& w);   // nc_scene_objects.inl
// Every later frame shows the HUD only; said once, with the reason.
static void sceneFailed(World::Impl& w) {
  auto& s = *w.scene; if (s.told) return; s.told = true; logCoreState(GROUP_NAME[0], false, "CR_SCENE_TABLES", "a frame failed (next line)"); logf("world drawing STOPPED until the next map: %s", s.failed.c_str());
  w.noticeText = "Drawing stopped because of an error. Load the map again."; w.noticeWaiting = true;
}
static void recordScene(World::Impl& w, VkCommandBuffer cb, VkFramebuffer mainFb, int sw, int sh, const CameraIn& cam, double time, const uint8_t* poses, int nPoses, const std::function<void(VkCommandBuffer)>& overlay, int framebufferHeight) {
  typedef World::Impl::Scene Scene; auto& s = *w.scene; const auto t0 = std::chrono::steady_clock::now(); s.w = sw; s.h = sh;
  if (s.objects) placeObjects(w);
  if (s.failed.empty()) {
    ScFrameIn in = {}; fillFrameIn(w, cam, time, poses, nPoses, sw, sh, in);
    if (!sceneCall(SC_OP_FRAME, &in, sizeof in, s.frame) || s.frame.status) s.failed = "SC_OP_FRAME: " + sceneReason(s.frame); else s.takeHead(w, s.frame);
  }
  if (!s.failed.empty()) { sceneFailed(w); recordEmpty(w, cb, mainFb, sw, sh, overlay, framebufferHeight); return; }
  if (s.objects) s.recordStaged(*s.groups[SC_OBJECTS], cb);
  const uint32_t nPass = s.frame.count(SC_PASS); w.st.passes = (int)s.head.passes;
  const auto t1 = std::chrono::steady_clock::now();
  for (auto& g : s.groups) if (g && g->state == Scene::Group::ACTIVE && !g->fresh.empty()) { vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, (uint32_t)g->fresh.size(), g->fresh.data()); g->fresh.clear(); }
  for (uint32_t i = 0; i < nPass; ++i) {
    const ScPass& p = s.frame.row<ScPass>(SC_PASS, i); const bool main = p.target == SC_TARGET_MAIN; const Scene::Target* target = main ? nullptr : s.targetOf(p.target);
    if ((!main && !target) || p.slot >= (uint32_t)MAX_PASS_SLOTS) { s.failed = "SC_PASS: no such target or slot"; continue; }
    const uint32_t rw = main ? (uint32_t)sw : target->w, rh = main ? (uint32_t)sh : target->h;
    VkClearValue cv[2] = {}; memcpy(cv[0].color.float32, p.clear, sizeof p.clear); cv[1].depthStencil = {p.clearDepth, 0};
    VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; w.passSamples = main ? w.sceneSamples : VK_SAMPLE_COUNT_1_BIT; rb.renderPass = target ? target->pass : w.passSamples == VK_SAMPLE_COUNT_1_BIT ? w.rpScreen : w.rpScene; rb.framebuffer = main ? mainFb : target->fb;
    rb.renderArea = {{0, 0}, {rw, main ? (uint32_t)framebufferHeight : rh}}; rb.clearValueCount = 2; rb.pClearValues = cv; vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport vp = {0, 0, (float)rw, (float)rh, 0, 1}; const VkRect2D sc = {{0, 0}, {rw, rh}}; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &sc);
    const float zero[4] = {}; vkCmdSetBlendConstants(cb, zero); vkCmdSetDepthBias(cb, 0.f, 0.f, 0.f);
    recordSceneRows(w, cb, s.frame, p, main ? Scene::MAIN : target->depth ? Scene::SINGLE : Scene::COLOUR, sw, sh);
    if (main && overlay) overlay(cb);
    vkCmdEndRenderPass(cb);
    if (target && target->readDepth) imageBarrier(cb, target->readDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
      VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, VK_IMAGE_ASPECT_DEPTH_BIT);
  }
  w.st.planMs = std::chrono::duration<double, std::milli>(t1 - t0).count(); w.st.recordMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
}
static const ScPass* sceneMinimap(World::Impl& w, const QcMinimapOut& view, double playerY, double minY, double time, const uint8_t* poses, int nPoses) {
  auto& s = *w.scene; if (s.objects) placeObjects(w); if (!s.failed.empty()) return nullptr;
  ScMinimapIn in = {}; in.playerY = playerY; in.minY = minY; in.time = time; in.view = (uint64_t)(uintptr_t)&view; in.poses = (uint64_t)(uintptr_t)poses; in.poseCount = poses && nPoses > 0 ? (uint32_t)nPoses : 0; in.patches = passPatches(w);
  if (!sceneCall(SC_OP_MINIMAP, &in, sizeof in, s.mini) || s.mini.status || s.mini.count(SC_PASS) != 1) { s.failed = "SC_OP_MINIMAP: " + sceneReason(s.mini); return nullptr; }   // logged by the next frame
  s.takeHead(w, s.mini); return &s.mini.row<ScPass>(SC_PASS, 0);
}
static void recordSceneMinimap(World::Impl& w, VkCommandBuffer cb, const ScPass& pass) { recordSceneRows(w, cb, w.scene->mini, pass, World::Impl::Scene::SINGLE, 0, 0); }

#include "nc_scene_objects.inl"
