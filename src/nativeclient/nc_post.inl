// Included by nc_world.cpp: the images a scene is drawn into when it does not go straight to the screen (r_renderScale, r_gamma, r_contrast, ambient occlusion).
// What turns them into the picture on the screen is the core's post passes (CR_GPU_PHASE 1, run by nc_gpuexec.cpp). At the default values no image is made.

static VkRenderPass makeSampledColorPass(const Context& c, VkFormat format) {
  VkAttachmentDescription at{};
  at.format = format;
  at.samples = VK_SAMPLE_COUNT_1_BIT;
  at.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  at.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  at.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkAttachmentReference output{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &output;
  VkSubpassDependency deps[] = {
    {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
     VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0},
    {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 0}
  };
  VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  info.attachmentCount = 1; info.pAttachments = &at;
  info.subpassCount = 1; info.pSubpasses = &sub;
  info.dependencyCount = 2; info.pDependencies = deps;
  VkRenderPass pass;
  NC_CK(vkCreateRenderPass(c.dev, &info, nullptr, &pass));
  return pass;
}

static void postFree(const Context& c, Image& im) { if (im.view) vkDestroyImageView(c.dev, im.view, nullptr); if (im.img) vkDestroyImage(c.dev, im.img, nullptr); if (im.mem) vkFreeMemory(c.dev, im.mem, nullptr); im = Image(); }

// An ambient occlusion pass reads the depth: multisampled scenes bring their own (msDepth, SceneTargets), else it is made here.
void PostPass::resize(const Context& c, VkRenderPass screenPass, int nw, int nh) {
  NC_CK(vkDeviceWaitIdle(c.dev)); if (fb) vkDestroyFramebuffer(c.dev, fb, nullptr); fb = VK_NULL_HANDLE; postFree(c, color); postFree(c, depth); w = nw; h = nh; ++generation;
  color = makeImage(c, w, h, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 1, VK_IMAGE_ASPECT_COLOR_BIT);
  if (!msDepth) {
    depth = makeImage(c, w, h, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | (frameOcclusion ? VK_IMAGE_USAGE_SAMPLED_BIT : 0), 1, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView v[2] = {color.view, depth.view}; VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO}; fi.renderPass = screenPass; fi.attachmentCount = 2; fi.pAttachments = v; fi.width = (uint32_t)w; fi.height = (uint32_t)h; fi.layers = 1; NC_CK(vkCreateFramebuffer(c.dev, &fi, nullptr, &fb));
  }
  logf("post pass: scene %d x %d", w, h);
}
