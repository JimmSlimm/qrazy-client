#include "nc_vk.h"
#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <map>
#include <set>
#include <mutex>
#if !defined(NC_WINDOWS)
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>   // Linux: SDL owns the window and creates the surface (Wayland); no platform surface code here
#endif

#define NC_DEF(n) PFN_##n n;
NC_VK_FUNCS(NC_DEF)
#undef NC_DEF

namespace nc {

thread_local RouteTrace* activeRouteTrace = nullptr;
VkResult routeAllocateDescriptorSets(const char* caller, VkDevice device, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* sets) {
  const VkResult result = (vkAllocateDescriptorSets)(device, info, sets);
  if (result == VK_SUCCESS && activeRouteTrace)
    activeRouteTrace->add("descriptor-set", info->descriptorSetCount, "%s", caller);
  return result;
}
void RouteTrace::add(const char* kind, unsigned count, const char* format, ...) {
  char message[384];
  va_list args;
  va_start(args, format);
  vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  events.push_back({nextFrame, kind, message, count});
}

static FILE* g_log = nullptr;
void setLogFile(const std::string& path) { if (g_log || path.empty()) return; const size_t dot = path.rfind('.'); if (dot != std::string::npos) { const std::string previous = path.substr(0, dot) + "-previous" + path.substr(dot); remove(previous.c_str()); rename(path.c_str(), previous.c_str()); }   /* the last run's log survives a restart (a freeze is reported after one) */
  g_log = fopen(path.c_str(), "w"); }   // the host's own log file (the QRAZY_NC_LOG variable still wins when set)
void logf(const char* fmt, ...) {
  va_list a; va_start(a, fmt); char buf[1024]; vsnprintf(buf, sizeof buf, fmt, a); va_end(a);
  fputs(buf, stdout); fputc('\n', stdout); fflush(stdout);
  if (!g_log) { const char* p = getenv("QRAZY_NC_LOG"); if (p && *p) g_log = fopen(p, "w"); }
  if (g_log) { fputs(buf, g_log); fputc('\n', g_log); fflush(g_log); }
}
thread_local bool optionalGraphics = false;
thread_local bool recoverableGraphics = false;
bool g_throwOnFatal = false;
void fatal(const char* fmt, ...) {
  va_list a; va_start(a, fmt); char buf[1024]; vsnprintf(buf, sizeof buf, fmt, a); va_end(a);
  logf("FATAL: %s", buf);
  if (optionalGraphics || recoverableGraphics || g_throwOnFatal) throw std::runtime_error(buf);
  exit(1);
}

// Built pipelines, kept in a file between matches and launches. Every failure here only means pipelines are built again.
// The file is the driver's data followed by its checksum, so a damaged file is never handed to the driver.
static std::string g_pipelineCacheFile;
static VkDevice g_pipelineCacheDevice = VK_NULL_HANDLE;
static VkPipelineCache g_pipelineCache = VK_NULL_HANDLE;
static uint64_t g_pipelineCacheLoaded = 0;   // checksum of the data on disk
static constexpr size_t kPipelineCacheLimit = 64u << 20;
void setPipelineCacheFile(const std::string& path) { g_pipelineCacheFile = path; }
static uint64_t checksum(const uint8_t* p, size_t n) {
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
  return h;
}
static std::vector<uint8_t> readPipelineCache(const VkPhysicalDeviceProperties& props) {
  std::vector<uint8_t> data;
  FILE* f = g_pipelineCacheFile.empty() ? nullptr : fopen(g_pipelineCacheFile.c_str(), "rb");
  if (!f) return data;
  uint8_t chunk[65536];
  for (size_t n; data.size() <= kPipelineCacheLimit && (n = fread(chunk, 1, sizeof chunk, f)) > 0;) data.insert(data.end(), chunk, chunk + n);
  fclose(f);
  uint64_t stored = 0;
  uint32_t header[4] = {};   // length, version, vendor, device; the cache UUID follows
  if (data.size() < sizeof header + VK_UUID_SIZE + sizeof stored || data.size() > kPipelineCacheLimit) return {};
  memcpy(&stored, data.data() + data.size() - sizeof stored, sizeof stored);
  data.resize(data.size() - sizeof stored);
  memcpy(header, data.data(), sizeof header);
  if (stored != checksum(data.data(), data.size()) || header[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || header[2] != props.vendorID ||
      header[3] != props.deviceID || memcmp(data.data() + sizeof header, props.pipelineCacheUUID, VK_UUID_SIZE) != 0) return {};
  g_pipelineCacheLoaded = stored;
  return data;
}
static void openPipelineCache(const Context& c) {
  g_pipelineCacheLoaded = 0;
  const std::vector<uint8_t> data = readPipelineCache(c.props);
  VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
  ci.initialDataSize = data.size();
  ci.pInitialData = data.empty() ? nullptr : data.data();
  if (vkCreatePipelineCache(c.dev, &ci, nullptr, &g_pipelineCache) != VK_SUCCESS) { g_pipelineCache = VK_NULL_HANDLE; return; }
  g_pipelineCacheDevice = c.dev;
  logf("pipeline cache: loaded %zu bytes", data.size());
}
static void closePipelineCache(VkDevice dev) {
  if (dev != g_pipelineCacheDevice || !g_pipelineCache) return;
  size_t size = 0;
  if (!g_pipelineCacheFile.empty() && vkGetPipelineCacheData(dev, g_pipelineCache, &size, nullptr) == VK_SUCCESS && size && size < kPipelineCacheLimit - 8) {
    std::vector<uint8_t> data(size);
    if (vkGetPipelineCacheData(dev, g_pipelineCache, &size, data.data()) == VK_SUCCESS) {
      data.resize(size);
      const uint64_t sum = checksum(data.data(), data.size());
      if (sum != g_pipelineCacheLoaded) {
        const std::string temporary = g_pipelineCacheFile + ".tmp";
        if (FILE* f = fopen(temporary.c_str(), "wb")) {
          bool ok = fwrite(data.data(), 1, data.size(), f) == data.size() && fwrite(&sum, 1, sizeof sum, f) == sizeof sum;
          ok = fclose(f) == 0 && ok;
          std::error_code error;
          if (ok) std::filesystem::rename(temporary, g_pipelineCacheFile, error);
          if (ok && !error) logf("pipeline cache: saved %zu bytes", data.size());
          else { logf("pipeline cache: could not be saved"); std::filesystem::remove(temporary, error); }
        }
      }
    }
  }
  vkDestroyPipelineCache(dev, g_pipelineCache, nullptr);
  g_pipelineCache = VK_NULL_HANDLE;
  g_pipelineCacheDevice = VK_NULL_HANDLE;
}

static PFN_vkGetInstanceProcAddr pGIPA = nullptr;
#if !defined(NC_WINDOWS)
// One instance for the whole process. NVIDIA's Wayland driver crashes the next surface call of any other instance in the
// process after one is destroyed, and an embedding host draws its menu with its own instance.
static VkInstance g_keptInstance = VK_NULL_HANDLE;
// One device too: destroying a match's device stalled NVIDIA's Linux driver for about 11 s. Each match still frees all
// its resources; the device itself goes with the process.
static VkDevice g_keptDevice = VK_NULL_HANDLE;
static VkPhysicalDevice g_keptPhysicalDevice = VK_NULL_HANDLE;
#endif

bool loadLoader() {
#if defined(NC_WINDOWS)
  HMODULE lib = LoadLibraryA("vulkan-1.dll"); if (!lib) return false;
  pGIPA = (PFN_vkGetInstanceProcAddr)GetProcAddress(lib, "vkGetInstanceProcAddr");
#else
  if (!SDL_Vulkan_LoadLibrary(nullptr)) return false;
  pGIPA = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
#endif
  if (!pGIPA) return false;
  vkCreateInstance = (PFN_vkCreateInstance)pGIPA(nullptr, "vkCreateInstance");
  vkEnumerateInstanceExtensionProperties = (PFN_vkEnumerateInstanceExtensionProperties)pGIPA(nullptr, "vkEnumerateInstanceExtensionProperties");
  return vkCreateInstance != nullptr;
}

#if defined(NC_WINDOWS)
static bool hasExtension(const std::vector<VkExtensionProperties>& extensions, const char* name) {
  return std::any_of(extensions.begin(), extensions.end(), [name](const VkExtensionProperties& ext) {
    return std::strcmp(ext.extensionName, name) == 0;
  });
}
#endif

// Query only on demand. Leave headroom for the regular renderer and other apps.
VkDeviceSize reliefBudget(const Context& c) {
  const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(pGIPA(c.inst, "vkGetPhysicalDeviceMemoryProperties2"));
  const auto enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(pGIPA(c.inst, "vkEnumerateDeviceExtensionProperties"));
  VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
  uint32_t count = 0;
  bool known = false;
  if (query && enumerate && c.props.apiVersion >= VK_API_VERSION_1_2 &&
      enumerate(c.pd, nullptr, &count, nullptr) == VK_SUCCESS) {
    std::vector<VkExtensionProperties> extensions(count);
    if (enumerate(c.pd, nullptr, &count, extensions.data()) == VK_SUCCESS)
      for (const auto& ext : extensions) if (!strcmp(ext.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) {
        VkPhysicalDeviceMemoryProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
        props.pNext = &budget;
        query(c.pd, &props);
        known = true;
        break;
      }
  }
  VkDeviceSize room = 0;
  for (uint32_t i=0; i<c.mem.memoryHeapCount; ++i) {
    const auto& heap = c.mem.memoryHeaps[i];
    if (!(heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
    const auto available = known ? budget.heapBudget[i] - std::min(budget.heapBudget[i], budget.heapUsage[i]) : heap.size/8;
    room = std::max(room, available/4);
  }
  return std::min<VkDeviceSize>(room, 68ull<<20);
}

bool createContext(Context& c, void* nativeWindow, void* nativeInstance) {
#if defined(NC_WINDOWS)
  const char* iext[] = {"VK_KHR_surface", "VK_KHR_win32_surface",
    VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME};
  uint32_t extensionCount = 0;
  NC_CK(vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr));
  std::vector<VkExtensionProperties> instanceExtensions(extensionCount);
  NC_CK(vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, instanceExtensions.data()));
  instanceExtensions.resize(extensionCount);
  const bool fullscreenPolicyAvailable = hasExtension(instanceExtensions, iext[2]) && hasExtension(instanceExtensions, iext[3]);
  const uint32_t iextCount = fullscreenPolicyAvailable ? 4 : 2;
#else
  Uint32 sdlCount = 0; const char* const* sdlExt = SDL_Vulkan_GetInstanceExtensions(&sdlCount); if (!sdlExt) return false;   // the window system's surface extensions, as SDL knows them
  const char* const* iext = sdlExt; const uint32_t iextCount = sdlCount;
#endif
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_0; app.pApplicationName = "qrazy-native";
  uint32_t loaderVersion = VK_API_VERSION_1_0;
  if (const auto version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(pGIPA(nullptr, "vkEnumerateInstanceVersion"))) version(&loaderVersion);
  if (loaderVersion >= VK_API_VERSION_1_2) app.apiVersion = VK_API_VERSION_1_2;
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app; ici.enabledExtensionCount = iextCount; ici.ppEnabledExtensionNames = iext;
#if !defined(NC_WINDOWS)
  c.inst = g_keptInstance;
#endif
  if (!c.inst) { const VkResult r = vkCreateInstance(&ici, nullptr, &c.inst);
    if (r == VK_ERROR_INCOMPATIBLE_DRIVER) fatal("No Vulkan graphics driver was found on this computer.");
    if (r != VK_SUCCESS) fatal("Vulkan could not start (error %d).", (int)r); }
#if !defined(NC_WINDOWS)
  g_keptInstance = c.inst;
#endif
#define NC_LOADI(n) if (!n) n = (PFN_##n)pGIPA(c.inst, #n);
  NC_VK_FUNCS(NC_LOADI)
#undef NC_LOADI
#if defined(NC_WINDOWS)
  { auto create = (PFN_vkCreateWin32SurfaceKHR)pGIPA(c.inst, "vkCreateWin32SurfaceKHR");
    VkWin32SurfaceCreateInfoKHR sci = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR}; sci.hinstance = (HINSTANCE)nativeInstance; sci.hwnd = (HWND)nativeWindow; NC_CK(create(c.inst, &sci, nullptr, &c.surf)); }
#else
  (void)nativeInstance; if (!SDL_Vulkan_CreateSurface((SDL_Window*)nativeWindow, c.inst, nullptr, &c.surf)) { logf("SDL_Vulkan_CreateSurface: %s", SDL_GetError()); return false; }
#endif
  uint32_t n = 0; vkEnumeratePhysicalDevices(c.inst, &n, nullptr); std::vector<VkPhysicalDevice> pds(n); vkEnumeratePhysicalDevices(c.inst, &n, pds.data());
  const char* want = getenv("QRAZY_NC_GPU");   // substring of the device name, for choosing between the iGPU and the dGPU
  for (int pass = 0; pass < 2 && !c.pd; ++pass) for (auto d : pds) {
    VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(d, &p);
    if (want && *want) { if (!strstr(p.deviceName, want)) continue; } else if (pass == 0 && p.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) continue;
    uint32_t qn = 0; vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, nullptr); std::vector<VkQueueFamilyProperties> qp(qn); vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, qp.data());
    for (uint32_t i = 0; i < qn; ++i) {
      VkBool32 ok = VK_FALSE; vkGetPhysicalDeviceSurfaceSupportKHR(d, i, c.surf, &ok);
      if (ok && (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { c.pd = d; c.qfam = i; c.props = p; break; }
    }
    if (c.pd) break;
  }
  if (!c.pd) return false;
  logf("GPU: %s (Vulkan %u.%u.%u)", c.props.deviceName, VK_VERSION_MAJOR(c.props.apiVersion), VK_VERSION_MINOR(c.props.apiVersion), VK_VERSION_PATCH(c.props.apiVersion));
  c.timestampPeriod = c.props.limits.timestampPeriod;
  c.depthResolve = app.apiVersion >= VK_API_VERSION_1_2 && c.props.apiVersion >= VK_API_VERSION_1_2 && vkCreateRenderPass2;
  vkGetPhysicalDeviceMemoryProperties(c.pd, &c.mem);
  VkPhysicalDeviceFeatures have = {}; vkGetPhysicalDeviceFeatures(c.pd, &have);
  VkPhysicalDeviceFeatures use = {}; use.samplerAnisotropy = have.samplerAnisotropy; use.fillModeNonSolid = have.fillModeNonSolid;
  float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qci.queueFamilyIndex = c.qfam; qci.queueCount = 1; qci.pQueuePriorities = &prio;
  const char* dext[] = {"VK_KHR_swapchain"
#if defined(NC_WINDOWS)
    , VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME
#endif
  };
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = dext; dci.pEnabledFeatures = &use;
#if defined(NC_WINDOWS)
  if (fullscreenPolicyAvailable) {
    const auto enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(pGIPA(c.inst, "vkEnumerateDeviceExtensionProperties"));
    extensionCount = 0;
    NC_CK(enumerate(c.pd, nullptr, &extensionCount, nullptr));
    std::vector<VkExtensionProperties> deviceExtensions(extensionCount);
    NC_CK(enumerate(c.pd, nullptr, &extensionCount, deviceExtensions.data()));
    deviceExtensions.resize(extensionCount);
    if (hasExtension(deviceExtensions, dext[1])) dci.enabledExtensionCount = 2;
  }
#endif
#if !defined(NC_WINDOWS)
  if (g_keptDevice && g_keptPhysicalDevice == c.pd) c.dev = g_keptDevice;
#endif
  if (!c.dev) NC_CK(vkCreateDevice(c.pd, &dci, nullptr, &c.dev));
  vkGetDeviceQueue(c.dev, c.qfam, 0, &c.queue);
#if !defined(NC_WINDOWS)
  g_keptDevice = c.dev; g_keptPhysicalDevice = c.pd;
#endif
#if defined(NC_WINDOWS)
  if (dci.enabledExtensionCount == 2) {
    c.windowedPresentModes = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfacePresentModes2EXT>(
      pGIPA(c.inst, "vkGetPhysicalDeviceSurfacePresentModes2EXT"));
  }
  logf("Vulkan fullscreen policy: %s", c.windowedPresentModes ? "available" : "driver extension unavailable");
#endif
  VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pci.queueFamilyIndex = c.qfam;
  NC_CK(vkCreateCommandPool(c.dev, &pci, nullptr, &c.pool));
  openPipelineCache(c);
  return true;
}

static uint32_t memType(const Context& c, uint32_t bits, VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < c.mem.memoryTypeCount; ++i) if ((bits & (1u << i)) && (c.mem.memoryTypes[i].propertyFlags & want) == want) return i;
  fatal("no memory type for flags 0x%x", (unsigned)want);
}

Buf makeBuf(const Context& c, size_t size, VkBufferUsageFlags usage) {
  Buf b; b.size = size; VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; ci.size = size; ci.usage = usage; ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; NC_CK(vkCreateBuffer(c.dev, &ci, nullptr, &b.buf));
  VkMemoryRequirements mr; vkGetBufferMemoryRequirements(c.dev, b.buf, &mr);
  VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = mr.size; ai.memoryTypeIndex = memType(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  NC_CK(vkAllocateMemory(c.dev, &ai, nullptr, &b.mem)); NC_CK(vkBindBufferMemory(c.dev, b.buf, b.mem, 0)); NC_CK(vkMapMemory(c.dev, b.mem, 0, VK_WHOLE_SIZE, 0, (void**)&b.ptr));
  return b;
}

Image makeImage(const Context& c, int w, int h, VkFormat fmt, VkImageUsageFlags usage, uint32_t mips, VkImageAspectFlags aspect, VkSampleCountFlagBits samples) {
  Image im; im.w = w; im.h = h; im.fmt = fmt;
  VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = {(uint32_t)w, (uint32_t)h, 1}; ci.mipLevels = mips; ci.arrayLayers = 1;
  ci.samples = samples; ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = usage; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; NC_CK(vkCreateImage(c.dev, &ci, nullptr, &im.img));
  VkMemoryRequirements mr; vkGetImageMemoryRequirements(c.dev, im.img, &mr);
  VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = mr.size; ai.memoryTypeIndex = memType(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VkResult allocated = vkAllocateMemory(c.dev, &ai, nullptr, &im.mem);
  // Uploaded textures can use another heap without changing the core-selected pixels or mip chain.
  if (allocated == VK_ERROR_OUT_OF_DEVICE_MEMORY && (usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
      (usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
    uint32_t tried = 1u << c.mem.memoryTypes[ai.memoryTypeIndex].heapIndex;
    for (uint32_t i = 0; i < c.mem.memoryTypeCount; ++i) {
      const auto& type = c.mem.memoryTypes[i];
      const uint32_t heap = 1u << type.heapIndex;
      if (!(mr.memoryTypeBits & (1u << i)) || (tried & heap) ||
          (type.propertyFlags & (VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_PROTECTED_BIT))) continue;
      tried |= heap;
      ai.memoryTypeIndex = i;
      allocated = vkAllocateMemory(c.dev, &ai, nullptr, &im.mem);
      if (allocated != VK_ERROR_OUT_OF_DEVICE_MEMORY) break;
    }
  }
  if (allocated != VK_SUCCESS) {
    vkDestroyImage(c.dev, im.img, nullptr);
    fatal("Vulkan image allocation failed (%d): %dx%d, format %d, samples %u, mip levels %u, %.1f MiB requested", (int)allocated, w, h, (int)fmt, (unsigned)samples, mips, (double)mr.size / (1024.0 * 1024.0));
  }
  NC_CK(vkBindImageMemory(c.dev, im.img, im.mem, 0));
  VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; vi.image = im.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt; vi.subresourceRange = {aspect, 0, mips, 0, 1};
  NC_CK(vkCreateImageView(c.dev, &vi, nullptr, &im.view));
  return im;
}

void imageBarrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds,
                  uint32_t baseMip, uint32_t mips, VkImageAspectFlags aspect) {
  VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; b.srcAccessMask = sa; b.dstAccessMask = da; b.oldLayout = from; b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = img; b.subresourceRange = {aspect, baseMip, mips, 0, 1};
  vkCmdPipelineBarrier(cb, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
}

VkRenderPass makeScreenRenderPass(const Context& c, VkFormat colour, ScreenPass pass) {
  const bool scene = pass == ScreenPass::Scene;
  const bool overlay = pass == ScreenPass::Overlay;
  // Post overwrites every pixel. Only the HUD overlay needs the resolved scene colour.
  VkAttachmentDescription at[2] = {};
  at[0].format = colour; at[0].samples = VK_SAMPLE_COUNT_1_BIT; at[0].loadOp = overlay ? VK_ATTACHMENT_LOAD_OP_LOAD : scene ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; at[0].initialLayout = overlay ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_UNDEFINED; at[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  // The HUD and post shader ignore depth. The minimap clears its own rectangle.
  // Scene depth must remain available for ambient occlusion.
  at[1].format = VK_FORMAT_D32_SFLOAT; at[1].samples = VK_SAMPLE_COUNT_1_BIT;
  at[1].loadOp = scene ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  at[1].storeOp = scene ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
  at[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; at[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  VkAttachmentReference cr = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, dr = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sp = {}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pDepthStencilAttachment = &dr;
  VkSubpassDependency dep = {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, 0,
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0};
  VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO}; rpi.attachmentCount = 2; rpi.pAttachments = at; rpi.subpassCount = 1; rpi.pSubpasses = &sp; rpi.dependencyCount = 1; rpi.pDependencies = &dep;
  VkRenderPass rp; NC_CK(vkCreateRenderPass(c.dev, &rpi, nullptr, &rp)); return rp;
}

VkSampleCountFlagBits pickSceneSamples(const Context& c) {
  const auto counts = [&](VkFormat f, VkImageUsageFlags usage) -> VkSampleCountFlags {
    VkImageFormatProperties p = {};
    return vkGetPhysicalDeviceImageFormatProperties(c.pd, f, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT, 0, &p) == VK_SUCCESS ? p.sampleCounts : 0;
  };
  const VkSampleCountFlags have = c.props.limits.framebufferColorSampleCounts & c.props.limits.framebufferDepthSampleCounts & c.props.limits.sampledImageDepthSampleCounts
    & counts(VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) & counts(VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
  return (have & VK_SAMPLE_COUNT_4_BIT) ? VK_SAMPLE_COUNT_4_BIT : (have & VK_SAMPLE_COUNT_2_BIT) ? VK_SAMPLE_COUNT_2_BIT : VK_SAMPLE_COUNT_1_BIT;
}

VkRenderPass makeSceneRenderPass(const Context& c, VkFormat colour, VkSampleCountFlagBits samples, bool keepDepth) {
  VkAttachmentDescription at[3] = {};
  for (auto& a : at) { a.samples = samples; a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; a.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; }
  at[0].format = colour; at[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  at[1].format = VK_FORMAT_D32_SFLOAT; at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  const bool resolveDepth = keepDepth && c.depthResolve;
  if (keepDepth && !resolveDepth) at[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  at[2].format = colour; at[2].samples = VK_SAMPLE_COUNT_1_BIT; at[2].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[2].storeOp = VK_ATTACHMENT_STORE_OP_STORE; at[2].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  VkAttachmentReference cr = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, dr = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}, rr = {2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sp = {}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pResolveAttachments = &rr; sp.pDepthStencilAttachment = &dr;
  const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
  const VkAccessFlags writes = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  // Both variants need the same dependencies to stay compatible. The fragment shader stage covers the post pass reading the resolved depth.
  VkSubpassDependency dep[2] = {{VK_SUBPASS_EXTERNAL, 0, stages | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, stages, writes, writes, 0},
    {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, 0}};   // the HUD pass loads the resolved image
  if (!resolveDepth) {
    VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO}; rpi.attachmentCount = 3; rpi.pAttachments = at; rpi.subpassCount = 1; rpi.pSubpasses = &sp; rpi.dependencyCount = 2; rpi.pDependencies = dep;
    VkRenderPass rp; NC_CK(vkCreateRenderPass(c.dev, &rpi, nullptr, &rp)); return rp;
  }
  // The same pass plus a one-sample depth copy (sample 0), so the multisampled depth never leaves the pass.
  // Compatible with the plain pass: with one subpass, resolve attachments are ignored for compatibility.
  VkAttachmentDescription2 at2[4] = {};
  for (auto& a : at2) a.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
  for (int i = 0; i < 3; ++i) {
    at2[i].format = at[i].format; at2[i].samples = at[i].samples; at2[i].loadOp = at[i].loadOp; at2[i].storeOp = at[i].storeOp;
    at2[i].stencilLoadOp = at[i].stencilLoadOp; at2[i].stencilStoreOp = at[i].stencilStoreOp; at2[i].initialLayout = at[i].initialLayout; at2[i].finalLayout = at[i].finalLayout;
  }
  at2[3].format = VK_FORMAT_D32_SFLOAT; at2[3].samples = VK_SAMPLE_COUNT_1_BIT; at2[3].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at2[3].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  at2[3].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at2[3].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; at2[3].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  const auto ref = [](uint32_t index, VkImageLayout layout, VkImageAspectFlags aspect) {
    VkAttachmentReference2 r = {VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2}; r.attachment = index; r.layout = layout; r.aspectMask = aspect; return r;
  };
  const VkAttachmentReference2 cr2 = ref(0, cr.layout, VK_IMAGE_ASPECT_COLOR_BIT), dr2 = ref(1, dr.layout, VK_IMAGE_ASPECT_DEPTH_BIT), rr2 = ref(2, rr.layout, VK_IMAGE_ASPECT_COLOR_BIT),
    zr2 = ref(3, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
  VkSubpassDescriptionDepthStencilResolve zr = {VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE};
  zr.depthResolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; zr.stencilResolveMode = VK_RESOLVE_MODE_NONE; zr.pDepthStencilResolveAttachment = &zr2;
  VkSubpassDescription2 sp2 = {VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2}; sp2.pNext = &zr; sp2.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp2.colorAttachmentCount = 1; sp2.pColorAttachments = &cr2; sp2.pResolveAttachments = &rr2; sp2.pDepthStencilAttachment = &dr2;
  VkSubpassDependency2 dep2[2] = {};
  for (int i = 0; i < 2; ++i) {
    dep2[i].sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2; dep2[i].srcSubpass = dep[i].srcSubpass; dep2[i].dstSubpass = dep[i].dstSubpass;
    dep2[i].srcStageMask = dep[i].srcStageMask; dep2[i].dstStageMask = dep[i].dstStageMask; dep2[i].srcAccessMask = dep[i].srcAccessMask; dep2[i].dstAccessMask = dep[i].dstAccessMask;
  }
  VkRenderPassCreateInfo2 rpi2 = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2}; rpi2.attachmentCount = 4; rpi2.pAttachments = at2; rpi2.subpassCount = 1; rpi2.pSubpasses = &sp2; rpi2.dependencyCount = 2; rpi2.pDependencies = dep2;
  VkRenderPass rp; NC_CK(vkCreateRenderPass2(c.dev, &rpi2, nullptr, &rp)); return rp;
}

static void freeImage(const Context& c, Image& im) { if (im.view) vkDestroyImageView(c.dev, im.view, nullptr); if (im.img) vkDestroyImage(c.dev, im.img, nullptr); if (im.mem) vkFreeMemory(c.dev, im.mem, nullptr); im = Image(); }

void SceneTargets::destroy(const Context& c) {
  for (VkFramebuffer f : fbs) vkDestroyFramebuffer(c.dev, f, nullptr);
  fbs.clear(); freeImage(c, colour); freeImage(c, depth); freeImage(c, depthResolve); samples = VK_SAMPLE_COUNT_1_BIT; w = h = 0; key = 0;
}

void SceneTargets::update(const Context& c, VkRenderPass scenePass, VkSampleCountFlagBits n, int nw, int nh, const VkImageView* resolve, size_t count, uint64_t nkey, bool sampledDepth) {
  if (n == samples && (n == VK_SAMPLE_COUNT_1_BIT || (nw == w && nh == h && nkey == key))) return;
  NC_CK(vkDeviceWaitIdle(c.dev)); destroy(c);
  if (n == VK_SAMPLE_COUNT_1_BIT) return;
  samples = n; w = nw; h = nh; key = nkey; ++generation;
  colour = makeImage(c, w, h, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT, 1, VK_IMAGE_ASPECT_COLOR_BIT, n);
  const bool resolveDepth = sampledDepth && c.depthResolve;
  if (resolveDepth) depthResolve = makeImage(c, w, h, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 1, VK_IMAGE_ASPECT_DEPTH_BIT);
  depth = makeImage(c, w, h, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | (sampledDepth && !resolveDepth ? VK_IMAGE_USAGE_SAMPLED_BIT : VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT), 1, VK_IMAGE_ASPECT_DEPTH_BIT, n);
  fbs.assign(count, VK_NULL_HANDLE);
  for (size_t i = 0; i < count; ++i) {
    VkImageView at[4] = {colour.view, depth.view, resolve[i], depthResolve.view}; VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO}; fi.renderPass = scenePass; fi.attachmentCount = resolveDepth ? 4 : 3; fi.pAttachments = at; fi.width = (uint32_t)w; fi.height = (uint32_t)h; fi.layers = 1;
    NC_CK(vkCreateFramebuffer(c.dev, &fi, nullptr, &fbs[i]));
  }
}

void recordOverlayPass(VkCommandBuffer cb, VkRenderPass pass, VkFramebuffer target, int w, int h, const std::function<void(VkCommandBuffer)>& overlay) {
  VkClearValue cv[2] = {}; cv[1].depthStencil = {1.0f, 0};
  VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; rb.renderPass = pass; rb.framebuffer = target; rb.renderArea = {{0, 0}, {(uint32_t)w, (uint32_t)h}}; rb.clearValueCount = 2; rb.pClearValues = cv;
  vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp = {0, 0, (float)w, (float)h, 0, 1}; VkRect2D sc = {{0, 0}, {(uint32_t)w, (uint32_t)h}}; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &sc);
  overlay(cb);
  vkCmdEndRenderPass(cb);
}

void destroySwapchain(const Context& c, Swapchain& s) {
  for (VkFramebuffer f : s.fbs) if (f) vkDestroyFramebuffer(c.dev, f, nullptr);
  for (VkImageView v : s.views) if (v) vkDestroyImageView(c.dev, v, nullptr);
  for (VkSemaphore m : s.done) if (m) vkDestroySemaphore(c.dev, m, nullptr);
  if (s.depth.view) vkDestroyImageView(c.dev, s.depth.view, nullptr); if (s.depth.img) vkDestroyImage(c.dev, s.depth.img, nullptr); if (s.depth.mem) vkFreeMemory(c.dev, s.depth.mem, nullptr);
  if (s.sc) vkDestroySwapchainKHR(c.dev, s.sc, nullptr); s = Swapchain();
}
// Names the cleanup step that took long: logs only steps over 200 ms.
namespace {
struct CleanupLap {
  std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
  void operator()(const char* step) {
    const auto now = std::chrono::steady_clock::now(); const double ms = std::chrono::duration<double, std::milli>(now - last).count(); last = now;
    if (ms > 200) logf("match stop: slow %s ms=%.0f", step, ms);
  }
};
}
void destroyMatchGraphics(Context& c, Swapchain& s) {
  if (c.dev) {
    CleanupLap lap;
    vkDeviceWaitIdle(c.dev); lap("device-wait");
    destroyTrackedResources(c.dev); lap("resources");
    s.fbs.clear(); s.views.clear(); s.done.clear(); s.depth = Image();
    destroySwapchain(c, s); lap("swapchain");
  }
  destroyContext(c);
}
#if !defined(NC_WINDOWS)
void releaseSurface(Context& c, Swapchain& s) {
  NC_CK(vkDeviceWaitIdle(c.dev));
  const uint32_t generation = s.generation;   // keeps counting up, so framebuffers made on the old views are seen as stale
  destroySwapchain(c, s); s.generation = generation;
  vkDestroySurfaceKHR(c.inst, c.surf, nullptr); c.surf = VK_NULL_HANDLE;
}
void acquireSurface(Context& c, void* nativeWindow) {
  if (!SDL_Vulkan_CreateSurface((SDL_Window*)nativeWindow, c.inst, nullptr, &c.surf)) fatal("Vulkan surface: %s", SDL_GetError());
  VkBool32 ok = VK_FALSE; NC_CK(vkGetPhysicalDeviceSurfaceSupportKHR(c.pd, c.qfam, c.surf, &ok));
  if (!ok) fatal("The GPU can no longer present to this window (Vulkan).");
}
#endif
void destroyContext(Context& c) {
  CleanupLap lap;
  const bool deviceUsable = c.dev && vkDeviceWaitIdle(c.dev) == VK_SUCCESS;
  lap("context-wait");
  if (c.surf) vkDestroySurfaceKHR(c.inst, c.surf, nullptr); c.surf = VK_NULL_HANDLE;
  lap("surface");
  if (c.dev) { closePipelineCache(c.dev); lap("pipeline-cache"); destroyTrackedResources(c.dev); lap("remaining-resources");
#if !defined(NC_WINDOWS)
    if (!deviceUsable) { vkDestroyDevice(c.dev, nullptr); g_keptDevice = VK_NULL_HANDLE; }   // a lost device is not reused
#else
    (void)deviceUsable; vkDestroyDevice(c.dev, nullptr);
#endif
    lap("device"); } c.dev = VK_NULL_HANDLE;
#if defined(NC_WINDOWS)
  if (c.inst) vkDestroyInstance(c.inst, nullptr);
#endif
  c.inst = VK_NULL_HANDLE;   // Linux: the instance is kept, see g_keptInstance
}

void buildSwapchain(const Context& c, Swapchain& s, int w, int h, PresentMode pm, VkRenderPass renderPass) {
  VkSurfaceCapabilitiesKHR caps; NC_CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c.pd, c.surf, &caps));
  if (caps.currentExtent.width != 0xFFFFFFFFu) { w = (int)caps.currentExtent.width; h = (int)caps.currentExtent.height; }
#if defined(NC_WINDOWS)
  // Immediate presentation can cause a disruptive display format switch when the driver takes over scanout.
  VkSurfaceFullScreenExclusiveInfoEXT fullscreen = {VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT};
  fullscreen.fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT;
  const bool windowed = c.windowedPresentModes && pm == PresentMode::Immediate;
  VkPhysicalDeviceSurfaceInfo2KHR surface = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR};
  surface.surface = c.surf;
  surface.pNext = &fullscreen;
#endif
  const auto queryPresentModes = [&](uint32_t* count, VkPresentModeKHR* modes) {
#if defined(NC_WINDOWS)
    if (windowed) return c.windowedPresentModes(c.pd, &surface, count, modes);
#endif
    return vkGetPhysicalDeviceSurfacePresentModesKHR(c.pd, c.surf, count, modes);
  };
  uint32_t pmn = 0;
  NC_CK(queryPresentModes(&pmn, nullptr));
  std::vector<VkPresentModeKHR> pms(pmn);
  NC_CK(queryPresentModes(&pmn, pms.data()));
  pms.resize(pmn);
  s.requested = pm;
  VkPresentModeKHR want = pm == PresentMode::Immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR : pm == PresentMode::Mailbox ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
  if (std::find(pms.begin(), pms.end(), want) == pms.end()) want = VK_PRESENT_MODE_FIFO_KHR;
  s.actual = want == VK_PRESENT_MODE_IMMEDIATE_KHR ? PresentMode::Immediate : want == VK_PRESENT_MODE_MAILBOX_KHR ? PresentMode::Mailbox : PresentMode::Fifo;
  vkDeviceWaitIdle(c.dev);
  for (auto f : s.fbs) vkDestroyFramebuffer(c.dev, f, nullptr);
  for (auto v : s.views) vkDestroyImageView(c.dev, v, nullptr);
  s.fbs.clear(); s.views.clear();
  VkSwapchainCreateInfoKHR sc = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR}; sc.surface = c.surf; sc.minImageCount = std::max(2u, caps.minImageCount);
#if defined(NC_WINDOWS)
  if (windowed) sc.pNext = &fullscreen;
#endif
  if (caps.maxImageCount && sc.minImageCount > caps.maxImageCount) sc.minImageCount = caps.maxImageCount;
  s.format = VK_FORMAT_B8G8R8A8_UNORM; sc.imageFormat = s.format; sc.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR; sc.imageExtent = {(uint32_t)w, (uint32_t)h}; sc.imageArrayLayers = 1;
  sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT; sc.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE; sc.preTransform = caps.currentTransform;
  sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR; sc.presentMode = want; sc.clipped = VK_TRUE; sc.oldSwapchain = s.sc;
  VkSwapchainKHR ns; NC_CK(vkCreateSwapchainKHR(c.dev, &sc, nullptr, &ns)); if (s.sc) vkDestroySwapchainKHR(c.dev, s.sc, nullptr); s.sc = ns; s.w = w; s.h = h; ++s.generation;
#if defined(NC_WINDOWS)
  if (windowed) logf("Vulkan swapchain: exclusive fullscreen disallowed, present mode %s",
                     want == VK_PRESENT_MODE_IMMEDIATE_KHR ? "Immediate" : "FIFO fallback");
#endif
  uint32_t n = 0; vkGetSwapchainImagesKHR(c.dev, s.sc, &n, nullptr); s.images.resize(n); vkGetSwapchainImagesKHR(c.dev, s.sc, &n, s.images.data());
  if (s.depth.img) { vkDestroyImageView(c.dev, s.depth.view, nullptr); vkDestroyImage(c.dev, s.depth.img, nullptr); vkFreeMemory(c.dev, s.depth.mem, nullptr); }
  s.depth = makeImage(c, w, h, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 1, VK_IMAGE_ASPECT_DEPTH_BIT);
  for (auto im : s.images) {
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; vi.image = im; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = s.format; vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView v; NC_CK(vkCreateImageView(c.dev, &vi, nullptr, &v)); s.views.push_back(v);
    if (renderPass) {
      VkImageView at[2] = {v, s.depth.view}; VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO}; fi.renderPass = renderPass; fi.attachmentCount = 2; fi.pAttachments = at; fi.width = w; fi.height = h; fi.layers = 1;
      VkFramebuffer fb; NC_CK(vkCreateFramebuffer(c.dev, &fi, nullptr, &fb)); s.fbs.push_back(fb);
    }
  }
  VkSemaphoreCreateInfo semi = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; if (s.done.size() != n) { s.done.assign(n, VK_NULL_HANDLE); for (auto& d : s.done) NC_CK(vkCreateSemaphore(c.dev, &semi, nullptr, &d)); }
}

}  // namespace nc

namespace nc {
struct Tracked {
  std::set<VkFramebuffer> Framebuffer;
  std::set<VkImageView> ImageView;
  std::set<VkImage> Image;
  std::set<VkBuffer> Buffer;
  std::set<VkSampler> Sampler;
  std::set<VkShaderModule> ShaderModule;
  std::set<VkDescriptorSetLayout> DescriptorSetLayout;
  std::set<VkPipelineLayout> PipelineLayout;
  std::set<VkDescriptorPool> DescriptorPool;
  std::set<VkRenderPass> RenderPass;
  std::set<VkCommandPool> CommandPool;
  std::set<VkFence> Fence;
  std::set<VkSemaphore> Semaphore;
  std::set<VkQueryPool> QueryPool;
  std::set<VkDeviceMemory> Memory;
  std::set<VkPipeline> Pipeline;
};
namespace {
std::mutex trackedMutex;
std::map<VkDevice, Tracked> tracked;
std::set<Tracked*> owners;   // every live ResourceSet's
thread_local Tracked* owner = nullptr;
}
VkResult trackedCreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo* i, const VkAllocationCallbacks* a, VkFramebuffer* o) { VkResult r = (vkCreateFramebuffer)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].Framebuffer.insert(*o); if (owner) owner->Framebuffer.insert(*o); } return r; }
VkResult trackedCreateImageView(VkDevice d, const VkImageViewCreateInfo* i, const VkAllocationCallbacks* a, VkImageView* o) { VkResult r = (vkCreateImageView)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].ImageView.insert(*o); if (owner) owner->ImageView.insert(*o); } return r; }
VkResult trackedCreateImage(VkDevice d, const VkImageCreateInfo* i, const VkAllocationCallbacks* a, VkImage* o) { VkResult r = (vkCreateImage)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); if (activeRouteTrace) activeRouteTrace->add("image", 1, "usage=%u size=%ux%u", i->usage, i->extent.width, i->extent.height); tracked[d].Image.insert(*o); if (owner) owner->Image.insert(*o); } return r; }
VkResult trackedCreateBuffer(VkDevice d, const VkBufferCreateInfo* i, const VkAllocationCallbacks* a, VkBuffer* o) { VkResult r = (vkCreateBuffer)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); if (activeRouteTrace) activeRouteTrace->add("buffer", 1, "usage=%u bytes=%llu", i->usage, (unsigned long long)i->size); tracked[d].Buffer.insert(*o); if (owner) owner->Buffer.insert(*o); } return r; }
VkResult trackedCreateSampler(VkDevice d, const VkSamplerCreateInfo* i, const VkAllocationCallbacks* a, VkSampler* o) { VkResult r = (vkCreateSampler)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].Sampler.insert(*o); if (owner) owner->Sampler.insert(*o); } return r; }
VkResult trackedCreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* i, const VkAllocationCallbacks* a, VkShaderModule* o) { VkResult r = (vkCreateShaderModule)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].ShaderModule.insert(*o); if (owner) owner->ShaderModule.insert(*o); } return r; }
VkResult trackedCreateDescriptorSetLayout(VkDevice d, const VkDescriptorSetLayoutCreateInfo* i, const VkAllocationCallbacks* a, VkDescriptorSetLayout* o) { VkResult r = (vkCreateDescriptorSetLayout)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].DescriptorSetLayout.insert(*o); if (owner) owner->DescriptorSetLayout.insert(*o); } return r; }
VkResult trackedCreatePipelineLayout(VkDevice d, const VkPipelineLayoutCreateInfo* i, const VkAllocationCallbacks* a, VkPipelineLayout* o) { VkResult r = (vkCreatePipelineLayout)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].PipelineLayout.insert(*o); if (owner) owner->PipelineLayout.insert(*o); } return r; }
VkResult trackedCreateDescriptorPool(VkDevice d, const VkDescriptorPoolCreateInfo* i, const VkAllocationCallbacks* a, VkDescriptorPool* o) { VkResult r = (vkCreateDescriptorPool)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].DescriptorPool.insert(*o); if (owner) owner->DescriptorPool.insert(*o); } return r; }
VkResult trackedCreateRenderPass(VkDevice d, const VkRenderPassCreateInfo* i, const VkAllocationCallbacks* a, VkRenderPass* o) { VkResult r = (vkCreateRenderPass)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].RenderPass.insert(*o); if (owner) owner->RenderPass.insert(*o); } return r; }
VkResult trackedCreateRenderPass2(VkDevice d, const VkRenderPassCreateInfo2* i, const VkAllocationCallbacks* a, VkRenderPass* o) { VkResult r = (vkCreateRenderPass2)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].RenderPass.insert(*o); if (owner) owner->RenderPass.insert(*o); } return r; }
VkResult trackedCreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo* i, const VkAllocationCallbacks* a, VkCommandPool* o) { VkResult r = (vkCreateCommandPool)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].CommandPool.insert(*o); if (owner) owner->CommandPool.insert(*o); } return r; }
VkResult trackedCreateFence(VkDevice d, const VkFenceCreateInfo* i, const VkAllocationCallbacks* a, VkFence* o) { VkResult r = (vkCreateFence)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].Fence.insert(*o); if (owner) owner->Fence.insert(*o); } return r; }
VkResult trackedCreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo* i, const VkAllocationCallbacks* a, VkSemaphore* o) { VkResult r = (vkCreateSemaphore)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].Semaphore.insert(*o); if (owner) owner->Semaphore.insert(*o); } return r; }
VkResult trackedCreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo* i, const VkAllocationCallbacks* a, VkQueryPool* o) { VkResult r = (vkCreateQueryPool)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].QueryPool.insert(*o); if (owner) owner->QueryPool.insert(*o); } return r; }
void trackedDestroyFramebuffer(VkDevice d, VkFramebuffer h, const VkAllocationCallbacks* a) { if (!h) return; { std::lock_guard<std::mutex> lock(trackedMutex); auto it = tracked.find(d); if (it != tracked.end()) it->second.Framebuffer.erase(h); for (Tracked* set : owners) set->Framebuffer.erase(h); } (vkDestroyFramebuffer)(d, h, a); }
void trackedDestroyImageView(VkDevice d, VkImageView h, const VkAllocationCallbacks* a) { if (!h) return; { std::lock_guard<std::mutex> lock(trackedMutex); auto it = tracked.find(d); if (it != tracked.end()) it->second.ImageView.erase(h); for (Tracked* set : owners) set->ImageView.erase(h); } (vkDestroyImageView)(d, h, a); }
void trackedDestroyImage(VkDevice d, VkImage h, const VkAllocationCallbacks* a) { if (!h) return; { std::lock_guard<std::mutex> lock(trackedMutex); auto it = tracked.find(d); if (it != tracked.end()) it->second.Image.erase(h); for (Tracked* set : owners) set->Image.erase(h); } (vkDestroyImage)(d, h, a); }
void trackedDestroyBuffer(VkDevice d, VkBuffer h, const VkAllocationCallbacks* a) { if (!h) return; { std::lock_guard<std::mutex> lock(trackedMutex); auto it = tracked.find(d); if (it != tracked.end()) it->second.Buffer.erase(h); for (Tracked* set : owners) set->Buffer.erase(h); } (vkDestroyBuffer)(d, h, a); }
void trackedDestroySemaphore(VkDevice d, VkSemaphore h, const VkAllocationCallbacks* a) { if (!h) return; { std::lock_guard<std::mutex> lock(trackedMutex); auto it = tracked.find(d); if (it != tracked.end()) it->second.Semaphore.erase(h); for (Tracked* set : owners) set->Semaphore.erase(h); } (vkDestroySemaphore)(d, h, a); }
VkResult trackedAllocateMemory(VkDevice d, const VkMemoryAllocateInfo* i, const VkAllocationCallbacks* a, VkDeviceMemory* o) { VkResult r = (vkAllocateMemory)(d, i, a, o); if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lock(trackedMutex); tracked[d].Memory.insert(*o); if (owner) owner->Memory.insert(*o); } return r; }
void trackedFreeMemory(VkDevice d, VkDeviceMemory h, const VkAllocationCallbacks* a) { if (!h) return; { std::lock_guard<std::mutex> lock(trackedMutex); auto it = tracked.find(d); if (it != tracked.end()) it->second.Memory.erase(h); for (Tracked* set : owners) set->Memory.erase(h); } (vkFreeMemory)(d, h, a); }
VkResult trackedCreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo* i, const VkAllocationCallbacks* a, VkPipeline* o) { if (!optionalGraphics && !cache && d == g_pipelineCacheDevice) cache = g_pipelineCache; for (uint32_t j = 0; j < n; ++j) o[j] = VK_NULL_HANDLE; VkResult r = (vkCreateGraphicsPipelines)(d, cache, n, i, a, o); { std::lock_guard<std::mutex> lock(trackedMutex); for (uint32_t j = 0; j < n; ++j) if (o[j]) { if (activeRouteTrace) {
      const auto& p = i[j];
      const auto* blend = p.pColorBlendState;
      const auto* depth = p.pDepthStencilState;
      activeRouteTrace->add("pipeline", 1, "pass=%p subpass=%u blend=%u depthTest=%u depthWrite=%u compare=%u",
        (void*)(uintptr_t)p.renderPass, p.subpass, blend && blend->attachmentCount ? blend->pAttachments[0].blendEnable : 0,
        depth ? depth->depthTestEnable : 0, depth ? depth->depthWriteEnable : 0, depth ? depth->depthCompareOp : 0);
    }
    tracked[d].Pipeline.insert(o[j]); if (owner) owner->Pipeline.insert(o[j]); } } return r; }
namespace {
void destroyAll(VkDevice d, const Tracked& t) {
  for (auto h : t.CommandPool) (vkDestroyCommandPool)(d, h, nullptr);
  for (auto h : t.Framebuffer) (vkDestroyFramebuffer)(d, h, nullptr);
  for (auto h : t.Pipeline) (vkDestroyPipeline)(d, h, nullptr);
  for (auto h : t.DescriptorPool) (vkDestroyDescriptorPool)(d, h, nullptr);
  for (auto h : t.PipelineLayout) (vkDestroyPipelineLayout)(d, h, nullptr);
  for (auto h : t.DescriptorSetLayout) (vkDestroyDescriptorSetLayout)(d, h, nullptr);
  for (auto h : t.Sampler) (vkDestroySampler)(d, h, nullptr);
  for (auto h : t.ShaderModule) (vkDestroyShaderModule)(d, h, nullptr);
  for (auto h : t.RenderPass) (vkDestroyRenderPass)(d, h, nullptr);
  for (auto h : t.ImageView) (vkDestroyImageView)(d, h, nullptr);
  for (auto h : t.Image) (vkDestroyImage)(d, h, nullptr);
  for (auto h : t.Buffer) (vkDestroyBuffer)(d, h, nullptr);
  for (auto h : t.Memory) (vkFreeMemory)(d, h, nullptr);
  for (auto h : t.Fence) (vkDestroyFence)(d, h, nullptr);
  for (auto h : t.Semaphore) (vkDestroySemaphore)(d, h, nullptr);
  for (auto h : t.QueryPool) (vkDestroyQueryPool)(d, h, nullptr);
}
}

void destroyTrackedResources(VkDevice d) {
  Tracked t; { std::lock_guard<std::mutex> lock(trackedMutex); auto it = tracked.find(d); if (it == tracked.end()) return; t = std::move(it->second); tracked.erase(it); for (Tracked* set : owners) *set = Tracked(); }
  logf("Vulkan cleanup: %zu images, %zu buffers, %zu memory allocations, %zu framebuffers", t.Image.size(), t.Buffer.size(), t.Memory.size(), t.Framebuffer.size());
  destroyAll(d, t);
}

ResourceSet::ResourceSet() : held(new Tracked()) { std::lock_guard<std::mutex> lock(trackedMutex); owners.insert(held.get()); }
ResourceSet::~ResourceSet() { std::lock_guard<std::mutex> lock(trackedMutex); owners.erase(held.get()); }
void ResourceSet::release(VkDevice d) {
  Tracked t;
  {
    std::lock_guard<std::mutex> lock(trackedMutex);
    auto it = tracked.find(d); if (it == tracked.end()) return;
    // Transfer the existing nodes on retirement. Rebuilding the sets allocates
    // once per handle on the render thread while holding the tracking lock.
    const auto take = [](auto& from, auto& all, auto& out) {
      out.swap(from);
      for (auto h = out.begin(); h != out.end();) {
        if (all.erase(*h)) ++h;
        else h = out.erase(h);
      }
    };
    take(held->Framebuffer, it->second.Framebuffer, t.Framebuffer);
    take(held->ImageView, it->second.ImageView, t.ImageView);
    take(held->Image, it->second.Image, t.Image);
    take(held->Buffer, it->second.Buffer, t.Buffer);
    take(held->Sampler, it->second.Sampler, t.Sampler);
    take(held->ShaderModule, it->second.ShaderModule, t.ShaderModule);
    take(held->DescriptorSetLayout, it->second.DescriptorSetLayout, t.DescriptorSetLayout);
    take(held->PipelineLayout, it->second.PipelineLayout, t.PipelineLayout);
    take(held->DescriptorPool, it->second.DescriptorPool, t.DescriptorPool);
    take(held->RenderPass, it->second.RenderPass, t.RenderPass);
    take(held->CommandPool, it->second.CommandPool, t.CommandPool);
    take(held->Fence, it->second.Fence, t.Fence);
    take(held->Semaphore, it->second.Semaphore, t.Semaphore);
    take(held->QueryPool, it->second.QueryPool, t.QueryPool);
    take(held->Memory, it->second.Memory, t.Memory);
    take(held->Pipeline, it->second.Pipeline, t.Pipeline);
  }
  logf("Vulkan release: %zu images, %zu buffers, %zu memory allocations, %zu pipelines", t.Image.size(), t.Buffer.size(), t.Memory.size(), t.Pipeline.size());
  destroyAll(d, t);
}
ResourceScope::ResourceScope(ResourceSet* set) : before_(owner) { owner = set ? set->held.get() : nullptr; }
ResourceScope::~ResourceScope() { owner = before_; }
} // namespace nc
