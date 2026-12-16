cmake_minimum_required(VERSION 3.24)
project(CrossFireCore VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /utf-8 /EHsc /bigobj)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE SPDLOG_WCHAR_FILENAMES)
elseif(MINGW)
    add_compile_options(-Wall -Wextra -Wno-unknown-pragmas -Wno-missing-field-initializers -Wno-cast-function-type)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _WIN32_WINNT=0x0A00 SPDLOG_WCHAR_FILENAMES)
endif()

include(FetchContent)

# spdlog for structured logging
FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG v1.14.1
    GIT_SHALLOW TRUE
)
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)

# nlohmann/json for IPC protocol & serialization
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
    GIT_SHALLOW TRUE
)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)

# Khronos Vulkan-Headers (header-only; vulkan-1.dll is loaded dynamically at runtime)
FetchContent_Declare(
    vulkan_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
    GIT_TAG v1.3.290
    GIT_SHALLOW TRUE
)

FetchContent_MakeAvailable(spdlog nlohmann_json vulkan_headers)

add_library(cfr_core STATIC
    src/common/Logger.cpp
    src/hardware/VulkanProbe.cpp
    src/hardware/HardwareManager.cpp
    src/monitor/AdlSensorProvider.cpp
    src/monitor/NvmlSensorProvider.cpp
    src/monitor/GameFpsMonitor.cpp
    src/monitor/GpuMonitor.cpp
    src/vram/ResourceCatalog.cpp
    src/vram/ResidencyManager.cpp
    src/vram/ResourcePlacementEngine.cpp
    src/vram/AdaptiveColdTextureCache.cpp
    src/vram/BasicVramManager.cpp
    src/transfer/VulkanContext.cpp
    src/transfer/P2PProbe.cpp
    src/transfer/StagingBufferPool.cpp
    src/transfer/TransferEngine.cpp
    src/transfer/TransferBenchmark.cpp
    src/streaming/StreamingEngine.cpp
    src/assist/DualAssistEngine.cpp
    src/render/ComputePipelineHelper.cpp
    src/render/Fsr1Upscaler.cpp
    src/render/PreviewWindow.cpp
    src/render/TestRenderer.cpp
    src/render/AfrPipeline.cpp
    src/render/SplitRender.cpp
    src/scheduler/FramePacer.cpp
    src/scheduler/AdaptiveMultiGpuScheduler.cpp
    src/scheduler/ModeTrial.cpp
    src/diagnostics/DiagnosticsRunner.cpp
    src/diagnostics/DualGpuMeasure.cpp
    src/ipc/NamedPipeServer.cpp
)

target_include_directories(cfr_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(cfr_core PUBLIC
    spdlog::spdlog
    nlohmann_json::nlohmann_json
    Vulkan::Headers
    dxgi
    pdh
    psapi
    setupapi
    cfgmgr32
    ole32
    uuid
)

add_executable(CrossFireCore
    src/main.cpp
)
target_link_libraries(CrossFireCore PRIVATE cfr_core)

add_executable(CrossFireCoreTests
    tests/core_self_test.cpp
)
target_link_libraries(CrossFireCoreTests PRIVATE cfr_core)

add_executable(CrossFireVramTests
    tests/vram_phase2_test.cpp
)
target_link_libraries(CrossFireVramTests PRIVATE cfr_core)

add_executable(CrossFireTransferTests
    tests/transfer_phase3_test.cpp
)
target_link_libraries(CrossFireTransferTests PRIVATE cfr_core)

add_executable(CrossFireStreamingTests
    tests/streaming_phase4_test.cpp
)
target_link_libraries(CrossFireStreamingTests PRIVATE cfr_core)

add_executable(CrossFireAssistTests
    tests/assist_phase5_test.cpp
)
target_link_libraries(CrossFireAssistTests PRIVATE cfr_core)

add_executable(CrossFireRenderTests
    tests/render_phase6_test.cpp
)
target_link_libraries(CrossFireRenderTests PRIVATE cfr_core)

add_executable(CrossFirePhase7Tests
    tests/testing_phase7_test.cpp
)
target_link_libraries(CrossFirePhase7Tests PRIVATE cfr_core)

add_executable(CrossFireSchedulerTests
    tests/scheduler_phase8_test.cpp
)
target_link_libraries(CrossFireSchedulerTests PRIVATE cfr_core)

# Native Vulkan 1.1/1.2 Implicit Layer DLL (standalone, zero external MinGW runtime DLLs)
add_library(CrossFireVulkanLayer SHARED
    layer/CrossFireVulkanLayer.cpp
    layer/CrossFireVulkanLayer.def
)
set_target_properties(CrossFireVulkanLayer PROPERTIES
    PREFIX ""
    OUTPUT_NAME "CrossFireVulkanLayer"
)
target_link_libraries(CrossFireVulkanLayer PRIVATE
    Vulkan::Headers
    nlohmann_json::nlohmann_json
)
add_custom_command(TARGET CrossFireVulkanLayer POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/layer/VK_LAYER_CROSSFIRE_REBORN.json"
        "$<TARGET_FILE_DIR:CrossFireVulkanLayer>/VK_LAYER_CROSSFIRE_REBORN.json"
)

# DX12 measurement hook (proxy for version.dll; stage 1 for Cyberpunk-class DX12 games)
add_library(CrossFireDx12Hook SHARED
    dx12hook/Dx12Hook.cpp
    dx12hook/Dx12Hook.def
)
set_target_properties(CrossFireDx12Hook PROPERTIES
    PREFIX ""
    OUTPUT_NAME "CrossFireDx12Hook"
)
target_link_libraries(CrossFireDx12Hook PRIVATE user32)

add_executable(CrossFireDx12HookTests
    tests/dx12_hook_test.cpp
)
target_link_libraries(CrossFireDx12HookTests PRIVATE d3d12 dxgi user32)
add_dependencies(CrossFireDx12HookTests CrossFireDx12Hook)

add_executable(CrossFireDx12TraceTest
    tests/dx12_trace_test.cpp
)
target_link_libraries(CrossFireDx12TraceTest PRIVATE d3d12 dxgi user32)
add_dependencies(CrossFireDx12TraceTest CrossFireDx12Hook)

# Multi-GPU layer, step 1 (scaffold): DLL injected into an unchanged DX12 program + launcher
add_library(CrossFireMgpuLayer SHARED mgpulayer/MgpuLayer.cpp)
set_target_properties(CrossFireMgpuLayer PROPERTIES PREFIX "" OUTPUT_NAME "CrossFireMgpuLayer")
target_link_libraries(CrossFireMgpuLayer PRIVATE dxgi user32)
add_library(CrossFireDx11Trace SHARED dx11layer/Dx11Trace.cpp)
set_target_properties(CrossFireDx11Trace PROPERTIES PREFIX "" OUTPUT_NAME "CrossFireDx11Trace")
target_link_libraries(CrossFireDx11Trace PRIVATE d3d11 dxgi user32)
add_library(CrossFireMgpuDx11 SHARED dx11layer/MgpuDx11.cpp)
set_target_properties(CrossFireMgpuDx11 PROPERTIES PREFIX "" OUTPUT_NAME "CrossFireMgpuDx11")
target_link_libraries(CrossFireMgpuDx11 PRIVATE d3d11 dxgi user32)
add_library(CrossFireMgpuDx11Proxy SHARED dx11layer/MgpuDx11.cpp dx11layer/winmm_forward.def)
set_target_properties(CrossFireMgpuDx11Proxy PROPERTIES PREFIX "" OUTPUT_NAME "CrossFireMgpuDx11Proxy")
target_link_libraries(CrossFireMgpuDx11Proxy PRIVATE d3d11 dxgi user32)
add_library(CrossFireFpsLog SHARED dx11layer/FpsLog.cpp dx11layer/winmm_forward.def)
set_target_properties(CrossFireFpsLog PROPERTIES PREFIX "" OUTPUT_NAME "CrossFireFpsLog")
target_link_libraries(CrossFireFpsLog PRIVATE d3d11 dxgi user32)
add_library(CrossFireDx11Proxy SHARED dx11layer/Dx11Trace.cpp dx11layer/winmm_forward.def)
set_target_properties(CrossFireDx11Proxy PROPERTIES PREFIX "" OUTPUT_NAME "CrossFireDx11Proxy")
target_link_libraries(CrossFireDx11Proxy PRIVATE d3d11 dxgi user32)
add_executable(CrossFireDx11TwoDevProbe tests/dx11_two_dev_probe.cpp)
target_link_libraries(CrossFireDx11TwoDevProbe PRIVATE d3d11 dxgi)
add_executable(CrossFireAgsProbe tests/ags_probe.cpp)
target_link_libraries(CrossFireAgsProbe PRIVATE d3d11 dxgi user32)
add_executable(CrossFireDx11Scene tests/dx11_scene.cpp)
target_link_libraries(CrossFireDx11Scene PRIVATE d3d11 dxgi user32)
add_executable(CrossFireLayerRun mgpulayer/LayerRun.cpp)
if(MINGW)
    target_link_options(CrossFireLayerRun PRIVATE -municode)
endif()

add_executable(CrossFireLinkProbe
    tests/link_probe.cpp
)
target_link_libraries(CrossFireLinkProbe PRIVATE d3d12 dxgi)

add_executable(CrossFireDx12AfrTest
    tests/dx12_afr_test.cpp
)
target_link_libraries(CrossFireDx12AfrTest PRIVATE d3d12 dxgi)

add_executable(CrossFireRemoteMemProbe
    tests/dx12_remote_mem_probe.cpp
)
target_link_libraries(CrossFireRemoteMemProbe PRIVATE d3d12 dxgi)

add_executable(CrossFireDx12SplitTest
    tests/dx12_split_test.cpp
)
target_link_libraries(CrossFireDx12SplitTest PRIVATE d3d12 dxgi)

add_executable(CrossFireDx12DualDemo
    tests/dx12_dual_demo.cpp
)
target_link_libraries(CrossFireDx12DualDemo PRIVATE d3d12 dxgi user32)
target_include_directories(CrossFireDx12DualDemo PRIVATE tests)
set_target_properties(CrossFireDx12DualDemo PROPERTIES WIN32_EXECUTABLE ON)

# Stage M0 of the real-scene renderer: glTF scene (Sponza) on one node, classic rasterization pipeline.
add_executable(CrossFireDx12SceneM0
    tests/scene/dx12_scene_m0.cpp
)
target_link_libraries(CrossFireDx12SceneM0 PRIVATE d3d12 dxgi user32)
target_include_directories(CrossFireDx12SceneM0 PRIVATE third_party/tinygltf)

# Stage M1: textures (bindless table), forward PBR, normal maps, alpha-mask, 16 point lights; the one-card baseline.
add_executable(CrossFireDx12SceneM1
    tests/scene/dx12_scene_m1.cpp
)
target_link_libraries(CrossFireDx12SceneM1 PRIVATE d3d12 dxgi user32)
target_include_directories(CrossFireDx12SceneM1 PRIVATE third_party/tinygltf)

# Linked-adapter API probe for the game-transparent mGPU layer design (address equality of mirrored allocations, node masks).
add_executable(CrossFireDx12LdaProbe
    tests/dx12_lda_probe.cpp
)
target_link_libraries(CrossFireDx12LdaProbe PRIVATE d3d12 dxgi)

# Stage M3: cascaded shadows, depth pre-pass, Forward+ tiled light culling (compute), GPU timestamps per stage.
add_executable(CrossFireDx12SceneM3
    tests/scene/dx12_scene_m3.cpp
)
target_link_libraries(CrossFireDx12SceneM3 PRIVATE d3d12 dxgi user32)
target_include_directories(CrossFireDx12SceneM3 PRIVATE third_party/tinygltf tests/scene)

# Stage M2: the M3 scene split by material over two linked nodes (push of colour+depth through the copy queue, merge by depth).
add_executable(CrossFireDx12SceneM2
    tests/scene/dx12_scene_m2.cpp
)
target_link_libraries(CrossFireDx12SceneM2 PRIVATE d3d12 dxgi user32)
target_include_directories(CrossFireDx12SceneM2 PRIVATE third_party/tinygltf tests/scene)

add_executable(CrossFireVulkanLayerTests
    tests/vulkan_layer_test.cpp
)
target_link_libraries(CrossFireVulkanLayerTests PRIVATE cfr_core)

add_executable(CrossFireAfrTests
    tests/afr_pipeline_test.cpp
)
target_link_libraries(CrossFireAfrTests PRIVATE cfr_core)

add_executable(CrossFireLayerSceneTests
    tests/layer_scene_test.cpp
)
target_link_libraries(CrossFireLayerSceneTests PRIVATE Vulkan::Headers)
add_dependencies(CrossFireLayerSceneTests CrossFireVulkanLayer)

if(MINGW)
    target_link_options(CrossFireAfrTests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireLayerSceneTests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireLinkProbe PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12AfrTest PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireRemoteMemProbe PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12DualDemo PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12SceneM0 PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12SceneM1 PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12SceneM3 PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12LdaProbe PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireMgpuLayer PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireLayerRun PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx11Trace PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx11TwoDevProbe PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx11Scene PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireMgpuDx11 PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireMgpuDx11Proxy PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireAgsProbe PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireFpsLog PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx11Proxy PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12SceneM2 PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12SplitTest PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12Hook PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12HookTests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireDx12TraceTest PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireVulkanLayer PRIVATE -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
    target_link_options(CrossFireCore PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireCoreTests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireVramTests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireTransferTests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireStreamingTests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireAssistTests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireRenderTests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFirePhase7Tests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireSchedulerTests PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_options(CrossFireVulkanLayerTests PRIVATE -static -static-libgcc -static-libstdc++)
endif()
