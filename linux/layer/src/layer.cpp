// SPDX-License-Identifier: GPL-3.0-or-later
// NRLive frame generation as a Vulkan layer (Linux / Proton: DXVK and vkd3d-proton
// present through native Vulkan, so every game reaches vkQueuePresentKHR here).
//
// Phase 1: OpenFG 2X on the final image. At each present of a single swapchain the
// layer acquires a second image of the same swapchain and records, after the game's
// semaphores: motion from the game's frame (guides.cpp, FidelityFX Optical Flow),
// then OpenFG's frame between the previous real frame and this one, written into the
// acquired image (NRLIVE_FG_MARK=1 puts a magenta square on it). The generated
// frame is presented before the real one, so the display gets two presents per game
// frame (FIFO: each held for a refresh).
//
// OpenFG (our runtime, built into the library) needs the extensions and features of
// its kernels on the game's device (OfgPrepareVkDeviceChain at vkCreateDevice), its
// kernels in openfg/ beside the library and the weights of the user's own
// nvngx_dlssg.dll (NRLIVE_FG_DLSSG=<path>). Anything missing or failing: the frame is
// presented as the game gave it, with the reason in the log.
//
// Off (NRLIVE_FG unset or not "1" at vkCreateDevice) the device gets the next
// layer's functions straight from vkGetDeviceProcAddr: nothing is intercepted.

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include "guides.h"
#include "openfg_api.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#define NRL_EXPORT extern "C"   // exported by layer.def (vk_layer.h declares it without dllexport)
#else
#define NRL_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint64_t kAcquireTimeoutNs = 50'000'000;   // no free image in 50 ms: present only the real frame
constexpr uint64_t kFenceTimeoutNs = 1'000'000'000;

void* dispatchKey(const void* handle) { return *static_cast<void* const*>(handle); }

bool envIs(const char* name, const char* value) {
  const char* v = std::getenv(name);
  return v && std::strcmp(v, value) == 0;
}

std::mutex g_logMutex;
FILE* g_logFile = nullptr;

void logf(const char* fmt, ...) {
  std::lock_guard<std::mutex> lock(g_logMutex);
  if (!g_logFile) {
    const char* path = std::getenv("NRLIVE_FG_LOG");
    if (path && *path) g_logFile = std::fopen(path, "a");
    if (!g_logFile) g_logFile = stderr;
  }
  std::fputs("[NRLive FG] ", g_logFile);
  va_list args;
  va_start(args, fmt);
  std::vfprintf(g_logFile, fmt, args);
  va_end(args);
  std::fputc('\n', g_logFile);
  std::fflush(g_logFile);
}

void ofgLog(int level, const char* message) { logf("OpenFG%s: %s", level == 2 ? " error" : "", message); }

struct InstanceData {
  VkInstance instance = VK_NULL_HANDLE;
  uint32_t apiVersion = VK_API_VERSION_1_0;
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkDestroyInstance DestroyInstance = nullptr;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
  PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties = nullptr;
  PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR GetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
};

// One per frame in flight: the generated frame's command buffer and its semaphores.
struct Slot {
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkSemaphore acquired = VK_NULL_HANDLE;       // the generated frame's image is ours
  VkSemaphore insertedReady = VK_NULL_HANDLE;  // present of the generated frame waits on it
  VkSemaphore realReady = VK_NULL_HANDLE;      // present of the game's image waits on it
  bool submitted = false;
};

struct Swapchain {
  VkSwapchainKHR handle = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  VkExtent2D extent{};
  std::vector<VkImage> images;
  std::vector<VkImageView> views;   // sampled views the guides read the game's frame through
  bool generate = false;            // usage and size fit: OpenFG is (being) made for it

  // made on a thread of its own (pipelines and weights take seconds): 0 building, 1 ready, -1 off
  std::atomic<int> state{0};
  std::thread builder;
  nrl::Guides guides;
  OfgContext* ofg = nullptr;
  uint64_t frame = 0;

  uint32_t family = UINT32_MAX;
  VkCommandPool pool = VK_NULL_HANDLE;
  std::vector<Slot> slots;
  uint32_t next = 0;

  VkImage marker = VK_NULL_HANDLE;
  VkDeviceMemory markerMemory = VK_NULL_HANDLE;
  bool markerReady = false;

  uint64_t presents = 0;
  uint64_t inserted = 0;
  uint64_t skipped = 0;
};

#define NRL_DEVICE_FUNCTIONS(X) \
  X(GetDeviceProcAddr) X(DestroyDevice) X(GetDeviceQueue) X(GetDeviceQueue2) \
  X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) \
  X(AcquireNextImageKHR) X(QueuePresentKHR) X(QueueSubmit) \
  X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) \
  X(ResetCommandBuffer) X(BeginCommandBuffer) X(EndCommandBuffer) \
  X(CmdPipelineBarrier) X(CmdCopyImage) X(CmdBlitImage) X(CmdClearColorImage) \
  X(CreateSemaphore) X(DestroySemaphore) X(CreateFence) X(DestroyFence) \
  X(WaitForFences) X(ResetFences) X(CreateImage) X(DestroyImage) \
  X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) \
  X(CreateImageView) X(DestroyImageView)

struct DeviceData {
  VkDevice device = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  InstanceData* instance = nullptr;
  PFN_vkSetDeviceLoaderData setLoaderData = nullptr;
  bool active = false;
  bool mark = false;
  std::wstring dlssg;   // NRLIVE_FG_DLSSG: the user's nvngx_dlssg.dll
  std::vector<VkQueueFamilyProperties> families;
  std::unordered_map<VkQueue, uint32_t> queueFamily;
  std::unordered_map<VkSwapchainKHR, std::unique_ptr<Swapchain>> swapchains;

#define NRL_MEMBER(name) PFN_vk##name name = nullptr;
  NRL_DEVICE_FUNCTIONS(NRL_MEMBER)
#undef NRL_MEMBER
};

std::mutex g_mutex;
std::unordered_map<void*, std::unique_ptr<InstanceData>> g_instances;
std::unordered_map<void*, std::unique_ptr<DeviceData>> g_devices;

InstanceData* instanceOf(const void* handle) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_instances.find(dispatchKey(handle));
  return it == g_instances.end() ? nullptr : it->second.get();
}

DeviceData* deviceOf(const void* handle) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_devices.find(dispatchKey(handle));
  return it == g_devices.end() ? nullptr : it->second.get();
}

// the swapchain formats OpenFG takes (8-bit, HDR10 / 10-bit SDR, scRGB)
bool formatOk(VkFormat f) {
  switch (f) {
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_R16G16B16A16_SFLOAT:
      return true;
    default:
      return false;
  }
}

// ---------------------------------------------------------------------------
// Per-swapchain resources

void destroySlots(DeviceData* d, Swapchain* sc) {
  for (Slot& s : sc->slots) {
    if (s.submitted) d->WaitForFences(d->device, 1, &s.fence, VK_TRUE, kFenceTimeoutNs);
    d->DestroyFence(d->device, s.fence, nullptr);
    d->DestroySemaphore(d->device, s.acquired, nullptr);
    d->DestroySemaphore(d->device, s.insertedReady, nullptr);
    d->DestroySemaphore(d->device, s.realReady, nullptr);
  }
  sc->slots.clear();
  if (sc->pool) d->DestroyCommandPool(d->device, sc->pool, nullptr);
  sc->pool = VK_NULL_HANDLE;
  sc->family = UINT32_MAX;
}

// before the swapchain goes: the builder done, our command buffers done, then what read its images
void releaseGenerator(DeviceData* d, Swapchain* sc) {
  if (sc->builder.joinable()) sc->builder.join();
  for (Slot& s : sc->slots)
    if (s.submitted) d->WaitForFences(d->device, 1, &s.fence, VK_TRUE, kFenceTimeoutNs);
  if (sc->ofg) OfgDestroyNow(sc->ofg);
  sc->ofg = nullptr;
  sc->guides.destroy();
  for (VkImageView v : sc->views) d->DestroyImageView(d->device, v, nullptr);
  sc->views.clear();
}

void destroySwapchainData(DeviceData* d, Swapchain* sc) {
  releaseGenerator(d, sc);
  destroySlots(d, sc);
  if (sc->marker) d->DestroyImage(d->device, sc->marker, nullptr);
  if (sc->markerMemory) d->FreeMemory(d->device, sc->markerMemory, nullptr);
  sc->marker = VK_NULL_HANDLE;
  sc->markerMemory = VK_NULL_HANDLE;
  logf("swapchain %ux%u closed: %llu presents, %llu frames generated, %llu skipped",
       sc->extent.width, sc->extent.height, (unsigned long long)sc->presents,
       (unsigned long long)sc->inserted, (unsigned long long)sc->skipped);
}

bool createSlots(DeviceData* d, Swapchain* sc, uint32_t family) {
  destroySlots(d, sc);
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = family;
  if (d->CreateCommandPool(d->device, &pci, nullptr, &sc->pool) != VK_SUCCESS) return false;
  sc->family = family;

  // More slots than images: a slot's semaphores come back only after the
  // presents that waited on them are long done.
  const uint32_t count = static_cast<uint32_t>(sc->images.size()) + 2;
  sc->slots.resize(count);
  sc->next = 0;
  for (Slot& s : sc->slots) {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = sc->pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (d->AllocateCommandBuffers(d->device, &ai, &s.cmd) != VK_SUCCESS) return false;
    // command buffers made by a layer need the loader's dispatch pointer
    if (d->setLoaderData) d->setLoaderData(d->device, s.cmd);
    else *reinterpret_cast<void**>(s.cmd) = dispatchKey(d->device);

    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (d->CreateFence(d->device, &fci, nullptr, &s.fence) != VK_SUCCESS ||
        d->CreateSemaphore(d->device, &sci, nullptr, &s.acquired) != VK_SUCCESS ||
        d->CreateSemaphore(d->device, &sci, nullptr, &s.insertedReady) != VK_SUCCESS ||
        d->CreateSemaphore(d->device, &sci, nullptr, &s.realReady) != VK_SUCCESS)
      return false;
  }
  return true;
}

bool createMarker(DeviceData* d, Swapchain* sc) {
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = VK_FORMAT_R8G8B8A8_UNORM;
  ici.extent = {8, 8, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  if (d->CreateImage(d->device, &ici, nullptr, &sc->marker) != VK_SUCCESS) return false;

  VkMemoryRequirements req{};
  d->GetImageMemoryRequirements(d->device, sc->marker, &req);
  VkPhysicalDeviceMemoryProperties mp{};
  d->instance->GetPhysicalDeviceMemoryProperties(d->physical, &mp);
  uint32_t type = UINT32_MAX;
  for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; ++i)
    if ((req.memoryTypeBits & (1u << i)) &&
        (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      type = i;
  for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; ++i)
    if (req.memoryTypeBits & (1u << i)) type = i;
  if (type == UINT32_MAX) return false;

  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = type;
  return d->AllocateMemory(d->device, &mai, nullptr, &sc->markerMemory) == VK_SUCCESS &&
         d->BindImageMemory(d->device, sc->marker, sc->markerMemory, 0) == VK_SUCCESS;
}

// The guides and the OpenFG context of a swapchain, on the builder thread.
void buildGenerator(DeviceData* d, Swapchain* sc) {
  const char* why = nullptr;
  for (VkImage image : sc->images) {
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = sc->format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (d->CreateImageView(d->device, &vci, nullptr, &view) != VK_SUCCESS) {
      why = "image views of the swapchain failed";
      break;
    }
    sc->views.push_back(view);
  }

  nrl::GuidesDevice gd;
  gd.instance = d->instance->instance;
  gd.physical = d->physical;
  gd.device = d->device;
  gd.gipa = d->instance->gipa;
  gd.gdpa = d->GetDeviceProcAddr;
  if (!why && !sc->guides.create(gd, sc->extent.width, sc->extent.height, sc->views,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
    why = sc->guides.status();

  std::string error;
  if (!why) {
    OfgCreateInfo ci{};
    ci.size = sizeof(ci);
    ci.width = sc->extent.width;
    ci.height = sc->extent.height;
    ci.format = static_cast<uint32_t>(sc->format);
    ci.dlssg_dll = d->dlssg.c_str();
    ci.log = ofgLog;
    ci.preset = OFG_PRESET_C;
    // HDR10 swapchains are worked on in the SDR-like space, as OptiScaler does
    ci.color_space = sc->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
                     sc->colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT;
    OfgVkDevice vk{sizeof(vk), d->physical, d->device, reinterpret_cast<void*>(d->GetDeviceProcAddr),
                   reinterpret_cast<void*>(d->instance->gipa), d->instance->instance};
    if (OfgCreateVk(&ci, &vk, &sc->ofg) != OFG_OK) {
      error = OfgGetLastError(nullptr);
      why = error.c_str();
      sc->ofg = nullptr;
    }
  }
  if (why) logf("swapchain %ux%u: no frame generation, %s", sc->extent.width, sc->extent.height, why);
  else logf("swapchain %ux%u: OpenFG ready, frame generation on", sc->extent.width, sc->extent.height);
  sc->state = why ? -1 : 1;
}

// ---------------------------------------------------------------------------
// The generated frame

void imageBarrier(DeviceData* d, VkCommandBuffer cmd, VkImage image,
                  VkImageLayout from, VkImageLayout to,
                  VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                  VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = srcAccess;
  b.dstAccessMask = dstAccess;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  d->CmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void recordMarker(DeviceData* d, Swapchain* sc, VkCommandBuffer cmd, VkImage inserted) {
  const VkPipelineStageFlags T = VK_PIPELINE_STAGE_TRANSFER_BIT;
  if (!sc->markerReady) {
    imageBarrier(d, cmd, sc->marker, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, T);
    const VkClearColorValue magenta{{1.0f, 0.0f, 1.0f, 1.0f}};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    d->CmdClearColorImage(cmd, sc->marker, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &magenta, 1, &range);
    imageBarrier(d, cmd, sc->marker, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, T, T);
  }
  imageBarrier(d, cmd, inserted, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, T);
  const int32_t side = static_cast<int32_t>(std::max(16u, sc->extent.height / 8));
  const int32_t x = static_cast<int32_t>(sc->extent.width / 32);
  const int32_t y = static_cast<int32_t>(sc->extent.height / 32);
  VkImageBlit blit{};
  blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.srcOffsets[1] = {8, 8, 1};
  blit.dstSubresource = blit.srcSubresource;
  blit.dstOffsets[0] = {x, y, 0};
  blit.dstOffsets[1] = {std::min(x + side, static_cast<int32_t>(sc->extent.width)),
                        std::min(y + side, static_cast<int32_t>(sc->extent.height)), 1};
  d->CmdBlitImage(cmd, sc->marker, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  inserted, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
}

// Guides from the game's frame, OpenFG's inputs and its frame between the previous real one and this one into the
// acquired image. The game's image goes PRESENT_SRC -> SHADER_READ_ONLY (the guides sample it, OpenFG copies from it
// and puts it back) -> PRESENT_SRC; the acquired one UNDEFINED -> TRANSFER_DST (OpenFG writes it) -> PRESENT_SRC.
bool recordGenerate(DeviceData* d, Swapchain* sc, VkCommandBuffer cmd, uint32_t realIndex, VkImage inserted) {
  const VkImage real = sc->images[realIndex];
  const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  imageBarrier(d, cmd, real, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               0, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT, all, all);
  imageBarrier(d, cmd, inserted, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               0, VK_ACCESS_TRANSFER_WRITE_BIT, all, all);

  const bool valid = sc->guides.record(cmd, realIndex);
  const uint32_t w = sc->extent.width, h = sc->extent.height;
  OfgVkImage depth{(uint64_t)(sc->guides.depth()), VK_FORMAT_R32_SFLOAT, w, h};
  OfgVkImage motion{(uint64_t)(sc->guides.motion()), VK_FORMAT_R16G16_SFLOAT, w, h};
  OfgVkImage back{(uint64_t)(real), static_cast<uint32_t>(sc->format), w, h};
  OfgVkImage out{(uint64_t)(inserted), static_cast<uint32_t>(sc->format), w, h};

  // motion in pixels at output size; no camera (identity), flat depth; without flow yet, no history
  OfgFrameInputs fi{};
  fi.size = sizeof(fi);
  fi.depth = {&depth, VK_IMAGE_LAYOUT_GENERAL};
  fi.motion_vectors = {&motion, VK_IMAGE_LAYOUT_GENERAL};
  fi.mv_scale[0] = 1.0f / static_cast<float>(w);
  fi.mv_scale[1] = 1.0f / static_cast<float>(h);
  fi.reset = valid ? 0 : 1;
  const uint32_t slot = static_cast<uint32_t>(sc->frame++ % OFG_SLOTS);

  OfgGenerateDesc gd{};
  gd.size = sizeof(gd);
  gd.backbuffer = {&back, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  gd.outputs[0] = {&out, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL};
  gd.count = 1;
  uint32_t interpolated = 0;
  OfgResult r = OfgRecordFrameInputs(sc->ofg, cmd, slot, &fi);
  if (r == OFG_OK) r = OfgRecordGenerate(sc->ofg, cmd, slot, &gd, &interpolated);
  if (r != OFG_OK) {
    logf("OpenFG recording failed (%d): %s; frame generation off", static_cast<int>(r), OfgGetLastError(sc->ofg));
    return false;
  }
  if (sc->marker) recordMarker(d, sc, cmd, inserted);

  imageBarrier(d, cmd, real, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               0, 0, all, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  imageBarrier(d, cmd, inserted, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               VK_ACCESS_MEMORY_WRITE_BIT, 0, all, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  return true;
}

void recordCopy(DeviceData* d, Swapchain* sc, VkCommandBuffer cmd, VkImage real, VkImage inserted) {
  const VkPipelineStageFlags T = VK_PIPELINE_STAGE_TRANSFER_BIT;
  imageBarrier(d, cmd, real, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               0, VK_ACCESS_TRANSFER_READ_BIT, T, T);
  imageBarrier(d, cmd, inserted, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               0, VK_ACCESS_TRANSFER_WRITE_BIT, T, T);
  VkImageCopy region{};
  region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.dstSubresource = region.srcSubresource;
  region.extent = {sc->extent.width, sc->extent.height, 1};
  d->CmdCopyImage(cmd, real, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, inserted, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                  &region);
  imageBarrier(d, cmd, real, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               0, 0, T, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  imageBarrier(d, cmd, inserted, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               VK_ACCESS_TRANSFER_WRITE_BIT, 0, T, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
}

VkResult worse(VkResult a, VkResult b) {
  if (a < 0) return a;
  if (b < 0) return b;
  return a != VK_SUCCESS ? a : b;
}

// false: nothing was done, the caller presents the frame as given
bool presentWithFrame(DeviceData* d, Swapchain* sc, VkQueue queue, uint32_t family,
                      const VkPresentInfoKHR* info, VkResult* result) {
  if (sc->family != family && !createSlots(d, sc, family)) {
    logf("command pool / sync objects for queue family %u failed: frame generation off", family);
    destroySlots(d, sc);
    sc->generate = false;
    return false;
  }

  Slot& s = sc->slots[sc->next];
  if (s.submitted && d->WaitForFences(d->device, 1, &s.fence, VK_TRUE, kFenceTimeoutNs) != VK_SUCCESS)
    return false;
  s.submitted = false;

  uint32_t index = 0;
  const VkResult acquire = d->AcquireNextImageKHR(d->device, sc->handle, kAcquireTimeoutNs,
                                                  s.acquired, VK_NULL_HANDLE, &index);
  if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR) return false;

  // From here the acquired image has to be presented (and its semaphore waited on).
  const uint32_t realIndex = info->pImageIndices[0];
  d->ResetFences(d->device, 1, &s.fence);
  d->ResetCommandBuffer(s.cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  d->BeginCommandBuffer(s.cmd, &bi);
  const bool recorded = recordGenerate(d, sc, s.cmd, realIndex, sc->images[index]);
  if (!recorded) {
    // OpenFG refused the recording: the acquired image (it has to be presented) gets a copy of the real frame,
    // and frame generation stops
    d->ResetCommandBuffer(s.cmd, 0);
    d->BeginCommandBuffer(s.cmd, &bi);
    recordCopy(d, sc, s.cmd, sc->images[realIndex], sc->images[index]);
    sc->generate = false;
  }
  d->EndCommandBuffer(s.cmd);

  std::vector<VkSemaphore> waits(info->pWaitSemaphores, info->pWaitSemaphores + info->waitSemaphoreCount);
  waits.push_back(s.acquired);
  std::vector<VkPipelineStageFlags> stages(waits.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  const VkSemaphore signals[2] = {s.insertedReady, s.realReady};
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = static_cast<uint32_t>(waits.size());
  si.pWaitSemaphores = waits.data();
  si.pWaitDstStageMask = stages.data();
  si.commandBufferCount = 1;
  si.pCommandBuffers = &s.cmd;
  si.signalSemaphoreCount = 2;
  si.pSignalSemaphores = signals;
  const VkResult submit = d->QueueSubmit(queue, 1, &si, s.fence);
  if (submit != VK_SUCCESS) {
    *result = submit;   // device lost / out of memory: the game hears it from the present
    return true;
  }
  s.submitted = true;
  sc->markerReady = sc->marker != VK_NULL_HANDLE && recorded;
  sc->next = (sc->next + 1) % static_cast<uint32_t>(sc->slots.size());

  VkPresentInfoKHR inserted{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
  inserted.waitSemaphoreCount = 1;
  inserted.pWaitSemaphores = &s.insertedReady;
  inserted.swapchainCount = 1;
  inserted.pSwapchains = &sc->handle;
  inserted.pImageIndices = &index;
  const VkResult first = d->QueuePresentKHR(queue, &inserted);

  VkPresentInfoKHR real = *info;
  real.waitSemaphoreCount = 1;
  real.pWaitSemaphores = &s.realReady;
  const VkResult second = d->QueuePresentKHR(queue, &real);

  if (recorded) ++sc->inserted;
  *result = worse(second, worse(first, acquire));
  return true;
}

// ---------------------------------------------------------------------------
// Device hooks

VKAPI_ATTR void VKAPI_CALL nrlGetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue) {
  DeviceData* d = deviceOf(device);
  d->GetDeviceQueue(device, family, index, queue);
  if (*queue) {
    std::lock_guard<std::mutex> lock(g_mutex);
    d->queueFamily[*queue] = family;
  }
}

VKAPI_ATTR void VKAPI_CALL nrlGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* queue) {
  DeviceData* d = deviceOf(device);
  d->GetDeviceQueue2(device, info, queue);
  if (*queue) {
    std::lock_guard<std::mutex> lock(g_mutex);
    d->queueFamily[*queue] = info->queueFamilyIndex;
  }
}

VKAPI_ATTR VkResult VKAPI_CALL nrlCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* info,
                                                     const VkAllocationCallbacks* allocator, VkSwapchainKHR* swapchain) {
  DeviceData* d = deviceOf(device);
  VkSwapchainCreateInfoKHR ci = *info;
  const char* why = nullptr;
  char size[96];

  VkSurfaceCapabilitiesKHR caps{};
  const VkImageUsageFlags usage =
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  const VkExtent2D e = info->imageExtent;
  if (!d->instance->GetPhysicalDeviceSurfaceCapabilitiesKHR ||
      d->instance->GetPhysicalDeviceSurfaceCapabilitiesKHR(d->physical, info->surface, &caps) != VK_SUCCESS)
    why = "surface capabilities unavailable";
  else if ((caps.supportedUsageFlags & usage) != usage)
    why = "the surface does not allow transfer + sampled usage";
  else if (info->imageArrayLayers != 1)
    why = "layered swapchain";
  else if (!formatOk(info->imageFormat))
    why = "a swapchain format OpenFG does not take";
  else if (e.width < 1026 || e.width > 4096 || e.height > 2880) {
    std::snprintf(size, sizeof(size), "OpenFG takes 1026 to 4096 wide and up to 2880 lines, not %ux%u", e.width,
                  e.height);
    why = size;
  }

  if (!why) {
    ci.imageUsage |= usage;
    // one image more: the game holds one while the layer acquires the generated one
    if (!caps.maxImageCount || ci.minImageCount < caps.maxImageCount) ++ci.minImageCount;
  }

  VkResult r = d->CreateSwapchainKHR(device, &ci, allocator, swapchain);
  if (r != VK_SUCCESS && !why) {
    why = "the swapchain with transfer + sampled usage failed";
    r = d->CreateSwapchainKHR(device, info, allocator, swapchain);
  }
  if (r != VK_SUCCESS) return r;

  auto sc = std::make_unique<Swapchain>();
  sc->handle = *swapchain;
  sc->format = info->imageFormat;
  sc->colorSpace = info->imageColorSpace;
  sc->extent = info->imageExtent;
  sc->generate = !why;
  uint32_t count = 0;
  d->GetSwapchainImagesKHR(device, *swapchain, &count, nullptr);
  sc->images.resize(count);
  d->GetSwapchainImagesKHR(device, *swapchain, &count, sc->images.data());

  if (sc->generate && d->mark) {
    VkFormatProperties dst{}, src{};
    d->instance->GetPhysicalDeviceFormatProperties(d->physical, sc->format, &dst);
    d->instance->GetPhysicalDeviceFormatProperties(d->physical, VK_FORMAT_R8G8B8A8_UNORM, &src);
    if ((dst.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) &&
        (src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) && !createMarker(d, sc.get())) {
      if (sc->marker) d->DestroyImage(device, sc->marker, nullptr);
      if (sc->markerMemory) d->FreeMemory(device, sc->markerMemory, nullptr);
      sc->marker = VK_NULL_HANDLE;
      sc->markerMemory = VK_NULL_HANDLE;
    }
  }

  logf("swapchain %ux%u format %d, %u images (asked %u), present mode %d: %s%s", info->imageExtent.width,
       info->imageExtent.height, static_cast<int>(info->imageFormat), count, info->minImageCount,
       static_cast<int>(info->presentMode), why ? "passthrough, " : "frame generation, building OpenFG",
       why ? why : (sc->marker ? " (marker)" : ""));

  Swapchain* p = sc.get();
  if (p->generate) p->builder = std::thread(buildGenerator, d, p);
  else p->state = -1;
  std::lock_guard<std::mutex> lock(g_mutex);
  d->swapchains[*swapchain] = std::move(sc);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL nrlDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                  const VkAllocationCallbacks* allocator) {
  DeviceData* d = deviceOf(device);
  std::unique_ptr<Swapchain> sc;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = d->swapchains.find(swapchain);
    if (it != d->swapchains.end()) {
      sc = std::move(it->second);
      d->swapchains.erase(it);
    }
  }
  if (sc) releaseGenerator(d, sc.get());
  d->DestroySwapchainKHR(device, swapchain, allocator);
  if (sc) destroySwapchainData(d, sc.get());
}

VKAPI_ATTR VkResult VKAPI_CALL nrlQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info) {
  DeviceData* d = deviceOf(queue);
  Swapchain* sc = nullptr;
  uint32_t family = UINT32_MAX;
  if (info->swapchainCount == 1) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = d->swapchains.find(info->pSwapchains[0]);
    if (it != d->swapchains.end()) sc = it->second.get();
    auto q = d->queueFamily.find(queue);
    if (q != d->queueFamily.end()) family = q->second;
  }
  if (!sc) return d->QueuePresentKHR(queue, info);

  ++sc->presents;
  if (sc->state != 0 && sc->builder.joinable()) sc->builder.join();   // built (or failed): the thread is done
  // OpenFG records compute and transfer work: a queue of a family that takes compute
  VkResult result = VK_SUCCESS;
  if (!sc->generate || sc->state != 1 || family >= d->families.size() ||
      !(d->families[family].queueFlags & VK_QUEUE_COMPUTE_BIT) ||
      !presentWithFrame(d, sc, queue, family, info, &result)) {
    if (sc->generate && sc->state == 1) ++sc->skipped;
    result = d->QueuePresentKHR(queue, info);
  }
  if (sc->presents % 1000 == 0) {
    OfgInfo oi{};
    oi.size = sizeof(oi);
    if (sc->ofg) OfgGetInfo(sc->ofg, &oi);
    logf("%llu presents, %llu frames generated (%u interpolated), %llu skipped; GPU %.3f ms real + %.3f ms generated",
         (unsigned long long)sc->presents, (unsigned long long)sc->inserted, oi.interpolated,
         (unsigned long long)sc->skipped, oi.gpu_ms_real, oi.gpu_ms_generated);
  }
  return result;
}

VKAPI_ATTR void VKAPI_CALL nrlDestroyDevice(VkDevice device, const VkAllocationCallbacks* allocator) {
  std::unique_ptr<DeviceData> d;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(dispatchKey(device));
    if (it == g_devices.end()) return;
    d = std::move(it->second);
    g_devices.erase(it);
  }
  for (auto& [handle, sc] : d->swapchains) destroySwapchainData(d.get(), sc.get());
  d->DestroyDevice(device, allocator);
}

PFN_vkVoidFunction deviceHook(const char* name, bool active) {
  if (!std::strcmp(name, "vkDestroyDevice")) return reinterpret_cast<PFN_vkVoidFunction>(nrlDestroyDevice);
  if (!active) return nullptr;
#define NRL_HOOK(fn) \
  if (!std::strcmp(name, "vk" #fn)) return reinterpret_cast<PFN_vkVoidFunction>(nrl##fn);
  NRL_HOOK(GetDeviceQueue)
  NRL_HOOK(GetDeviceQueue2)
  NRL_HOOK(CreateSwapchainKHR)
  NRL_HOOK(DestroySwapchainKHR)
  NRL_HOOK(QueuePresentKHR)
#undef NRL_HOOK
  return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nrlGetDeviceProcAddr(VkDevice device, const char* name);

// NRLIVE_FG_DLSSG as a wide path (empty: unset or not a file)
std::wstring dlssgPath() {
  const char* p = std::getenv("NRLIVE_FG_DLSSG");
  if (!p || !*p) return {};
  std::error_code ec;
  const std::filesystem::path path(reinterpret_cast<const char8_t*>(p));
  return std::filesystem::is_regular_file(path, ec) ? path.wstring() : std::wstring();
}

VKAPI_ATTR VkResult VKAPI_CALL nrlCreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info,
                                               const VkAllocationCallbacks* allocator, VkDevice* device) {
  auto* link = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(info->pNext));
  while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
    link = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(link->pNext));
  if (!link) return VK_ERROR_INITIALIZATION_FAILED;
  auto* callback = static_cast<const VkLayerDeviceCreateInfo*>(info->pNext);
  while (callback && !(callback->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                       callback->function == VK_LOADER_DATA_CALLBACK))
    callback = static_cast<const VkLayerDeviceCreateInfo*>(callback->pNext);

  const PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  const PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  VkLayerDeviceLink* const below = link->u.pLayerInfo->pNext;
  link->u.pLayerInfo = below;

  InstanceData* inst = instanceOf(physical);
  auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(inst ? inst->instance : VK_NULL_HANDLE, "vkCreateDevice"));
  if (!inst || !create) return VK_ERROR_INITIALIZATION_FAILED;

  bool active = envIs("NRLIVE_FG", "1");
  const std::wstring dlssg = active ? dlssgPath() : std::wstring();
  if (active && dlssg.empty()) {
    logf("NRLIVE_FG_DLSSG is not set to the path of an nvngx_dlssg.dll: frame generation off");
    active = false;
  }

  // the extensions and features of OpenFG's kernels, added to the game's (put back after the create)
  VkDeviceCreateInfo prepared{};
  void* setup = nullptr;
  if (active) {
    OfgVkDevice vk{sizeof(vk), physical, nullptr, nullptr, reinterpret_cast<void*>(gipa), inst->instance};
    if (OfgPrepareVkDeviceChain(&vk, inst->apiVersion, info, &prepared, &setup) != OFG_OK) {
      logf("OpenFG cannot run on this device (%s): frame generation off", OfgGetLastError(nullptr));
      active = false;
    }
  }
  VkResult r = create(physical, active ? &prepared : info, allocator, device);
  if (active) {
    OfgFinishVkDevice(setup, r == VK_SUCCESS ? *device : nullptr);
    if (r == VK_SUCCESS) {
      logf("OpenFG's device additions: %s", OfgGetLastError(nullptr));
    } else {
      logf("the device with OpenFG's additions failed (%d): made as the game asked, frame generation off",
           static_cast<int>(r));
      active = false;
      link->u.pLayerInfo = below;   // the layers below took their link off the chain
      r = create(physical, info, allocator, device);
    }
  }
  if (r != VK_SUCCESS) return r;

  auto d = std::make_unique<DeviceData>();
  d->device = *device;
  d->physical = physical;
  d->instance = inst;
  d->setLoaderData = callback ? callback->u.pfnSetDeviceLoaderData : nullptr;
  d->active = active;
  d->mark = envIs("NRLIVE_FG_MARK", "1");
  d->dlssg = dlssg;
#define NRL_LOAD(name) d->name = reinterpret_cast<PFN_vk##name>(gdpa(*device, "vk" #name));
  NRL_DEVICE_FUNCTIONS(NRL_LOAD)
#undef NRL_LOAD
  d->GetDeviceProcAddr = gdpa;

  uint32_t families = 0;
  inst->GetPhysicalDeviceQueueFamilyProperties(physical, &families, nullptr);
  d->families.resize(families);
  inst->GetPhysicalDeviceQueueFamilyProperties(physical, &families, d->families.data());

  // swapchain functions only exist with VK_KHR_swapchain on; without them nothing to do
  if (d->active && (!d->CreateSwapchainKHR || !d->QueuePresentKHR || !d->AcquireNextImageKHR)) d->active = false;
  logf("device created, frame generation %s", d->active ? "on" : "off");

  std::lock_guard<std::mutex> lock(g_mutex);
  g_devices[dispatchKey(*device)] = std::move(d);
  return VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nrlGetDeviceProcAddr(VkDevice device, const char* name) {
  if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(nrlGetDeviceProcAddr);
  DeviceData* d = deviceOf(device);
  if (!d) return nullptr;
  if (PFN_vkVoidFunction hook = deviceHook(name, d->active)) return hook;
  return d->GetDeviceProcAddr(device, name);
}

// ---------------------------------------------------------------------------
// Instance hooks

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nrlGetInstanceProcAddr(VkInstance instance, const char* name);

VKAPI_ATTR VkResult VKAPI_CALL nrlCreateInstance(const VkInstanceCreateInfo* info,
                                                 const VkAllocationCallbacks* allocator, VkInstance* instance) {
  auto* link = static_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(info->pNext));
  while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
    link = static_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(link->pNext));
  if (!link) return VK_ERROR_INITIALIZATION_FAILED;

  const PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  VkLayerInstanceLink* const below = link->u.pLayerInfo->pNext;
  link->u.pLayerInfo = below;
  auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
  if (!create) return VK_ERROR_INITIALIZATION_FAILED;

  // OpenFG's kernels need a Vulkan 1.3 instance (DXVK and vkd3d-proton ask for it; older apps get it raised)
  uint32_t api = info->pApplicationInfo ? info->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
  if (!api) api = VK_API_VERSION_1_0;
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  VkInstanceCreateInfo raised = *info;
  const bool raise = envIs("NRLIVE_FG", "1") && api < VK_API_VERSION_1_3;
  if (raise) {
    if (info->pApplicationInfo) app = *info->pApplicationInfo;
    app.apiVersion = VK_API_VERSION_1_3;
    raised.pApplicationInfo = &app;
  }
  VkResult r = create(raise ? &raised : info, allocator, instance);
  if (raise && r != VK_SUCCESS) {
    link->u.pLayerInfo = below;
    r = create(info, allocator, instance);
  } else if (raise) {
    api = VK_API_VERSION_1_3;
  }
  if (r != VK_SUCCESS) return r;

  auto d = std::make_unique<InstanceData>();
  d->instance = *instance;
  d->apiVersion = api;
  d->gipa = gipa;
#define NRL_LOAD(name) d->name = reinterpret_cast<PFN_vk##name>(gipa(*instance, "vk" #name));
  NRL_LOAD(DestroyInstance)
  NRL_LOAD(GetPhysicalDeviceQueueFamilyProperties)
  NRL_LOAD(GetPhysicalDeviceMemoryProperties)
  NRL_LOAD(GetPhysicalDeviceFormatProperties)
  NRL_LOAD(GetPhysicalDeviceSurfaceCapabilitiesKHR)
#undef NRL_LOAD

  std::lock_guard<std::mutex> lock(g_mutex);
  g_instances[dispatchKey(*instance)] = std::move(d);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL nrlDestroyInstance(VkInstance instance, const VkAllocationCallbacks* allocator) {
  std::unique_ptr<InstanceData> d;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_instances.find(dispatchKey(instance));
    if (it == g_instances.end()) return;
    d = std::move(it->second);
    g_instances.erase(it);
  }
  d->DestroyInstance(instance, allocator);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nrlGetInstanceProcAddr(VkInstance instance, const char* name) {
#define NRL_HOOK(fn) \
  if (!std::strcmp(name, "vk" #fn)) return reinterpret_cast<PFN_vkVoidFunction>(nrl##fn);
  NRL_HOOK(GetInstanceProcAddr)
  NRL_HOOK(CreateInstance)
  NRL_HOOK(DestroyInstance)
  NRL_HOOK(CreateDevice)
  NRL_HOOK(GetDeviceProcAddr)
#undef NRL_HOOK
  if (!instance) return nullptr;
  InstanceData* d = instanceOf(instance);
  return d ? d->gipa(instance, name) : nullptr;
}

}  // namespace

NRL_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* version) {
  if (!version || version->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
  if (version->loaderLayerInterfaceVersion < 2) return VK_ERROR_INITIALIZATION_FAILED;
  version->loaderLayerInterfaceVersion = 2;
  version->pfnGetInstanceProcAddr = nrlGetInstanceProcAddr;
  version->pfnGetDeviceProcAddr = nrlGetDeviceProcAddr;
  version->pfnGetPhysicalDeviceProcAddr = nullptr;
  return VK_SUCCESS;
}
