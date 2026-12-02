cmake_minimum_required(VERSION 3.22.1)
project(ryokuen_engine LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

get_filename_component(RYOKUEN_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../.." ABSOLUTE)
set(TINYGLTF_V3_DIR "${RYOKUEN_REPO_ROOT}/third_party/tinygltf_v3")

# Pinned MIT tinygltf v3 C11 memory-only runtime (FS & stb_image disabled by default for minimal attack surface)
add_library(tinygltf_v3 STATIC
    "${TINYGLTF_V3_DIR}/tiny_gltf_v3.c"
)
target_include_directories(tinygltf_v3 PUBLIC "${TINYGLTF_V3_DIR}")
target_compile_options(tinygltf_v3 PRIVATE -fstack-protector-strong)

# Platform-independent engine core (shared by Android APK and Host ASan/UBSan test gate)
add_library(ryokuen_core STATIC
    world/city_generator.cpp
    world/world_streamer.cpp
    world/first_person_controller.cpp
    world/vehicle_physics.cpp
    world/crowd_traffic_ai.cpp
    world/dynamic_entities.cpp
    gameplay/mission_director.cpp
    graphics/vulkan_probe.cpp
    graphics/csm_calculator.cpp
    graphics/render_graph.cpp
    graphics/scene_lighting_culler.cpp
    graphics/vk_memory_pool.cpp
    graphics/vk_geometry_arena.cpp
    assets/asset_loader.cpp
    audio/spatial_audio_engine.cpp
)

target_link_libraries(ryokuen_core PUBLIC tinygltf_v3)
target_include_directories(ryokuen_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(ryokuen_core PRIVATE
    -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion
    -fno-rtti
    -fstack-protector-strong
)

if(ANDROID)
    add_library(ryokuen_engine SHARED
        graphics/vk_device_context.cpp
        graphics/vk_pipeline_builder.cpp
        graphics/vulkan_renderer.cpp
        graphics/vk_render_graph_passes.cpp
        graphics/vk_raytracing.cpp
        platform/android_bridge.cpp
    )

    target_link_libraries(ryokuen_engine PRIVATE
        ryokuen_core
        android
        nativewindow
        aaudio
        log
        vulkan
    )

    # Phase 15 (Q125:A): Formal CMake toggles eliminating silent -D flag drift
    option(RYOKUEN_ENABLE_VK_VALIDATION "Enable VK_LAYER_KHRONOS_validation layer on Android builds" OFF)
    option(RYOKUEN_ENABLE_APA_MARKERS "Enable VK_EXT_debug_utils / APA pass markers on Android builds" OFF)

    # Compiler hardening + 16 KB page-size ELF & GNU_RELRO alignment (Google Play requirement)
    target_compile_definitions(ryokuen_engine PRIVATE
        VK_USE_PLATFORM_ANDROID_KHR
        _FORTIFY_SOURCE=2
        $<$<BOOL:${RYOKUEN_ENABLE_VK_VALIDATION}>:RYOKUEN_ENABLE_VK_VALIDATION=1>
        $<$<BOOL:${RYOKUEN_ENABLE_APA_MARKERS}>:RYOKUEN_ENABLE_APA_MARKERS=1>
    )
    target_compile_options(ryokuen_engine PRIVATE
        -Wall -Wextra -Wpedantic
        -fstack-protector-strong
        -fvisibility=hidden
    )
    target_link_options(ryokuen_engine PRIVATE
        -Wl,-z,relro
        -Wl,-z,now
        -Wl,-z,noexecstack
        -Wl,-z,max-page-size=16384
        -Wl,-z,common-page-size=16384
    )
endif()
