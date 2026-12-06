#!/bin/sh
# Linux builds of the layer (x86_64 and i686, for 64- and 32-bit games) with
# `zig c++` as a cross compiler; runs on Windows (Git Bash) or Linux.
#   ZIG=/path/to/zig VULKAN_INCLUDE=/path/to/Vulkan-Headers/include ./build-zig.sh [out-dir]
# libc++ is linked in statically; glibc 2.28 is the oldest it asks for (the
# Steam Linux Runtime containers have it).
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-"$here/../../build-layer-linux"}
: "${ZIG:=zig}"
: "${VULKAN_INCLUDE:=${VULKAN_SDK:+$VULKAN_SDK/Include}}"
[ -n "$VULKAN_INCLUDE" ] || { echo "set VULKAN_INCLUDE (Vulkan-Headers include folder)"; exit 1; }
for arch in x86_64 x86; do
  mkdir -p "$out/$arch"
  "$ZIG" c++ -target "$arch-linux-gnu.2.28" -std=c++20 -O2 -s -fPIC -shared -fvisibility=hidden \
    -Wall -Wextra -Wno-missing-field-initializers -Wl,--no-undefined -Wl,--version-script="$here/src/layer.map" -I "$VULKAN_INCLUDE" \
    "$here/src/layer.cpp" -o "$out/$arch/libnrlive_fg_layer.so"
  echo "$out/$arch/libnrlive_fg_layer.so"
done
