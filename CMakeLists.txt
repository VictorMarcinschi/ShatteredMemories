cmake_minimum_required(VERSION 3.28)
# Before project(), so that CMake's check of the compiler links the same library: the set-up downloads no other one.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_TRY_COMPILE_CONFIGURATION Release)
project(ShatteredMemories LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT WIN32)
  message(FATAL_ERROR "Windows only (Win32 + Vulkan).")
endif()

# Strict FP: guest float semantics are emulated explicitly; the host compiler must not
# reassociate or contract across FPSCR / rounding-mode changes.
# Hardware FMA (AVX2 era CPUs) so std::fma is one instruction, not a CRT call.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(/fp:strict -mavx2 -mfma -Wno-unused-parameter -Wno-unused-function)
else()
  add_compile_options(/fp:strict /arch:AVX2 /permissive- /Zc:__cplusplus /utf-8)
endif()
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)

option(SHSM_DEV_CHECKS "Development checks: unresolved guest calls fail with their address" ON)
option(SHSM_TRACE_ENTRY "Function-entry trace hook in guest code (SHSM_TRACE_FUNCS), dev tool" OFF)

# Vulkan: the headers and the loader's export list are in third_party/vulkan, so nobody needs the Vulkan SDK to build.
add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/vulkan-1.lib"
  COMMAND "${CMAKE_AR}" /nologo /machine:x64 "/def:${CMAKE_SOURCE_DIR}/third_party/vulkan/vulkan-1.def" "/out:${CMAKE_BINARY_DIR}/vulkan-1.lib"
  DEPENDS "${CMAKE_SOURCE_DIR}/third_party/vulkan/vulkan-1.def"
  COMMENT "vulkan-1.lib")
add_custom_target(shsm_vulkan_lib DEPENDS "${CMAKE_BINARY_DIR}/vulkan-1.lib")
add_library(shsm_vulkan INTERFACE)
target_include_directories(shsm_vulkan SYSTEM INTERFACE "${CMAKE_SOURCE_DIR}/third_party/vulkan/include")
target_link_libraries(shsm_vulkan INTERFACE "${CMAKE_BINARY_DIR}/vulkan-1.lib")
add_dependencies(shsm_vulkan shsm_vulkan_lib)

# --- Shaders -> SPIR-V headers (AOT) -----------------------------------------------
# A release holds them compiled (prebuilt/shaders, tools/release/package.ps1). A checkout has no such folder and
# compiles them with glslangValidator, from the Vulkan SDK or the PATH.
set(SHSM_SHADER_PREBUILT "${CMAKE_SOURCE_DIR}/prebuilt/shaders")
set(SHSM_SHADER_GEN "${CMAKE_BINARY_DIR}/shaders")
if(EXISTS "${SHSM_SHADER_PREBUILT}")
  set(SHSM_SHADER_OUT "${SHSM_SHADER_PREBUILT}")
else()
  set(SHSM_SHADER_OUT "${SHSM_SHADER_GEN}")
  find_program(SHSM_GLSLANG glslangValidator HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)
endif()
# shsm_shader(<list> <name> <source> <vulkan version> [DEFINES ...] [DEPENDS ...]): <name>.h with the array <name>
function(shsm_shader list name source version)
  cmake_parse_arguments(A "" "" "DEFINES;DEPENDS" ${ARGN})
  set(out "${SHSM_SHADER_OUT}/${name}.h")
  if(SHSM_SHADER_OUT STREQUAL SHSM_SHADER_PREBUILT)
    if(NOT EXISTS "${out}")
      message(FATAL_ERROR "The release is incomplete: ${out} is missing.")
    endif()
  else()
    list(TRANSFORM A_DEPENDS PREPEND "${CMAKE_SOURCE_DIR}/")
    add_custom_command(OUTPUT "${out}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${SHSM_SHADER_OUT}"
      COMMAND "${SHSM_GLSLANG}" -V --target-env vulkan${version} ${A_DEFINES} --vn ${name} -o "${out}" "${CMAKE_SOURCE_DIR}/${source}"
      DEPENDS "${CMAKE_SOURCE_DIR}/${source}" ${A_DEPENDS}
      COMMENT "glslang ${name}")
  endif()
  set(${list} ${${list}} "${out}" PARENT_SCOPE)
endfunction()

# The built-in material table (ray-traced reflections): the per-title text file as a string literal.
set(SHSM_MATERIALS_TXT "${CMAKE_SOURCE_DIR}/tools/recomp/config/SHLPA4/materials.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SHSM_MATERIALS_TXT}")
file(READ "${SHSM_MATERIALS_TXT}" SHSM_MATERIALS_TEXT)
file(WRITE "${SHSM_SHADER_GEN}/materials_table.h" "R\"shsmmat(${SHSM_MATERIALS_TEXT})shsmmat\"
")

set(SHSM_SHADER_HEADERS)
set(gx runtime/gpu/shaders/gx_uber)
set(gx_common DEPENDS runtime/gpu/shaders/gx_common.glsl)
foreach(stage vert frag)
  shsm_shader(SHSM_SHADER_HEADERS gx_uber_${stage} ${gx}.${stage} 1.3 ${gx_common})
  # a second colour output: view-space normals (ray tracing, runtime/gpu/rt.cpp)
  shsm_shader(SHSM_SHADER_HEADERS gx_uber_g_${stage} ${gx}.${stage} 1.3 DEFINES -DSHSM_GBUF ${gx_common})
  # the EFB clear with one of colour / alpha masked (SHSM_MASKED_CLEAR=1)
  shsm_shader(SHSM_SHADER_HEADERS efb_clear_${stage} runtime/gpu/shaders/efb_clear.${stage} 1.3)
endforeach()
# a second blend source: destination alpha (SHSM_DST_ALPHA=1, BP 0x42)
shsm_shader(SHSM_SHADER_HEADERS gx_uber_d_frag ${gx}.frag 1.3 DEFINES -DSHSM_DUAL ${gx_common})
# a fourth output on top: the draw's material (ray-traced reflections)
shsm_shader(SHSM_SHADER_HEADERS gx_uber_m_frag ${gx}.frag 1.3 DEFINES -DSHSM_GBUF -DSHSM_MAT ${gx_common})
# the copy decoder with a palette: C4 / C8 lookups of EFB copies (SHSM_EFB_PAL=1)
shsm_shader(SHSM_SHADER_HEADERS efb_decode_p_comp runtime/gpu/shaders/efb_decode.comp 1.3 DEFINES -DSHSM_PAL)
foreach(name efb_encode efb_decode efb_tile efb_untile efb_down efb_down_z efb_copy_hi efb_down_lin efb_encode_z
             rt_ao_trace rt_ao_blur rt_ao_apply rt_refl_trace rt_refl_blur post_scale post_sharpen
             smaa_edges smaa_weights smaa_blend overlay_blend hdr_out)
  shsm_shader(SHSM_SHADER_HEADERS ${name}_comp runtime/gpu/shaders/${name}.comp 1.3 DEPENDS runtime/gpu/shaders/rt_surface.glsl)
endforeach()
add_custom_target(shsm_shaders DEPENDS ${SHSM_SHADER_HEADERS})
set(SHSM_GPU_SOURCES runtime/gpu/renderer.cpp runtime/gpu/gpu_thread.cpp runtime/gpu/materials.cpp runtime/gpu/rt.cpp runtime/gpu/post.cpp runtime/gpu/swapchain.cpp runtime/gpu/hdr.cpp runtime/gpu/vertex_loader.cpp runtime/gpu/texture_decode.cpp runtime/gpu/texture_pool.cpp)
list(APPEND SHSM_GPU_SOURCES runtime/gpu/auto_scale.cpp)  # Match Display on a slow card (gpu/auto_scale.h)
list(APPEND SHSM_GPU_SOURCES runtime/gpu/prompts.cpp)  # PC button prompts (gpu/prompts.h)
list(APPEND SHSM_GPU_SOURCES runtime/gpu/hd_textures.cpp)  # the player's own HD texture pack (gpu/hd_textures.h)
list(APPEND SHSM_GPU_SOURCES runtime/gpu/notice_vk.cpp)  # on-screen notices (core/notice.h)

# --- Program icons -----------------------------------------------------------------------
# The project's own icon, and for the game the one set-up made from the player's disc once it is there.
# The menu (ShatteredMemories.exe) is in the release, so it only ever gets the project's own.
function(shsm_icon target ico)
  set(SHSM_ICON "${ico}")
  set(rc "${CMAKE_BINARY_DIR}/icons/${target}.rc")
  configure_file("${CMAKE_SOURCE_DIR}/frontend/icon/icon.rc.txt" "${rc}" @ONLY)
  set_source_files_properties("${rc}" PROPERTIES OBJECT_DEPENDS "${ico}")
  target_sources(${target} PRIVATE "${rc}")
endfunction()
set(SHSM_OWN_ICON "${CMAKE_SOURCE_DIR}/frontend/icon/own.ico")
set(SHSM_GAME_ICON "${CMAKE_SOURCE_DIR}/gamedata/icon.ico")
if(NOT EXISTS "${SHSM_GAME_ICON}")
  set(SHSM_GAME_ICON "${SHSM_OWN_ICON}")
endif()

# --- Host tool: PowerPC (Broadway) -> C++ recompiler -------------------------------------
add_executable(shsm_recomp
  tools/recomp/src/main.cpp
  tools/recomp/src/dol.cpp
  tools/recomp/src/icon.cpp
  tools/recomp/src/hdtex.cpp
  tools/recomp/src/ppc_decode.cpp
  tools/recomp/src/ppc_disasm.cpp
  tools/recomp/src/analysis.cpp
  tools/recomp/src/codegen.cpp
  tools/recomp/src/rso.cpp
)
target_include_directories(shsm_recomp PRIVATE tools/recomp/src)

# --- Runtime -----------------------------------------------------------------------------
add_library(shsm_runtime STATIC
  runtime/core/log.cpp
  runtime/core/memory.cpp
  runtime/core/loader.cpp
  runtime/core/crash.cpp
  runtime/core/profiler.cpp
  runtime/core/notice.cpp
  runtime/core/settings.cpp
  runtime/cpu/cpu_helpers.cpp
  runtime/cpu/dispatch.cpp
  runtime/cpu/system.cpp
  runtime/hw/timebase.cpp
  runtime/os/threads.cpp
  runtime/os/interrupts.cpp
  runtime/os/boot.cpp
  runtime/os/report.cpp
  runtime/os/unlock.cpp
  runtime/os/hle_os.cpp
  runtime/ios/ipc.cpp
  runtime/ios/devices.cpp
  runtime/ios/disc.cpp
  runtime/ios/di_reader.cpp
  runtime/ios/bluetooth.cpp
  runtime/input/wiimote.cpp
  runtime/input/game_fixes.cpp
  runtime/os/snow.cpp
  runtime/os/camera.cpp
  runtime/os/hide.cpp
  runtime/os/start_point.cpp
  runtime/os/cutscene.cpp
  runtime/input/input.cpp
  runtime/input/bindings.cpp
  runtime/input/pads.cpp
  runtime/input/hint_texts.cpp
  runtime/input/main_menu.cpp
  runtime/input/controls_overlay.cpp
  runtime/hw/vi.cpp
  runtime/hw/display_sync.cpp
  runtime/hw/ai.cpp
  runtime/hw/dsp.cpp
  runtime/audio/ax_hle.cpp
  runtime/audio/audio_out.cpp
  runtime/audio/remote_speaker.cpp
  runtime/gx/command_processor.cpp
  runtime/gx/gx_core.cpp
  runtime/gx/capture.cpp
  runtime/gx/present.cpp
  runtime/core/png.cpp
  ${SHSM_GPU_SOURCES}
)
target_include_directories(shsm_runtime PUBLIC runtime)
# Hot paths are optimised in every configuration (Debug otherwise spent 25 ms per frame
# converting the EFB copy to YUYV): renderer, GX parser, presenting, PNG.
set(SHSM_HOT_SOURCES runtime/audio/ax_hle.cpp runtime/gx/gx_core.cpp runtime/gx/present.cpp runtime/gx/command_processor.cpp
    runtime/core/png.cpp ${SHSM_GPU_SOURCES})
set_source_files_properties(${SHSM_HOT_SOURCES} PROPERTIES COMPILE_OPTIONS "/O2")
target_link_libraries(shsm_runtime PUBLIC xinput ole32)
target_compile_definitions(shsm_runtime PUBLIC SHSM_TRACE_ENTRY=$<BOOL:${SHSM_TRACE_ENTRY}> SHSM_DEV_CHECKS=$<BOOL:${SHSM_DEV_CHECKS}>
                                              SHSM_HAVE_VULKAN=1)
target_link_libraries(shsm_runtime PUBLIC shsm_vulkan)
target_include_directories(shsm_runtime PRIVATE "${SHSM_SHADER_OUT}" "${SHSM_SHADER_GEN}")
add_dependencies(shsm_runtime shsm_shaders)

# --- Generated guest code (git-ignored, produced from your own DOLs) ------------------------
set(SHSM_GENERATED_DIR "${CMAKE_SOURCE_DIR}/generated" CACHE PATH "Recompiler output")
file(GLOB SHSM_GENERATED_SOURCES CONFIGURE_DEPENDS "${SHSM_GENERATED_DIR}/*.cpp")

if(SHSM_GENERATED_SOURCES)
  add_library(shsm_guest STATIC ${SHSM_GENERATED_SOURCES})
  target_include_directories(shsm_guest PRIVATE ${SHSM_GENERATED_DIR})
  target_link_libraries(shsm_guest PUBLIC shsm_runtime)
  # Guest code is always optimised (unoptimised it is far too slow to run); labels and
  # temporaries the generator emits unconditionally are not warnings.
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(shsm_guest PRIVATE /O2 /GS- -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable)
  else()
    target_compile_options(shsm_guest PRIVATE /O2 /bigobj)
  endif()
endif()

# --- The game executable -----------------------------------------------------------------
# Only with generated guest code: the runtime's OS layer (threads, interrupts, dispatch) links
# against the recompiled DOL and its title symbols. Without it the build stops at the tools.
if(SHSM_GENERATED_SOURCES)
  add_executable(shsm_game launcher/main.cpp launcher/selftest.cpp launcher/window.cpp)
  target_link_libraries(shsm_game PRIVATE shsm_runtime shsm_guest user32 gdi32)
  target_compile_definitions(shsm_game PRIVATE SHSM_HAVE_GENERATED=1)
  # the version in the first line of the log; build.ps1 configures each time, so an update is seen
  file(STRINGS VERSION SHSM_VERSION LIMIT_COUNT 1)
  set_source_files_properties(launcher/main.cpp PROPERTIES COMPILE_DEFINITIONS "SHSM_VERSION=\"${SHSM_VERSION}\"")
  shsm_icon(shsm_game "${SHSM_GAME_ICON}")
else()
  message(STATUS "No generated guest code in ${SHSM_GENERATED_DIR}: shsm_game.exe is not built "
                 "(recompile the extracted DOL with shsm_recomp first).")
endif()

# --- Instruction semantics tests (tests/ppc/semantics.py writes generated_tests/) -------------
set(SHSM_TESTS_GENERATED_DIR "${CMAKE_SOURCE_DIR}/generated_tests/ppc")
file(GLOB SHSM_TEST_GENERATED_SOURCES CONFIGURE_DEPENDS "${SHSM_TESTS_GENERATED_DIR}/*.cpp")
if(SHSM_TEST_GENERATED_SOURCES)
  add_executable(ppc_semantics tests/ppc/driver.cpp tests/ppc/rso_stub.cpp ${SHSM_TEST_GENERATED_SOURCES})
  target_include_directories(ppc_semantics PRIVATE ${SHSM_TESTS_GENERATED_DIR})
  target_link_libraries(ppc_semantics PRIVATE shsm_runtime)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set_source_files_properties(${SHSM_TEST_GENERATED_SOURCES} PROPERTIES COMPILE_OPTIONS
      "/O2;-Wno-unused-label;-Wno-unused-variable;-Wno-unused-but-set-variable")
  endif()
endif()

# Standalone GX capture replay: same parser as the game, no guest code.
# With Vulkan it also renders: the same renderer as the game, PNG of every EFB->XFB copy.
add_executable(gxreplay tools/gxreplay/main.cpp runtime/gx/gx_core.cpp runtime/core/log.cpp runtime/core/png.cpp runtime/input/bindings.cpp
               runtime/core/notice.cpp runtime/input/controls_overlay.cpp
               ${SHSM_GPU_SOURCES})
target_include_directories(gxreplay PRIVATE runtime)
target_link_libraries(gxreplay PRIVATE shsm_vulkan)
target_include_directories(gxreplay PRIVATE "${SHSM_SHADER_OUT}" "${SHSM_SHADER_GEN}")
target_compile_definitions(gxreplay PRIVATE SHSM_HAVE_VULKAN=1)
add_dependencies(gxreplay shsm_shaders)

# --- ShatteredMemories.exe (docs/LAUNCHER.md): native window, Vulkan menus, set-up, starts the game ----
# Shares the settings table, the bindings and the controller code with the game.
set(SHSM_UI_SHADER_HEADERS)
foreach(stage vert frag)
  shsm_shader(SHSM_UI_SHADER_HEADERS ui_${stage} frontend/shaders/ui.${stage} 1.1)
endforeach()
add_custom_target(shsm_ui_shaders DEPENDS ${SHSM_UI_SHADER_HEADERS})
add_executable(shsm_frontend WIN32 frontend/main.cpp frontend/game.cpp frontend/prepare.cpp frontend/vk_ui.cpp frontend/font.cpp
               runtime/core/png.cpp runtime/core/log.cpp runtime/core/settings.cpp runtime/input/bindings.cpp runtime/input/pads.cpp)
set_target_properties(shsm_frontend PROPERTIES OUTPUT_NAME ShatteredMemories)
target_include_directories(shsm_frontend PRIVATE frontend runtime "${SHSM_SHADER_OUT}")
target_link_libraries(shsm_frontend PRIVATE shsm_vulkan xinput user32 gdi32 shell32 ole32)
target_link_options(shsm_frontend PRIVATE /ENTRY:wWinMainCRTStartup)
add_dependencies(shsm_frontend shsm_ui_shaders)
shsm_icon(shsm_frontend "${SHSM_OWN_ICON}")
