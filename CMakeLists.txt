cmake_minimum_required(VERSION 3.18)
project(FO4RemixPlugin VERSION 0.1.0 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# clang-cl (the Linux cross-build): options that keep its code close to MSVC's, for every target below.
# Set here, before any target, so a new target or static library cannot miss them.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    # The engine reads guard faulting loads with __try/__except. MSVC catches those under /EHsc, but clang-cl only
    # catches a fault raised inside a __try block with asynchronous exceptions (/EHa).
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/EHa>)
    # clang-cl contracts a*b+c by default and folds such an expression of constants as one fused multiply-add,
    # while at run time it stays a multiply and an add, so a value could depend on inlining. MSVC's /fp:precise does
    # not contract. The runtime's cross file passes the same flag.
    add_compile_options(/clang:-ffp-contract=off)
endif()

# Tracy profiler instrumentation (2026-07-18, BetaRT port). OFF by default:
# the shipped DLL carries zero instrumentation cost. Enable for perf hunts:
#   cmake -B build -DFO4REMIX_ENABLE_TRACY=ON
# then connect the Tracy profiler to port 8086 (BetaRT uses 8087; distinct
# so both can profile side by side).
option(FO4REMIX_ENABLE_TRACY "Enable Tracy profiling zones" OFF)
# Test driver (src/test_driver.h): never on in release builds.
option(FO4RTX_TEST_DRIVER "Build the automated test driver" OFF)
set(FO4REMIX_TRACY_PORT "8086" CACHE STRING "Tracy data port")

# F4SE SDK paths
set(F4SE_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../f4se-0.7.7")

# Fetch MinHook
include(FetchContent)
FetchContent_Declare(
    minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG        master
)
FetchContent_MakeAvailable(minhook)

# Copy remix_c.h from a dxvk-remix source. Prefer the in-source RTX Remix Plus
# checkout (dxvk-remix/) over the legacy sibling (../dxvk-remix-gmod/). Always
# refresh the snapshot at configure time so an upstream ABI change picked up
# via 'git pull' is reflected on the next build without manual cache deletion.
set(REMIX_HEADER_DST "${CMAKE_CURRENT_SOURCE_DIR}/extern/remix/remix_c.h")
set(REMIX_HEADER_SRC "")
# -DREMIX_HEADER_SOURCE=<path to remix_c.h> pins the runtime tree to vendor
# from (e.g. a worktree), ahead of the sibling-directory guesses below.
set(REMIX_HEADER_SOURCE "" CACHE FILEPATH "remix_c.h to vendor into extern/remix (empty = search siblings)")
foreach(REMIX_CANDIDATE
        "${REMIX_HEADER_SOURCE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/public/include/remix/remix_c.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/dxvk-remix/public/include/remix/remix_c.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/../dxvk-remix/public/include/remix/remix_c.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../dxvk-remix/public/include/remix/remix_c.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../../dxvk-remix/public/include/remix/remix_c.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/../dxvk-remix-gmod/public/include/remix/remix_c.h")
    if(EXISTS "${REMIX_CANDIDATE}")
        set(REMIX_HEADER_SRC "${REMIX_CANDIDATE}")
        break()
    endif()
endforeach()
# The plugin needs the API 1.2+ declarations (CreateMeshFromBuffers). A sibling
# checkout with an older header (a 0.1000.x or 1.0/1.1 runtime tree) must not
# replace the vendored one, so the refresh only takes a header whose version is
# at least the vendored header's. Versions compare as MAJOR * 100000 + MINOR.
function(remix_header_version path out)
    file(STRINGS "${path}" _major REGEX "^#define REMIXAPI_VERSION_MAJOR [0-9]+")
    file(STRINGS "${path}" _minor REGEX "^#define REMIXAPI_VERSION_MINOR [0-9]+")
    string(REGEX REPLACE ".* ([0-9]+).*" "\\1" _major "${_major}")
    string(REGEX REPLACE ".* ([0-9]+).*" "\\1" _minor "${_minor}")
    if(_major STREQUAL "" OR _minor STREQUAL "")
        set(${out} 0 PARENT_SCOPE)
    else()
        math(EXPR _v "${_major} * 100000 + ${_minor}")
        set(${out} ${_v} PARENT_SCOPE)
    endif()
endfunction()
set(REMIX_HEADER_KEPT FALSE)
if(REMIX_HEADER_SRC AND EXISTS "${REMIX_HEADER_DST}")
    remix_header_version("${REMIX_HEADER_SRC}" REMIX_SRC_VERSION)
    remix_header_version("${REMIX_HEADER_DST}" REMIX_DST_VERSION)
    if(REMIX_SRC_VERSION LESS REMIX_DST_VERSION)
        message(STATUS "Kept the vendored remix_c.h: ${REMIX_HEADER_SRC} has an older API version")
        set(REMIX_HEADER_SRC "")
        set(REMIX_HEADER_KEPT TRUE)
    endif()
endif()
if(REMIX_HEADER_SRC)
    file(COPY "${REMIX_HEADER_SRC}" DESTINATION "${CMAKE_CURRENT_SOURCE_DIR}/extern/remix/")
    message(STATUS "Refreshed remix_c.h from ${REMIX_HEADER_SRC}")
elseif(NOT REMIX_HEADER_KEPT)
    message(WARNING "remix_c.h source not found; using cached snapshot at ${REMIX_HEADER_DST}")
endif()

# F4SE SDK: headers only. Its .cpp files define RelocPtr/RelocAddr globals at
# hardcoded 1.11.191 RVAs (g_playerCamera, LookupFormByID, g_mainHeap, ...);
# the plugin reaches those addresses through its own table instead
# (src/game_addresses.h, src/f4se_sdk_shim.cpp). Relocation.cpp is left out
# too, so any SDK code that still used a hardcoded address would fail to link
# (unresolved RelocationManager::s_baseAddr) instead of running on the wrong
# game version. We use our own compatibility header (f4se_compat.h) instead
# of xse::common.
add_library(f4se_minimal INTERFACE)
target_include_directories(f4se_minimal INTERFACE
    "${F4SE_SDK_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"   # for f4se_compat.h
)
target_compile_definitions(f4se_minimal INTERFACE
    RUNTIME_VERSION=RUNTIME_VERSION_1_11_191
)
# Force-include our compatibility header before anything else
target_compile_options(f4se_minimal INTERFACE /FIf4se_compat.h)

# Plugin DLL
add_library(FO4RemixPlugin SHARED
    src/main.cpp
    src/alpha_census.h
    src/alpha_census.cpp
    src/picture_holes.h
    src/picture_holes.cpp
    src/decal_cut.h
    src/plate_order.h
    src/exposure_step.h
    src/projected_decals.h
    src/projected_decals.cpp
    src/loading_menu_watch.h
    src/loading_menu_watch.cpp
    src/world_reset.h
    src/world_reset.cpp
    src/config.h
    src/config.cpp
    src/crash_diag.h
    src/crash_diag.cpp
    src/present_hook.h
    src/present_hook.cpp
    src/remix_api.h
    src/remix_api.cpp
    src/host_settings.h
    src/host_settings.cpp
    src/remix_renderer.h
    src/remix_renderer.cpp
    src/remix_renderer_internal.h
    src/remix_renderer_guard.cpp
    src/remix_renderer_state.cpp
    src/remix_renderer_resources.cpp
    src/remix_renderer_submit.cpp
    src/camera.h
    src/camera.cpp
    src/bs_extraction.h
    src/light_follow.h
    src/bs_extraction.cpp
    src/draw_capture.h
    src/draw_capture.cpp
    src/hzb_occlusion.h
    src/hzb_occlusion.cpp
    src/raster_suppress.h
    src/raster_suppress.cpp
    src/plugin_stats.h
    src/guest_menus.h
    src/guest_menus.cpp
    src/plugin_stats.cpp
    src/game_addresses.h
    src/game_addresses.cpp
    src/game_addresses_versions.h
    src/game_side_patches.h
    src/game_side_patches.cpp
    src/long_mod_lists.h
    src/long_mod_lists.cpp
    src/game_setting_overrides.h
    src/game_setting_overrides.cpp
    src/idle_camera_hold.h
    src/idle_camera_hold.cpp
    src/mesh_lod_distance.h
    src/mesh_lod_distance.cpp
    src/mesh_lod_distance_math.h
    src/plant_look.h
    src/plant_look.cpp
    src/plant_look_rules.h
    src/hook_chain.h
    src/hook_chain.cpp
    src/hook_chain_game.h
    src/hook_chain_game.cpp
    src/hook_chain_probe.h
    src/hook_chain_probe.cpp
    src/hook_forms.h
    src/interface3d_capture.h
    src/interface3d_capture.cpp
    src/workshop_highlight.h
    src/workshop_highlight.cpp
    src/menu_screen_projector.h
    src/menu_screen_projector.cpp
    src/pipboy_screen_feed.h
    src/pipboy_screen_feed.cpp
    src/screen_menu_capture.h
    src/screen_menu_capture.cpp
    src/fo4_diagnostics.h
    src/fo4_diagnostics.cpp
    src/perf_log.h
    src/perf_log.cpp
    src/report/build_info.h
    src/report/crash_log.h
    src/report/crash_log.cpp
    src/report/fault_report.h
    src/report/fault_report.cpp
    src/report/hang_dump.h
    src/report/module_list.h
    src/report/module_list.cpp
    src/report/report.h
    src/report/report.cpp
    src/report/sampler.h
    src/report/sampler.cpp
    src/report/session_archive.h
    src/report/session_archive.cpp
    src/report/session_files.h
    src/report/session_log.h
    src/report/session_log.cpp
    src/report/session_report.h
    src/report/session_report.cpp
    src/report/session_zip.h
    src/report/session_zip.cpp
    src/report/zip_store.h
    src/report/zip_store.cpp
    src/semantic_capture.h
    src/semantic_capture.cpp
    src/foliage_wind_capture.h
    src/foliage_wind_capture.cpp
    src/foliage_wind_math.h
    src/skinned_meshes.h
    src/skinned_meshes.cpp
    src/resolvers/lighting_static.h
    src/resolvers/lighting_static.cpp
    src/resolvers/lighting_static_internal.h
    src/resolvers/lighting_static_readback.cpp
    src/resolvers/lighting_static_instancing.cpp
    src/resolvers/lighting_static_material.cpp
    src/resolvers/lighting_static_terrain.cpp
    src/resolvers/water.h
    src/resolvers/water.cpp
    src/resolvers/effects.h
    src/resolvers/effects.cpp
    src/effects.h
    src/effects.cpp
    src/terrain_bake.h
    src/terrain_bake.cpp
    src/texture_stamp.h
    src/texture_stamp.cpp
    src/mesh_override.h
    src/mesh_override.cpp
    src/asset_keys.h
    src/asset_keys.cpp
    src/filler_triangles.h
    src/shape_keys.h
    src/shape_keys.cpp
    src/shape_keys_table.cpp
    src/placed_shapes.h
    src/placed_shapes.cpp
    src/fixture_lights.h
    src/light_rules.h
    src/fixture_lights_game.h
    src/fixture_lights.cpp
    src/fixture_lights_data.inc
    src/fill_lights.h
    src/fill_lights_game.h
    src/fill_lights.cpp
    src/fill_lights_data.inc
    src/window_lights.h
    src/window_lights_game.h
    src/window_lights.cpp
    src/window_lights_data.inc
    src/glass.h
    src/glass.cpp
    src/glass_data.inc
    src/material_class.h
    src/material_table.h
    src/material_table.cpp
    src/material_table_data.inc
    src/material_layers.h
    src/material_layers.cpp
    src/material_signals.h
    src/level_colour.h
    src/picture_colour.h
    src/picture_colour.cpp
    src/game_files.h
    src/game_files.cpp
    src/heightmaps.h
    src/heightmaps.cpp
    src/palette_gloss.h
    src/palette_row_groups.h
    src/palette_gloss.cpp
    src/weather_bridge.h
    src/weather_bridge.cpp
    src/imagespace_bridge.cpp
    src/loading_fade.h
    src/loading_fade.cpp
    src/loading_fade_math.h
    src/game_lut.h
    src/game_lut.cpp
    src/lens_flares.cpp
    src/distortion_volumes.cpp
    src/scene_grade.h
    src/scene_grade.cpp
    src/window_manager.h
    src/window_manager.cpp
    src/f4se_compat.h
    src/f4se_sdk_shim.cpp
)

target_include_directories(FO4RemixPlugin PRIVATE
    "${F4SE_SDK_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/extern"
    # MinHook's length disassembler (hde64.h), for the HookChainTest probe.
    "${minhook_SOURCE_DIR}/src/hde"
)

target_link_libraries(FO4RemixPlugin PRIVATE
    f4se_minimal
    minhook
    d3d9
    d3d11
    dxgi
    shell32
    psapi
    winmm
)

target_compile_definitions(FO4RemixPlugin PRIVATE
    RUNTIME_VERSION=RUNTIME_VERSION_1_11_191
)

if(FO4RTX_TEST_DRIVER)
    target_sources(FO4RemixPlugin PRIVATE src/test_driver.h src/test_driver.cpp)
    target_compile_definitions(FO4RemixPlugin PRIVATE FO4RTX_TEST_DRIVER)
    # The same driver as a standalone F4SE plugin, for A/B runs without FO4RemixPlugin.
    add_library(FO4RTXTestDriver SHARED src/test_driver.cpp src/test_driver_standalone.cpp)
    target_link_libraries(FO4RTXTestDriver PRIVATE f4se_minimal user32)
    target_compile_definitions(FO4RTXTestDriver PRIVATE FO4RTX_TEST_DRIVER FO4RTX_TEST_DRIVER_STANDALONE
        RUNTIME_VERSION=RUNTIME_VERSION_1_11_191)
    target_include_directories(FO4RTXTestDriver PRIVATE src)
endif()

if(FO4REMIX_ENABLE_TRACY)
    # Separate lib: TracyClient.cpp includes winsock2, which conflicts with
    # the plugin target's force-included f4se_compat.h (Windows.h first).
    add_library(tracy_client STATIC extern/tracy/public/TracyClient.cpp)
    target_include_directories(tracy_client PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/extern/tracy/public")
    target_compile_definitions(tracy_client PUBLIC
        TRACY_ENABLE
        TRACY_PORT=${FO4REMIX_TRACY_PORT}
    )
    target_link_libraries(FO4RemixPlugin PRIVATE tracy_client)
    target_compile_definitions(FO4RemixPlugin PRIVATE FO4REMIX_ENABLE_TRACY)
endif()

# Force-include compatibility header
target_compile_options(FO4RemixPlugin PRIVATE /FIf4se_compat.h)

# Debug info in Release: PDB alongside the DLL (no runtime cost; /OPT:REF/ICF
# keep the binary identical to a no-/Zi build). WER LocalDumps full dumps land
# in %LOCALAPPDATA%\CrashDumps -- with the matching PDB a crash offset maps
# straight to a source line (the 2026-07-09 fail-fast hunt had none).
target_compile_options(FO4RemixPlugin PRIVATE "$<$<CONFIG:Release>:/Zi>")
target_link_options(FO4RemixPlugin PRIVATE
    "$<$<CONFIG:Release>:/DEBUG>"
    # The DLL names its PDB by file name only, with no local path.
    "$<$<CONFIG:Release>:/PDBALTPATH:%_PDB%>"
    "$<$<CONFIG:Release>:/OPT:REF>"
    "$<$<CONFIG:Release>:/OPT:ICF>"
    # Linker map: WER fault offsets (module+0xNNNNN in Event Viewer) resolve
    # to functions without debugger tooling on the box.
    "$<$<CONFIG:Release>:/MAP>"
)

# Build stamp: the release tag and commit the plugin and the reporter report
# (src/report/build_info.h). build.bat --release-tag <tag> sets FO4RTX_RELEASE;
# the stamp is rewritten on every build, and only when its text changes.
set(FO4RTX_RELEASE "dev" CACHE STRING "Release tag this build reports (build.bat --release-tag)")
set(FO4RTX_STAMP_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_custom_target(fo4rtx_build_stamp
    COMMAND "${CMAKE_COMMAND}" -DSRC=${CMAKE_CURRENT_SOURCE_DIR}
            -DOUT=${FO4RTX_STAMP_DIR}/build_stamp.h -DRELEASE=${FO4RTX_RELEASE}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_stamp.cmake"
    BYPRODUCTS "${FO4RTX_STAMP_DIR}/build_stamp.h"
    VERBATIM)
add_dependencies(FO4RemixPlugin fo4rtx_build_stamp)
target_include_directories(FO4RemixPlugin PRIVATE "${FO4RTX_STAMP_DIR}")

# miniz 3.1.2 (extern/miniz, MIT, unchanged): the deflate of the session zips
# (src/report/zip_store.cpp). Its own library so the plugin's force-included
# C++ header stays out of its C file.
add_library(fo4rtx_miniz STATIC extern/miniz/miniz.c)
target_compile_definitions(fo4rtx_miniz PRIVATE
    MINIZ_NO_STDIO MINIZ_NO_TIME MINIZ_NO_ARCHIVE_APIS MINIZ_NO_ZLIB_COMPATIBLE_NAMES)
target_link_libraries(FO4RemixPlugin PRIVATE fo4rtx_miniz)

# Material table files ([Materials] MaterialTable): data/materials/*.txt are
# staged next to the DLL as Data/FO4Remix/Materials/, the folder the plugin
# reads under the game directory. Deploy copies that folder to
# <game>/Data/FO4Remix/Materials. Without it the plugin uses its embedded copy
# of 00-base.txt (logged).
file(GLOB FO4REMIX_MATERIAL_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/data/materials/*.txt")
add_custom_command(TARGET FO4RemixPlugin POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:FO4RemixPlugin>/Data/FO4Remix/Materials"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FO4REMIX_MATERIAL_FILES}
            "$<TARGET_FILE_DIR:FO4RemixPlugin>/Data/FO4Remix/Materials/"
    COMMENT "Staging data/materials/*.txt as Data/FO4Remix/Materials")

# FO4RTX-Reporter.exe (src/reporter): installed next to the plugin DLL; the
# session report starts it at plugin load with the game's process id, and it
# zips the session into rtx-remix\logs\archive once the game process ends.
add_executable(FO4RTX-Reporter WIN32
    src/reporter/reporter.cpp
    src/reporter/reporter.rc
    src/report/session_zip.cpp
    src/report/zip_store.cpp
)
add_dependencies(FO4RTX-Reporter fo4rtx_build_stamp)
target_include_directories(FO4RTX-Reporter PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/report"
    "${CMAKE_CURRENT_SOURCE_DIR}/extern"
    "${FO4RTX_STAMP_DIR}"
)
target_compile_definitions(FO4RTX-Reporter PRIVATE UNICODE _UNICODE)
target_link_libraries(FO4RTX-Reporter PRIVATE fo4rtx_miniz shell32)

# Standalone unit tests (not part of the plugin). OFF by default:
#   cmake -B build -DFO4REMIX_BUILD_TESTS=ON && cmake --build build && ctest --test-dir build
#   cmake --build build --target texture_alpha_scale_test && ctest --test-dir build -R texture_alpha_scale
#   cmake --build build --target decal_solid_test && ctest --test-dir build -R decal_solid
#   cmake --build build --target water_medium_test && ctest --test-dir build -R water_medium
#   cmake --build build --target foliage_wind_test && ctest --test-dir build -R foliage_wind
#   cmake --build build --target seed_walk_test && ctest --test-dir build -R seed_walk
option(FO4REMIX_BUILD_TESTS "Build the standalone unit tests" OFF)
if(FO4REMIX_BUILD_TESTS)
    enable_testing()
    # What a material gets from the game's own values and pictures (src/material_signals.h, src/level_colour.h).
    add_executable(material_signals_test
        tests/material_signals/material_signals_test.cpp
    )
    target_include_directories(material_signals_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME material_signals COMMAND material_signals_test)
    # Palette rows per part of a mesh ([Materials] PaletteRowsPerPart, src/palette_row_groups.h).
    add_executable(palette_row_groups_test
        tests/palette_row_groups/palette_row_groups_test.cpp
    )
    target_include_directories(palette_row_groups_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME palette_row_groups COMMAND palette_row_groups_test)
    # Dirty glass alpha scaling ([Glass] DirtStrength): RGBA8 and BC3 alpha blocks (src/texture_alpha_scale.h).
    add_executable(texture_alpha_scale_test
        tests/texture_alpha_scale/texture_alpha_scale_test.cpp
    )
    target_include_directories(texture_alpha_scale_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME texture_alpha_scale COMMAND texture_alpha_scale_test)
    # Calm waves: steepness, no seam, calmer with distance ([Water] CalmWaves, src/resolvers/wave_field.h).
    add_executable(wave_field_test
        tests/wave_field/wave_field_test.cpp
    )
    target_include_directories(wave_field_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME wave_field COMMAND wave_field_test)
    # Decal-flagged shapes the game draws solid ([Materials] DecalSolidSurfaces, src/decal_solid.h).
    add_executable(decal_solid_test
        tests/decal_solid/decal_solid_test.cpp
    )
    target_include_directories(decal_solid_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME decal_solid COMMAND decal_solid_test)
    # Water absorption from the water type ([Water] Clarity, src/resolvers/water_medium.h).
    add_executable(water_medium_test
        tests/water_medium/water_medium_test.cpp
    )
    target_include_directories(water_medium_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME water_medium COMMAND water_medium_test)
    # Loading-screen fade ([Effects] LoadingFade): fade combining and the plugin's own fade (src/loading_fade_math.h).
    add_executable(loading_fade_test
        tests/loading_fade/loading_fade_test.cpp
    )
    target_include_directories(loading_fade_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME loading_fade COMMAND loading_fade_test)
    # Foliage wind ([Foliage] WindAnimation / WindGrass): remixapi_InstanceInfoWindEXT layout, the tree struct
    # through the runtime's formula against tools/foliage_wind/wind_ref.py, the grass weight fit and shear
    # (src/foliage_wind_math.h; vectors from tools/foliage_wind/make_test_vectors.py).
    add_executable(foliage_wind_test
        tests/foliage_wind/foliage_wind_test.cpp
    )
    target_include_directories(foliage_wind_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
                                                         "${CMAKE_CURRENT_SOURCE_DIR}/extern")
    add_test(NAME foliage_wind COMMAND foliage_wind_test)
    # Particle uploads ([Effects] CheapParticleUpdates): the size steps a particle system sends
    # (src/particle_upload_math.h).
    add_executable(particle_upload_test
        tests/particle_upload/particle_upload_test.cpp
    )
    target_include_directories(particle_upload_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME particle_upload COMMAND particle_upload_test)
    # Particle routes ([Effects] RasterSmoke): which systems the runtime's raster particle pass
    # draws and which stay path traced (src/particle_route.h).
    add_executable(particle_route_test
        tests/particle_route/particle_route_test.cpp
    )
    target_include_directories(particle_route_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME particle_route COMMAND particle_route_test)
    # Mesh LOD distances ([GameSideOverrides] MeshLodDistanceScale): the game's distance table map, its
    # checks, and scaling while the game refills it (src/mesh_lod_distance_math.h).
    add_executable(mesh_lod_distance_test
        tests/mesh_lod_distance/mesh_lod_distance_test.cpp
    )
    target_include_directories(mesh_lod_distance_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME mesh_lod_distance COMMAND mesh_lod_distance_test)
    # Look of the plant mod ([Foliage] PlantLook): the layer mod.usda names (src/plant_look_rules.h).
    add_executable(plant_look_test
        tests/plant_look/plant_look_test.cpp
    )
    target_include_directories(plant_look_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME plant_look COMMAND plant_look_test)

    # The game's rules for its lamps: flicker, spot edge, falloff, glow colour (src/light_rules.h).
    add_executable(light_rules_test
        tests/light_rules/light_rules_test.cpp
    )
    target_include_directories(light_rules_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME light_rules COMMAND light_rules_test)

    # Scrolling pictures of effects ([Effects] SkipBelowPixels): how far a step moves on the screen
    # (src/effect_step.h).
    add_executable(effect_step_test
        tests/effect_step/effect_step_test.cpp
    )
    target_include_directories(effect_step_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME effect_step COMMAND effect_step_test)

    # The number that names the file a texture came from (src/texture_stamp.h).
    add_executable(texture_stamp_test
        tests/texture_stamp/texture_stamp_test.cpp
    )
    target_include_directories(texture_stamp_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME texture_stamp COMMAND texture_stamp_test)

    # Texture formats that become RGBA8 on their way (src/small_formats.h).
    add_executable(small_formats_test
        tests/small_formats/small_formats_test.cpp
    )
    target_include_directories(small_formats_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME small_formats COMMAND small_formats_test)
    # Seed walk ([Culling] SeedNearby / SeedInteriorRooms): node kinds, why an app-culled node is
    # walked or skipped, the per-reason counters and the interior room pass (src/seed_walk_rules.h).
    add_executable(seed_walk_test
        tests/seed_walk/seed_walk_test.cpp
    )
    target_include_directories(seed_walk_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME seed_walk COMMAND seed_walk_test)
    # Removed objects ([SemanticCapture] EngineLifetime): which culled objects stay and which
    # removed references hide (src/removed_rules.h).
    add_executable(removed_rules_test
        tests/removed_rules/removed_rules_test.cpp
    )
    target_include_directories(removed_rules_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME removed_rules COMMAND removed_rules_test)
    # Whether a shape shows a hole of its picture ([Materials] OpaqueWithoutHoles, src/picture_holes.h).
    add_executable(picture_holes_test
        tests/picture_holes/picture_holes_test.cpp
    )
    target_include_directories(picture_holes_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME picture_holes COMMAND picture_holes_test)
    # The part of a surface inside a projected decal's box ([Decals], src/decal_cut.h).
    add_executable(decal_cut_test
        tests/decal_cut/decal_cut_test.cpp
    )
    target_include_directories(decal_cut_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME decal_cut COMMAND decal_cut_test)
    # How many stops dull weather darkens the picture ([GameSky] Exposure, src/exposure_step.h).
    add_executable(exposure_step_test
        tests/exposure_step/exposure_step_test.cpp
    )
    target_include_directories(exposure_step_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME exposure_step COMMAND exposure_step_test)

    # Plates that face opposite ways in almost one plane ([Materials] SeparatePlates, src/plate_order.h).
    add_executable(plate_order_test
        tests/plate_order/plate_order_test.cpp
    )
    target_include_directories(plate_order_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME plate_order COMMAND plate_order_test)
    # Names of merged pieces and engine grass ([Replacements] ShapeKeys): the list's rows and lookups
    # (src/shape_keys.h) and the engine's filler triangles (src/filler_triangles.h).
    add_executable(shape_keys_test
        tests/shape_keys/shape_keys_test.cpp
        src/shape_keys_table.cpp
    )
    target_include_directories(shape_keys_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME shape_keys COMMAND shape_keys_test "${CMAKE_CURRENT_SOURCE_DIR}")

    # Listed shapes in baked meshes ([Replacements] SplitPlacedShapes, src/placed_shapes.h).
    add_executable(placed_shapes_test
        tests/placed_shapes/placed_shapes_test.cpp
        src/placed_shapes.cpp
        src/shape_keys_table.cpp
    )
    target_include_directories(placed_shapes_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME placed_shapes COMMAND placed_shapes_test)
endif()

# Output name without lib prefix
set_target_properties(FO4RemixPlugin PROPERTIES
    PREFIX ""
    OUTPUT_NAME "FO4RemixPlugin"
)
