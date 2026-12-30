#pragma once
// Draws the menu (CEF's offscreen pictures) and the native cards into the client's one Wayland window with Vulkan.
// It owns the window's surface only while no match is drawing: Release() hands the window to the match renderer,
// and the next Present() takes it back. Its device and pictures stay alive meanwhile, so taking it back is quick.
// Everything is image copies and blits; there are no shaders or pipelines. Main thread only.
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include "menu_fallback.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#define QRAZY_PRESENTER_FUNCS(X) \
  X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceMemoryProperties) \
  X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) \
  X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define QRAZY_PRESENTER_DEVICE_FUNCS(X) \
  X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
  X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkQueueSubmit) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
  X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) \
  X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
  X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) \
  X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkCmdCopyImageToBuffer) X(vkGetMemoryFdPropertiesKHR)

class MenuPresenter {
 public:
  enum Slot { kView, kPopup, kCard, kSlots };
  enum class Result { Shown, Skipped, Failed };
  struct Rect { int x = 0, y = 0, width = 0, height = 0; };
  /* One DMA-BUF plane, as CEF hands it over. The file descriptor stays the caller's. */
  struct DmaBuf { int fd; uint32_t offset, stride; uint64_t modifier; bool bgra; int coded_width, coded_height; Rect visible; };

  bool Init(SDL_Window* window, bool vsync) {
    window_ = window; vsync_ = vsync;
    if (!SDL_Vulkan_LoadLibrary(nullptr)) return Fail("Vulkan loader unavailable");
    get_ = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
    auto create = get_ ? reinterpret_cast<PFN_vkCreateInstance>(get_(nullptr, "vkCreateInstance")) : nullptr;
    Uint32 count = 0; const char* const* extensions = SDL_Vulkan_GetInstanceExtensions(&count);
    if (!create || !extensions) return Fail("Vulkan instance functions unavailable");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.pApplicationName = "qrazy-menu"; app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; info.pApplicationInfo = &app; info.enabledExtensionCount = count; info.ppEnabledExtensionNames = extensions;
    if (create(&info, nullptr, &instance_) != VK_SUCCESS) return Fail("Vulkan 1.2 instance unavailable");
#define QRAZY_LOAD(n) n = reinterpret_cast<PFN_##n>(get_(instance_, #n));
    QRAZY_PRESENTER_FUNCS(QRAZY_LOAD)
#undef QRAZY_LOAD
    return PickDevice() && CreateDevice();
  }

  const char* DeviceName() const { return properties_.deviceName; }
  const char* DriverInfo() const { return driver_.driverInfo; }
  bool NvidiaDriver() const { return driver_.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY; }
  bool AmdGpu() const { return properties_.vendorID == 0x1002; }
  bool CanImport() const { return can_import_; }
  bool HasSurface() const { return surface_ != VK_NULL_HANDLE; }
  bool Has(Slot slot) const { return pictures_[slot].image != VK_NULL_HANDLE; }
  void Size(Slot slot, int& w, int& h) const { w = pictures_[slot].width; h = pictures_[slot].height; }
  /* False while the picture would have to be stretched to fill the window. */
  bool Fits(Slot slot) const {
    int w = 0, h = 0; SDL_GetWindowSizeInPixels(window_, &w, &h);
    return std::abs(pictures_[slot].width - w) <= 2 && std::abs(pictures_[slot].height - h) <= 2;
  }

  /* BGRA pixels from memory. The pixels are copied before this returns; the GPU copy runs behind it. */
  bool Upload(Slot slot, const void* pixels, int w, int h) {
    if (!pixels || w <= 0 || h <= 0 || !device_) return false;
    if (!Wait(transfer_fence_) || !Ensure(pictures_[slot], w, h, VK_FORMAT_B8G8R8A8_UNORM)) return false;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * 4;
    if (bytes > staging_size_ && !GrowStaging(bytes)) return false;
    std::memcpy(staging_data_, pixels, static_cast<size_t>(bytes));
    Picture& p = pictures_[slot];
    if (!Begin(transfer_)) return false;
    Move(transfer_, p, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy copy{}; copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; copy.imageExtent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
    vkCmdCopyBufferToImage(transfer_, staging_, p.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    Move(transfer_, p, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT);
    return Submit(transfer_, transfer_fence_);
  }

  /* Reads the whole picture back and waits for it: a one-time check, never per frame. */
  bool Flat(Slot slot) {
    Picture& p = pictures_[slot];
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(p.width) * p.height * 4;
    if (!Has(slot) || !Wait(transfer_fence_) || (bytes > staging_size_ && !GrowStaging(bytes)) || !Begin(transfer_)) return false;
    VkBufferImageCopy copy{}; copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; copy.imageExtent = {static_cast<uint32_t>(p.width), static_cast<uint32_t>(p.height), 1};
    vkCmdCopyImageToBuffer(transfer_, p.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging_, 1, &copy);
    if (!Submit(transfer_, transfer_fence_) || !Wait(transfer_fence_)) return false;
    return MenuFallback::Flat(static_cast<const uint32_t*>(staging_data_), static_cast<size_t>(bytes / 4));
  }

  /* Copies CEF's shared picture. Returns only after the GPU is done with it, because CEF reuses the buffer. */
  bool Import(Slot slot, const DmaBuf& in) {
    const Rect& r = in.visible;
    if (!can_import_ || in.fd < 0 || in.coded_width <= 0 || in.coded_height <= 0 || r.x < 0 || r.y < 0 || r.width <= 0 || r.height <= 0 ||
        r.x + r.width > in.coded_width || r.y + r.height > in.coded_height) return Fail("DMA-BUF import unavailable or invalid");
    if (!Wait(transfer_fence_)) return false;
    pollfd ready{in.fd, POLLIN, 0}; /* the producer's implicit write fence; Vulkan does not wait for it by itself */
    if (poll(&ready, 1, 100) < 0) return Fail("DMA-BUF wait failed");
    const VkFormat format = in.bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    VkSubresourceLayout layout{}; layout.offset = in.offset; layout.rowPitch = in.stride;
    VkImageDrmFormatModifierExplicitCreateInfoEXT modifier{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    modifier.drmFormatModifier = in.modifier == UINT64_C(0x00ffffffffffffff) ? 0 : in.modifier; /* unspecified: CEF asks for linear buffers */
    modifier.drmFormatModifierPlaneCount = 1; modifier.pPlaneLayouts = &layout;
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO}; external.pNext = &modifier; external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageCreateInfo create = ImageInfo(in.coded_width, in.coded_height, format, VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    create.pNext = &external; create.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    VkImage source = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE;
    if (vkCreateImage(device_, &create, nullptr, &source) != VK_SUCCESS) return Fail("DMA-BUF image refused");
    bool ok = false;
    VkMemoryFdPropertiesKHR fd_properties{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    VkMemoryRequirements requirements; vkGetImageMemoryRequirements(device_, source, &requirements);
    const int duplicate = fcntl(in.fd, F_DUPFD_CLOEXEC, 0);
    if (duplicate >= 0 && vkGetMemoryFdPropertiesKHR(device_, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, duplicate, &fd_properties) == VK_SUCCESS) {
      VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO}; dedicated.image = source;
      VkImportMemoryFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR}; import.pNext = &dedicated; import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT; import.fd = duplicate;
      const int type = MemoryType(requirements.memoryTypeBits & fd_properties.memoryTypeBits, 0);
      VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; allocate.pNext = &import; allocate.allocationSize = requirements.size; allocate.memoryTypeIndex = static_cast<uint32_t>(type);
      if (type >= 0 && vkAllocateMemory(device_, &allocate, nullptr, &memory) == VK_SUCCESS) ok = vkBindImageMemory(device_, source, memory, 0) == VK_SUCCESS;
      else close(duplicate); /* a successful import owns the descriptor */
    } else if (duplicate >= 0) close(duplicate);
    if (ok) ok = Ensure(pictures_[slot], r.width, r.height, format) && Begin(transfer_);
    if (ok) {
      Picture& p = pictures_[slot];
      VkImageMemoryBarrier take{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; take.image = source; take.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      take.oldLayout = VK_IMAGE_LAYOUT_GENERAL; take.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; take.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      take.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT; take.dstQueueFamilyIndex = family_;
      vkCmdPipelineBarrier(transfer_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &take);
      Move(transfer_, p, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT);
      VkImageCopy copy{}; copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      copy.srcOffset = {r.x, r.y, 0}; copy.extent = {static_cast<uint32_t>(r.width), static_cast<uint32_t>(r.height), 1};
      vkCmdCopyImage(transfer_, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
      Move(transfer_, p, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT);
      ok = Submit(transfer_, transfer_fence_) && Wait(transfer_fence_);
    }
    vkDestroyImage(device_, source, nullptr);
    if (memory) vkFreeMemory(device_, memory, nullptr);
    return ok ? true : Fail("DMA-BUF copy failed");
  }

  /* Draws `base` over the whole window and, if given, the popup picture at `popup` (window pixels). Takes the window's surface if needed. */
  Result Present(Slot base, const Rect* popup = nullptr) {
    if (!device_ || !Has(base)) return Result::Skipped;
    if (SDL_GetWindowFlags(window_) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) return Result::Skipped;
    int w = 0, h = 0; SDL_GetWindowSizeInPixels(window_, &w, &h);
    if (w <= 0 || h <= 0) return Result::Skipped;
    if (!surface_) {
      if (!SDL_Vulkan_CreateSurface(window_, instance_, nullptr, &surface_)) { surface_ = VK_NULL_HANDLE; Fail(SDL_GetError()); return Result::Failed; }
      VkBool32 supported = VK_FALSE;
      if (vkGetPhysicalDeviceSurfaceSupportKHR(physical_, family_, surface_, &supported) != VK_SUCCESS || !supported) { Fail("GPU cannot present to this window"); return Result::Failed; }
    }
    if ((!swapchain_ || w != width_ || h != height_) && !BuildSwapchain(w, h)) return Result::Failed;
    if (!Wait(present_fence_)) return Result::Failed;
    uint32_t index = 0;
    /* A covered window can stop giving images back: never block the browser loop on it. */
    VkResult result = vkAcquireNextImageKHR(device_, swapchain_, 50000000ull, acquired_, VK_NULL_HANDLE, &index);
    if (result == VK_TIMEOUT || result == VK_NOT_READY) return Result::Skipped;
    if (result == VK_ERROR_OUT_OF_DATE_KHR) { DestroySwapchain(); return Result::Skipped; }
    if (result == VK_ERROR_SURFACE_LOST_KHR) { Release(); return Result::Skipped; }
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) { Fail("swapchain acquire failed"); return Result::Failed; }
    if (!Begin(present_)) return Result::Failed;
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; barrier.image = images_[index]; barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(present_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    const Picture& p = pictures_[base];
    /* A picture within a pixel or two is a rounding artifact, not a resize: stay sharp at fractional scales. */
    Blit(images_[index], p, {0, 0, width_, height_}, Fits(base) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    if (popup && Has(kPopup)) {
      VkImageMemoryBarrier order = barrier; order.oldLayout = order.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; order.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vkCmdPipelineBarrier(present_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &order);
      Blit(images_[index], pictures_[kPopup], *popup, VK_FILTER_NEAREST);
    }
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; barrier.dstAccessMask = 0;
    vkCmdPipelineBarrier(present_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    if (!Submit(present_, present_fence_, acquired_, done_[index])) return Result::Failed;
    VkPresentInfoKHR show{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR}; show.waitSemaphoreCount = 1; show.pWaitSemaphores = &done_[index]; show.swapchainCount = 1; show.pSwapchains = &swapchain_; show.pImageIndices = &index;
    result = vkQueuePresentKHR(queue_, &show);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) { DestroySwapchain(); return Result::Skipped; }
    if (result == VK_ERROR_SURFACE_LOST_KHR) { Release(); return Result::Skipped; }
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) { Fail("presentation failed"); return Result::Failed; }
    return Result::Shown;
  }

  /* Gives the window up. Needed before anything else may create a Vulkan surface for it. */
  void Release() {
    if (!surface_) return;
    DestroySwapchain();
    vkDestroySurfaceKHR(instance_, surface_, nullptr); surface_ = VK_NULL_HANDLE;
  }

  void Shutdown() {
    if (device_) {
      Release(); vkDeviceWaitIdle(device_);
      for (Picture& p : pictures_) Destroy(p);
      if (staging_) vkDestroyBuffer(device_, staging_, nullptr);
      if (staging_memory_) vkFreeMemory(device_, staging_memory_, nullptr);
      vkDestroyFence(device_, transfer_fence_, nullptr); vkDestroyFence(device_, present_fence_, nullptr);
      vkDestroySemaphore(device_, acquired_, nullptr); vkDestroyCommandPool(device_, pool_, nullptr);
      vkDestroyDevice(device_, nullptr); device_ = VK_NULL_HANDLE; staging_ = VK_NULL_HANDLE; staging_memory_ = VK_NULL_HANDLE; staging_size_ = 0;
    }
    if (instance_) { vkDestroyInstance(instance_, nullptr); instance_ = VK_NULL_HANDLE; SDL_Vulkan_UnloadLibrary(); }
  }

 private:
  friend struct MenuPresenterTest;
  struct Picture {
    VkImage image = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE; int width = 0, height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED; VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; VkAccessFlags access = 0;
  };
  static bool Fail(const char* what) { std::fprintf(stderr, "QRAZY menu-graphics: %s\n", what); return false; }

  /* The GPU the compositor and Chromium use by default, which on a PC with two GPUs need not be the fastest one. */
  bool DefaultRenderNode(dev_t& node) const {
    void* display = SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
    auto platform = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    auto query_display = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(eglGetProcAddress("eglQueryDisplayAttribEXT"));
    auto query_device = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(eglGetProcAddress("eglQueryDeviceStringEXT"));
    if (!display || !platform || !query_display || !query_device) return false;
    EGLDisplay egl = platform(EGL_PLATFORM_WAYLAND_KHR, display, nullptr);
    if (egl == EGL_NO_DISPLAY || !eglInitialize(egl, nullptr, nullptr)) return false;
    bool found = false;
    EGLAttrib device = 0;
    if (query_display(egl, EGL_DEVICE_EXT, &device) && device) {
      const char* path = query_device(reinterpret_cast<EGLDeviceEXT>(device), 0x3377 /* EGL_DRM_RENDER_NODE_FILE_EXT */);
      struct stat info{};
      if (path && !stat(path, &info)) { node = info.st_rdev; found = true; }
    }
    eglTerminate(egl);
    return found;
  }

  std::vector<VkExtensionProperties> Extensions(VkPhysicalDevice device) const {
    uint32_t n = 0; vkEnumerateDeviceExtensionProperties(device, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> list(n); vkEnumerateDeviceExtensionProperties(device, nullptr, &n, list.data());
    return list;
  }
  static bool Contains(const std::vector<VkExtensionProperties>& list, const char* name) {
    for (const auto& e : list) if (!std::strcmp(e.extensionName, name)) return true;
    return false;
  }

  bool PickDevice() {
    uint32_t n = 0; vkEnumeratePhysicalDevices(instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> devices(n); vkEnumeratePhysicalDevices(instance_, &n, devices.data());
    dev_t wanted = 0; const bool known = DefaultRenderNode(wanted);
    const char* forced = std::getenv("QRAZY_MENU_GPU"); /* substring of the device name, for checks */
    int best = 0;
    for (VkPhysicalDevice device : devices) {
      const auto list = Extensions(device);
      VkPhysicalDeviceDrmPropertiesEXT drm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
      VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
      if (Contains(list, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) driver.pNext = &drm;
      VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2}; properties.pNext = &driver;
      vkGetPhysicalDeviceProperties2(device, &properties);
      const auto& p = properties.properties;
      if (p.apiVersion < VK_API_VERSION_1_2 || !Contains(list, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;
      if (forced && *forced && !std::strstr(p.deviceName, forced)) continue;
      int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
      if (known && drm.hasRender && makedev(drm.renderMajor, drm.renderMinor) == wanted) score += 10;
      if (score > best) { best = score; physical_ = device; properties_ = p; driver_ = driver; driver_.pNext = nullptr; }
    }
    if (!physical_) return Fail("no Vulkan 1.2 GPU with swapchain support");
    vkGetPhysicalDeviceMemoryProperties(physical_, &memory_);
    uint32_t families = 0; vkGetPhysicalDeviceQueueFamilyProperties(physical_, &families, nullptr);
    std::vector<VkQueueFamilyProperties> queues(families); vkGetPhysicalDeviceQueueFamilyProperties(physical_, &families, queues.data());
    for (uint32_t i = 0; i < families; ++i) if (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family_ = i; return true; }
    return Fail("no graphics queue");
  }

  bool CreateDevice() {
    const auto list = Extensions(physical_);
    std::vector<const char*> wanted = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    const char* import[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                            VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
    can_import_ = true;
    for (const char* name : import) can_import_ = can_import_ && Contains(list, name);
    if (can_import_) wanted.insert(wanted.end(), std::begin(import), std::end(import));
    float priority = 1;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; queue.queueFamilyIndex = family_; queue.queueCount = 1; queue.pQueuePriorities = &priority;
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; info.queueCreateInfoCount = 1; info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = static_cast<uint32_t>(wanted.size()); info.ppEnabledExtensionNames = wanted.data();
    if (vkCreateDevice(physical_, &info, nullptr, &device_) != VK_SUCCESS) return Fail("Vulkan device unavailable");
#define QRAZY_LOAD(n) n = reinterpret_cast<PFN_##n>(vkGetDeviceProcAddr(device_, #n));
    QRAZY_PRESENTER_DEVICE_FUNCS(QRAZY_LOAD)
#undef QRAZY_LOAD
    vkGetDeviceQueue(device_, family_, 0, &queue_);
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pool.queueFamilyIndex = family_;
    if (vkCreateCommandPool(device_, &pool, nullptr, &pool_) != VK_SUCCESS) return Fail("command pool");
    VkCommandBufferAllocateInfo buffers{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; buffers.commandPool = pool_; buffers.commandBufferCount = 1;
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    return (vkAllocateCommandBuffers(device_, &buffers, &transfer_) == VK_SUCCESS && vkAllocateCommandBuffers(device_, &buffers, &present_) == VK_SUCCESS &&
            vkCreateFence(device_, &fence, nullptr, &transfer_fence_) == VK_SUCCESS && vkCreateFence(device_, &fence, nullptr, &present_fence_) == VK_SUCCESS &&
            vkCreateSemaphore(device_, &semaphore, nullptr, &acquired_) == VK_SUCCESS) || Fail("device objects");
  }

  bool BuildSwapchain(int w, int h) {
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &caps) != VK_SUCCESS) return Fail("surface capabilities");
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return Fail("surface cannot be copied to");
    uint32_t n = 0; vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n); vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, &n, modes.data());
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    /* VSync off: never block, the newest picture wins (what a swap interval of 0 did). */
    if (!vsync_) for (VkPresentModeKHR m : {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR})
      if (std::find(modes.begin(), modes.end(), m) != modes.end()) mode = m;
    if (swapchain_) vkDeviceWaitIdle(device_);
    VkSwapchainKHR old = swapchain_;
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR}; info.surface = surface_;
    info.minImageCount = std::max(mode == VK_PRESENT_MODE_MAILBOX_KHR ? 3u : 2u, caps.minImageCount);
    if (caps.maxImageCount) info.minImageCount = std::min(info.minImageCount, caps.maxImageCount);
    info.imageFormat = VK_FORMAT_B8G8R8A8_UNORM; info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h)}; info.imageArrayLayers = 1; info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.preTransform = caps.currentTransform; info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR; info.presentMode = mode; info.clipped = VK_TRUE; info.oldSwapchain = old;
    const VkResult result = vkCreateSwapchainKHR(device_, &info, nullptr, &swapchain_);
    if (old) vkDestroySwapchainKHR(device_, old, nullptr);
    if (result != VK_SUCCESS) { swapchain_ = VK_NULL_HANDLE; return Fail("swapchain creation failed"); }
    width_ = w; height_ = h;
    vkGetSwapchainImagesKHR(device_, swapchain_, &n, nullptr); images_.resize(n); vkGetSwapchainImagesKHR(device_, swapchain_, &n, images_.data());
    for (VkSemaphore s : done_) vkDestroySemaphore(device_, s, nullptr);
    done_.assign(n, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (VkSemaphore& s : done_) if (vkCreateSemaphore(device_, &semaphore, nullptr, &s) != VK_SUCCESS) return Fail("semaphore");
    return true;
  }
  void DestroySwapchain() {
    vkDeviceWaitIdle(device_);
    for (VkSemaphore s : done_) vkDestroySemaphore(device_, s, nullptr);
    done_.clear(); images_.clear();
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
  }

  int MemoryType(uint32_t bits, VkMemoryPropertyFlags wanted) const {
    for (uint32_t i = 0; i < memory_.memoryTypeCount; ++i) if ((bits & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & wanted) == wanted) return static_cast<int>(i);
    return -1;
  }
  static VkImageCreateInfo ImageInfo(int w, int h, VkFormat format, VkImageUsageFlags usage) {
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; info.imageType = VK_IMAGE_TYPE_2D; info.format = format;
    info.extent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1}; info.mipLevels = 1; info.arrayLayers = 1; info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL; info.usage = usage;
    return info;
  }
  void Destroy(Picture& p) {
    if (p.image) vkDestroyImage(device_, p.image, nullptr);
    if (p.memory) vkFreeMemory(device_, p.memory, nullptr);
    p = Picture();
  }
  bool Ensure(Picture& p, int w, int h, VkFormat format) {
    if (p.image && p.width == w && p.height == h && p.format == format) return true;
    vkDeviceWaitIdle(device_); Destroy(p);
    const VkImageCreateInfo info = ImageInfo(w, h, format, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (vkCreateImage(device_, &info, nullptr, &p.image) != VK_SUCCESS) return Fail("picture image");
    VkMemoryRequirements requirements; vkGetImageMemoryRequirements(device_, p.image, &requirements);
    const int type = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; allocate.allocationSize = requirements.size; allocate.memoryTypeIndex = static_cast<uint32_t>(type);
    if (type < 0 || vkAllocateMemory(device_, &allocate, nullptr, &p.memory) != VK_SUCCESS || vkBindImageMemory(device_, p.image, p.memory, 0) != VK_SUCCESS) { Destroy(p); return Fail("picture memory"); }
    p.width = w; p.height = h; p.format = format;
    return true;
  }
  bool GrowStaging(VkDeviceSize bytes) {
    if (staging_) vkDestroyBuffer(device_, staging_, nullptr);
    if (staging_memory_) vkFreeMemory(device_, staging_memory_, nullptr);
    staging_ = VK_NULL_HANDLE; staging_memory_ = VK_NULL_HANDLE; staging_size_ = 0;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; info.size = bytes; info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(device_, &info, nullptr, &staging_) != VK_SUCCESS) return Fail("staging buffer");
    VkMemoryRequirements requirements; vkGetBufferMemoryRequirements(device_, staging_, &requirements);
    const int type = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; allocate.allocationSize = requirements.size; allocate.memoryTypeIndex = static_cast<uint32_t>(type);
    if (type < 0 || vkAllocateMemory(device_, &allocate, nullptr, &staging_memory_) != VK_SUCCESS || vkBindBufferMemory(device_, staging_, staging_memory_, 0) != VK_SUCCESS ||
        vkMapMemory(device_, staging_memory_, 0, VK_WHOLE_SIZE, 0, &staging_data_) != VK_SUCCESS) return Fail("staging memory");
    staging_size_ = bytes;
    return true;
  }
  bool Wait(VkFence fence) { return vkWaitForFences(device_, 1, &fence, VK_TRUE, 2000000000ull) == VK_SUCCESS || Fail("GPU did not finish"); }
  bool Begin(VkCommandBuffer commands) {
    VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return (vkResetCommandBuffer(commands, 0) == VK_SUCCESS && vkBeginCommandBuffer(commands, &info) == VK_SUCCESS) || Fail("command buffer");
  }
  bool Submit(VkCommandBuffer commands, VkFence fence, VkSemaphore wait = VK_NULL_HANDLE, VkSemaphore signal = VK_NULL_HANDLE) {
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO}; info.commandBufferCount = 1; info.pCommandBuffers = &commands;
    if (wait) { info.waitSemaphoreCount = 1; info.pWaitSemaphores = &wait; info.pWaitDstStageMask = &stage; }
    if (signal) { info.signalSemaphoreCount = 1; info.pSignalSemaphores = &signal; }
    return (vkEndCommandBuffer(commands) == VK_SUCCESS && vkResetFences(device_, 1, &fence) == VK_SUCCESS && vkQueueSubmit(queue_, 1, &info, fence) == VK_SUCCESS) || Fail("submit");
  }
  void Move(VkCommandBuffer commands, Picture& p, VkImageLayout layout, VkAccessFlags access) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; barrier.image = p.image; barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.oldLayout = p.layout; barrier.newLayout = layout; barrier.srcAccessMask = p.access; barrier.dstAccessMask = access;
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    p.layout = layout; p.access = access;
  }
  /* Scales the whole picture into `to`, clipped to the window. */
  void Blit(VkImage target, const Picture& p, const Rect& to, VkFilter filter) {
    if (to.width <= 0 || to.height <= 0) return;
    const int x0 = std::max(to.x, 0), y0 = std::max(to.y, 0), x1 = std::min(to.x + to.width, width_), y1 = std::min(to.y + to.height, height_);
    if (x1 <= x0 || y1 <= y0) return;
    auto source = [](int at, int start, int span, int size) { return static_cast<int>((static_cast<int64_t>(at - start) * size + span / 2) / span); };
    VkImageBlit blit{}; blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {source(x0, to.x, to.width, p.width), source(y0, to.y, to.height, p.height), 0};
    blit.srcOffsets[1] = {source(x1, to.x, to.width, p.width), source(y1, to.y, to.height, p.height), 1};
    blit.dstOffsets[0] = {x0, y0, 0}; blit.dstOffsets[1] = {x1, y1, 1};
    vkCmdBlitImage(present_, p.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, filter);
  }

#define QRAZY_DECLARE(n) PFN_##n n = nullptr;
  QRAZY_PRESENTER_FUNCS(QRAZY_DECLARE)
  QRAZY_PRESENTER_DEVICE_FUNCS(QRAZY_DECLARE)
#undef QRAZY_DECLARE
  PFN_vkGetInstanceProcAddr get_ = nullptr;
  SDL_Window* window_ = nullptr;
  bool vsync_ = true, can_import_ = false;
  VkInstance instance_ = VK_NULL_HANDLE; VkPhysicalDevice physical_ = VK_NULL_HANDLE; VkDevice device_ = VK_NULL_HANDLE; VkQueue queue_ = VK_NULL_HANDLE;
  uint32_t family_ = 0;
  VkPhysicalDeviceProperties properties_{}; VkPhysicalDeviceDriverProperties driver_{}; VkPhysicalDeviceMemoryProperties memory_{};
  VkSurfaceKHR surface_ = VK_NULL_HANDLE; VkSwapchainKHR swapchain_ = VK_NULL_HANDLE; int width_ = 0, height_ = 0;
  std::vector<VkImage> images_; std::vector<VkSemaphore> done_;
  VkCommandPool pool_ = VK_NULL_HANDLE; VkCommandBuffer transfer_ = VK_NULL_HANDLE, present_ = VK_NULL_HANDLE;
  VkFence transfer_fence_ = VK_NULL_HANDLE, present_fence_ = VK_NULL_HANDLE; VkSemaphore acquired_ = VK_NULL_HANDLE;
  VkBuffer staging_ = VK_NULL_HANDLE; VkDeviceMemory staging_memory_ = VK_NULL_HANDLE; void* staging_data_ = nullptr; VkDeviceSize staging_size_ = 0;
  Picture pictures_[kSlots];
};
