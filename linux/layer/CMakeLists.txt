# NRLive frame generation Vulkan layer. Standalone (not part of the Windows app's
# build): cmake -S linux/layer -B build-layer -DNRL_OPENFG_DIR=<OpenFG checkout> && cmake --build build-layer
# OpenFG (our GPL-3.0 runtime) is built into the library; its kernels go to openfg/
# beside it (Linux: copy them from an OpenFG package, see LEIA-ME of the test kit).
cmake_minimum_required(VERSION 3.24)
project(nrlive_fg_layer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

set(NRL_OPENFG_DIR "" CACHE PATH "OpenFG checkout (runtime/ inside)")
if(NOT EXISTS "${NRL_OPENFG_DIR}/runtime/include/openfg_api.h")
  message(FATAL_ERROR "set NRL_OPENFG_DIR to an OpenFG checkout")
endif()
set(OFG ${NRL_OPENFG_DIR}/runtime)
set(FFX ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fidelityfx)

find_package(Vulkan REQUIRED)

# FidelityFX Optical Flow and its Vulkan backend (MIT), with ffx_glue.h forced in
set(FFX_SOURCES ${FFX}/api/internal/ffx_assert.cpp ${FFX}/api/internal/ffx_object_management.cpp
  ${FFX}/backend/vk/ffx_vk.cpp ${FFX}/framegeneration/fsr3/internal/ffx_opticalflow.cpp
  ${FFX}/framegeneration/fsr3/internal/ffx_opticalflow_shaderblobs.cpp)
set(OFG_SOURCES ${OFG}/src/runtime.cpp ${OFG}/src/vkhost.cpp ${OFG}/src/weights.cpp)

add_library(nrlive_fg_layer MODULE src/layer.cpp src/guides.cpp ${FFX_SOURCES} ${OFG_SOURCES}
  $<$<BOOL:${WIN32}>:src/layer.def>)
target_include_directories(nrlive_fg_layer PRIVATE src src/ffx_compat ${OFG}/include ${OFG}/src
  ${FFX}/api/include ${FFX}/api/internal ${FFX}/backend/vk ${FFX}/framegeneration/fsr3/include
  ${FFX}/framegeneration/fsr3/internal ${FFX}/gen)
target_compile_definitions(nrlive_fg_layer PRIVATE OPENFG_STATIC)
target_link_libraries(nrlive_fg_layer PRIVATE Vulkan::Headers)

if(WIN32)
  # the runtime's D3D12 half comes along on Windows (as in OpenFG.asi): its DXIL stub and the kernels from OpenFG's
  # own CMake (targets rt_nop, rt_shaders; the kernels in <build>/stage/openfg)
  set(OPENFG_ASI OFF CACHE BOOL "" FORCE)
  add_subdirectory(${OFG} openfg EXCLUDE_FROM_ALL)
  target_sources(nrlive_fg_layer PRIVATE ${OFG}/src/d3d12.cpp ${OFG}/src/vkc.cpp)
  target_include_directories(nrlive_fg_layer PRIVATE ${CMAKE_BINARY_DIR}/gen)
  target_link_libraries(nrlive_fg_layer PRIVATE Vulkan::Vulkan d3d12 dxgi gdi32 shell32 ole32)
  add_dependencies(nrlive_fg_layer rt_nop rt_shaders)
  target_compile_definitions(nrlive_fg_layer PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
  set_source_files_properties(${FFX_SOURCES} PROPERTIES COMPILE_OPTIONS "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_glue.h")
else()
  # no libvulkan: every Vulkan function comes from the layer chain
  # (FidelityFX's headers mark their entry points __declspec(dllexport) everywhere)
  target_compile_definitions(nrlive_fg_layer PRIVATE OFG_NO_VK_LOADER FFX_GCC "__declspec(x)=")
  target_compile_options(nrlive_fg_layer PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
  set_source_files_properties(${FFX_SOURCES} PROPERTIES COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_glue.h;-w")
  target_link_libraries(nrlive_fg_layer PRIVATE ${CMAKE_DL_LIBS})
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
