#define _USE_MATH_DEFINES
#include "nc_hud.h"
#include "nc_replay.h"
#include "nc_assets.h"
#include "nc_coreload.h"
#include "nc_coretable.h"
#include "command_context.h"
#include "nc_shader.h"
#include "nc_gpuexec.h"
#include "nc_platform.h"
#include "text_api.h"
#include "core_records.h"
#include "image_strength.h"
#include "qrazy_core_api.h"
#include "hud_list.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <array>
#include <mutex>
#include <set>
#include <vector>
#include <ctime>
#if defined(NC_WINDOWS)
#include <windows.h>
#endif

namespace nc {

static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
struct HudVertex { float x, y, u, v; uint32_t c; float cx, cy, cr; };   // cx, cy, cr: the circle clip in pixels (cr 0 = none)
static_assert(sizeof(HudVertex) == 32, "HudVertex");
// One allocation, with vertices first and a separate index range after them.
// Each emitted item is at most one quad. Triangles share the same draw batches.
static constexpr size_t HUD_QUAD_BYTES = 4 * sizeof(HudVertex) + 6 * sizeof(uint32_t);
static constexpr VkBufferUsageFlags HUD_GEOMETRY = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
static size_t hudIndexOffset(const Buf& buffer) {
  return (buffer.size / HUD_QUAD_BYTES) * 4 * sizeof(HudVertex);
}
struct HudDraw { uint32_t tex, blend, first, count; int32_t sx, sy; uint32_t sw, sh; };

// The pinned text core provides 16 atlas pages and 2048 reusable glyph slots.
static constexpr uint32_t REPLAY_ATLAS_PAGES = 16, HUD_GLYPH_SLOTS = 2048;
static constexpr size_t REPLAY_HUD_QUADS = 4096 + 32768;
static const uint32_t PAGE_TEX = 0x10000;   // texture id of an atlas page: PAGE_TEX + page id

struct Hud::Impl {
  Context c; VkRenderPass rp = VK_NULL_HANDLE; bool ok = false;
  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE; VkPipelineLayout layout = VK_NULL_HANDLE; VkPipeline pipes[3] = {}; VkDescriptorPool pool = VK_NULL_HANDLE; VkSampler sampLinear = VK_NULL_HANDLE, sampNearest = VK_NULL_HANDLE;
  Buf vb, stage; std::map<uint32_t, VkDescriptorSet> texSets; std::vector<Image> images;
  struct Page { Image img; bool ready = false; }; std::map<uint32_t, Page> pages;
  std::vector<hud::GlyphDef> glyphSlots;
  std::map<uint32_t, hud::GlyphDef> extraGlyphs;  // Preserve larger IDs from other live core versions.
  void allocateAtlasPage(uint32_t page);
  std::vector<std::vector<uint8_t>> fonts; bool privateText = false; float uiScale = 1.f, rasterScale = 1.f;
  // the HUD on records (core_records.h CR_HUD_*): the events since the last frame, the facts, the core's answer
  std::vector<uint8_t> events; CrHudAnswer answer{};
  uint32_t speedoMode = 0; double conHeight = 0.5, conOpacity = 0.9, conScale = 1.0; bool chatHistory = false;
  struct Pointer { uint8_t kind, button, mods; float x, y, wheel; double time; };
  std::mutex pointerMu; std::vector<Pointer> pointers;
  int devW = 0, devH = 0;   // the target's size in device px (set by record)
  std::vector<HudDraw> draws; const uint8_t* cur = nullptr; uint32_t curBytes = 0; uint32_t serial = 0; bool haveSerial = false; uint32_t nVerts = 0;

  void event(uint16_t type, const uint8_t* payload, uint32_t len);
  void send();   // the CR_HUD_EVENT just written (HudOp)
  void take(const uint8_t* out, uint32_t len);
  void exchange();
  void frame(VkCommandBuffer cb, const CrHudFacts& f);
  void show(VkCommandBuffer cb, const uint8_t* list, uint32_t bytes);
  void registerTexture(uint32_t id, const Image& im, bool nearest);
  void apply(VkCommandBuffer cb, const uint8_t* wire, size_t len);
  void buildVertices(const uint8_t* wire);
};

// ---- to the core -------------------------------------------------------------------------------------------------------------------------------------------
static std::atomic<bool> s_over{false};   // for the host's threads: the pointer is on something clickable
bool Hud::pointerOver() { return s_over.load(); }
void Hud::Impl::event(uint16_t type, const uint8_t* payload, uint32_t len) {
  const size_t at = events.size(); events.resize(at + CORE_RECORD_HEADER + len); uint32_t n = 0;
  core_record_put(events.data() + at, CORE_RECORD_HEADER + len, &n, type, 1, payload, len);
}
// One CR_HUD_EVENT: its fields go into one buffer that keeps its size (events come when something changes, not every frame).
struct HudOp {
  static std::vector<uint8_t>& buf() { static std::vector<uint8_t> b; return b; }   // render thread only
  explicit HudOp(uint8_t op) { buf().clear(); u8(op); }
  void raw(const void* p, size_t n) { const auto* q = static_cast<const uint8_t*>(p); buf().insert(buf().end(), q, q + n); }
  HudOp& u8(uint8_t v) { raw(&v, 1); return *this; }
  HudOp& u32(uint32_t v) { raw(&v, 4); return *this; }
  HudOp& f64(double v) { raw(&v, 8); return *this; }
  HudOp& str(const std::string& s) { u32((uint32_t)s.size()); raw(s.data(), s.size()); return *this; }
};
void Hud::Impl::send() { event(CR_HUD_EVENT, HudOp::buf().data(), (uint32_t)HudOp::buf().size()); }
void Hud::Impl::take(const uint8_t* out, uint32_t len) {
  CoreRecordReader r = {out, len, 0}; CoreRecord c;
  while (core_record_next(&r, &c)) {
    if (c.type == CR_HUD_LIST && c.version == 1) { answer = CrHudAnswer{}; memcpy(&answer, c.payload, std::min<size_t>(c.size, sizeof answer)); }
    else if (c.type == CR_UI_ACTION && c.version <= 2) {
      CoreFields f = {c.payload, c.size, 0, 0}; const uint8_t what = core_f8(&f);
      if (what == 1) { const uint32_t element = core_f32(&f); const int32_t index = (int32_t)core_f32(&f); if (!f.bad) tf::pageClick((int)element, index); }
      else if (what == 3) { const uint32_t element = core_f32(&f); const int32_t index = (int32_t)core_f32(&f); const double value = core_fdouble(&f); if (!f.bad && std::isfinite(value)) tf::pageClick((int)element, index, value); }
      else if (what == 2 && c.size > 1) { const std::string url((const char*)c.payload + 1, c.size - 1); if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0) openUrl(url); }   // web addresses only, whatever the core says
    }
  }
}
void Hud::Impl::exchange() {   // everything since the last call, in order; the answer replaces the last one
  static uint8_t out[64 * 1024]; uint32_t n = 0; answer.flags = 0; answer.bytes = 0;
  if (coreFrameExchange(events.data(), (uint32_t)events.size(), out, (uint32_t)sizeof out, n)) { take(out, n); events.clear(); }
  else if (events.size() > (4u << 20)) events.clear();   // another core is current (never during a match): kept for the next frame, within reason
}

Hud::Hud() : m(new Impl()) {}
Hud::~Hud() { if (!m->privateText) { s_over = false; if (!m->events.empty()) m->exchange(); } delete m; }   // the last chat / console lines stay in the core for the next match
void Hud::setChat(const std::string& joined) { Impl& h = *m; HudOp(CR_HUD_OP_CHAT).str(joined); h.send(); }
void Hud::setChatHistory(bool on) { m->chatHistory = on; }
void Hud::setLayout(const std::vector<std::pair<std::string, double>>& fields) {
  Impl& h = *m; if (!h.ok) return;
  HudOp op(CR_HUD_OP_LAYOUT);
  for (const auto& [name, value] : fields) if (name.size() < 256) { op.f64(value).u8((uint8_t)name.size()); op.raw(name.data(), name.size()); }
  h.send();
}
static float s_uiScale = 1.f;   // the text engine's raster scale (it outlives a match)
void Hud::setPixelDensity(float density) {
  Impl& h = *m; if (!h.ok) return; const float s = std::min(4.f, std::max(1.f, floorf(density * 100.f + .5f) / 100.f)); if (s == h.rasterScale) return;
  text_reset_hud(); text_set_ui_scale(s); text_hud_reset(); h.rasterScale = h.uiScale = s; if (!h.privateText) s_uiScale = s; logf("HUD ui scale %.2f (monitor changed)", s);
}
void Hud::setUiScale(float scale) {
#if !defined(NC_WINDOWS)
  (void)scale; return;   // Linux follows the window (setPixelDensity); the hidden page's value can be from the previous monitor
#endif
  Impl& h = *m; if (!h.ok || scale < 0.5f || scale > 8.f) return; const float s = std::floor(scale * 100.f + .5f) / 100.f; if (s == h.uiScale) return;
  h.uiScale = s; logf("HUD ui scale %.2f", s);
}
double Hud::nowMs() { return (double)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 1000.0; }
void Hud::setElement(const Element& e) {
  Impl& h = *m;
  HudOp op(CR_HUD_OP_ELEMENT);
  op.u32((uint32_t)e.element).u32(e.kind).u32(e.color).u32(e.color2).u32(e.flags).u32(e.aux).f64(e.elX).f64(e.elY).f64(e.elScale).f64(e.num).f64(e.d0).f64(e.d1).f64(e.d2).f64(e.until).str(e.text).u32((uint32_t)e.links.size());
  for (const std::string& link : e.links) op.str(link);
  h.send();
}
void Hud::clearElement(int element) { Impl& h = *m; HudOp(CR_HUD_OP_CLEAR).u32((uint32_t)element); h.send(); }
void Hud::clearAllElements() { Impl& h = *m; HudOp(CR_HUD_OP_CLEAR).u32(0xFFFFFFFFu); h.send(); }
void Hud::setLoading(const std::string& text, double fraction) { Impl& h = *m; HudOp(CR_HUD_OP_LOADING).u8(1).f64(fraction).str(text); h.send(); }
void Hud::endLoading() { Impl& h = *m; HudOp(CR_HUD_OP_LOADING).u8(0).f64(-1).u32(0); h.send(); }
void Hud::setClippy(double ms, const std::string& text) {
  Impl& h = *m; const double at = ms >= 0 ? nowMs() - ms : -1;
  HudOp(CR_HUD_OP_CLIPPY).f64(at).str(text); h.send();
}
void Hud::setTimerStatus(const std::string& text) { Impl& h = *m; h.event(CR_TIMER_STATUS, (const uint8_t*)text.data(), (uint32_t)std::min<size_t>(text.size(), 128)); }
void Hud::setSpeedometer(uint32_t mode) { m->speedoMode = mode; }
void Hud::setConsoleLook(double height, double opacity, double scale) { m->conHeight = height; m->conOpacity = opacity; m->conScale = scale; }
void Hud::tabSetJson(const std::string& json) { Impl& h = *m; if (json.empty()) return; HudOp(CR_HUD_OP_TAB).str(json); h.send(); }
void Hud::tabClear() { Impl& h = *m; HudOp(CR_HUD_OP_TAB).u32(0); h.send(); }
void Hud::logOp(int view, char op, const std::string& text, uint32_t rgba, uint32_t flags, uint32_t group, uint32_t n) {   // the page's operations in order
  Impl& h = *m; if (!h.ok || view < 0 || view > 1) return; const uint32_t v = (uint32_t)view;
  HudOp(CR_HUD_OP_LOG).u8((uint8_t)view).u8((uint8_t)op).u32(rgba).u32(flags).u32(group).u32(n).str(text); h.send();
}
bool Hud::over() const { return (m->answer.flags & CR_HUD_A_OVER) != 0; }
float Hud::uiScale() const { return m->uiScale; }
uint32_t Hud::minimapWanted(bool& rotate) const { rotate = (m->answer.minimapFlags & 1u) != 0; return m->answer.minimapWanted; }
bool Hud::minimapBox(float out[4]) const {
  if (!m->cur) return false;
  memcpy(out, m->answer.minimap, sizeof m->answer.minimap); return (m->answer.flags & CR_HUD_A_MINIMAP) != 0;
}
// The pointer, from any thread: only queued. Moves in a row become one; a press or release is never dropped for them.
void Hud::pointer(int kind, int button, double px, double py, uint32_t mods, double wheel) {
  Impl& h = *m; std::lock_guard<std::mutex> lk(h.pointerMu); const Impl::Pointer p = {(uint8_t)kind, (uint8_t)button, (uint8_t)mods, (float)px, (float)py, (float)wheel, nowMs()};
  if ((kind == CR_POINTER_MOVE || kind == CR_POINTER_LEAVE) && !h.pointers.empty() && h.pointers.back().kind == kind) { h.pointers.back() = p; return; }   // (a hidden view says LEAVE on every pass and draws no frame)
  if (h.pointers.size() < 1024 || kind == CR_POINTER_UP || kind == CR_POINTER_LEAVE) h.pointers.push_back(p);
}

// The hold-Tab information board's footer time, in the user's own format: handed to the core only when the minute changes.
static bool tabClock(char (&tb)[64]) {
  static long long lastMin = -1; const long long min = (long long)time(nullptr) / 60; if (min == lastMin) return false; lastMin = min; tb[0] = 0;
#if defined(NC_WINDOWS)
  wchar_t w[64] = {}; if (GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, nullptr, nullptr, w, 64) > 0) WideCharToMultiByte(CP_UTF8, 0, w, -1, tb, (int)sizeof tb, nullptr, nullptr);
#else
  time_t now = time(nullptr); struct tm lt; localtime_r(&now, &lt); strftime(tb, sizeof tb, "%H:%M", &lt);
#endif
  return true;
}
uint32_t Hud::listBytes() const { return m->curBytes; }
uint32_t Hud::drawCount() const { return (uint32_t)m->draws.size(); }

void Hud::Impl::registerTexture(uint32_t id, const Image& im, bool nearest) {
  VkDescriptorSet set; VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; ai.descriptorPool = pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &setLayout; NC_CK(vkAllocateDescriptorSets(c.dev, &ai, &set));
  VkDescriptorImageInfo ii = {nearest ? sampNearest : sampLinear, im.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  w.dstSet = set; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &ii; vkUpdateDescriptorSets(c.dev, 1, &w, 0, nullptr); texSets[id] = set;
}

bool Hud::init(const Context& ctx, VkRenderPass renderPass, const std::string& fontDir, const std::string& assetsDir, float pixelDensity, bool privateText) {
  Impl& h = *m; h.c = ctx; h.rp = renderPass; h.privateText = privateText;
  VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}; VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; li.bindingCount = 1; li.pBindings = &b;
  NC_CK(vkCreateDescriptorSetLayout(ctx.dev, &li, nullptr, &h.setLayout));
  VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; pl.setLayoutCount = 1; pl.pSetLayouts = &h.setLayout; NC_CK(vkCreatePipelineLayout(ctx.dev, &pl, nullptr, &h.layout));
  VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64}; VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; dpi.maxSets = 64; dpi.poolSizeCount = 1; dpi.pPoolSizes = &ps; NC_CK(vkCreateDescriptorPool(ctx.dev, &dpi, nullptr, &h.pool));
  VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO}; si.magFilter = si.minFilter = VK_FILTER_LINEAR; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; si.maxLod = VK_LOD_CLAMP_NONE;
  NC_CK(vkCreateSampler(ctx.dev, &si, nullptr, &h.sampLinear)); si.magFilter = si.minFilter = VK_FILTER_NEAREST; si.maxLod = 0; NC_CK(vkCreateSampler(ctx.dev, &si, nullptr, &h.sampNearest));

  const char* vs = "#version 450\nlayout(location=0) in vec2 pos; layout(location=1) in vec2 uv; layout(location=2) in vec4 col; layout(location=3) in vec3 circ; layout(location=0) out vec2 vUv; layout(location=1) out vec4 vCol; layout(location=2) flat out vec3 vCirc;\nvoid main(){ vUv=uv; vCol=col; vCirc=circ; gl_Position=vec4(pos,0.0,1.0); }\n";
  const char* fs = "#version 450\nlayout(set=0,binding=0) uniform sampler2D tex; layout(location=0) in vec2 vUv; layout(location=1) in vec4 vCol; layout(location=2) flat in vec3 vCirc; layout(location=0) out vec4 outColor;\nvoid main(){ outColor = texture(tex, vUv) * vCol; if (vCirc.z > 0.0) outColor.a *= clamp(vCirc.z - length(gl_FragCoord.xy - vCirc.xy) + 0.5, 0.0, 1.0); }\n";
  std::vector<uint32_t> sv, sf; std::string log;
  if (!compileGlsl(ShaderStage::Vertex, vs, sv, log) || !compileGlsl(ShaderStage::Fragment, fs, sf, log)) { logf("HUD shaders failed:\n%s", log.c_str()); return false; }
  VkShaderModule vm, fm; VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; smi.codeSize = sv.size() * 4; smi.pCode = sv.data(); NC_CK(vkCreateShaderModule(ctx.dev, &smi, nullptr, &vm)); smi.codeSize = sf.size() * 4; smi.pCode = sf.data(); NC_CK(vkCreateShaderModule(ctx.dev, &smi, nullptr, &fm));
  for (int blend = 0; blend < 3; ++blend) {
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vm; st[0].pName = "main"; st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fm; st[1].pName = "main";
    VkVertexInputBindingDescription vb = {0, sizeof(HudVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[4] = {{0, 0, VK_FORMAT_R32G32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32_SFLOAT, 8}, {2, 0, VK_FORMAT_R8G8B8A8_UNORM, 16}, {3, 0, VK_FORMAT_R32G32B32_SFLOAT, 20}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO}; vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &vb; vi.vertexAttributeDescriptionCount = 4; vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1; rs.cullMode = VK_CULL_MODE_NONE;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};   // the HUD ignores depth
    VkPipelineColorBlendAttachmentState ba = {}; ba.colorWriteMask = 15; ba.blendEnable = blend != hud::B_OPAQUE; ba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; ba.dstColorBlendFactor = blend == hud::B_ADD ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.colorBlendOp = VK_BLEND_OP_ADD; ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; ba.dstAlphaBlendFactor = blend == hud::B_ADD ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; ba.alphaBlendOp = VK_BLEND_OP_ADD;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR}; VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}; gi.stageCount = 2; gi.pStages = st; gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms; gi.pDepthStencilState = &ds; gi.pColorBlendState = &cb; gi.pDynamicState = &dy; gi.layout = h.layout; gi.renderPass = renderPass; NC_CK(vkCreateGraphicsPipelines(ctx.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &h.pipes[blend]));
  }
  h.vb = makeBuf(ctx, HUD_QUAD_BYTES * (privateText ? REPLAY_HUD_QUADS : 8192), HUD_GEOMETRY);
  h.stage = makeBuf(ctx, privateText ? REPLAY_ATLAS_PAGES * 512u * 512u : 2u << 20, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  h.glyphSlots.resize(HUD_GLYPH_SLOTS);
  if (privateText) {
    for (uint32_t page = 0; page < REPLAY_ATLAS_PAGES; ++page) h.allocateAtlasPage(page);
  }
  const uint8_t white[4] = {255, 255, 255, 255}; h.images.push_back(makeTexture(ctx, white, 1, 1, false)); h.registerTexture(0, h.images.back(), false);

  // ---- the text engine: fonts in fallback order, then the monospace and black faces
  // The text engine lives in the core library, which stays loaded for the whole process while matches come and go: it is set up ONCE (its font data must outlive every match, and text_init is once only); a later match
  // only asks it to resend every glyph and page to the new GPU objects (text_hud_reset).
  static bool s_textReady = false; static std::vector<std::vector<uint8_t>> s_fonts;
  if (s_textReady && !privateText) { h.uiScale = h.rasterScale = s_uiScale; text_hud_reset(); }
  else {
  text_init();
#if defined(NC_WINDOWS)
  const float uiDpi = std::min(4.f, std::max(1.f, floorf((float)GetDpiForSystem() / 96.f * 4.f + .5f) / 4.f));
#else
  const float uiDpi = std::min(4.f, std::max(1.f, floorf(pixelDensity * 100.f + .5f) / 100.f));   // Linux: the swapchain is in real pixels, so glyphs are rasterised at the desktop scale (else stretched and blurry)
#endif
  h.uiScale = h.rasterScale = uiDpi; if (uiDpi != 1.f) text_set_ui_scale(uiDpi);
  auto& fontBytes = privateText ? h.fonts : s_fonts;
  fontBytes.reserve(8); FileSource fonts; fonts.root = fontDir;
  for (const char* f : {"Arimo.ttf", "NotoSansArabic.ttf", "NotoSansSymbols.ttf"}) {
    std::vector<uint8_t> b; if (!fonts.read(f, b)) { logf("HUD font %s missing in %s", f, fontDir.c_str()); return false; }
    fontBytes.push_back(std::move(b)); if (text_add_font(fontBytes.back().data(), (uint32_t)fontBytes.back().size()) < 0) { logf("HUD font %s rejected", f); return false; }
  }
  { std::vector<uint8_t> mono, black;
    if (fonts.read("JetBrainsMono.ttf", mono)) { fontBytes.push_back(std::move(mono)); text_add_style_font(2, fontBytes.back().data(), (uint32_t)fontBytes.back().size()); text_add_style_font(4, fontBytes.back().data(), (uint32_t)fontBytes.back().size()); }
    if (fonts.read("ArchivoBlack.ttf", black)) { fontBytes.push_back(std::move(black)); text_add_style_font(3, fontBytes.back().data(), (uint32_t)fontBytes.back().size()); } }
  text_hud_init();
  if (!privateText) { s_textReady = true; s_uiScale = h.uiScale; }
  }
  if (!restart()) return false;
  // ---- the quad registry: hud-quads.table.bin ("HQT1", u32 count, then {u32 id; u16 w, h; u32 filter 0 nearest / 1 linear; char file[32]}); id 0 is the white texel
  FileSource assets; assets.root = assetsDir; std::vector<uint8_t> t;
  if (assets.read("hud-quads.table.bin", t) && t.size() >= 8 && !memcmp(t.data(), "HQT1", 4)) {
    const uint32_t n = rd32(t.data() + 4);
    for (uint32_t i = 0; i < n && 8 + (size_t)(i + 1) * 44 <= t.size(); ++i) {
      const uint8_t* e = t.data() + 8 + (size_t)i * 44; const uint32_t id = rd32(e), filter = rd32(e + 8); const std::string file((const char*)e + 12, strnlen((const char*)e + 12, 32)); if (id == 0) continue;
      std::vector<uint8_t> rgba; int w = 0, hh = 0; if (!loadImage(assets, file, rgba, w, hh)) { logf("HUD quad %u (%s) did not load", id, file.c_str()); continue; }
      h.images.push_back(makeTexture(ctx, rgba.data(), w, hh, false)); h.registerTexture(id, h.images.back(), filter == 0);
    }
  } else logf("HUD quad table not found in %s: icons and crosshair sheets will be missing", assetsDir.c_str());
  h.draws.reserve(privateText ? REPLAY_HUD_QUADS : 8192);
  h.ok = true; logf("HUD ready (ui scale %.2f)", h.uiScale); return true;
}

bool Hud::restart() {
  Impl& h = *m; h.events.clear(); h.cur = nullptr; if (!h.privateText) s_over = false;
  HudOp{CR_HUD_OP_RESET}; h.send(); h.exchange(); const bool ready = (h.answer.flags & CR_HUD_A_READY) != 0;
  logCoreState(h.privateText ? "replay HUD rules" : "HUD rules", ready, "CR_HUD_LIST", "the core did not answer the HUD reset: no HUD");
  return ready;
}

// per list, before the render pass: reset, atlas updates (copies), glyph defs (NATIVE-CLIENT.md 9.8)
void Hud::Impl::allocateAtlasPage(uint32_t page) {
  Page& pg = pages[page];
  pg.img = makeImage(c, 512, 512, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 1, VK_IMAGE_ASPECT_COLOR_BIT);
  vkDestroyImageView(c.dev, pg.img.view, nullptr);   // the view makeImage made has no swizzle; coverage must read as alpha with the run's colour
  VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; vi.image = pg.img.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = VK_FORMAT_R8_UNORM; vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vi.components = {VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R}; NC_CK(vkCreateImageView(c.dev, &vi, nullptr, &pg.img.view)); registerTexture(PAGE_TEX + page, pg.img, false);
}

void Hud::Impl::apply(VkCommandBuffer cb, const uint8_t* wire, size_t len) {
  const hud::Header* h = (const hud::Header*)wire; if (len < sizeof *h || h->magic != hud::MAGIC || h->version != hud::VERSION) { logf("HUD list refused (magic/version)"); return; }
  const hud::Item* it = (const hud::Item*)(wire + sizeof *h); const hud::Glyph* gl = (const hud::Glyph*)(it + h->itemCount); const hud::GlyphDef* dd = (const hud::GlyphDef*)(gl + h->glyphCount);
  const hud::AtlasUpdate* ups = (const hud::AtlasUpdate*)(dd + h->defCount); const uint8_t* upload = (const uint8_t*)(ups + h->updateCount);
  if (sizeof *h + (size_t)h->itemCount * sizeof *it + (size_t)h->glyphCount * sizeof *gl + (size_t)h->defCount * sizeof *dd + (size_t)h->updateCount * sizeof *ups + h->uploadBytes > len) { logf("HUD list truncated"); return; }
  if (h->flags & hud::F_RESET) {
    std::fill(glyphSlots.begin(), glyphSlots.end(), hud::GlyphDef{});
    extraGlyphs.clear();
  }   // the reset list resends every page in full
  if (h->uploadBytes > stage.size) {   // Live HUD resets can carry several MiB of atlas data.
    if (privateText) return;
    if (h->uploadBytes > (64u << 20)) { logf("HUD upload area too large (%u)", h->uploadBytes); return; }
    size_t want = stage.size; while (want < h->uploadBytes) want *= 2; vkDeviceWaitIdle(c.dev); vkDestroyBuffer(c.dev, stage.buf, nullptr); vkFreeMemory(c.dev, stage.mem, nullptr);
    stage = makeBuf(c, want, VK_BUFFER_USAGE_TRANSFER_SRC_BIT); logf("HUD staging buffer grown to %zu bytes", want);
  }
  if (h->updateCount) {
    memcpy(stage.ptr, upload, h->uploadBytes);
    for (uint32_t i = 0; i < h->updateCount; ++i) {
      const hud::AtlasUpdate& u = ups[i];
      if (privateText && u.page >= REPLAY_ATLAS_PAGES) continue;
      Page& pg = pages[u.page];
      if (!pg.img.img) allocateAtlasPage(u.page);
      imageBarrier(cb, pg.img.img, pg.ready ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, pg.ready ? VK_ACCESS_SHADER_READ_BIT : 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                   pg.ready ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      VkBufferImageCopy bc = {}; bc.bufferOffset = u.uploadOffset; bc.bufferRowLength = u.w; bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; bc.imageOffset = {u.x, u.y, 0}; bc.imageExtent = {u.w, u.h, 1};   // tightly packed rows of w texels
      if (activeRouteTrace) activeRouteTrace->add("hud-atlas-update", 1, "atlas subimage");
      vkCmdCopyBufferToImage(cb, stage.buf, pg.img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
      imageBarrier(cb, pg.img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
      pg.ready = true;
    }
  }
  for (uint32_t i = 0; i < h->defCount; ++i) {
    const uint32_t id = dd[i].glyphId;
    if (id < glyphSlots.size()) glyphSlots[id] = dd[i];
    else if (!privateText) extraGlyphs[id] = dd[i];
  }   // insert or REPLACE
}

// the executor proper: the list's bytes -> vertices and draw ranges
void Hud::Impl::buildVertices(const uint8_t* wire) {
  const hud::Header* h = (const hud::Header*)wire; const hud::Item* it = (const hud::Item*)(wire + sizeof(hud::Header)); const hud::Glyph* gl = (const hud::Glyph*)(it + h->itemCount);
  const size_t required = HUD_QUAD_BYTES * (size_t(h->itemCount) + h->glyphCount);
  if (required > vb.size) {
    if (privateText) { draws.clear(); return; }
    size_t capacity = vb.size;
    while (capacity < required) capacity *= 2;
    vkDeviceWaitIdle(c.dev);
    vkDestroyBuffer(c.dev, vb.buf, nullptr);
    vkFreeMemory(c.dev, vb.mem, nullptr);
    vb = makeBuf(c, capacity, HUD_GEOMETRY);
  }
  draws.clear(); HudVertex* v = (HudVertex*)vb.ptr; uint32_t nv = 0; const float sx = 2.f / h->fbWidth, sy = 2.f / h->fbHeight; const float S = uiScale;
  auto* indices = reinterpret_cast<uint32_t*>(vb.ptr + hudIndexOffset(vb));
  uint32_t ni = 0;
  struct Clip { int x, y, w, h; }; Clip stack[5]; int depth = 0; stack[0] = {0, 0, (int)h->fbWidth, (int)h->fbHeight}; float circ[3] = {0, 0, 0};   // circ: the circle clip (centre, radius in pixels), radius 0 = none; circles do not nest
  auto emit = [&](const HudVertex* q, uint32_t n, uint32_t tex, uint32_t blend) {
    memcpy(v + nv, q, n * sizeof(HudVertex));
    const uint32_t first = ni;
    indices[ni++] = nv; indices[ni++] = nv + 1; indices[ni++] = nv + 2;
    if (n == 4) {
      indices[ni++] = nv; indices[ni++] = nv + 2; indices[ni++] = nv + 3;
    }
    nv += n;
    const Clip& cl = stack[depth];
    if (!draws.empty()) {
      HudDraw& d = draws.back();
      if (d.tex == tex && d.blend == blend && d.sx == cl.x && d.sy == cl.y &&
          d.sw == (uint32_t)cl.w && d.sh == (uint32_t)cl.h && d.first + d.count == first) {
        d.count += ni - first;
        return;
      }
    }
    draws.push_back({tex, blend, first, ni - first, cl.x, cl.y, (uint32_t)cl.w, (uint32_t)cl.h});
  };
  auto ndc = [&](float x, float y, float u, float vv, uint32_t color) { return HudVertex{x * sx - 1, y * sy - 1, u, vv, color, circ[0], circ[1], circ[2]}; };
  auto add = [&](float x, float y, float w, float hh, float u0, float v0, float u1, float v1, uint32_t color, uint32_t tex, uint32_t blend) {
    const HudVertex q[4] = {ndc(x, y, u0, v0, color), ndc(x + w, y, u1, v0, color), ndc(x + w, y + hh, u1, v1, color), ndc(x, y + hh, u0, v1, color)}; emit(q, 4, tex, blend);
  };
  int chT = 0;   // the crosshair bar thickness in device px (set by each bar, read by the dot): a port of snapAxis in qlrace2 render-core/text/hud-executor.mjs, the reference
  struct Snap { int lo, hi; };
  auto rnd = [](float q) { return (int)floorf(q + .5f); };   // JS Math.round: half up
  auto snapAxis = [&](float lo, float hi, float cl, int C, int par, int T, bool across) -> Snap {
    const float e1 = lo - cl, e2 = hi - cl;
    if (across || (e1 < -0.001f && e2 > 0.001f)) { int n = std::max(1, rnd((hi - lo) * S)); if (par >= 0 && (n & 1) != par) n = n > 1 ? n - 1 : n + 1; const int odd = n & 1, hh = (n - odd) / 2; return {C - hh, C + hh + odd}; }
    const int sg = e1 >= -0.001f ? 1 : -1; const float nearE = sg > 0 ? e1 : -e2, farE = sg > 0 ? e2 : -e1; const int o = C + ((sg > 0 && (T & 1)) ? 1 : 0);
    const int nn = rnd(nearE * S); int ff = rnd(farE * S); if (ff <= nn) ff = nn + 1;
    return sg > 0 ? Snap{o + nn, o + ff} : Snap{o - ff, o - nn};
  };
  for (uint32_t oi = 0; oi < h->itemCount; ++oi) {   // emission order is the z-order (the layer numbers are the engine's grouping, hud_list.hpp)
    const hud::Item& m = it[oi];
    const uint32_t blend = m.flags & 255u;
    switch (m.kind) {
      case hud::K_RECT:
        if (S != 1.f && hud::layerOf(m) == 0 && !(m.flags & 4096u)) {   // the crosshair: every edge placed from the device centre pixel, so it is centred for any size, thickness and scale
          const float lw = m.w, lh = m.h;
          if (lw < lh) chT = std::max(1, rnd(lw * S)); else if (lh < lw) chT = std::max(1, rnd(lh * S));
          const int par = lw == lh ? (chT > 0 ? (chT & 1) : -1) : (lw < lh ? -1 : (chT & 1)), parY = lw == lh ? par : (lh < lw ? -1 : (chT & 1));
          const Snap sx0 = snapAxis(m.x, m.x + lw, (float)(h->fbWidth >> 1), devW >> 1, par, chT, lw < lh), sy0 = snapAxis(m.y, m.y + lh, (float)(h->fbHeight >> 1), devH >> 1, parY, chT, lh < lw);
          add(sx0.lo / S, sy0.lo / S, (sx0.hi - sx0.lo) / S, (sy0.hi - sy0.lo) / S, .5f, .5f, .5f, .5f, m.color, 0, blend);
        } else if (S != 1.f) { const float x0 = floorf(m.x * S + .5f), y0 = floorf(m.y * S + .5f); add(x0 / S, y0 / S, std::max(1.f, floorf(m.w * S + .5f)) / S, std::max(1.f, floorf(m.h * S + .5f)) / S, .5f, .5f, .5f, .5f, m.color, 0, blend); }   // whole device pixels, at least 1
        else add(m.x, m.y, m.w, m.h, .5f, .5f, .5f, .5f, m.color, 0, blend);
        break;
      case hud::K_QUAD: add(m.x, m.y, m.w, m.h, m.u0, m.v0, m.u1, m.v1, m.color, m.tex, blend); break;
      case hud::K_QUAD_ROT: {   // the rectangle turned by `first` (float bits, radians, clockwise on screen) around its centre
        float a; memcpy(&a, &m.first, 4); const float cs = cosf(a), sn = sinf(a), cx = m.x + m.w * .5f, cy = m.y + m.h * .5f, hx = m.w * .5f, hy = m.h * .5f;
        auto corner = [&](float dx, float dy, float u, float vv) { return ndc(cx + dx * cs - dy * sn, cy + dx * sn + dy * cs, u, vv, m.color); };
        const HudVertex a0 = corner(-hx, -hy, m.u0, m.v0), b0 = corner(hx, -hy, m.u1, m.v0), c0 = corner(hx, hy, m.u1, m.v1), d0 = corner(-hx, hy, m.u0, m.v1); const HudVertex q[4] = {a0, b0, c0, d0}; emit(q, 4, m.tex, blend); break; }
      case hud::K_TRI: { const HudVertex q[3] = {ndc(m.x, m.y, .5f, .5f, m.color), ndc(m.w, m.h, .5f, .5f, m.color), ndc(m.u0, m.v0, .5f, .5f, m.color)}; emit(q, 3, 0, blend); break; }   // points (x,y), (w,h), (u0,v0)
      case hud::K_GLYPHS: {
        if (m.tex != 0) break;   // the static interim atlases are not used by the engine's producers
        const float originX = floorf(S * m.x + .5f), originY = floorf(S * m.y + .5f);
        for (uint32_t k = 0; k < m.count; ++k) {
          const hud::Glyph& g = gl[m.first + k];
          const float px = (originX + floorf(S * g.dx26 / 64.f + .5f)) / S, py = (originY + floorf(S * g.dy26 / 64.f + .5f)) / S;   // run origin and glyph offset rounded separately, so a shadow copy keeps one offset for every glyph
          const hud::GlyphDef* def = nullptr;
          if (g.glyphId < glyphSlots.size()) def = &glyphSlots[g.glyphId];
          else if (!privateText) {
            const auto found = extraGlyphs.find(g.glyphId);
            if (found != extraGlyphs.end()) def = &found->second;
          }
          if (!def || !def->w) continue;
          const hud::GlyphDef& e = *def;
          // The core's atlas keeps its raster scale for the life of the process.
          const float st = (e.reserved ? e.reserved : 256) / (256.f * rasterScale);
          add(px + e.bearingX * st, py + e.bearingY * st, e.w * st, e.h * st, e.x / 512.f, e.y / 512.f, (e.x + e.w) / 512.f, (e.y + e.h) / 512.f, m.color, PAGE_TEX + e.page, blend);
        }
        break;
      }
      case hud::K_CLIP_PUSH: case hud::K_CIRCLE_CLIP_PUSH:
        if (depth < 4) {
          const Clip& cl = stack[depth]; const int x0 = std::max(cl.x, (int)m.x), y0 = std::max(cl.y, (int)m.y), x1 = std::min(cl.x + cl.w, (int)(m.x + m.w)), y1 = std::min(cl.y + cl.h, (int)(m.y + m.h));
          stack[depth + 1] = {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)}; ++depth;
          if (m.kind == hud::K_CIRCLE_CLIP_PUSH) { circ[0] = m.x + m.w * .5f; circ[1] = m.y + m.h * .5f; circ[2] = std::min(m.w, m.h) * .5f; }   // the circle inscribed in the rectangle, anti-aliased in the fragment shader
        }
        break;
      case hud::K_CLIP_POP: if (depth > 0) --depth; circ[2] = 0; break;
    }
  }
  nVerts = nv;
}

static void numbersBlock(const HudNumbers& n, TextHudFrame& f) {   // the sim's numbers as the engine's block
  static_assert(sizeof(TextHudFrame) == 288, "TextHudFrame");
  memset(&f, 0, sizeof f); f.health = n.health; f.armor = n.armor; f.ammo = n.ammo;
  for (int i = 0; i < TEXT_HUD_MAX_BAR; ++i) f.barAmmo[i] = n.barAmmo[i];
  for (int i = 0; i < TEXT_HUD_MAX_PU; ++i) { f.puLeft[i] = n.puLeft[i]; f.puIndex[i] = n.puIndex[i]; }
  f.timerMs = n.timerMs; f.held = n.held; f.speed = n.speed; f.fps = -1; f.barOwned = n.barOwned; f.puRaw = n.puCount; f.puCount = n.puCount;
}
void Hud::Impl::show(VkCommandBuffer cb, const uint8_t* list, uint32_t bytes) { cur = nullptr; if (!bytes || !list) return; cur = list; curBytes = bytes; apply(cb, cur, bytes); }

void Hud::prepare(VkCommandBuffer cb, int W, int H, const HudNumbers& n, CrHudFacts& f) {
  Impl& h = *m; h.cur = nullptr; if (!h.ok) return;
  TextHudFrame block; numbersBlock(n, block);
  f.nowMs = nowMs(); f.numbers = (uint64_t)(size_t)&block; f.width = (uint32_t)W; f.height = (uint32_t)H; f.uiScale = h.uiScale; f.speed = -1;
  f.weapon = n.weaponInHand; f.selected = n.selected; f.weaponState = n.weaponState; f.speedometer = h.speedoMode; f.conHeight = h.conHeight; f.conOpacity = h.conOpacity; f.conScale = h.conScale;
  if (h.chatHistory) f.flags |= CR_HUD_F_CHAT_HISTORY;
  char clock[64]; const bool minute = tabClock(clock);
  if (minute) { HudOp(CR_HUD_OP_TAB_CLOCK).str(clock); h.send(); }
  h.frame(cb, f);
}
// Pointer events first (what the player saw is the last frame), then the changes, then the facts.
void Hud::Impl::frame(VkCommandBuffer cb, const CrHudFacts& f) {
  bool pointed = false;
  { std::lock_guard<std::mutex> lk(pointerMu);
    if (!pointers.empty()) { pointed = true;
      static std::vector<uint8_t> later; later.swap(events); events.clear();
      for (const Pointer& p : pointers) { uint8_t b[24]; CoreWriter w = {b, sizeof b, 0, 0}; core_w8(&w, p.kind); core_w8(&w, p.button); core_w8(&w, p.mods); core_w8(&w, 0); core_wfloat(&w, p.x); core_wfloat(&w, p.y); core_wfloat(&w, p.wheel); core_wdouble(&w, p.time); event(CR_POINTER, b, w.pos); }
      events.insert(events.end(), later.begin(), later.end()); later.clear(); pointers.clear();
    } }
  event(CR_HUD_FRAME, (const uint8_t*)&f, sizeof f);
  exchange();
  if (!(answer.flags & CR_HUD_A_READY) && !answer.bytes) logCoreState("HUD rules", false, "CR_HUD_FRAME", "no list came back for this frame"); else logCoreState("HUD rules", true, "CR_HUD_LIST", "");
  if (pointed) tf::afterPointer();   // what the pointer did in the text field: closed, a link, the clipboard
  if (!privateText) s_over = (answer.flags & CR_HUD_A_OVER) != 0;
  if (answer.flags & CR_HUD_A_CARET) tf::setCaret(answer.caret[0], answer.caret[1], answer.caret[2], answer.caret[3]);
  show(cb, (const uint8_t*)(size_t)answer.list, answer.bytes);
}

void Hud::prepareReplay(VkCommandBuffer cb, int W, int H, ReplaySession& replay, double speed) {
  Impl& h = *m; h.cur = nullptr;
  double t = 0; int flags = 0;
  if (!h.ok || replay.viewHeight() == 0 || !replay.time(std::chrono::steady_clock::now(), t, flags)) return;
  if (const std::string* info = replay.newInfo()) { HudOp(CR_HUD_OP_REPLAY_INFO).str(*info); h.send(); }
  CrHudFacts f{}; f.nowMs = nowMs(); f.width = (uint32_t)W; f.height = (uint32_t)H; f.uiScale = h.uiScale; f.followed = -1; f.speed = speed; f.speedometer = h.speedoMode;
  f.conHeight = h.conHeight; f.conOpacity = h.conOpacity; f.conScale = h.conScale; f.flags = CR_HUD_F_REPLAY | (h.chatHistory ? CR_HUD_F_CHAT_HISTORY : 0);
  const ReplayClock& clock = replay.pageClock();
  f.viewHeight = replay.viewHeight(); f.replayFlags = clock.flags | (clock.playing ? uint32_t(TEXT_REPLAY_F_PLAYING) : 0u); f.replayTime = t; f.replayDuration = replay.info().duration; f.replaySpeed = clock.speed;
  h.frame(cb, f);
}

void Hud::prepareLoading(VkCommandBuffer cb, int W, int H, const std::string& text, double fraction) {
  Impl& h = *m; h.cur = nullptr; if (!h.ok) return;
  setLoading(text, fraction);
  CrHudFacts f{}; f.nowMs = nowMs(); f.width = (uint32_t)W; f.height = (uint32_t)H; f.uiScale = h.uiScale; f.followed = -1; f.flags = CR_HUD_F_LOADING; f.speed = -1; h.frame(cb, f);
}

void Hud::record(VkCommandBuffer cb, int W, int H) {
  Impl& h = *m; if (!h.ok || !h.cur) return; const hud::Header* hd = (const hud::Header*)h.cur;
  if (!h.haveSerial || h.devW != W || h.devH != H || hd->serial != h.serial || (hd->flags & hud::F_RESET)) { h.devW = W; h.devH = H; h.buildVertices(h.cur); h.serial = hd->serial; h.haveSerial = true; }   // serial unchanged: the vertices of the last frame are reused
  VkDeviceSize zero = 0; vkCmdBindVertexBuffers(cb, 0, 1, &h.vb.buf, &zero); VkViewport vp = {0, 0, (float)W, (float)H, 0, 1}; vkCmdSetViewport(cb, 0, 1, &vp);
  vkCmdBindIndexBuffer(cb, h.vb.buf, hudIndexOffset(h.vb), VK_INDEX_TYPE_UINT32);
  const float kx = (float)W / (float)hd->fbWidth, ky = (float)H / (float)hd->fbHeight;   // the clip boxes are in the list's pixels; the target may be another size
  // All HUD pipelines share one layout and use dynamic scissors. Both bindings
  // survive blend changes, but must be established anew for each HUD pass.
  const HudDraw* previous = nullptr;
  for (const HudDraw& d : h.draws) {
    const bool newTexture = !previous || d.tex != previous->tex;
    const auto ts = newTexture ? h.texSets.find(d.tex) : h.texSets.end();
    if (newTexture && ts == h.texSets.end()) continue;
    if (!previous || d.sx != previous->sx || d.sy != previous->sy || d.sw != previous->sw || d.sh != previous->sh) {
      const int cx0 = std::max(0, (int)floorf(d.sx * kx)), cy0 = std::max(0, (int)floorf(d.sy * ky));
      const int cx1 = std::min(W, (int)ceilf((d.sx + d.sw) * kx)), cy1 = std::min(H, (int)ceilf((d.sy + d.sh) * ky));
      if (cx1 <= cx0 || cy1 <= cy0) continue;
      VkRect2D sc = {{cx0, cy0}, {(uint32_t)(cx1 - cx0), (uint32_t)(cy1 - cy0)}};
      vkCmdSetScissor(cb, 0, 1, &sc);
    }
    if (!previous || d.blend != previous->blend)
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, h.pipes[std::min<uint32_t>(d.blend, 2)]);
    if (newTexture)
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, h.layout, 0, 1, &ts->second, 0, nullptr);
    previous = &d;
    vkCmdDrawIndexed(cb, d.count, 1, d.first, 0, 0);
  }
}

}  // namespace nc
