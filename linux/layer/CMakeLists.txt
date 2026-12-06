# NRLive frame generation Vulkan layer. Standalone (not part of the Windows app's
# build): cmake -S linux/layer -B build-layer && cmake --build build-layer
cmake_minimum_required(VERSION 3.24)
project(nrlive_fg_layer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

find_package(Vulkan REQUIRED)

add_library(nrlive_fg_layer MODULE src/layer.cpp $<$<BOOL:${WIN32}>:src/layer.def>)
target_link_libraries(nrlive_fg_layer PRIVATE Vulkan::Headers)
if(MSVC)
  set_property(TARGET nrlive_fg_layer PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
  target_compile_options(nrlive_fg_layer PRIVATE /W4)
  target_compile_definitions(nrlive_fg_layer PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(nrlive_fg_layer PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
  target_link_options(nrlive_fg_layer PRIVATE -static-libstdc++ -static-libgcc -Wl,--no-undefined
    -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/layer.map)
endif()
set_target_properties(nrlive_fg_layer PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/out
  LIBRARY_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/out)

# Explicit manifest beside the library (VK_ADD_LAYER_PATH + VK_INSTANCE_LAYERS).
# The implicit one (loaded when NRLIVE_FG=1, like MangoHud's) needs the absolute
# library path: rodar.sh writes it when installing.
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(NRL_ARCH 64)
else()
  set(NRL_ARCH 32)
endif()
if(WIN32)
  set(NRL_LIBRARY ".\\\\nrlive_fg_layer.dll")   # a JSON-escaped backslash
else()
  set(NRL_LIBRARY "./libnrlive_fg_layer.so")
endif()
set(NRL_IMPLICIT "")
configure_file(VkLayer_nrlive_fg.json.in ${CMAKE_BINARY_DIR}/out/VkLayer_nrlive_fg.json @ONLY)
