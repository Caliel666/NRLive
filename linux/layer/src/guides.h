// SPDX-License-Identifier: GPL-3.0-or-later
// Motion and depth for frame generation on the final image (no game motion vectors): FidelityFX Optical Flow
// (third_party/fidelityfx, MIT) on the game's device, densified to per-pixel motion and held over the frame the flow
// calls a scene change; depth is a flat 0.5. Ported from our OptiScaler fork (OptiScaler/framegen/openfg/
// OpenFG_VkGuides.cpp, the guides of its D3D12 final image) to the layer's dispatch: every function comes from the
// next layer, none from the loader's exports.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace nrl {

struct GuidesDevice {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkGetDeviceProcAddr gdpa = nullptr;
};

class Guides {
 public:
  Guides();
  ~Guides();

  // sources: sampled views of the images the guides are made from (the swapchain's), the size given, in `layout`
  // when recorded. false: status() says why; nothing is left made
  bool create(const GuidesDevice& dev, uint32_t width, uint32_t height, const std::vector<VkImageView>& sources,
              VkImageLayout layout);
  void destroy();

  // This frame's guides from sources[source], into the same images each frame (record on one queue: each frame's
  // passes wait for the frame before). true: motion() holds this frame's motion; false: zero motion (the flow warms
  // up for 7 frames, or failed).
  bool record(VkCommandBuffer cmd, uint32_t source);
  bool failed() const;
  const char* status() const;

  // R16G16_SFLOAT motion in pixels and R32_SFLOAT depth, in VK_IMAGE_LAYOUT_GENERAL after record
  VkImage motion() const;
  VkImage depth() const;

  struct State;

 private:
  std::unique_ptr<State> s;
};

}  // namespace nrl
