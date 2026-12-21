// The map's plain programs, material sets and buffers never change. The optional
// overlay is created only on request, and owns everything derived from them.
struct LiveBinding { VkDescriptorSet set = VK_NULL_HANDLE; VkPipeline pipe = VK_NULL_HANDLE; };

struct World::Impl::LiveRelief {
  Impl gpu;  // isolated program and pipeline cache using the ordinary executor
  struct Upload {
    ResourceSet temporary;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    size_t bytes = 0;
  };
  struct High {
    Buf materials{}, shadow{};
    int32_t candidates[32]{};
    int n = 0, probes = 0;
    size_t stride = 0, offset = 0;
    bool logged = false;
  };
  std::unique_ptr<High> high;

  void updateShadow() {
    if (!high || !high->n) return;
    if (reliefReader()(12, high->shadow.ptr, 1088, high->n, 0, high->candidates)==1 && !high->logged) {
      logf("High shadow active");
      high->logged = true;
    }
  }
  int level = 0;
  using Sources = std::map<std::pair<std::string,int>, std::vector<uint32_t>>;
  struct MaterialImage { uint32_t id; VkImageView view; };
  std::atomic<bool> cancel{false};
  std::future<void> worker;
  std::unique_ptr<Upload> upload;
  std::atomic<bool> pending{false};
  bool submitted = false, active = false;
  std::vector<MaterialImage> materials;
  std::vector<VkDescriptorSet> sets;
  uint32_t samplerBinding = 0;
  size_t bound = 0;
  LiveBinding last;
  const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

  // A single producer and consumer. Only the render thread submits to the
  // graphics queue. The worker recycles staging after the upload fence signals.
  void flush() {
    if (!upload || cancel) return;
    NC_CK(vkEndCommandBuffer(upload->command));
    pending.store(true);
    while (pending.load() && !cancel.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (cancel) return; // the render thread retires a submitted wave on cancellation
    upload->temporary.release(gpu.c.dev);
    upload.reset();
  }

  void beginUpload() {
    upload = std::make_unique<Upload>();
    ResourceScope scope(&upload->temporary);
    VkCommandPoolCreateInfo pool = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = gpu.c.qfam;
    pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkCommandPool handle;
    NC_CK(vkCreateCommandPool(gpu.c.dev, &pool, nullptr, &handle));
    VkCommandBufferAllocateInfo alloc = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = handle; alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; alloc.commandBufferCount = 1;
    NC_CK(vkAllocateCommandBuffers(gpu.c.dev, &alloc, &upload->command));
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    NC_CK(vkBeginCommandBuffer(upload->command, &begin));
    VkFenceCreateInfo info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    NC_CK(vkCreateFence(gpu.c.dev, &info, nullptr, &upload->fence));
  }

  void prepare(ReliefV1 api, const FileSource& fs, const std::vector<uint8_t>& record,
               const Sources& sources, const std::vector<DrawState>& states) {
    ResourceScope scope(&gpu.owned);
    struct Restore { bool prior = optionalGraphics; ~Restore() { optionalGraphics = prior; } } restore;
    optionalGraphics = true; // this dedicated async thread never touches the shared pipeline cache
    VkImageFormatProperties support{};
    const auto flags = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (vkGetPhysicalDeviceImageFormatProperties(gpu.c.pd, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
          VK_IMAGE_TILING_OPTIMAL, flags, 0, &support) != VK_SUCCESS)
      throw std::runtime_error("texture format unsupported");
    const VkDeviceSize budget = reliefBudget(gpu.c);
    VkDeviceSize allocatedBytes = 0;
    if (budget < (4u<<20)) throw std::runtime_error("insufficient graphics memory");
    Program p;
    memcpy(&p, record.data(), sizeof p);
    const size_t offset = sizeof p + size_t(p.uniformCount) * sizeof(UniformSlot);
    if (offset > record.size() || p.uniformFirst || p.vertexOffset > record.size()-offset ||
        p.vertexLen > record.size()-offset-p.vertexOffset || p.fragmentOffset > record.size()-offset ||
        p.fragmentLen > record.size()-offset-p.fragmentOffset) throw std::runtime_error("invalid relief program");
    gpu.progs.resize(1);
    Prog& program = gpu.progs.front();
    gpu.buildProgram(program, p, reinterpret_cast<const UniformSlot*>(record.data()+sizeof p),
                     record.data()+offset, -1);
    program.names = nullptr;
    if (!program.ok) throw std::runtime_error("relief shader unavailable");
    for (const auto& u : program.slots)
      if (u.source == US_DIFFUSE && u.arg == 1) samplerBinding = u.binding;
    if (!samplerBinding) throw std::runtime_error("missing companion slot");
    for (const auto& state : states) {
      if (cancel) return;
      gpu.passSamples = VK_SAMPLE_COUNT_1_BIT;
      gpu.pipelineFor(0, state);
      if (gpu.sceneSamples != VK_SAMPLE_COUNT_1_BIT) {
        gpu.passSamples = gpu.sceneSamples;
        gpu.pipelineFor(0, state);
      }
    }
    int32_t usage[2] = {};
    std::map<std::tuple<int,int,int,std::string>, VkImageView> images;
    for (const auto& src : sources) {
      if (cancel) return;
      const int recipe = src.first.second;
      TexturePixels pixels{src.first.first};
      if (!pixels.load(fs, true, gpu.picmip)) continue;
      const int w = pixels.size[0], h = pixels.size[1];
      const size_t len = size_t(w) * h * 4;
      if (len > pixels.rgba.size() || len > INT_MAX || cancel) continue;
      auto& view = images[{w,h,recipe,sha256Hex(pixels.rgba.data(),len)}];
      if (!view) {
        if (api(1+recipe, pixels.rgba.data(), int(len), w, h, usage) != 1 || cancel) continue;
        if (allocatedBytes + len + len/3 > budget) break;
        if (upload && upload->bytes + len > (4u<<20)) flush();
        if (cancel) return;
        if (!upload) beginUpload();
        Buf staging; uint32_t mips;
        const Image image = stageTexture(gpu.c, pixels.rgba.data(), w, h, true, false,
                                         staging, mips, &upload->temporary);
        VkMemoryRequirements requirements;
        vkGetImageMemoryRequirements(gpu.c.dev, image.img, &requirements);
        allocatedBytes += requirements.size;
        if (allocatedBytes > budget) throw std::runtime_error("graphics budget exceeded");
        recordTextureUpload(upload->command, image, staging, mips);
        upload->bytes += len;
        view = image.view;
      }
      for (uint32_t id : src.second) materials.push_back({id, view});
    }
    flush();
    if (cancel || materials.empty()) return;
    const uint32_t count = uint32_t(materials.size());
    if (level == 3) {
      high = std::make_unique<High>();
      for (const auto& u : program.slots)
        if (u.block == BLK_MATERIAL && u.source == US_STAGE_DATA && u.arg == 1 && u.size == 112)
          high->offset = u.offset;
      if (!high->offset || program.stageVec4 != 68) throw std::runtime_error("invalid High lighting layout");
      const size_t align = std::max<size_t>(256, gpu.c.props.limits.minUniformBufferOffsetAlignment);
      high->stride = (std::max<size_t>(512, high->offset+112)+align-1)/align*align;
      const size_t bytes = high->stride*count;
      if (bytes > (16u<<20) || allocatedBytes+bytes+1088 > budget) throw std::runtime_error("High lighting budget exceeded");
      high->materials = makeBuf(gpu.c, bytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
      high->shadow = makeBuf(gpu.c, 1088, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
      memset(high->shadow.ptr, 0, 1088);
    }
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2*count},
                                    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3*count}};
    VkDescriptorPoolCreateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    info.poolSizeCount = 2; info.pPoolSizes = sizes; info.maxSets = count;
    NC_CK(vkCreateDescriptorPool(gpu.c.dev, &info, nullptr, &gpu.pool));
    std::vector<VkDescriptorSetLayout> layouts(count, program.set2);
    std::vector<VkDescriptorSet> allocated(count);
    VkDescriptorSetAllocateInfo alloc = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = gpu.pool; alloc.descriptorSetCount = count; alloc.pSetLayouts = layouts.data();
    NC_CK(vkAllocateDescriptorSets(gpu.c.dev, &alloc, allocated.data()));
    for (size_t i = 0; i < count; ++i) sets[materials[i].id] = allocated[i];
    logf("relief prepared: textures=%zu allocatedBytes=%llu materials=%u", std::count_if(images.begin(), images.end(), [](const auto& entry){return !!entry.second;}), (unsigned long long)allocatedBytes, count);
  }

  bool uploadReady() {
    if (!pending.load()) return true;
    if (!submitted) {
      if (cancel) return true;
      VkSubmitInfo info = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
      info.commandBufferCount = 1; info.pCommandBuffers = &upload->command;
      if (vkQueueSubmit(gpu.c.queue, 1, &info, upload->fence) != VK_SUCCESS)
        throw std::runtime_error("relief upload failed");
      submitted = true;
      return false;
    }
    if (vkWaitForFences(gpu.c.dev, 1, &upload->fence, VK_TRUE, 0) == VK_TIMEOUT) return false;
    submitted = false;
    pending.store(false);
    return true;
  }

  // The program uses the exact base block bindings plus a single companion.
  // Copy the original descriptors after the frame fence, never rewrite them.
  void bind(const Impl& world) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(400);
    do {
      const auto& item = materials[bound++];
      const auto set = sets[item.id];
      VkCopyDescriptorSet copies[4] = {};
      uint32_t count = 0;
      const auto copy = [&](uint32_t slot) {
        auto& c = copies[count++]; c.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
        c.srcSet = world.matGpu[item.id].set; c.dstSet = set;
        c.srcBinding = c.dstBinding = slot; c.descriptorCount = 1;
      };
      VkWriteDescriptorSet writes[3]{};
      VkDescriptorBufferInfo buffers[2]{};
      if (!high) { copy(0); copy(1); }
      else {
        const auto api = reliefReader();
        if (bound == 1) high->n = std::clamp(api(11, reinterpret_cast<uint8_t*>(high->candidates), 128, 0, 0, nullptr), 0, 32);
        const size_t offset = (bound-1)*high->stride;
        auto dst = high->materials.ptr+offset;
        memcpy(dst, world.matBuf.ptr+world.matGpu[item.id].matOff, 512);
        memset(dst+high->offset, 0, 112);
        if (bound <= 2048 && api(10, dst+high->offset, 112, item.id, 0, nullptr)==1) ++high->probes;
        buffers[0] = {high->materials.buf, offset, high->stride};
        buffers[1] = {high->shadow.buf, 0, 1088};
        for (unsigned i=0; i<2; ++i) {
          auto& u = writes[i+1];
          u.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
          u.dstSet = set; u.dstBinding = i; u.descriptorCount = 1;
          u.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; u.pBufferInfo = buffers+i;
        }
      }
      for (const auto& u : gpu.progs[0].slots)
        if (u.block == BLK_SAMPLER && u.binding != samplerBinding) {
          if (count == 4) throw std::runtime_error("unexpected relief binding");
          copy(u.binding);
        }
      VkDescriptorImageInfo image = {world.samp, item.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      auto& write = writes[0]; write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      write.dstSet = set; write.dstBinding = samplerBinding; write.descriptorCount = 1;
      write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; write.pImageInfo = &image;
      vkUpdateDescriptorSets(gpu.c.dev, high ? 3 : 1, writes, count, copies);
    } while (bound < materials.size() && std::chrono::steady_clock::now() < deadline);
    if (bound == materials.size()) {
      if (high) logf("High lighting: probes=%d caster batches=%d", high->probes, high->n);
      active = true;
      logf("relief active in %.1f ms", std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count());
      std::vector<MaterialImage>().swap(materials);
    }
  }

  const LiveBinding* binding(uint32_t id, const DrawState& state, VkSampleCountFlagBits samples) {
    if (!active || id>=sets.size() || !sets[id]) return nullptr;
    auto& cached = gpu.progs[0].lastPipeline;
    const uint32_t key = state.sampleKey(samples);
    if (!cached.pipe || cached.key != state.pipelineKey || cached.samples != key) {
      auto found = gpu.pipes.find({0, state.pipelineKey, key});
      if (found == gpu.pipes.end()) return nullptr; // never compile while recording
      cached = {state.pipelineKey, key, found->second.pipe};
    }
    last = {sets[id], cached.pipe};
    return &last;
  }
};

void World::Impl::requestRelief() {
  const auto api = reliefReader();
  const int requested = api ? api(0, nullptr, 0, 3, 0, nullptr) : 0;
  if (requested != wantRelief) { bloomFailed = false; reliefFailed = false; reliefNotice = nullptr; }
  wantRelief = requested;
}
const char* World::takeGraphicsNotice() {
  const char* message = m->reliefNotice;
  m->reliefNotice = nullptr;
  return message;
}
void World::stopGraphics() { m->stopBloom(); m->stopRelief(); }
void World::updateGraphics() { if (!m->worldless) m->requestRelief(); }

void World::Impl::stopRelief() {
  if (!live) return;
  if (live->active) vkDeviceWaitIdle(c.dev);
  live->cancel = true;
  if (live->worker.valid()) live->worker.wait();
  if (live->submitted) vkWaitForFences(c.dev, 1, &live->upload->fence, VK_TRUE, UINT64_MAX);
  if (live->upload) live->upload->temporary.release(c.dev);
  live->gpu.owned.release(c.dev);
  live.reset();
  logf("relief retired");
}

void World::Impl::refreshRelief() {
  const bool changing = wantedPicmip != picmip || picmipJob.valid() || !picmipUploads.empty();
  try {
    if (live) {
      if (live->level != wantRelief || changing || live->gpu.sceneSamples != sceneSamples) {
        live->active = false;
        live->cancel = true;
      }
      if (live->active) return;
      if (!live->uploadReady()) return;
      if (live->worker.valid()) {
        if (live->worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        live->worker.get();
      }
      if (live->cancel) { stopRelief(); return; }
      if (live->materials.empty()) throw std::runtime_error("no supported textures");
      live->bind(*this);
      if (live->active) reliefNotice = "Enhanced Graphics active.";
      return;
    }
    if (!wantRelief || changing || reliefFailed || worldless || !fs || mats.empty() || pipes.empty()) return;
    const auto api = reliefReader();
    if (!api) return;
    const auto& limits = c.props.limits;
    std::vector<uint8_t> eligible(mats.size());
    const int len = api(wantRelief == 3 ? 13 : 1, eligible.data(), int(eligible.size()), int(limits.maxPerStageDescriptorSampledImages),
                        int(limits.maxPerStageDescriptorSamplers), nullptr);
    if (len < int(sizeof(Program))) throw std::runtime_error(len ? "unsupported program" : "no eligible materials");
    const auto ptr = rc_variant_ptr();
    std::vector<uint8_t> record(ptr, ptr+len);
    LiveRelief::Sources sources;
    std::set<uint32_t> ids;
    for (uint32_t i=0; i<eligible.size(); ++i) if (eligible[i] && matGpu[i].set && !matGpu[i].diffuse.empty()) {
      sources[{lower(matGpu[i].diffuse),eligible[i]}].push_back(i);
      ids.insert(matGpu[i].programId);
    }
    if (sources.empty()) throw std::runtime_error("no resolved images");
    std::vector<DrawState> states;
    for (const auto& p : pipes) if (ids.count(std::get<0>(p.first))) states.push_back(p.second.state);
    if (states.empty()) throw std::runtime_error("no compatible pipelines");
    live = std::make_unique<LiveRelief>();
    live->level = wantRelief;
    auto& overlay = live->gpu;
    overlay.c = c; overlay.picmip = picmip;
    overlay.set0Layout = set0Layout; overlay.set1Layout = set1Layout;
    overlay.rpScreen = rpScreen; overlay.rpScene = rpScene; overlay.sceneSamples = sceneSamples;
    live->sets.resize(mats.size());
    reliefNotice = "Enhanced Graphics preparing surfaces for this map.";
    logf("relief preparing: %zu sources", sources.size());
    live->worker = std::async(std::launch::async,
      [job=live.get(), api, dispatch=currentCoreDispatch(), files=fs->snapshot(),
       sources=std::move(sources), record=std::move(record), states=std::move(states)] {
        CoreDispatchScope scope(dispatch);
        job->prepare(api, files, record, sources, states);
      });
  } catch (const std::exception& e) {
    logf("relief unavailable: %s", e.what());
    reliefNotice = (!strcmp(e.what(), "no eligible materials") || !strcmp(e.what(), "no supported textures"))
      ? "Enhanced Graphics Off on this map. No eligible surfaces."
      : "Enhanced Graphics Off. See the client log for details.";
    if(wantRelief>=2 && bloom && !bloom->cancel)
      reliefNotice = bloom->active ? "Enhanced Graphics glow active. No surface relief."
                                  : "No surface relief. Preparing glow.";
    reliefFailed = true;
    if (live) { live->active = false; live->cancel = true; }
  }
}
