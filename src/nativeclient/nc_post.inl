// Included by nc_world.cpp: r_renderScale, r_gamma and r_contrast. The frame is drawn into an offscreen image (scaled), then one fullscreen triangle puts it on the screen
// (bilinear, as the browser's canvas upscale; gamma then contrast as the page's CSS filter). At the default values the client never calls this: no image, no pass.

static const char* const POST_VS = "#version 450\nlayout(location=0) out vec2 uv;\nvoid main(){uv=vec2((gl_VertexIndex<<1)&2,gl_VertexIndex&2);gl_Position=vec4(uv*2.0-1.0,0.0,1.0);}\n";
static const char* const POST_FS = R"GLSL(#version 450
#extension GL_EXT_control_flow_attributes : require
layout(location=0) in vec2 uv;
#ifdef AO_BUILD
layout(location=0) out vec2 aoDepth;
#else
layout(location=0) out vec4 o;
layout(set=0,binding=0) uniform sampler2D src;
#endif
layout(push_constant,std430) uniform P {
  float exponent, contrast, strength, ao;
  ivec2 offsets[12], margin, size;
} p;
#ifdef AO_ENABLED
#ifdef MS
layout(binding=1) uniform sampler2DMS sceneDepth;
#else
layout(binding=1) uniform sampler2D sceneDepth;
#endif
#ifdef AO_BUILD
float pairWeight(ivec2 pos, ivec2 d, float z, float scale) {
  float a=texelFetch(sceneDepth,pos+d,0).r,b=texelFetch(sceneDepth,pos-d,0).r;
  vec2 delta=(z-vec2(a,b))*scale;
  float weight=smoothstep(.002,.045,delta.x+delta.y)*(1.-smoothstep(.12,.45,max(abs(delta.x),abs(delta.y))));
  return min(a,b)<=.001 || max(a,b)>=1. ? 0. : weight;
}
void main(){
  // Half-grid point (i,j) represents full-resolution texel (2i,2j), even on odd-sized targets.
  ivec2 pos=ivec2(gl_FragCoord.xy)*2;
  float z=texelFetch(sceneDepth,pos,0).r;
  if(z<=.001 || z>=1.){aoDepth=vec2(1.,0.);return;}
  float scale=1./max(1.-z,0.00001), sum=0.;
  // Opposite taps cancel the slope on flat surfaces. Only edge pixels need per-pair bounds checks.
  ivec2 room=min(pos,p.size-1-pos);
  if(all(greaterThanEqual(room,p.margin))){
    [[unroll]] for(int i=0;i<12;i++) sum+=pairWeight(pos,p.offsets[i],z,scale);
  }else{
    for(int i=0;i<12;i++){
      ivec2 d=p.offsets[i];
      if(all(lessThanEqual(abs(d),room))) sum+=pairWeight(pos,d,z,scale);
    }
  }
  // High adds a rotated kernel in the same pass at the user's strength.
  if(p.ao<0.){
    for(int i=0;i<12;i++){
      ivec2 d=ivec2(-p.offsets[i].y,p.offsets[i].x);
      if(all(lessThanEqual(abs(d),room))) sum+=pairWeight(pos,d,z,scale);
    }
    sum*=.5;
  }
  // Store 1-z so half floats retain precision for distant geometry.
  aoDepth=vec2(1.-abs(p.ao)*.55*sum/12.,1.-z);
}
#else
layout(binding=2) uniform sampler2D halfAo;
float visibility(){
  vec2 full=uv*vec2(p.size);
  ivec2 pos=clamp(ivec2(full),ivec2(0),p.size-1);
  float z=texelFetch(sceneDepth,pos,0).r;
  if(z<=.001 || z>=1.)return 1.;
  vec2 grid=(full-.5)*.5;
  ivec2 base=ivec2(floor(grid)), limit=(p.size-1)/2;
  vec2 f=fract(grid);
  vec4 spatial=vec4(1.-f.x,f.x,1.-f.x,f.x)*vec4(1.-f.y,1.-f.y,f.y,f.y);
  vec2 a=texelFetch(halfAo,clamp(base,ivec2(0),limit),0).rg;
  vec2 b=texelFetch(halfAo,clamp(base+ivec2(1,0),ivec2(0),limit),0).rg;
  vec2 c=texelFetch(halfAo,clamp(base+ivec2(0,1),ivec2(0),limit),0).rg;
  vec2 d=texelFetch(halfAo,clamp(base+ivec2(1,1),ivec2(0),limit),0).rg;
  float depth=1.-z;
  vec4 error=abs(vec4(a.y,b.y,c.y,d.y)-depth)/max(depth,0.00001);
  vec4 weights=spatial*(1.-smoothstep(vec4(.015),vec4(.10),error));
  float total=dot(weights,vec4(1.));
  // A thin foreground surface can have no matching half-resolution neighbours.
  return total>1.e-5 ? dot(weights,vec4(a.x,b.x,c.x,d.x))/total : 1.;
}
#endif
#else
float visibility(){return 1.;}
#endif
#ifndef AO_BUILD
)GLSL"
  "void main(){vec3 c=texture(src,uv).rgb*visibility();if(p.exponent!=1.0||p.contrast!=1.0){c=pow(c,vec3(p.exponent));c=clamp(c*p.contrast+0.5-0.5*p.contrast,0.0,1.0);}if(p.strength>0.0){vec3 curve=c+c*(1.0-c)*(2.0*c-0.85)*0.32;float y=dot(curve,vec3(.2126,.7152,.0722));c=mix(c,clamp(curve+0.18*(curve-y),0.0,1.0),p.strength);}o=vec4(c,1.0);}\n#endif\n";

static void setOcclusionOffsets(PostPass::Parameters& p, int width, int height) {
  p.size[0] = width;
  p.size[1] = height;
  p.margin[0] = p.margin[1] = 0;
  for (int i = 0; i < 12; ++i) {
    const float angle = i * 2.399963f;
    const float radius = std::max(1.f, height * (.002f + .0016f * i));
    p.offsets[i][0] = int32_t(std::round(std::cos(angle) * radius));
    p.offsets[i][1] = int32_t(std::round(std::sin(angle) * radius));
    for (int axis = 0; axis < 2; ++axis)
      p.margin[axis] = std::max(p.margin[axis], std::abs(p.offsets[i][axis]));
  }
}

static constexpr VkFormat AO_FORMAT = VK_FORMAT_R16G16_SFLOAT;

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

static VkPipeline fullscreenPipeline(const Context& c, VkShaderModule vs, VkShaderModule fs,
    VkPipelineLayout layout, VkRenderPass screenPass, VkSampleCountFlagBits samples, bool additive) {
    VkPipeline pipe;
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}}; st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main"; st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO}; VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1; VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = samples; VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba = {}; ba.colorWriteMask = additive ? 7 : 15;
    if (additive) {
      ba.blendEnable = VK_TRUE;
      ba.srcColorBlendFactor = ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    } VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR}; VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}; gi.stageCount = 2; gi.pStages = st; gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs; gi.pMultisampleState = &ms; gi.pDepthStencilState = &ds; gi.pColorBlendState = &cb; gi.pDynamicState = &dy; gi.layout = layout; gi.renderPass = screenPass;
    NC_CK(vkCreateGraphicsPipelines(c.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &pipe));
    return pipe;
}

void PostPass::resize(const Context& c, VkRenderPass screenPass, int nw, int nh) {
  if (!pipe) {
    std::string fragment = POST_FS;
    if (frameOcclusion) fragment.insert(fragment.find('\n') + 1, "#define AO_ENABLED\n");
    if (msDepth && !resolvedDepth) fragment.insert(fragment.find('\n') + 1, "#define MS\n");
    std::vector<uint32_t> sv, sf; std::string log; if (!compileGlsl(ShaderStage::Vertex, POST_VS, sv, log) || !compileGlsl(ShaderStage::Fragment, fragment.c_str(), sf, log)) fatal("post pass shader: %s", log.c_str());
    VkShaderModule vs, fs; VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; ci.codeSize = sv.size() * 4; ci.pCode = sv.data(); NC_CK(vkCreateShaderModule(c.dev, &ci, nullptr, &vs)); ci.codeSize = sf.size() * 4; ci.pCode = sf.data(); NC_CK(vkCreateShaderModule(c.dev, &ci, nullptr, &fs));
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO}; si.magFilter = si.minFilter = VK_FILTER_LINEAR; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; NC_CK(vkCreateSampler(c.dev, &si, nullptr, &sampler));
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    VkSampler nearest;
    NC_CK(vkCreateSampler(c.dev, &si, nullptr, &nearest));
    // The AO pass reads only binding 1. The composite reads all three after the AO pass ends.
    VkDescriptorSetLayoutBinding bindings[] = {
      {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &nearest},
      {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &nearest}
    };
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = frameOcclusion ? 3 : 2;
    li.pBindings = bindings;
    VkDescriptorSetLayout sl;
    NC_CK(vkCreateDescriptorSetLayout(c.dev, &li, nullptr, &sl));
    VkPushConstantRange pc = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Parameters)}; VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; pl.setLayoutCount = 1; pl.pSetLayouts = &sl; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pc; NC_CK(vkCreatePipelineLayout(c.dev, &pl, nullptr, &layout));
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, li.bindingCount}; VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; pi.maxSets = 1; pi.poolSizeCount = 1; pi.pPoolSizes = &ps; VkDescriptorPool pool; NC_CK(vkCreateDescriptorPool(c.dev, &pi, nullptr, &pool));
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; ai.descriptorPool = pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &sl; NC_CK(vkAllocateDescriptorSets(c.dev, &ai, &set));
    pipe = fullscreenPipeline(c, vs, fs, layout, screenPass, VK_SAMPLE_COUNT_1_BIT, false);
    if (frameOcclusion) {
      aoPass = makeSampledColorPass(c, AO_FORMAT);
      fragment.insert(fragment.find('\n') + 1, "#define AO_BUILD\n");
      sf.clear();  // glslang appends to the output vector.
      if (!compileGlsl(ShaderStage::Fragment, fragment, sf, log)) fatal("AO shader: %s", log.c_str());
      ci.codeSize = sf.size() * sizeof(uint32_t);
      ci.pCode = sf.data();
      NC_CK(vkCreateShaderModule(c.dev, &ci, nullptr, &fs));
      aoPipe = fullscreenPipeline(c, vs, fs, layout, aoPass, VK_SAMPLE_COUNT_1_BIT, false);
    }
  }
  NC_CK(vkDeviceWaitIdle(c.dev)); if (fb) vkDestroyFramebuffer(c.dev, fb, nullptr); postFree(c, color); postFree(c, depth); w = nw; h = nh; ++generation;
  color = makeImage(c, w, h, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 1, VK_IMAGE_ASPECT_COLOR_BIT);
  setOcclusionOffsets(params, w, h);
  // MSAA resolves directly into color. Its scene framebuffer already owns the sampled depth.
  if (!msDepth) {
    depth = makeImage(c, w, h, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | (frameOcclusion?VK_IMAGE_USAGE_SAMPLED_BIT:0), 1, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView v[2] = {color.view, depth.view}; VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO}; fi.renderPass = screenPass; fi.attachmentCount = 2; fi.pAttachments = v; fi.width = (uint32_t)w; fi.height = (uint32_t)h; fi.layers = 1; NC_CK(vkCreateFramebuffer(c.dev, &fi, nullptr, &fb));
  }
  VkDescriptorImageInfo ii = {sampler, color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; wr.dstSet = set; wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &ii; vkUpdateDescriptorSets(c.dev, 1, &wr, 0, nullptr);
  if (aoPass) {
    if (aoFb) vkDestroyFramebuffer(c.dev, aoFb, nullptr);
    postFree(c, halfAo);
    const int hw = (w + 1) / 2, hh = (h + 1) / 2;
    halfAo = makeImage(c, hw, hh, AO_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 1, VK_IMAGE_ASPECT_COLOR_BIT);
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = aoPass; fi.attachmentCount = 1; fi.pAttachments = &halfAo.view;
    fi.width = hw; fi.height = hh; fi.layers = 1;
    NC_CK(vkCreateFramebuffer(c.dev, &fi, nullptr, &aoFb));
    ii.imageView = halfAo.view;
    wr.dstBinding = 2;
    vkUpdateDescriptorSets(c.dev, 1, &wr, 0, nullptr);
    logf("ambient occlusion: %d x %d, depth-aware upscale", hw, hh);
  }
  msBound=0;
  if(!msDepth){ii.imageView=frameOcclusion?depth.view:color.view;wr.dstBinding=1;vkUpdateDescriptorSets(c.dev,1,&wr,0,nullptr);}
  logf("post pass: scene %d x %d", w, h);
}

void PostPass::bindDepth(const Context& c, const Image& sceneDepth, uint32_t sceneGeneration) {
  if (msBound == sceneGeneration) return;
  NC_CK(vkDeviceWaitIdle(c.dev)); msBound = sceneGeneration; msImage = sceneDepth.img;
  VkDescriptorImageInfo ii = {sampler, sceneDepth.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; wr.dstSet = set; wr.dstBinding = 1; wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &ii; vkUpdateDescriptorSets(c.dev, 1, &wr, 0, nullptr);
}

void PostPass::record(VkCommandBuffer cb, VkRenderPass screenPass, VkFramebuffer target, int sw, int sh, double gamma, double contrast,
                      const std::function<void(VkCommandBuffer)>& overlay) {
  imageBarrier(cb, color.img, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
  const auto transition=[&](bool read){
    if(resolvedDepth)return;
    VkImageMemoryBarrier b={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.image=msDepth?msImage:depth.img;b.subresourceRange={VK_IMAGE_ASPECT_DEPTH_BIT,0,1,0,1};
    b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    b.oldLayout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;b.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask=VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;b.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
    VkPipelineStageFlags src=VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,dst=VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    if(!read){std::swap(src,dst);std::swap(b.oldLayout,b.newLayout);std::swap(b.srcAccessMask,b.dstAccessMask);}
    vkCmdPipelineBarrier(cb,src,dst,0,0,nullptr,0,nullptr,1,&b);
  };
  params.exponent = float(gamma > 0 ? 1.0 / gamma : 1.0);
  params.contrast = float(contrast);
  params.strength = qrazyImageStrength.load() / 100.f;
  params.ao = (highAo ? -1.f : 1.f) * frameOcclusion / 100.f;
  if (aoPass) {
    transition(true);
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass = aoPass; begin.framebuffer = aoFb;
    begin.renderArea.extent = {uint32_t((w + 1) / 2), uint32_t((h + 1) / 2)};
    vkCmdBeginRenderPass(cb, &begin, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{0, 0, float(begin.renderArea.extent.width), float(begin.renderArea.extent.height), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &viewport);
    vkCmdSetScissor(cb, 0, 1, &begin.renderArea);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, aoPipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof params, &params);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
  }
  VkClearValue cv[2] = {}; cv[1].depthStencil = {1.0f, 0}; VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; rb.renderPass = screenPass; rb.framebuffer = target; rb.renderArea = {{0, 0}, {(uint32_t)sw, (uint32_t)sh}}; rb.clearValueCount = 2; rb.pClearValues = cv; vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp = {0, 0, (float)sw, (float)sh, 0, 1}; VkRect2D sc = {{0, 0}, {(uint32_t)sw, (uint32_t)sh}}; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &sc);
  vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
  vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof params, &params); vkCmdDraw(cb, 3, 1, 0, 0);
  if (overlay) overlay(cb);
  vkCmdEndRenderPass(cb);if(aoPass)transition(false);
}
