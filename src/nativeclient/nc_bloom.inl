// Quarter-resolution world emission. The regular scene and the gun/HUD never
// enter either filter. Only the core selects stages and supplies filter math.
struct World::Impl::Bloom {
  Impl gpu;
  struct Variant { uint32_t id, original; std::string fragment; };
  std::future<void> worker;
  std::atomic<bool> cancel{false};
  bool active = false;
  int width = 0, height = 0;
  uint32_t originals = 0;
  std::vector<uint32_t> programs;
  Image source, horizontal, depth;
  VkRenderPass horizontalPass{};
  VkFramebuffer fb[2]{};
  VkPipelineLayout layout{};
  VkDescriptorSet sets[2]{};
  VkPipeline blur{}, composite{};

  VkShaderModule module(ShaderStage stage, const std::string& code) {
    std::vector<uint32_t> words; std::string error;
    if (!compileGlsl(stage, code, words, error)) throw std::runtime_error(error);
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = words.size()*4; ci.pCode = words.data();
    VkShaderModule shader;
    NC_CK(vkCreateShaderModule(gpu.c.dev,&ci,nullptr,&shader));
    return shader;
  }

  void prepare(ReliefV1 api, const std::vector<Variant>& variants,
               const std::vector<std::pair<uint32_t,DrawState>>& states) {
    ResourceScope scope(&gpu.owned);
    struct Restore { bool prior = optionalGraphics; ~Restore(){optionalGraphics=prior;} } restore;
    optionalGraphics = true;
    const auto& c = gpu.c;
    if (reliefBudget(c) < VkDeviceSize(width)*height*16) throw std::runtime_error("insufficient memory");
    for (const auto& v : variants) {
      if (cancel) return;
      gpu.progs[v.id].fs = module(ShaderStage::Fragment, v.fragment);
    }
    for (const auto& p : states) {
      if (cancel) return;
      gpu.pipelineFor(p.first, p.second);
    }
    if (cancel) return;
    const auto image = [&] {
      return makeImage(c,width,height,VK_FORMAT_B8G8R8A8_UNORM,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,1,VK_IMAGE_ASPECT_COLOR_BIT);
    };
    source=image(); horizontal=image();
    depth=makeImage(c,width,height,VK_FORMAT_D32_SFLOAT,VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,1,VK_IMAGE_ASPECT_DEPTH_BIT);
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter=si.minFilter=VK_FILTER_LINEAR;
    si.addressModeU=si.addressModeV=si.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSampler sampler;
    NC_CK(vkCreateSampler(c.dev,&si,nullptr,&sampler));
    VkDescriptorSetLayoutBinding bindings[2] = {
      {0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr},
      {1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr}};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount=2; li.pBindings=bindings;
    VkDescriptorSetLayout sl;
    NC_CK(vkCreateDescriptorSetLayout(c.dev,&li,nullptr,&sl));
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount=1; pl.pSetLayouts=&sl;
    NC_CK(vkCreatePipelineLayout(c.dev,&pl,nullptr,&layout));
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,4};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets=2; pool.poolSizeCount=1; pool.pPoolSizes=&ps;
    NC_CK(vkCreateDescriptorPool(c.dev,&pool,nullptr,&gpu.pool));
    VkDescriptorSetLayout layouts[]={sl,sl};
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool=gpu.pool; alloc.descriptorSetCount=2; alloc.pSetLayouts=layouts;
    NC_CK(vkAllocateDescriptorSets(c.dev,&alloc,sets));
    horizontalPass=makeSampledColorPass(c,VK_FORMAT_B8G8R8A8_UNORM);
    const auto vs=module(ShaderStage::Vertex,POST_VS);
    for(int i=0;i<2;++i){
      VkImageView views[]={i?horizontal.view:source.view,depth.view};
      VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fi.renderPass=i?horizontalPass:gpu.rpTarget; fi.attachmentCount=i?1:2; fi.pAttachments=views;
      fi.width=width; fi.height=height; fi.layers=1;
      NC_CK(vkCreateFramebuffer(c.dev,&fi,nullptr,&fb[i]));
      for(int k=0;k<2;k++){
        VkDescriptorImageInfo ii{sampler,k?source.view:views[0],VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr.dstSet=sets[i]; wr.dstBinding=k; wr.descriptorCount=1;
        wr.descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo=&ii;
        vkUpdateDescriptorSets(c.dev,1,&wr,0,nullptr);
      }
      uint8_t bytes[4096];
      int n=api(8+i,bytes,sizeof bytes,0,0,nullptr);
      if(n<=0||n>int(sizeof bytes))throw std::runtime_error("missing filter");
      auto fs=module(ShaderStage::Fragment,std::string((char*)bytes,n));
      if(!i) blur=fullscreenPipeline(c,vs,fs,layout,horizontalPass,VK_SAMPLE_COUNT_1_BIT,false);
      else composite=fullscreenPipeline(c,vs,fs,layout,
        gpu.sceneSamples==VK_SAMPLE_COUNT_1_BIT?gpu.rpScreen:gpu.rpScene,gpu.sceneSamples,true);
    }
  }

  bool visible(const Grabbed& list) const {
    if(!active)return false;
    bool found=false;
    // Most views have no lights. Skip the state checks as well as both passes.
    for(const auto& e:list.ent)if(!e.kind){
      const auto id=programs[list.draws[e.index].materialId];
      if(id!=NO_PROGRAM&&id>=originals){found=true;break;}
    }
    if(!found)return false;
    for(size_t k=0;k<list.ent.size();k++){
      const auto& e=list.ent[k];
      if(e.kind)continue;
      auto id=programs[list.draws[e.index].materialId];
      if(id==NO_PROGRAM)continue;
      const auto& s=list.states[k];
      if(id<originals && !(s.flags&rc::os::OS_DEPTH_WRITE))continue;
      // Never let an unprepared occluder show a light through a wall.
      if(!gpu.pipes.count({id,s.pipelineKey,s.sampleKey(1)}))return false;
    }
    return true;
  }
  void begin(VkCommandBuffer cb,int index) const {
    VkClearValue cv[2]={}; cv[1].depthStencil={1,0};
    VkRenderPassBeginInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    info.renderPass=index?horizontalPass:gpu.rpTarget;info.framebuffer=fb[index];
    info.renderArea.extent={uint32_t(width),uint32_t(height)};
    info.clearValueCount=index?0:2;info.pClearValues=cv;
    vkCmdBeginRenderPass(cb,&info,VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp{0,0,float(width),float(height),0,1};
    vkCmdSetViewport(cb,0,1,&vp);vkCmdSetScissor(cb,0,1,&info.renderArea);
    float zero[4]={};vkCmdSetBlendConstants(cb,zero);vkCmdSetDepthBias(cb,0,0,0);
  }
  void filter(VkCommandBuffer cb,int index) const {
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,index?composite:blur);
    vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,layout,0,1,&sets[index],0,nullptr);
    vkCmdDraw(cb,3,1,0,0);
  }
};

void World::Impl::stopBloom(){
  if(!bloom)return;
  bloom->cancel=true;
  if(bloom->worker.valid())bloom->worker.wait();
  if(bloom->active)vkDeviceWaitIdle(c.dev); // teardown only
  bloom->gpu.owned.release(c.dev);
  bloom.reset();
  logf("bloom retired");
}

void World::Impl::refreshBloom(int sw,int sh){
  const int width=std::min(960,(sw+3)/4),height=std::min(540,(sh+3)/4);
  try{
    if(bloom){
      if(wantRelief<2||bloom->width!=width||bloom->height!=height||bloom->gpu.sceneSamples!=sceneSamples){
        bloom->active=false;
        bloom->cancel=true;
      }
      if(bloom->active)return;
      if(bloom->worker.valid()){
        if(bloom->worker.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        bloom->worker.get();
      }
      if(bloom->cancel){stopBloom();return;}
      bloom->active=true;
      logf("bloom active %dx%d",width,height);
      if(reliefFailed)reliefNotice="Enhanced Graphics glow active. No surface relief.";
      return;
    }
    if(wantRelief<2||bloomFailed||!width||!height||pipes.empty())return;
    const auto api=reliefReader();
    if(!api){bloomFailed=true;return;}
    std::vector<uint8_t> masks(mats.size());
    const int count=api(6,masks.data(),int(masks.size()),0,0,nullptr);
    if(count<=0){bloomFailed=true;logf("bloom: no authored sources");return;}
    bloom=std::make_unique<Bloom>();
    auto& job=*bloom;
    job.width=width;job.height=height;
    auto& g=job.gpu;
    g.c=c;g.rpTarget=rpTarget;g.rpScreen=rpScreen;g.rpScene=rpScene;g.sceneSamples=sceneSamples;
    job.originals=uint32_t(progs.size());
    job.programs.resize(mats.size(),NO_PROGRAM);
    g.progs.resize(progs.size());
    std::map<std::pair<uint32_t,uint8_t>,uint32_t> distinct;
    std::vector<Bloom::Variant> variants;
    for(uint32_t i=0;i<masks.size();i++){
      const auto original=matGpu[i].programId;
      if(!matGpu[i].set||original>=progs.size())continue;
      if(!g.progs[original].ok){
        g.progs[original]=progs[original];g.progs[original].lastPipeline={};
        g.progs[original].blackMask=true;
      }
      job.programs[i]=original;
      if(!masks[i])continue;
      auto& id=distinct[{original,masks[i]}];
      if(!id){
        const int n=api(7,nullptr,0,int(i),0,nullptr);
        if(n<int(sizeof(Program)))throw std::runtime_error("emission program unavailable");
        auto data=rc_variant_ptr();
        Program p;memcpy(&p,data,sizeof p);
        size_t off=sizeof p+size_t(p.uniformCount)*sizeof(UniformSlot)+p.fragmentOffset;
        if(off>size_t(n)||p.fragmentLen>size_t(n)-off)throw std::runtime_error("bad emission record");
        id=uint32_t(g.progs.size());
        g.progs.push_back(progs[original]);g.progs.back().lastPipeline={};
        variants.push_back({id,original,std::string((const char*)data+off,p.fragmentLen)});
      }
      job.programs[i]=id;
    }
    if(variants.empty())throw std::runtime_error("no resolved lights");
    std::vector<std::pair<uint32_t,DrawState>> states;
    for(const auto& item:pipes){
      auto id=std::get<0>(item.first);
      if(id>=job.originals||!g.progs[id].ok)continue;
      const auto& state=item.second.state;
      if(state.flags&rc::os::OS_DEPTH_WRITE)states.push_back({id,state});
      for(auto& v:variants)if(id==v.original)states.push_back({v.id,state});
    }
    logf("bloom: %d materials, %zu variants",count,variants.size());
    job.worker=std::async(std::launch::async,[task=bloom.get(),api,dispatch=currentCoreDispatch(),
                          variants=std::move(variants),states=std::move(states)]{
      CoreDispatchScope scope(dispatch);
      task->prepare(api,variants,states);
    });
  }catch(const std::exception& e){
    logf("bloom unavailable: %s",e.what());bloomFailed=true;stopBloom();
  }
}
