// What a worker thread needs to upload images it makes: used by the core's scene groups (nc_scene.inl).
struct UploadLane {
  struct Upload {
    ResourceSet temporary;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    size_t bytes = 0;
  };
  Context context;
  std::atomic<bool> cancel{false};
  std::unique_ptr<Upload> upload;
  std::atomic<bool> pending{false};
  bool submitted = false;

  // A single producer and consumer. Only the render thread submits to the
  // graphics queue. The worker recycles staging after the upload fence signals.
  void flush() {
    if (!upload || cancel) return;
    NC_CK(vkEndCommandBuffer(upload->command));
    pending.store(true);
    while (pending.load() && !cancel.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (cancel) return; // the render thread retires a submitted wave on cancellation
    upload->temporary.release(context.dev);
    upload.reset();
  }

  void beginUpload() {
    upload = std::make_unique<Upload>();
    ResourceScope scope(&upload->temporary);
    VkCommandPoolCreateInfo pool = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = context.qfam;
    pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkCommandPool handle;
    NC_CK(vkCreateCommandPool(context.dev, &pool, nullptr, &handle));
    VkCommandBufferAllocateInfo alloc = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = handle; alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; alloc.commandBufferCount = 1;
    NC_CK(vkAllocateCommandBuffers(context.dev, &alloc, &upload->command));
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    NC_CK(vkBeginCommandBuffer(upload->command, &begin));
    VkFenceCreateInfo info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    NC_CK(vkCreateFence(context.dev, &info, nullptr, &upload->fence));
  }

  bool uploadReady() {
    if (!pending.load()) return true;
    if (!submitted) {
      if (cancel) return true;
      VkSubmitInfo info = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
      info.commandBufferCount = 1; info.pCommandBuffers = &upload->command;
      if (vkQueueSubmit(context.queue, 1, &info, upload->fence) != VK_SUCCESS)
        throw std::runtime_error("texture upload failed");
      submitted = true;
      return false;
    }
    if (vkWaitForFences(context.dev, 1, &upload->fence, VK_TRUE, 0) == VK_TIMEOUT) return false;
    submitted = false;
    pending.store(false);
    return true;
  }

  // Render thread, after the worker ended.
  void releaseLane() {
    if (submitted) vkWaitForFences(context.dev, 1, &upload->fence, VK_TRUE, UINT64_MAX);
    if (upload) upload->temporary.release(context.dev);
    upload.reset(); submitted = false; pending.store(false);
  }
};
// Companion images computed from the map's own files, one per distinct pixel content and recipe.
struct DerivedImages {
  enum { OK, SKIP, FULL };
  std::map<std::tuple<int,int,int,std::string>, Image> images;
  template <class Derive>
  int make(UploadLane& lane, const FileSource& fs, const std::string& name, int recipe, int picmip, bool flip, bool srgb,
           VkDeviceSize budget, VkDeviceSize& allocatedBytes, Image& out, const Derive& derive) {
    const Context& c = lane.context;
    TexturePixels pixels{name};
    if (!pixels.load(fs, true, picmip)) return SKIP;
    const int w = pixels.size[0], h = pixels.size[1];
    const size_t len = size_t(w) * h * 4;
    if (len > pixels.rgba.size() || len > INT_MAX || lane.cancel) return SKIP;
    const auto key = std::make_tuple(w, h, recipe, sha256Hex(pixels.rgba.data(), len));
    const auto found = images.find(key);
    if (found != images.end()) { out = found->second; return OK; }
    if (!derive(pixels.rgba.data(), int(len), w, h) || lane.cancel) return SKIP;
    if (allocatedBytes + len + len/3 > budget) return FULL;
    if (lane.upload && lane.upload->bytes + len > (4u<<20)) lane.flush();
    if (lane.cancel) return SKIP;
    if (!lane.upload) lane.beginUpload();
    Buf staging; uint32_t mips;
    out = stageTexture(c, pixels.rgba.data(), w, h, flip, srgb, staging, mips, &lane.upload->temporary);
    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(c.dev, out.img, &requirements);
    allocatedBytes += requirements.size;
    if (allocatedBytes > budget) throw std::runtime_error("graphics budget exceeded");
    recordTextureUpload(lane.upload->command, out, staging, mips);
    lane.upload->bytes += len;
    images[key] = out;
    return OK;
  }
};

// The level the core's settings ask for (rc_relief_live_v1 op 0): only what the picture's filters are told (World::highGraphics); which groups are drawn is the core's.
void World::Impl::readGraphicsLevel() { graphicsLevel = rc_relief_live_v1(0, nullptr, 0, 4, 0, nullptr); }
void World::updateGraphics() { if (!m->worldless) m->readGraphicsLevel(); }
// The graphics notice words come from the core (CR_GRAPHICS_EVENT -> CR_NOTICE).
void World::Impl::setNotice(int event) {
  uint8_t in[16], out[256]; uint32_t n = 0, got = 0; const uint8_t e = (uint8_t)event; core_record_put(in, sizeof in, &n, CR_GRAPHICS_EVENT, 1, &e, 1);
  if (coreFrameExchange(in, n, out, sizeof out, got)) {
    CoreRecordReader r = {out, got, 0}; CoreRecord c;
    while (core_record_next(&r, &c)) if (c.type == CR_NOTICE && c.version == 1 && c.size > 1 && c.payload[0] == e) { noticeText.assign((const char*)c.payload + 1, c.size - 1); noticeWaiting = true; logCoreState("graphics notice", true, "CR_NOTICE", ""); return; }
  }
  logCoreState("graphics notice", false, "CR_GRAPHICS_EVENT/CR_NOTICE", "the core sent no words for this event");
}
const char* World::takeGraphicsNotice() { if (!m->noticeWaiting) return nullptr; m->noticeWaiting = false; return m->noticeText.c_str(); }
void World::stopGraphics() { m->stopSceneGroups(); }
