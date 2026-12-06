#!/bin/sh
# Linux build of the layer (x86_64) with `zig c++` as a cross compiler; runs on
# Windows (Git Bash) or Linux. No i686 build: neither OpenFG's runtime nor
# FidelityFX's Vulkan backend compile for 32 bits (handles taken as pointers).
#   ZIG=/path/to/zig VULKAN_INCLUDE=/path/to/Vulkan-Headers/include OPENFG_DIR=/path/to/OpenFG ./build-zig.sh [out-dir]
# OpenFG's runtime (runtime/src of an OpenFG checkout) is built in; its kernels go to
# openfg/ beside the library (taken from an OpenFG package). libc++ is linked in
# statically; glibc 2.28 is the oldest it asks for (the Steam Linux Runtime
# containers have it). No libvulkan: every Vulkan function comes from the layer chain.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-"$here/../../build-layer-linux"}
: "${ZIG:=zig}"
: "${VULKAN_INCLUDE:=${VULKAN_SDK:+$VULKAN_SDK/Include}}"
[ -n "$VULKAN_INCLUDE" ] || { echo "set VULKAN_INCLUDE (Vulkan-Headers include folder)"; exit 1; }
[ -f "$OPENFG_DIR/runtime/include/openfg_api.h" ] || { echo "set OPENFG_DIR (OpenFG checkout)"; exit 1; }
ofg="$OPENFG_DIR/runtime"
ffx="$here/third_party/fidelityfx"
inc="-I $here/src -I $here/src/ffx_compat -I $ofg/include -I $ofg/src -I $ffx/api/include -I $ffx/api/internal
  -I $ffx/backend/vk -I $ffx/framegeneration/fsr3/include -I $ffx/framegeneration/fsr3/internal -I $ffx/gen -I $VULKAN_INCLUDE"
for arch in x86_64; do
  obj="$out/$arch/obj"
  mkdir -p "$obj"
  cc="$ZIG c++ -target $arch-linux-gnu.2.28 -std=c++20 -O2 -fPIC -fvisibility=hidden -D__declspec(x)= -DOPENFG_STATIC
    -DOFG_NO_VK_LOADER -DFFX_GCC $inc"
  for f in api/internal/ffx_assert.cpp api/internal/ffx_object_management.cpp backend/vk/ffx_vk.cpp \
           framegeneration/fsr3/internal/ffx_opticalflow.cpp framegeneration/fsr3/internal/ffx_opticalflow_shaderblobs.cpp; do
    $cc -w -include "$here/src/ffx_glue.h" -c "$ffx/$f" -o "$obj/$(basename "$f" .cpp).o"
  done
  for f in "$ofg/src/runtime.cpp" "$ofg/src/vkhost.cpp" "$ofg/src/weights.cpp"; do
    $cc -w -c "$f" -o "$obj/ofg_$(basename "$f" .cpp).o"
  done
  for f in "$here/src/layer.cpp" "$here/src/guides.cpp"; do
    $cc -Wall -Wextra -Wno-missing-field-initializers -c "$f" -o "$obj/$(basename "$f" .cpp).o"
  done
  $ZIG c++ -target "$arch-linux-gnu.2.28" -shared -s -Wl,--no-undefined -Wl,--version-script="$here/src/layer.map" \
    "$obj"/*.o -o "$out/$arch/libnrlive_fg_layer.so"
  echo "$out/$arch/libnrlive_fg_layer.so"
done
