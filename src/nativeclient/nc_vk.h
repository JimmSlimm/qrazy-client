// Native client: Vulkan context (instance, device, swapchain, small resource helpers). No game knowledge here.
#pragma once
#include "nc_platform.h"
#define VK_NO_PROTOTYPES
#if defined(NC_WINDOWS)
#define VK_USE_PLATFORM_WIN32_KHR
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <memory>
#include <windows.h>
#endif
#include <vulkan/vulkan.h>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#define NC_VK_FUNCS(X) \
  X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties) X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
  X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFeatures) X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceImageFormatProperties) \
  X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR) X(vkDestroySurfaceKHR) \
  X(vkCreateDevice) X(vkGetDeviceQueue) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) \
  X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
  X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateSampler) X(vkCreateShaderModule) \
  X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateRenderPass) X(vkCreateRenderPass2) \
  X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkCmdDispatch) X(vkCmdDrawIndirect) X(vkCmdDrawIndexedIndirect) X(vkResetDescriptorPool) X(vkCreatePipelineCache) X(vkGetPipelineCacheData) X(vkDestroyPipelineCache) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) X(vkBeginCommandBuffer) \
  X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) X(vkCmdBlitImage) X(vkCmdCopyImageToBuffer) X(vkCmdBeginRenderPass) \
  X(vkCmdEndRenderPass) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) X(vkCmdDraw) \
  X(vkCmdPushConstants) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetDepthBias) X(vkCmdSetBlendConstants) X(vkCmdClearAttachments) X(vkCreateFence) X(vkWaitForFences) X(vkResetFences) \
  X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkDestroyFence) X(vkDestroyQueryPool) X(vkDestroyCommandPool) X(vkDestroyPipeline) X(vkDestroyPipelineLayout) X(vkDestroyDescriptorPool) X(vkDestroyDescriptorSetLayout) X(vkDestroySampler) X(vkDestroyShaderModule) X(vkDestroyRenderPass) X(vkDestroyDevice) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkDeviceWaitIdle) X(vkCreateQueryPool) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults)
#define NC_DECL(n) extern PFN_##n n;
NC_VK_FUNCS(NC_DECL)
#undef NC_DECL

namespace nc {

#define NC_CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { nc::fatal("%s failed: %d (%s:%d)", #x, (int)r_, __FILE__, __LINE__); } } while (0)
// Optional workers recover allocation failures and never populate the persistent pipeline cache.
extern thread_local bool optionalGraphics;
extern thread_local bool recoverableGraphics;   // fatal() throws on this thread while a caller can still fall back; the pipeline cache stays in use
extern bool g_throwOnFatal;   // embedded in another process: a fatal error throws std::runtime_error instead of ending that process
[[noreturn]] void fatal(const char* fmt, ...);
void setLogFile(const std::string& path);   // opens (truncates) the file the log is also written to, unless one is open
void logf(const char* fmt, ...);   // stdout + the log file when one is open
void setPipelineCacheFile(const std::string& path);   // where built pipelines are kept between matches and launches

struct Buf { VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; uint8_t* ptr = nullptr; size_t size = 0; };
struct Image { VkImage img = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; int w = 0, h = 0; VkFormat fmt = VK_FORMAT_UNDEFINED; };

struct Context {
  VkInstance inst = VK_NULL_HANDLE; VkPhysicalDevice pd = VK_NULL_HANDLE; VkDevice dev = VK_NULL_HANDLE; VkQueue queue = VK_NULL_HANDLE; uint32_t qfam = 0;
  VkSurfaceKHR surf = VK_NULL_HANDLE; VkPhysicalDeviceProperties props = {}; VkPhysicalDeviceMemoryProperties mem = {}; VkCommandPool pool = VK_NULL_HANDLE;
  float timestampPeriod = 1.0f;   // ns per tick, for GPU timing
  bool depthResolve = false;   // Vulkan 1.2: a multisampled scene pass can write a one-sample copy of its depth
#if defined(NC_WINDOWS)
  PFN_vkGetPhysicalDeviceSurfacePresentModes2EXT windowedPresentModes = nullptr;
#endif
};

VkDeviceSize reliefBudget(const Context& c);
// Loads vulkan-1 and the global entry points. false = no Vulkan runtime.
bool loadLoader();
// Instance + surface for the native window, then the best GPU (discrete first) that can present to it.
bool createContext(Context& c, void* nativeWindow, void* nativeInstance);

Buf makeBuf(const Context& c, size_t size, VkBufferUsageFlags usage);   // host visible + coherent, persistently mapped
Image makeImage(const Context& c, int w, int h, VkFormat fmt, VkImageUsageFlags usage, uint32_t mips, VkImageAspectFlags aspect, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
void imageBarrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds,
                  uint32_t baseMip = 0, uint32_t mips = 1, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT);
template <class F> void oneShot(const Context& c, F fn) {
  VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; ai.commandPool = c.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
  VkCommandBuffer cb; NC_CK(vkAllocateCommandBuffers(c.dev, &ai, &cb));
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT; NC_CK(vkBeginCommandBuffer(cb, &bi)); fn(cb); NC_CK(vkEndCommandBuffer(cb));
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cb; NC_CK(vkQueueSubmit(c.queue, 1, &si, VK_NULL_HANDLE)); NC_CK(vkQueueWaitIdle(c.queue));
  vkFreeCommandBuffers(c.dev, c.pool, 1, &cb);
}

enum class PresentMode { Immediate, Mailbox, Fifo };

// Swapchain with a depth image and one framebuffer per image for `renderPass` (colour attachment 0 = the swapchain image, 1 = depth).
struct Swapchain {
  VkSwapchainKHR sc = VK_NULL_HANDLE; VkFormat format = VK_FORMAT_B8G8R8A8_UNORM; int w = 0, h = 0; PresentMode requested = PresentMode::Immediate; PresentMode actual = PresentMode::Fifo;
  std::vector<VkImage> images; std::vector<VkImageView> views; std::vector<VkFramebuffer> fbs; std::vector<VkSemaphore> done; Image depth;
  uint32_t generation = 0;   // counts (re)builds: framebuffers made on `views` elsewhere are stale when it changes
};
// (Re)creates the swapchain for the surface at w x h. The old chain is retired. renderPass may be VK_NULL_HANDLE (framebuffers are then built later by the caller from `views`).
void buildSwapchain(const Context& c, Swapchain& s, int w, int h, PresentMode pm, VkRenderPass renderPass);
// Shutdown, in this order after the device is idle: the swapchain's own objects, then the surface, the device (which frees everything made on it) and the instance. Without it the window stays owned by the old swapchain and the next start on the same window fails.
void destroySwapchain(const Context& c, Swapchain& s);
void destroyMatchGraphics(Context& c, Swapchain& s);
void destroyContext(Context& c);
#if !defined(NC_WINDOWS)
// An embedding host with one window: give its surface up while the host draws there, and take it back (then buildSwapchain).
void releaseSurface(Context& c, Swapchain& s);
void acquireSurface(Context& c, void* nativeWindow);
#endif
// Compatible passes with different attachment load/store requirements.
enum class ScreenPass { Scene, Overlay, Post };
VkRenderPass makeScreenRenderPass(const Context& c, VkFormat colour, ScreenPass pass);

// ---- anti-aliasing (the shared "antialias" setting)
// 4 samples where the device renders both the scene's colour and depth formats with them, else 2, else 1 (no multisampling).
VkSampleCountFlagBits pickSceneSamples(const Context& c);
// The multisampled scene pass: attachment 0 colour and 1 depth at `samples`, 2 the single-sample image they resolve into (left in PRESENT_SRC, as the screen pass leaves it).
// keepDepth stores the depth for ambient occlusion; both variants are compatible (same pipelines and framebuffers).
VkRenderPass makeSceneRenderPass(const Context& c, VkFormat colour, VkSampleCountFlagBits samples, bool keepDepth = false);
// The multisampled images and one framebuffer per resolve target. update() does nothing while the key, the size and the sample count stay the same; otherwise it waits for the GPU and rebuilds.
// samples 1 frees everything.
struct SceneTargets {
  Image colour, depth, depthResolve; std::vector<VkFramebuffer> fbs; VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT; int w = 0, h = 0; uint64_t key = 0;
  uint32_t generation = 0;   // counts rebuilds: `depth` is a new image after each
  void update(const Context& c, VkRenderPass scenePass, VkSampleCountFlagBits samples, int w, int h, const VkImageView* resolve, size_t count, uint64_t key, bool sampledDepth = false);
  void destroy(const Context& c);
};
// Draws `overlay` over the resolved image in `target` (a framebuffer of the screen pass); pass = makeScreenRenderPass(..., ScreenPass::Overlay).
void recordOverlayPass(VkCommandBuffer cb, VkRenderPass pass, VkFramebuffer target, int w, int h, const std::function<void(VkCommandBuffer)>& overlay);

}  // namespace nc

// Track each device-owned object until it is explicitly destroyed.
namespace nc {
VkResult trackedCreateFramebuffer(VkDevice, const VkFramebufferCreateInfo*, const VkAllocationCallbacks*, VkFramebuffer*);
VkResult trackedCreateImageView(VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView*);
VkResult trackedCreateImage(VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage*);
VkResult trackedCreateBuffer(VkDevice, const VkBufferCreateInfo*, const VkAllocationCallbacks*, VkBuffer*);
VkResult trackedCreateSampler(VkDevice, const VkSamplerCreateInfo*, const VkAllocationCallbacks*, VkSampler*);
VkResult trackedCreateShaderModule(VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*, VkShaderModule*);
VkResult trackedCreateDescriptorSetLayout(VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout*);
VkResult trackedCreatePipelineLayout(VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout*);
VkResult trackedCreateDescriptorPool(VkDevice, const VkDescriptorPoolCreateInfo*, const VkAllocationCallbacks*, VkDescriptorPool*);
VkResult trackedCreateRenderPass(VkDevice, const VkRenderPassCreateInfo*, const VkAllocationCallbacks*, VkRenderPass*);
VkResult trackedCreateRenderPass2(VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*, VkRenderPass*);
VkResult trackedCreateCommandPool(VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool*);
VkResult trackedCreateFence(VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence*);
VkResult trackedCreateSemaphore(VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore*);
VkResult trackedCreateQueryPool(VkDevice, const VkQueryPoolCreateInfo*, const VkAllocationCallbacks*, VkQueryPool*);
void trackedDestroyFramebuffer(VkDevice, VkFramebuffer, const VkAllocationCallbacks*);
void trackedDestroyImageView(VkDevice, VkImageView, const VkAllocationCallbacks*);
void trackedDestroyImage(VkDevice, VkImage, const VkAllocationCallbacks*);
void trackedDestroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks*);
void trackedDestroySemaphore(VkDevice, VkSemaphore, const VkAllocationCallbacks*);
VkResult trackedAllocateMemory(VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkDeviceMemory*);
void trackedFreeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*);
VkResult trackedCreateGraphicsPipelines(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo*, const VkAllocationCallbacks*, VkPipeline*);
void destroyTrackedResources(VkDevice);
// What one owner created: while a ResourceScope names the set (this thread), every tracked create is noted in it, and release() destroys what of it still exists.
struct Tracked;
class ResourceSet {
 public:
  ResourceSet();
  ~ResourceSet();
  ResourceSet(const ResourceSet&) = delete;
  ResourceSet& operator=(const ResourceSet&) = delete;
  void release(VkDevice device);   // the device must be idle
  const std::unique_ptr<Tracked> held;
};
// Render-thread diagnostics. Frame 1 is the first accepted gameplay present.
struct RouteTrace {
  struct Event { size_t frame; std::string kind, detail; unsigned count; };
  size_t nextFrame = 1;
  std::vector<Event> events;
  void add(const char* kind, unsigned count, const char* format, ...);
};
extern thread_local RouteTrace* activeRouteTrace;
VkResult routeAllocateDescriptorSets(const char* caller, VkDevice device, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* sets);
class ResourceScope {
 public:
  explicit ResourceScope(ResourceSet* set);   // null: nothing is noted (someone else's objects made inside an owner's call)
  ~ResourceScope();
 private:
  Tracked* before_;
};
}
#define vkCreateFramebuffer(...) nc::trackedCreateFramebuffer(__VA_ARGS__)
#define vkCreateImageView(...) nc::trackedCreateImageView(__VA_ARGS__)
#define vkCreateImage(...) nc::trackedCreateImage(__VA_ARGS__)
#define vkCreateBuffer(...) nc::trackedCreateBuffer(__VA_ARGS__)
#define vkCreateSampler(...) nc::trackedCreateSampler(__VA_ARGS__)
#define vkCreateShaderModule(...) nc::trackedCreateShaderModule(__VA_ARGS__)
#define vkCreateDescriptorSetLayout(...) nc::trackedCreateDescriptorSetLayout(__VA_ARGS__)
#define vkCreatePipelineLayout(...) nc::trackedCreatePipelineLayout(__VA_ARGS__)
#define vkAllocateDescriptorSets(...) nc::routeAllocateDescriptorSets(__func__, __VA_ARGS__)
#define vkCreateDescriptorPool(...) nc::trackedCreateDescriptorPool(__VA_ARGS__)
#define vkCreateRenderPass(...) nc::trackedCreateRenderPass(__VA_ARGS__)
#define vkCreateRenderPass2(...) nc::trackedCreateRenderPass2(__VA_ARGS__)
#define vkCreateCommandPool(...) nc::trackedCreateCommandPool(__VA_ARGS__)
#define vkCreateFence(...) nc::trackedCreateFence(__VA_ARGS__)
#define vkCreateSemaphore(...) nc::trackedCreateSemaphore(__VA_ARGS__)
#define vkCreateQueryPool(...) nc::trackedCreateQueryPool(__VA_ARGS__)
#define vkDestroyFramebuffer(...) nc::trackedDestroyFramebuffer(__VA_ARGS__)
#define vkDestroyImageView(...) nc::trackedDestroyImageView(__VA_ARGS__)
#define vkDestroyImage(...) nc::trackedDestroyImage(__VA_ARGS__)
#define vkDestroyBuffer(...) nc::trackedDestroyBuffer(__VA_ARGS__)
#define vkDestroySemaphore(...) nc::trackedDestroySemaphore(__VA_ARGS__)
#define vkAllocateMemory(...) nc::trackedAllocateMemory(__VA_ARGS__)
#define vkFreeMemory(...) nc::trackedFreeMemory(__VA_ARGS__)
#define vkCreateGraphicsPipelines(...) nc::trackedCreateGraphicsPipelines(__VA_ARGS__)
