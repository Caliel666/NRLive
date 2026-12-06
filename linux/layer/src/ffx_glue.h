// SPDX-License-Identifier: GPL-3.0-or-later
// Forced into each FidelityFX SDK file of the layer (third_party/fidelityfx, MIT): its Vulkan backend and Optical
// Flow built inside a Vulkan layer, on Windows and Linux.
//  - The backend calls a few functions through the loader's exports. A layer's physical device is the next layer's
//    handle, which the loader's exports do not take, and a layer's library has no loader to link (Linux): they go
//    to the layer's chain (guides.cpp).
//  - Outside Windows: the MSVC "_s" string functions and _countof it uses.
//  - ffx_provider.h (reached from ffx_opticalflow.cpp) wants the driver-side provider of AMD's internal tree;
//    Optical Flow never asks for one, so this one is never valid. Taken from our OptiScaler fork
//    (OptiScaler/framegen/openfg/OpenFG_VkFfxNames.h).
#pragma once

#define vkGetPhysicalDeviceProperties nrlFfxGetPhysicalDeviceProperties
#define vkGetPhysicalDeviceProperties2 nrlFfxGetPhysicalDeviceProperties2
#define vkGetPhysicalDeviceFeatures2 nrlFfxGetPhysicalDeviceFeatures2
#define vkGetPhysicalDeviceMemoryProperties nrlFfxGetPhysicalDeviceMemoryProperties
#define vkEnumerateDeviceExtensionProperties nrlFfxEnumerateDeviceExtensionProperties
#define vkGetDeviceProcAddr nrlFfxGetDeviceProcAddr
// device functions a few backend paths (resource size, heaps) call by name instead of through its function table
#define vkAllocateMemory nrlFfxAllocateMemory
#define vkCreateBuffer nrlFfxCreateBuffer
#define vkDestroyBuffer nrlFfxDestroyBuffer
#define vkGetBufferMemoryRequirements nrlFfxGetBufferMemoryRequirements
#define vkCreateImage nrlFfxCreateImage
#define vkDestroyImage nrlFfxDestroyImage
#define vkGetImageMemoryRequirements nrlFfxGetImageMemoryRequirements

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

#ifndef _WIN32
#define _TRUNCATE ((size_t)-1)
#define UNREFERENCED_PARAMETER(x) (void)(x)
#define _countof(a) (sizeof(a) / sizeof((a)[0]))
inline int wcscpy_s(wchar_t* d, size_t n, const wchar_t* s) {
  if (!n) return 1;
  std::wcsncpy(d, s, n - 1);
  d[n - 1] = 0;
  return 0;
}
template <size_t N> int wcscpy_s(wchar_t (&d)[N], const wchar_t* s) { return wcscpy_s(d, N, s); }
inline int strcpy_s(char* d, size_t n, const char* s) {
  if (!n) return 1;
  std::strncpy(d, s, n - 1);
  d[n - 1] = 0;
  return 0;
}
inline int strncpy_s(char* d, size_t n, const char* s, size_t) { return strcpy_s(d, n, s); }
inline int wcstombs_s(size_t* done, char* d, size_t n, const wchar_t* s, size_t) {
  size_t r = n ? std::wcstombs(d, s, n - 1) : 0;
  if (r == (size_t)-1) r = 0;
  if (n) d[r < n ? r : n - 1] = 0;
  if (done) *done = r + 1;
  return 0;
}
#define sprintf_s snprintf
#endif

class ffxProvider;
struct ffxProviderExternal {
  template <class... A> ffxProviderExternal(A&&...) {}
  bool Valid() const { return false; }
  uint64_t GetId() const { return 0; }
  const char* GetVersionName() const { return ""; }
  template <class T> bool CanProvide(T) const { return false; }
  template <class T> bool IsSupported(T) const { return false; }
  ffxProvider* operator&() { return nullptr; }
};
