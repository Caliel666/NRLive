// SPDX-License-Identifier: GPL-3.0-or-later
// See guides.h. The copy and densify shaders and the FidelityFX Optical Flow SPIR-V come prebuilt in
// third_party/fidelityfx/gen (made by tools/gen_ffx_opticalflow.ps1 -Spirv of our OptiScaler fork).
#include "guides.h"

#include "ffx_vk.h"
#include "ffx_opticalflow.h"
#include "opti_vk_guides_spirv.h"

#include <cstring>
#include <initializer_list>
#include <mutex>
#include <string>
#include <vector>

// The instance-level functions FidelityFX's Vulkan backend calls by their loader names (renamed by ffx_glue.h):
// the layer's chain of the device being made. One device's guides are made at a time.
namespace {
std::mutex g_ffxMutex;
PFN_vkGetPhysicalDeviceProperties g_props = nullptr;
PFN_vkGetPhysicalDeviceProperties2 g_props2 = nullptr;
PFN_vkGetPhysicalDeviceFeatures2 g_features2 = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties g_memory = nullptr;
PFN_vkEnumerateDeviceExtensionProperties g_extensions = nullptr;
PFN_vkGetDeviceProcAddr g_gdpa = nullptr;
}  // namespace

extern "C" {
VKAPI_ATTR void VKAPI_CALL nrlFfxGetPhysicalDeviceProperties(VkPhysicalDevice p, VkPhysicalDeviceProperties* o) {
  g_props(p, o);
}
VKAPI_ATTR void VKAPI_CALL nrlFfxGetPhysicalDeviceProperties2(VkPhysicalDevice p, VkPhysicalDeviceProperties2* o) {
  g_props2(p, o);
}
VKAPI_ATTR void VKAPI_CALL nrlFfxGetPhysicalDeviceFeatures2(VkPhysicalDevice p, VkPhysicalDeviceFeatures2* o) {
  g_features2(p, o);
}
VKAPI_ATTR void VKAPI_CALL nrlFfxGetPhysicalDeviceMemoryProperties(VkPhysicalDevice p,
                                                                   VkPhysicalDeviceMemoryProperties* o) {
  g_memory(p, o);
}
VKAPI_ATTR VkResult VKAPI_CALL nrlFfxEnumerateDeviceExtensionProperties(VkPhysicalDevice p, const char* layer,
                                                                        uint32_t* n, VkExtensionProperties* o) {
  return g_extensions(p, layer, n, o);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nrlFfxGetDeviceProcAddr(VkDevice d, const char* name) {
  return g_gdpa(d, name);
}
#define NRL_FORWARD(ret, name, params, args)                                                  VKAPI_ATTR ret VKAPI_CALL nrlFfx##name params {                                               return reinterpret_cast<PFN_vk##name>(g_gdpa(device, "vk" #name)) args;                  }
NRL_FORWARD(VkResult, AllocateMemory,
            (VkDevice device, const VkMemoryAllocateInfo* i, const VkAllocationCallbacks* a, VkDeviceMemory* o),
            (device, i, a, o))
NRL_FORWARD(VkResult, CreateBuffer,
            (VkDevice device, const VkBufferCreateInfo* i, const VkAllocationCallbacks* a, VkBuffer* o),
            (device, i, a, o))
NRL_FORWARD(void, DestroyBuffer, (VkDevice device, VkBuffer b, const VkAllocationCallbacks* a), (device, b, a))
NRL_FORWARD(void, GetBufferMemoryRequirements, (VkDevice device, VkBuffer b, VkMemoryRequirements* o), (device, b, o))
NRL_FORWARD(VkResult, CreateImage,
            (VkDevice device, const VkImageCreateInfo* i, const VkAllocationCallbacks* a, VkImage* o),
            (device, i, a, o))
NRL_FORWARD(void, DestroyImage, (VkDevice device, VkImage im, const VkAllocationCallbacks* a), (device, im, a))
NRL_FORWARD(void, GetImageMemoryRequirements, (VkDevice device, VkImage im, VkMemoryRequirements* o), (device, im, o))
#undef NRL_FORWARD
}

// ffx_backends.h's call into the backend, which ffx_opticalflow.cpp makes (ffx_backends_vk.cpp would bring every
// other effect along)
FfxErrorCode GetResourceSizeFromDescription(FfxDevice device, const FfxCreateResourceDescription* description,
                                            uint64_t* sizeInBytes, uint64_t* alignment) {
  return ffxGetResourceSizeFromDescriptionVK(device, description, sizeInBytes, alignment);
}

namespace nrl {

namespace {

struct Image {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkImageCreateInfo info{};
};

struct Pass {
  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkDescriptorSet set = VK_NULL_HANDLE;
};

// the bindings of the generated SPIR-V: t registers from 32, u from 64
constexpr uint32_t T0 = 32, U0 = 64;

#define NRL_GUIDE_FUNCTIONS(X) \
  X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) \
  X(BindImageMemory) X(CreateImageView) X(DestroyImageView) X(CreateDescriptorSetLayout) \
  X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateShaderModule) \
  X(DestroyShaderModule) X(CreateComputePipelines) X(DestroyPipeline) X(CreateDescriptorPool) \
  X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
  X(CmdPipelineBarrier) X(CmdClearColorImage) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) \
  X(CmdDispatch)

}  // namespace

struct Guides::State {
  GuidesDevice dev;
#define NRL_MEMBER(name) PFN_vk##name name = nullptr;
  NRL_GUIDE_FUNCTIONS(NRL_MEMBER)
#undef NRL_MEMBER
  VkPhysicalDeviceMemoryProperties memoryProperties{};
  uint32_t width = 0, height = 0;
  Image flowInput, flowSparse, flowScd, flowHeld, motion, depth;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  Pass copy, densify;
  std::vector<VkDescriptorSet> sources;   // the copy pass' set of each source view
  FfxOpticalflowContext flow{};
  std::vector<unsigned char> scratch;
  bool flowCreated = false, failed = false, fresh = true;
  uint32_t frames = 0;
  std::string status = "not made";

  uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags) const {
    for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (memoryProperties.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return UINT32_MAX;
  }

  bool makeImage(Image& out, VkFormat format, VkImageUsageFlags usage, uint32_t w = 0, uint32_t h = 0) {
    VkDevice d = dev.device;
    out.info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    out.info.imageType = VK_IMAGE_TYPE_2D;
    out.info.format = format;
    out.info.extent = {w ? w : width, h ? h : height, 1};
    out.info.mipLevels = out.info.arrayLayers = 1;
    out.info.samples = VK_SAMPLE_COUNT_1_BIT;
    out.info.tiling = VK_IMAGE_TILING_OPTIMAL;
    out.info.usage = usage;
    out.info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (CreateImage(d, &out.info, nullptr, &out.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    GetImageMemoryRequirements(d, out.image, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (alloc.memoryTypeIndex == UINT32_MAX || AllocateMemory(d, &alloc, nullptr, &out.memory) != VK_SUCCESS ||
        BindImageMemory(d, out.image, out.memory, 0) != VK_SUCCESS)
      return false;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = out.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return CreateImageView(d, &view, nullptr, &out.view) == VK_SUCCESS;
  }

  void freeImage(Image& i) {
    if (i.view) DestroyImageView(dev.device, i.view, nullptr);
    if (i.image) DestroyImage(dev.device, i.image, nullptr);
    if (i.memory) FreeMemory(dev.device, i.memory, nullptr);
    i = {};
  }

  // bindings: sampled images from T0, storage images from U0
  bool allocate(VkDescriptorSetLayout layout, VkDescriptorSet* set) {
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = pool;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &layout;
    return AllocateDescriptorSets(dev.device, &alloc, set) == VK_SUCCESS;
  }

  bool makePass(Pass& out, const uint8_t* code, size_t size, uint32_t sampled, uint32_t storage, uint32_t constants) {
    VkDevice d = dev.device;
    VkDescriptorSetLayoutBinding bindings[8]{};
    uint32_t n = 0;
    for (uint32_t i = 0; i < sampled; i++)
      bindings[n++] = {T0 + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    for (uint32_t i = 0; i < storage; i++)
      bindings[n++] = {U0 + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    setInfo.bindingCount = n;
    setInfo.pBindings = bindings;
    if (CreateDescriptorSetLayout(d, &setInfo, nullptr, &out.setLayout) != VK_SUCCESS) return false;
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, constants * 4};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &out.setLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &range;
    if (CreatePipelineLayout(d, &layoutInfo, nullptr, &out.layout) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    moduleInfo.codeSize = size;
    moduleInfo.pCode = reinterpret_cast<const uint32_t*>(code);
    VkShaderModule module = VK_NULL_HANDLE;
    if (CreateShaderModule(d, &moduleInfo, nullptr, &module) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module,
                  "main", nullptr};
    info.layout = out.layout;
    const bool made = CreateComputePipelines(d, VK_NULL_HANDLE, 1, &info, nullptr, &out.pipeline) == VK_SUCCESS;
    DestroyShaderModule(d, module, nullptr);
    return made && allocate(out.setLayout, &out.set);
  }

  void freePass(Pass& p) {
    if (p.pipeline) DestroyPipeline(dev.device, p.pipeline, nullptr);
    if (p.layout) DestroyPipelineLayout(dev.device, p.layout, nullptr);
    if (p.setLayout) DestroyDescriptorSetLayout(dev.device, p.setLayout, nullptr);
    p = {};
  }

  void write(VkDescriptorSet set, std::initializer_list<VkImageView> sampled, std::initializer_list<VkImageView> storage,
             VkImageLayout firstLayout) {
    VkDescriptorImageInfo infos[8]{};
    VkWriteDescriptorSet writes[8]{};
    uint32_t n = 0, i = 0;
    for (auto v : sampled) {
      infos[n] = {VK_NULL_HANDLE, v, n == 0 ? firstLayout : VK_IMAGE_LAYOUT_GENERAL};
      writes[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, T0 + i++, 0, 1,
                   VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &infos[n], nullptr, nullptr};
      n++;
    }
    i = 0;
    for (auto v : storage) {
      infos[n] = {VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL};
      writes[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, U0 + i++, 0, 1,
                   VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &infos[n], nullptr, nullptr};
      n++;
    }
    UpdateDescriptorSets(dev.device, n, writes, 0, nullptr);
  }

  FfxApiResource resource(const Image& i, const wchar_t* name) {
    return ffxGetResourceVK((void*)i.image, ffxGetImageResourceDescriptionVK(i.image, i.info, FFX_API_RESOURCE_USAGE_UAV),
                            name, FFX_API_RESOURCE_STATE_COMMON);
  }

  // our images stay in GENERAL; every step waits for everything before it (a few passes a frame)
  void barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0,
                       nullptr, 0, nullptr);
  }
};

Guides::Guides() : s(std::make_unique<State>()) {}
Guides::~Guides() { destroy(); }

bool Guides::create(const GuidesDevice& dev, uint32_t width, uint32_t height, const std::vector<VkImageView>& sources,
                    VkImageLayout layout) {
  destroy();
  s->dev = dev;
  s->width = width;
  s->height = height;
  bool ok = true;
#define NRL_LOAD(name) ok = ok && (s->name = reinterpret_cast<PFN_vk##name>(dev.gdpa(dev.device, "vk" #name)));
  NRL_GUIDE_FUNCTIONS(NRL_LOAD)
#undef NRL_LOAD
  auto memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
      dev.gipa(dev.instance, "vkGetPhysicalDeviceMemoryProperties"));
  if (!ok || !memory) {
    s->dev.device = VK_NULL_HANDLE;
    s->failed = true;
    s->status = "guides: device functions missing";
    return false;
  }
  memory(dev.physical, &s->memoryProperties);
  VkDevice device = dev.device;

  const char* step = "FidelityFX Optical Flow";
  {
    std::lock_guard<std::mutex> lock(g_ffxMutex);
#define NRL_INST(var, name) var = reinterpret_cast<decltype(var)>(dev.gipa(dev.instance, "vk" #name));
    NRL_INST(g_props, GetPhysicalDeviceProperties)
    NRL_INST(g_props2, GetPhysicalDeviceProperties2)
    NRL_INST(g_features2, GetPhysicalDeviceFeatures2)
    NRL_INST(g_memory, GetPhysicalDeviceMemoryProperties)
    NRL_INST(g_extensions, EnumerateDeviceExtensionProperties)
#undef NRL_INST
    g_gdpa = dev.gdpa;
    ok = g_props && g_props2 && g_features2 && g_memory && g_extensions;
    if (ok) s->scratch.resize(ffxGetScratchMemorySizeVK(dev.physical, FFX_OPTICALFLOW_CONTEXT_COUNT));
    VkDeviceContext context{device, dev.physical, dev.gdpa};
    FfxOpticalflowContextDescription desc{};
    desc.resolution = {width, height};
    ok = ok &&
         ffxGetInterfaceVK(&desc.backendInterface, ffxGetDeviceVK(&context), s->scratch.data(), s->scratch.size(),
                           FFX_OPTICALFLOW_CONTEXT_COUNT) == FFX_OK &&
         ffxOpticalflowContextCreate(&s->flow, &desc) == FFX_OK;
    s->flowCreated = ok;
  }
  FfxOpticalflowSharedResourceDescriptions shared{};
  ok = ok && ffxOpticalflowGetSharedResourceDescriptions(&s->flow, &shared) == FFX_OK;

  const auto storage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  if (ok) {
    step = "images";
    const auto& v = shared.opticalFlowVector.resourceDescription;
    const auto& c = shared.opticalFlowSCD.resourceDescription;
    ok = s->makeImage(s->flowInput, VK_FORMAT_R8G8B8A8_UNORM, storage) &&
         s->makeImage(s->flowSparse, VK_FORMAT_R16G16_SINT, storage, v.width, v.height) &&
         s->makeImage(s->flowScd, VK_FORMAT_R32_UINT, storage, c.width, c.height ? c.height : 1) &&
         s->makeImage(s->flowHeld, VK_FORMAT_R32_UINT, storage) &&
         s->makeImage(s->motion, VK_FORMAT_R16G16_SFLOAT, storage) &&
         s->makeImage(s->depth, VK_FORMAT_R32_SFLOAT, storage);
  }
  if (ok) {
    step = "guide shaders";
    const uint32_t n = static_cast<uint32_t>(sources.size());
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4 + n}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 + n}};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 2 + n;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = sizes;
    ok = s->CreateDescriptorPool(device, &poolInfo, nullptr, &s->pool) == VK_SUCCESS &&
         s->makePass(s->copy, g_optiVk_copy, sizeof(g_optiVk_copy), 1, 1, 2) &&
         s->makePass(s->densify, g_optiVk_densify, sizeof(g_optiVk_densify), 3, 2, 4);
  }
  if (ok)
    s->write(s->densify.set, {s->flowSparse.view, s->depth.view, s->flowScd.view}, {s->motion.view, s->flowHeld.view},
             VK_IMAGE_LAYOUT_GENERAL);
  // the copy pass of each source written once: a set is never changed while a frame that read it may still run
  s->sources.assign(sources.size(), VK_NULL_HANDLE);
  for (size_t i = 0; ok && i < sources.size(); i++)
    if ((ok = s->allocate(s->copy.setLayout, &s->sources[i])))
      s->write(s->sources[i], {sources[i]}, {s->flowInput.view}, layout);
  if (!ok) {
    destroy();
    s->failed = true;
    s->status = std::string("guides: ") + step + " failed";
    return false;
  }
  s->status = "guides: Optical Flow warming up";
  return true;
}

void Guides::destroy() {
  if (!s->dev.device) return;
  if (s->flowCreated) {
    std::lock_guard<std::mutex> lock(g_ffxMutex);
    g_gdpa = s->dev.gdpa;
    ffxOpticalflowContextDestroy(&s->flow);
  }
  for (Image* i : {&s->flowInput, &s->flowSparse, &s->flowScd, &s->flowHeld, &s->motion, &s->depth}) s->freeImage(*i);
  s->freePass(s->copy);
  s->freePass(s->densify);
  if (s->pool) s->DestroyDescriptorPool(s->dev.device, s->pool, nullptr);
  *s = {};
}

bool Guides::record(VkCommandBuffer cmd, uint32_t source) {
  if (s->failed || !s->dev.device || source >= s->sources.size()) return false;

  if (s->fresh) {
    VkImageMemoryBarrier b[6]{};
    uint32_t n = 0;
    for (Image* i : {&s->flowInput, &s->flowSparse, &s->flowScd, &s->flowHeld, &s->motion, &s->depth}) {
      b[n].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      b[n].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      b[n].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      b[n].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      b[n].srcQueueFamilyIndex = b[n].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b[n].image = i->image;
      b[n].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      n++;
    }
    s->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                          nullptr, n, b);
    s->fresh = false;
  }

  s->barrier(cmd);
  // motion cleared to zero and depth to 0.5 every frame; Optical Flow's scene change history cleared before each
  // dispatch (only the frame it detects one on goes without vectors, densify holds the motion there)
  const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkClearColorValue zero{}, half{};
  half.float32[0] = .5f;
  s->CmdClearColorImage(cmd, s->motion.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
  s->CmdClearColorImage(cmd, s->depth.image, VK_IMAGE_LAYOUT_GENERAL, &half, 1, &range);
  s->CmdClearColorImage(cmd, s->flowScd.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);

  s->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->copy.pipeline);
  s->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->copy.layout, 0, 1, &s->sources[source], 0, nullptr);
  const uint32_t size[] = {s->width, s->height};
  s->CmdPushConstants(cmd, s->copy.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), size);
  s->CmdDispatch(cmd, (s->width + 7) / 8, (s->height + 7) / 8, 1);
  s->barrier(cmd);

  FfxOpticalflowDispatchDescription dispatch{};
  dispatch.commandList = ffxGetCommandListVK(cmd);
  dispatch.color = s->resource(s->flowInput, L"NRLive flow input");
  dispatch.opticalFlowVector = s->resource(s->flowSparse, L"NRLive flow vectors");
  dispatch.opticalFlowSCD = s->resource(s->flowScd, L"NRLive scene change");
  dispatch.reset = s->frames == 0;
  dispatch.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
  dispatch.minMaxLuminance = {0.f, 1.f};
  FfxErrorCode r;
  {
    std::lock_guard<std::mutex> lock(g_ffxMutex);
    g_gdpa = s->dev.gdpa;
    r = ffxOpticalflowContextDispatch(&s->flow, &dispatch);
  }
  if (r != FFX_OK) {
    s->failed = true;
    s->status = "guides: Optical Flow dispatch failed";
    return false;
  }
  const bool valid = s->frames++ >= 6;
  s->barrier(cmd);
  if (valid) {
    s->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->densify.pipeline);
    s->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->densify.layout, 0, 1, &s->densify.set, 0,
                             nullptr);
    // hold: the held motion exists from the second valid frame on
    const uint32_t constants[] = {s->width, s->height, 0u, s->frames > 7 ? 1u : 0u};
    s->CmdPushConstants(cmd, s->densify.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), constants);
    s->CmdDispatch(cmd, (s->width + 7) / 8, (s->height + 7) / 8, 1);
    s->barrier(cmd);
  }
  s->status = valid ? "guides: FidelityFX Optical Flow" : "guides: Optical Flow warming up";
  return valid;
}

bool Guides::failed() const { return s->failed; }
const char* Guides::status() const { return s->status.c_str(); }
VkImage Guides::motion() const { return s->motion.image; }
VkImage Guides::depth() const { return s->depth.image; }

}  // namespace nrl
