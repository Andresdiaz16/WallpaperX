cmake_minimum_required(VERSION 3.25)
project(wallpaperx-renderer VERSION 0.1.0 LANGUAGES CXX)

# Optimised with debug info unless the caller chose. A tree configured with no build type
# was silently unoptimised, which made every timing taken against it pessimistic.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Off, only the library and its shaders are built.
option(BUILD_TESTING "Build the tests and everything only they use" ON)

# --------------------------------------------------------------------------- #
# Dependencies
# --------------------------------------------------------------------------- #

find_package(Vulkan REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(nlohmann_json REQUIRED)

pkg_check_modules(PIPEWIRE REQUIRED libpipewire-0.3)
pkg_check_modules(FFTW3    REQUIRED fftw3)
pkg_check_modules(SHADERC  REQUIRED shaderc)

# ffmpeg — decode for the video renderer. libavcodec decodes into the Vulkan device
# this renderer already owns (AVVulkanDeviceContext takes an existing VkDevice and
# returns VkImages), which is why no second GPU context is needed for video.
# libswresample brings a video's sound to the one format its PipeWire stream takes, and
# libavfilter's atempo stretches it to another speed with its pitch kept.
pkg_check_modules(LIBAV REQUIRED IMPORTED_TARGET
    libavcodec>=61
    libavformat>=61
    libavutil>=59
    libswresample>=5
    libavfilter>=10
)

# VulkanMemoryAllocator — vendored single header
set(VMA_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
if(NOT EXISTS "${VMA_INCLUDE_DIR}/vk_mem_alloc.h")
    message(FATAL_ERROR
        "vk_mem_alloc.h not found at renderer/third_party/vk_mem_alloc.h\n"
        "Run: curl -fsSL https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/master/include/vk_mem_alloc.h -o renderer/third_party/vk_mem_alloc.h"
    )
endif()

# stb_image — find system or vendored
find_path(STB_INCLUDE_DIR NAMES stb_image.h
    PATHS /usr/include /usr/local/include
    PATH_SUFFIXES stb
)
if(NOT STB_INCLUDE_DIR)
    message(FATAL_ERROR
        "stb_image.h not found.\n"
        "Arch: sudo pacman -S stb\n"
        "See renderer/DEPENDENCIES.md for other distros."
    )
endif()

find_program(GLSLC_EXECUTABLE glslc REQUIRED)

# Lavapipe (Mesa's software Vulkan implementation) — optional. When present,
# GPU-backed tests also get registered against it (separately from the real
# GPU), giving hardware-independent coverage and forcing the Classic/Buffer
# descriptor tiers to run every time instead of only when manually forced.
find_file(WALLPAPERX_LAVAPIPE_ICD
    NAMES lvp_icd.json lvp_icd.x86_64.json
    PATHS /usr/share/vulkan/icd.d
)

# --------------------------------------------------------------------------- #
# Static library target
# --------------------------------------------------------------------------- #

add_library(wallpaperx-renderer STATIC
    renderer.cpp
    wallpaper_file.cpp
    vulkan/gpu_fault.cpp
    vulkan/device.cpp
    vulkan/memory.cpp
    vulkan/memory_export.cpp
    vulkan/tier_selection.cpp
    vulkan/descriptor_slots.cpp
    vulkan/descriptor_classic.cpp
    vulkan/descriptor_buffer.cpp
    vulkan/descriptor_heap.cpp
    vulkan/offscreen.cpp
    vulkan/frame_export.cpp
    vulkan/shader_module.cpp
    vulkan/format_features.cpp
    renderers/static_renderer.cpp
    video/ffmpeg_file.cpp
    video/video_decoder.cpp
    video/reset_point.cpp
    video/software_scan.cpp
    video/ycbcr_planes.cpp
    video/ycbcr_renderer.cpp
    video/picture_source.cpp
    video/decode_ahead.cpp
    video/video_pipeline.cpp
    audio/audio_decoder.cpp
    audio/audio_output.cpp
    audio/other_sound.cpp
    audio/sound_server.cpp
)

target_include_directories(wallpaperx-renderer
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        # wallpaper_position.h, which the daemon and the app include too.
        ${CMAKE_CURRENT_SOURCE_DIR}/../shared
        ${Vulkan_INCLUDE_DIRS}
        ${STB_INCLUDE_DIR}
        ${VMA_INCLUDE_DIR}
    PRIVATE
        ${PIPEWIRE_INCLUDE_DIRS}
)

target_link_libraries(wallpaperx-renderer
    PUBLIC
        Vulkan::Vulkan
        ${CMAKE_DL_LIBS}
        PkgConfig::LIBAV
        ${PIPEWIRE_LIBRARIES}
        ${FFTW3_LIBRARIES}
        ${SHADERC_LIBRARIES}
        nlohmann_json::nlohmann_json
)

target_compile_options(wallpaperx-renderer PRIVATE
    ${PIPEWIRE_CFLAGS_OTHER}
    ${FFTW3_CFLAGS_OTHER}
    ${SHADERC_CFLAGS_OTHER}
)

# --------------------------------------------------------------------------- #
# Status
# --------------------------------------------------------------------------- #

message(STATUS "wallpaperx-renderer configured")
message(STATUS "  Vulkan:   ${Vulkan_VERSION}")
message(STATUS "  ffmpeg:   libavcodec ${LIBAV_libavcodec_VERSION}")
message(STATUS "  PipeWire: ${PIPEWIRE_VERSION}")
message(STATUS "  FFTW3:    ${FFTW3_VERSION}")
message(STATUS "  shaderc:  ${SHADERC_VERSION}")
message(STATUS "  VMA:      vendored (third_party/vk_mem_alloc.h)")
if(NOT BUILD_TESTING)
    message(STATUS "  Tests:    not built (BUILD_TESTING=OFF)")
elseif(WALLPAPERX_LAVAPIPE_ICD)
    message(STATUS "  Lavapipe: found (${WALLPAPERX_LAVAPIPE_ICD}) -- lavapipe ctest pass enabled")
else()
    message(STATUS "  Lavapipe: not found -- lavapipe ctest pass skipped (optional; pacman -S vulkan-swrast to enable)")
endif()

set(SHADER_OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/shaders)
file(MAKE_DIRECTORY ${SHADER_OUTPUT_DIR})

# Consumers built via add_subdirectory (the backend daemon) need this path at runtime
# to hand StaticRenderer a shader directory. A plain set() would not escape this
# scope, and hardcoding "<backend build>/renderer/shaders" on the other side would
# duplicate a layout only this file decides. INTERNAL rather than PARENT_SCOPE so it
# also works when the renderer is configured standalone (no parent to set).
set(WALLPAPERX_SHADER_OUTPUT_DIR ${SHADER_OUTPUT_DIR} CACHE INTERNAL
    "Directory holding the renderer's compiled SPIR-V")

set(SHADER_SPV_FILES "")
foreach(SHADER_SRC fullscreen.vert fullscreen_set.frag fullscreen_heap.frag ycbcr_convert.vert ycbcr_convert.frag ycbcr_draw.frag)
    set(SHADER_SPV ${SHADER_OUTPUT_DIR}/${SHADER_SRC}.spv)
    add_custom_command(
        OUTPUT ${SHADER_SPV}
        COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.3 -o ${SHADER_SPV} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SHADER_SRC}
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SHADER_SRC}
        COMMENT "Compiling shader ${SHADER_SRC}"
        VERBATIM
    )
    list(APPEND SHADER_SPV_FILES ${SHADER_SPV})
endforeach()

add_custom_target(wallpaperx-shaders DEPENDS ${SHADER_SPV_FILES})
# For the backend's daemon bundle, which copies them: a target dependency orders a build but never
# re-runs a rule when a file changes.
set(WALLPAPERX_SHADER_SPV_FILES ${SHADER_SPV_FILES} CACHE INTERNAL "The renderer's compiled SPIR-V files")

# Nothing a build without tests needs may come below this line.
if(NOT BUILD_TESTING)
    return()
endif()

# Where every probe that writes a PNG fixture puts it. Captured once, and used inside
# wallpaperx_add_shader_probe() below instead of ${CMAKE_CURRENT_BINARY_DIR}: the function
# expands its body at call time, so a future call from another add_subdirectory scope
# would otherwise silently point that probe's assets at a different directory.
set(WALLPAPERX_RENDERER_TEST_ASSET_DIR ${CMAKE_CURRENT_BINARY_DIR}/test_assets)

# The recipe every shader+asset probe needs, in one place. Four blocks used to repeat it
# character for character, so a change to the asset layout or the shader output path had
# to be made in lockstep in four places and a missed one produces a probe that silently
# reads a stale shader or writes into the previous layout.
#
# No option for the tests/ include path deliberately: quoted includes resolve relative to
# the including file, and every probe source lives in tests/, so none of them needs one.
function(wallpaperx_add_shader_probe target source)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE wallpaperx-renderer)
    add_dependencies(${target} wallpaperx-shaders)
    target_compile_definitions(${target} PRIVATE
        WALLPAPERX_SHADER_DIR="${SHADER_OUTPUT_DIR}"
        WALLPAPERX_TEST_IMAGE_DIR="${WALLPAPERX_RENDERER_TEST_ASSET_DIR}"
    )
endfunction()

add_executable(wallpaperx-device-probe tests/device_probe.cpp)
target_link_libraries(wallpaperx-device-probe PRIVATE wallpaperx-renderer)

add_executable(wallpaperx-tier-selection-test tests/tier_selection_test.cpp)
target_link_libraries(wallpaperx-tier-selection-test PRIVATE wallpaperx-renderer)

add_executable(wallpaperx-memory-export-test tests/memory_export_test.cpp)
target_link_libraries(wallpaperx-memory-export-test PRIVATE wallpaperx-renderer)

add_executable(wallpaperx-gpu-fault-test tests/gpu_fault_test.cpp)
target_link_libraries(wallpaperx-gpu-fault-test PRIVATE wallpaperx-renderer)

add_executable(wallpaperx-device-affinity-probe tests/device_affinity_probe.cpp)
target_link_libraries(wallpaperx-device-affinity-probe PRIVATE wallpaperx-renderer)

wallpaperx_add_shader_probe(wallpaperx-static-renderer-probe tests/static_renderer_probe.cpp)

# S4.9's probe interposes malloc/calloc/realloc to see stb_image's pixel allocation, and
# fopen to make the file change between stbi_info() and stbi_load() for the post-load
# re-check. Its assets -- mostly header-only stubs, one per budget edge, plus a
# deliberately mode-000 one -- share WALLPAPERX_TEST_IMAGE_DIR with static_renderer_probe,
# frame_export_probe
# and modifier_roundtrip_probe -- the bounds_ filename prefix is the ONLY thing keeping
# them apart, so keep that prefix on anything added here and do not add directory-scoped
# cleanup (a remove_all or a glob) to any of these probes: they hold different
# RESOURCE_LOCKs and can run concurrently under `ctest -jN`.
wallpaperx_add_shader_probe(wallpaperx-image-bounds-probe tests/image_bounds_probe.cpp)

# The probe's malloc interposition cannot coexist with a sanitizer runtime that replaces
# the allocator: the executable's strong malloc wins the link and hands out glibc pointers
# that the sanitizer's free() then operates on. The process dies before main -- a SEGV
# under TSan, "LeakSanitizer: CHECK failed: lsan_interceptors.cpp:83" and exit 23 under
# LSan. The probe compiles its instrument out and exits 77 (Skipped) when this is 0.
#
# Decided here rather than from predefined macros in the source, because that enumeration
# cannot be completed: GCC defines no macro at all for -fsanitize=leak (checked with -dM
# -E on gcc 16), so `-DWALLPAPERX_SANITIZE=leak` crashed instead of skipping -- observed,
# then fixed by this line. The definition lands on the
# target, so both the image_bounds_probe and image_bounds_probe_lavapipe entries are
# covered by this one line. Any non-empty value counts -- UBSan does not replace the
# allocator and could in principle still run the probe, but an allowlist of sanitizer
# names is the same maintenance burden that produced the bug, and over-skipping announces
# itself as a ctest Skip with the probe's printed reason.
if(WALLPAPERX_SANITIZE)
    target_compile_definitions(wallpaperx-image-bounds-probe PRIVATE WALLPAPERX_ALLOCATION_INSTRUMENT=0)
endif()

add_executable(wallpaperx-descriptor-allocator-probe tests/descriptor_allocator_probe.cpp)
target_link_libraries(wallpaperx-descriptor-allocator-probe PRIVATE wallpaperx-renderer)

# tests/support/ holds header-only test scaffolding shared with backend/tests -- kept
# out of the renderer library because nothing WallpaperX ships CPU-maps an exported
# frame; only a test needs to. It needs no include path: the probes reach it by quoted
# include, which resolves relative to the including file.
wallpaperx_add_shader_probe(wallpaperx-frame-export-probe tests/frame_export_probe.cpp)

wallpaperx_add_shader_probe(wallpaperx-modifier-roundtrip-probe tests/modifier_roundtrip_probe.cpp)

# Interposes vkCmdPipelineBarrier to read back the ownership-transfer barriers the export
# and the next render actually submitted. Unlike image_bounds_probe's malloc instrument
# this coexists with every sanitizer -- it replaces a Vulkan entry point, not the
# allocator -- so it needs no WALLPAPERX_SANITIZE opt-out.
wallpaperx_add_shader_probe(wallpaperx-ownership-transfer-probe tests/ownership_transfer_probe.cpp)

# The exporter's half of the dma_buf modifier negotiation the daemon's SetImportModifiers
# drives. Forces the dma_buf handle type itself (see its main()), so it runs on this GPU as
# well as on Lavapipe.
wallpaperx_add_shader_probe(wallpaperx-consumer-modifier-probe tests/consumer_modifier_probe.cpp)

# The acquire descriptor the exporter hands a consumer: that it is already signalled when it is
# handed over, and that each hand-over gets a payload of its own. It imports the descriptor back
# onto the same device and waits on it with a bounded fence timeout, so a defect reports as a
# failing check rather than as a ctest timeout.
wallpaperx_add_shader_probe(wallpaperx-frame-acquire-probe tests/frame_acquire_probe.cpp)

# Which image of a monitor's ring the next render is aimed at, and that holding one really
# does protect its pixels. Reads the held image back through Vulkan rather than through a
# CPU mapping of its exported fd, so it answers on the opaque-fd GPU as well as on Lavapipe.
# Writes ring_*.png into the shared asset directory -- keep that prefix.
wallpaperx_add_shader_probe(wallpaperx-target-ring-probe tests/target_ring_probe.cpp)

# Whether a descriptor the GPU may still be reading can be rewritten. Interposes
# vkWaitForFences, vkQueueSubmit and vkResetFences so "did the allocator have to wait?" is
# answered by the driver rather than by Device::hasCompleted() -- the function a mutation
# aimed at this fix would poison, taking any oracle routed through it along with it. Like
# ownership_transfer_probe it replaces Vulkan entry points and not the allocator, so it
# needs no WALLPAPERX_SANITIZE opt-out. No shaders and no PNG fixture, hence no lock.
add_executable(wallpaperx-descriptor-inflight-probe tests/descriptor_inflight_probe.cpp)
target_link_libraries(wallpaperx-descriptor-inflight-probe PRIVATE wallpaperx-renderer)

# usableDrmModifiers()'s tiling-feature filter and its reach into Memory::createExportableImage.
add_executable(wallpaperx-modifier-filter-probe tests/modifier_filter_probe.cpp)
target_link_libraries(wallpaperx-modifier-filter-probe PRIVATE wallpaperx-renderer)

# Which queue and fence results latch Device::lost(). Interposes vkQueueSubmit,
# vkWaitForFences and vkGetFenceStatus to hand the Device a scripted result, since no driver
# loses a device on demand. No shaders and no fixture.
add_executable(wallpaperx-device-lost-probe tests/device_lost_probe.cpp)
target_link_libraries(wallpaperx-device-lost-probe PRIVATE wallpaperx-renderer)

# --------------------------------------------------------------------------- #
# Video fixtures for the decoder probe
# --------------------------------------------------------------------------- #
#
# Built with the ffmpeg command line rather than checked in: the files are derived, and each one
# exists to make a specific decision come out a specific way, which a filename cannot record but a
# generating command can. They are also tiny (one second at 320x240) and regenerating them is
# cheaper than reviewing a binary in a diff.
#
# The command line is optional. Where it is missing nothing is generated and the probe reports a
# named skip; the alternative -- refusing to configure -- would make a full ffmpeg install a build
# requirement for a project that only links the libraries.
set(WALLPAPERX_VIDEO_ASSET_DIR ${CMAKE_CURRENT_BINARY_DIR}/video_assets)
find_program(WALLPAPERX_FFMPEG_EXECUTABLE ffmpeg)
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    file(MAKE_DIRECTORY ${WALLPAPERX_VIDEO_ASSET_DIR})
    set(WALLPAPERX_VIDEO_ASSETS "")
    # name;extra encoder arguments. The height of 238 in the first is deliberate: H.264 codes in
    # 16-pixel macroblocks, so the coded picture is 320x240 and two rows are cropped -- which is
    # what makes "the visible rectangle is read, not assumed" a question with a wrong answer.
    # 10-bit H.264 is what this decoder refuses outright, so it is the cheapest way to make the
    # hardware say no; mpeg4 is a codec no Vulkan decode queue advertises.
    set(WALLPAPERX_VIDEO_RECIPES
        "h264_crop.mp4|-f lavfi -i testsrc2=size=320x238:rate=10:duration=1|-c:v libx264 -pix_fmt yuv420p -profile:v baseline -g 5 -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv"
        "h264_10bit.mp4|-f lavfi -i testsrc2=size=320x240:rate=10:duration=1|-c:v libx264 -pix_fmt yuv420p10le -profile:v high10 -g 5"
        "mpeg4.avi|-f lavfi -i testsrc2=size=320x240:rate=10:duration=1|-c:v mpeg4 -g 5"
        "h264_raw.h264|-f lavfi -i testsrc2=size=320x240:rate=10:duration=2|-c:v libx264 -pix_fmt yuv420p -profile:v baseline -g 5 -bsf:v h264_mp4toannexb -f h264"
        "audio_only.m4a|-f lavfi -i sine=frequency=440:duration=1|-c:a aac"
        # Declared ends: Matroska carries only the container duration;
        # the MP4's sound outlasts its video, so the container's duration is not the video's.
        "declared_container_end.mkv|-f lavfi -i testsrc2=size=320x240:rate=10:duration=2|-c:v libx264 -pix_fmt yuv420p -profile:v baseline -g 5"
        "declared_stream_wins.mp4|-f lavfi -i testsrc2=size=320x240:rate=10:duration=2 -f lavfi -i sine=frequency=440:duration=3|-c:v libx264 -pix_fmt yuv420p -profile:v baseline -g 5 -c:a aac"
        # A Matroska file starting at 5 s: FFmpeg writes its container duration as the last end (7 s).
        "declared_offset_end.mkv|-f lavfi -i testsrc2=size=320x240:rate=10:duration=2|-c:v libx264 -pix_fmt yuv420p -profile:v baseline -g 5 -output_ts_offset 5"
        "declared_offset_end.webm|-f lavfi -i testsrc2=size=320x240:rate=10:duration=2|-c:v libvpx-vp9 -deadline realtime -g 5 -output_ts_offset 5"
    )
    foreach(RECIPE ${WALLPAPERX_VIDEO_RECIPES})
        string(REPLACE "|" ";" RECIPE_PARTS "${RECIPE}")
        list(GET RECIPE_PARTS 0 ASSET_NAME)
        list(GET RECIPE_PARTS 1 ASSET_INPUT)
        list(GET RECIPE_PARTS 2 ASSET_ENCODE)
        separate_arguments(ASSET_INPUT UNIX_COMMAND "${ASSET_INPUT}")
        separate_arguments(ASSET_ENCODE UNIX_COMMAND "${ASSET_ENCODE}")
        add_custom_command(
            OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/${ASSET_NAME}
            COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error ${ASSET_INPUT} ${ASSET_ENCODE}
                    ${WALLPAPERX_VIDEO_ASSET_DIR}/${ASSET_NAME}
            COMMENT "Generating video fixture ${ASSET_NAME}"
            VERBATIM
        )
        list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/${ASSET_NAME})
    endforeach()

    # The colour conversion probe's fixtures. Tags are set with the setparams filter, never with
    # -color_primaries / -color_trc: libx264 drops those two silently, which produced streams that
    # looked tagged and decoded untagged. SMPTE HD bars give large flat saturated regions, which is
    # where colour is compared. The edge fixtures pad the picture in red and crop the red away, so
    # reading past the visible rectangle is visible; the 4:2:0 _hw pair crops whole macroblocks at a
    # low quantiser with deblocking off, so the hardware decoder's lossy output stays flat at the edge,
    # and the 4:4:4 _hw pair is lossless H.265, which a hardware decoder takes at any crop offset.
    set(BT709 "colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv")
    set(BARS "-f lavfi -i smptehdbars=size=320x240:rate=10:duration=1")
    # Ramps for the placement entry: red rises with x and green with y, so a drawn pixel names the
    # position it was sampled from. Lossless 10-bit 4:4:4 keeps the round trip through Y'CbCr well
    # inside a code; H.265 cannot code 512x2, so that one is H.264.
    set(RAMP "-vf format=gbrp16le,geq=r=65535*X/(W-1):g=65535*Y/(H-1):b=32896,scale=out_color_matrix=bt709:out_range=tv,format=yuv444p10le,setparams=${BT709}")
    # static_renderer_probe's video twins of its PNG fixtures: lossless H.264, which codes the 2-texel
    # sides H.265 cannot. The agree_ pair's blue marks the texels outside [4, 20) of the long axis;
    # floor(abs(...)/8) is the comma-free form of that test, as separate_arguments eats escapes.
    set(RAMP_TAIL "scale=out_color_matrix=bt709:out_range=tv,format=yuv444p10le,setparams=${BT709}")
    set(STILL_TWIN "-c:v libx264 -qp 0 -g 5")
    set(WALLPAPERX_CONVERTER_RECIPES
        "conv_709_tv.mp4|${BARS}|-vf format=yuv420p,setparams=${BT709} -c:v libx264 -threads 1 -g 5"
        "conv_709_as_601.mp4|${BARS}|-vf format=yuv420p,setparams=colorspace=smpte170m:color_primaries=bt709:color_trc=bt709:range=tv -c:v libx264 -threads 1 -g 5"
        "conv_601_pc.mp4|${BARS}|-vf format=yuv420p,setparams=colorspace=smpte170m:color_primaries=smpte170m:color_trc=smpte170m:range=pc -c:v libx264 -g 5"
        "conv_709_tv_10bit.mp4|${BARS}|-vf format=yuv420p10le,setparams=${BT709} -c:v libx264 -profile:v high10 -g 5"
        "conv_709_tv_422.mp4|${BARS}|-vf format=yuv422p,setparams=${BT709} -c:v libx264 -g 5"
        "conv_709_tv_444.mp4|${BARS}|-vf format=yuv444p,setparams=${BT709} -c:v libx264 -g 5"
        "conv_hevc10.mp4|${BARS}|-vf format=yuv420p10le,setparams=${BT709} -c:v libx265 -x265-params log-level=error -g 5"
        "conv_hevc444.mp4|${BARS}|-vf format=yuv444p,setparams=${BT709} -c:v libx265 -x265-params log-level=error -g 5"
        "conv_hevc444_10.mp4|${BARS}|-vf format=yuv444p10le,setparams=${BT709} -c:v libx265 -x265-params log-level=error -g 5"
        "conv_hevc444_12.mp4|${BARS}|-vf format=yuv444p12le,setparams=${BT709} -c:v libx265 -x265-params log-level=error -g 5"
        "edge_offset_420.mp4|-f lavfi -i smptehdbars=size=312x230:rate=10:duration=0.5|-vf pad=w=320:h=240:x=4:y=6:color=red,format=yuv420p,setparams=${BT709} -c:v libx264 -qp 0 -g 5 -bsf:v h264_metadata=crop_left=4:crop_right=4:crop_top=6:crop_bottom=4"
        "edge_corner_420.mp4|-f lavfi -i smptehdbars=size=314x236:rate=10:duration=0.5|-vf pad=w=320:h=240:x=0:y=0:color=red,format=yuv420p,setparams=${BT709} -c:v libx264 -qp 0 -g 5 -bsf:v h264_metadata=crop_right=6:crop_bottom=4"
        "edge_offset_422.mp4|-f lavfi -i smptehdbars=size=312x232:rate=10:duration=0.5|-vf format=yuv422p,pad=w=320:h=240:x=4:y=3:color=red,setparams=${BT709} -c:v libx264 -qp 0 -g 5 -bsf:v h264_metadata=crop_left=4:crop_right=4:crop_top=3:crop_bottom=5"
        "edge_offset_444.mp4|-f lavfi -i smptehdbars=size=314x232:rate=10:duration=0.5|-vf format=yuv444p,crop=313:231:0:0,pad=w=320:h=240:x=3:y=5:color=red,setparams=${BT709} -c:v libx264 -qp 0 -g 5 -bsf:v h264_metadata=crop_left=3:crop_right=4:crop_top=5:crop_bottom=4"
        "edge_offset_420_hw.mp4|-f lavfi -i smptehdbars=size=288x208:rate=10:duration=0.5|-vf pad=w=320:h=240:x=16:y=16:color=red,format=yuv420p,setparams=${BT709} -c:v libx264 -qp 2 -x264-params no-deblock=1 -g 5 -bsf:v h264_metadata=crop_left=16:crop_right=16:crop_top=16:crop_bottom=16"
        "edge_corner_420_hw.mp4|-f lavfi -i smptehdbars=size=304x224:rate=10:duration=0.5|-vf pad=w=320:h=240:x=0:y=0:color=red,format=yuv420p,setparams=${BT709} -c:v libx264 -qp 2 -x264-params no-deblock=1 -g 5 -bsf:v h264_metadata=crop_right=16:crop_bottom=16"
        "edge_offset_444_hw.mp4|-f lavfi -i smptehdbars=size=314x232:rate=10:duration=0.5|-vf format=yuv444p,crop=313:231:0:0,pad=w=320:h=240:x=3:y=5:color=red,setparams=${BT709} -c:v libx265 -x265-params log-level=error:lossless=1 -g 5 -bsf:v hevc_metadata=crop_left=3:crop_right=4:crop_top=5:crop_bottom=4"
        "edge_offset_444_10_hw.mp4|-f lavfi -i smptehdbars=size=314x232:rate=10:duration=0.5|-vf format=yuv444p10le,crop=313:231:0:0,pad=w=320:h=240:x=3:y=5:color=red,setparams=${BT709} -c:v libx265 -x265-params log-level=error:lossless=1 -g 5 -bsf:v hevc_metadata=crop_left=3:crop_right=4:crop_top=5:crop_bottom=4"
        "tag_p3.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=colorspace=bt709:color_primaries=smpte432:color_trc=bt709:range=tv -c:v libx264"
        "tag_bt470m.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=colorspace=bt709:color_primaries=bt470m:color_trc=bt709:range=tv -c:v libx264"
        "tag_linear.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=linear:range=tv -c:v libx264"
        "tag_pq.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=smpte2084:range=tv -c:v libx264"
        "tag_hlg.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=arib-std-b67:range=tv -c:v libx264"
        "tag_bt2020.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=colorspace=bt2020nc:color_primaries=bt2020:color_trc=bt2020-10:range=tv -c:v libx264"
        "tag_bt2020_matrix.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=colorspace=bt2020nc:color_primaries=bt709:color_trc=bt709:range=tv -c:v libx264"
        "tag_bt709.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=${BT709} -c:v libx264"
        "tag_srgb.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=iec61966-2-1:range=tv -c:v libx264"
        "tag_smpte170m.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=colorspace=smpte170m:color_primaries=smpte170m:color_trc=smpte170m:range=tv -c:v libx264"
        "tag_bt2020_10_transfer.mp4|-f lavfi -i testsrc2=size=64x48:rate=10:duration=0.3|-vf format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt2020-10:range=tv -c:v libx264"
        "shape_part_large.h264|-f lavfi -i smptehdbars=size=320x240:rate=10:duration=0.5|-vf format=yuv420p,setparams=${BT709} -c:v libx264 -g 5 -bsf:v h264_mp4toannexb -f h264"
        "shape_part_small.h264|-f lavfi -i smptehdbars=size=160x120:rate=10:duration=0.5|-vf format=yuv420p,setparams=${BT709} -c:v libx264 -g 5 -bsf:v h264_mp4toannexb -f h264"
        "ramp_512x256.mp4|-f lavfi -i color=c=black:size=512x256:rate=10:duration=0.3|${RAMP} -c:v libx265 -x265-params log-level=error:lossless=1 -g 5"
        "ramp_256x512.mp4|-f lavfi -i color=c=black:size=256x512:rate=10:duration=0.3|${RAMP} -c:v libx265 -x265-params log-level=error:lossless=1 -g 5"
        "ramp_256x256.mp4|-f lavfi -i color=c=black:size=256x256:rate=10:duration=0.3|${RAMP} -c:v libx265 -x265-params log-level=error:lossless=1 -g 5"
        "ramp_512x2.mp4|-f lavfi -i color=c=black:size=512x2:rate=10:duration=0.3|${RAMP} -c:v libx264 -qp 0 -g 5"
        "ramp_mirror_pq_512x256.mp4|-f lavfi -i color=c=black:size=512x256:rate=10:duration=0.3|-vf format=gbrp16le,geq=r=65535*(W-1-X)/(W-1):g=65535*Y/(H-1):b=32896,scale=out_color_matrix=bt709:out_range=tv,format=yuv444p10le,setparams=colorspace=bt709:color_primaries=bt709:color_trc=smpte2084:range=tv -c:v libx265 -x265-params log-level=error:lossless=1 -g 5"
        "still_ramp_64x32.mp4|-f lavfi -i color=c=black:size=64x32:rate=10:duration=0.3|${RAMP} ${STILL_TWIN}"
        "still_ramp_50x30.mp4|-f lavfi -i color=c=black:size=50x30:rate=10:duration=0.3|${RAMP} ${STILL_TWIN}"
        "still_ramp_16x8.mp4|-f lavfi -i color=c=black:size=16x8:rate=10:duration=0.3|${RAMP} ${STILL_TWIN}"
        "still_ramp_1000x2.mp4|-f lavfi -i color=c=black:size=1000x2:rate=10:duration=0.3|${RAMP} ${STILL_TWIN}"
        "still_ramp_2x1000.mp4|-f lavfi -i color=c=black:size=2x1000:rate=10:duration=0.3|${RAMP} ${STILL_TWIN}"
        "still_agree_wide_24x12.mp4|-f lavfi -i color=c=black:size=24x12:rate=10:duration=0.3|-vf format=gbrp16le,geq=r=65535*X/(W-1):g=65535*Y/(H-1):b=65535*floor(abs(X-11.5)/8),${RAMP_TAIL} ${STILL_TWIN}"
        "still_agree_tall_12x24.mp4|-f lavfi -i color=c=black:size=12x24:rate=10:duration=0.3|-vf format=gbrp16le,geq=r=65535*X/(W-1):g=65535*Y/(H-1):b=65535*floor(abs(Y-11.5)/8),${RAMP_TAIL} ${STILL_TWIN}"
        "shape_part_pq.h264|-f lavfi -i smptehdbars=size=320x240:rate=10:duration=0.5|-vf format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=smpte2084:range=tv -c:v libx264 -g 5 -bsf:v h264_mp4toannexb -f h264"
    )
    foreach(RECIPE ${WALLPAPERX_CONVERTER_RECIPES})
        string(REPLACE "|" ";" RECIPE_PARTS "${RECIPE}")
        list(GET RECIPE_PARTS 0 ASSET_NAME)
        list(GET RECIPE_PARTS 1 ASSET_INPUT)
        list(GET RECIPE_PARTS 2 ASSET_ENCODE)
        separate_arguments(ASSET_INPUT UNIX_COMMAND "${ASSET_INPUT}")
        separate_arguments(ASSET_ENCODE UNIX_COMMAND "${ASSET_ENCODE}")
        add_custom_command(
            OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/${ASSET_NAME}
            COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error ${ASSET_INPUT} ${ASSET_ENCODE}
                    ${WALLPAPERX_VIDEO_ASSET_DIR}/${ASSET_NAME}
            COMMENT "Generating video fixture ${ASSET_NAME}"
            VERBATIM
        )
        list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/${ASSET_NAME})
    endforeach()
    # Two elementary streams back to back: a picture that changes size, and one whose transfer
    # changes to PQ at the same size. Raw Annex B concatenates byte for byte.
    foreach(PAIR "shape_resize.h264|shape_part_large.h264|shape_part_small.h264"
                 "shape_tags.h264|shape_part_large.h264|shape_part_pq.h264")
        string(REPLACE "|" ";" PAIR_PARTS "${PAIR}")
        list(GET PAIR_PARTS 0 PAIR_NAME)
        list(GET PAIR_PARTS 1 PAIR_FIRST)
        list(GET PAIR_PARTS 2 PAIR_SECOND)
        add_custom_command(
            OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/${PAIR_NAME}
            COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                    -i "concat:${WALLPAPERX_VIDEO_ASSET_DIR}/${PAIR_FIRST}|${WALLPAPERX_VIDEO_ASSET_DIR}/${PAIR_SECOND}"
                    -c copy -f h264 ${WALLPAPERX_VIDEO_ASSET_DIR}/${PAIR_NAME}
            DEPENDS ${WALLPAPERX_VIDEO_ASSET_DIR}/${PAIR_FIRST} ${WALLPAPERX_VIDEO_ASSET_DIR}/${PAIR_SECOND}
            COMMENT "Generating video fixture ${PAIR_NAME}"
            VERBATIM
        )
        list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/${PAIR_NAME})
    endforeach()

    # Counter fixtures: each picture draws its own frame number, which support/picture_counter.h
    # reads back, so a probe identifies a shown picture by its pixels and never by the timestamps
    # or packet numbers the decoder decides from. Sized so a resume's cost is visible without a slow
    # suite: 320 pictures with a keyframe every 24 puts a late failure twelve keyframe intervals in.
    # Scene-cut keyframes are off so the interval is the recipe's. OFFSET starts a segment's count
    # elsewhere, so two segments joined together still name every picture once. Commas are escaped
    # for the filtergraph, and the backslash doubled for CMake.
    set(COUNTER_BITS "if(lt(2*Y\\,H)\\,if(lt(2*X\\,W)\\,if(bitand(N+OFFSET\\,pow(2\\,floor(8*X/W)+4*floor(6*Y/H)))\\,235\\,16)\\,if(bitand(N+OFFSET\\,pow(2\\,floor(8*X/W)-4+4*floor(6*Y/H)))\\,16\\,235))\\,128)")
    set(COUNTER_H264 "-c:v libx264 -threads 1 -crf 18 -keyint_min 24 -g 24 -sc_threshold 0")
    set(COUNTER_H264_RAW "${COUNTER_H264} -bf 3 -bsf:v h264_mp4toannexb -f h264")
    set(COUNTER_HEVC_RAW "-c:v libx265 -x265-params log-level=error:keyint=24:min-keyint=24:scenecut=0:bframes=3 -bsf:v hevc_mp4toannexb -f hevc")
    set(COUNTER_H264_OPENGOP "-c:v libx264 -threads 1 -crf 18 -keyint_min 48 -g 48 -sc_threshold 0 -bf 3 -x264-params open-gop=1:b-adapt=0")
    set(COUNTER_GAP "-c:v libx264 -threads 1 -crf 18 -keyint_min 30 -g 30 -sc_threshold 0 -bf 0")
    set(COUNTER_HEVC_OPENGOP "-c:v libx265 -x265-params log-level=error:keyint=48:min-keyint=48:scenecut=0:bframes=3:b-adapt=0:open-gop=1")
    set(COUNTER_GAP_BF "-c:v libx264 -threads 1 -crf 18 -keyint_min 30 -g 30 -sc_threshold 0 -bf 3 -x264-params b-pyramid=normal:b-adapt=0:ref=1")
    # The size-change parts: one second each, the count continuing across the parts of a join. 160x120
    # HEVC is below what this GPU decodes, so that join's middle is a refusal.
    set(WALLPAPERX_SIZE_CHANGE_PARTS
        "counter_grow_small.h264|160x120|30|1|0|${COUNTER_H264_RAW}"
        "counter_grow_large.h264|320x240|30|1|30|${COUNTER_H264_RAW}"
        "counter_back_large.h264|320x240|30|1|60|${COUNTER_H264_RAW}"
        "counter_big_0.h264|640x480|30|1|0|${COUNTER_H264_RAW}"
        "counter_big_30.h264|320x240|30|1|30|${COUNTER_H264_RAW}"
        "counter_big_60.h264|640x480|30|1|60|${COUNTER_H264_RAW}"
        "counter_sg_0.ts|320x240|30|1|0|${COUNTER_H264} -bf 3 -f mpegts"
        "counter_sg_30.ts|160x120|30|1|30|${COUNTER_H264} -bf 3 -f mpegts"
        "counter_sg_60.ts|320x240|30|1|60|${COUNTER_H264} -bf 3 -f mpegts"
        "counter_sg_0.hevc|320x240|30|1|0|${COUNTER_HEVC_RAW}"
        "counter_sg_30.hevc|160x120|30|1|30|${COUNTER_HEVC_RAW}"
        "counter_sg_60.hevc|320x240|30|1|60|${COUNTER_HEVC_RAW}"
        "counter_big_0.hevc|640x480|30|1|0|${COUNTER_HEVC_RAW}"
        "counter_big_30.hevc|320x240|30|1|30|${COUNTER_HEVC_RAW}"
        "counter_big_60.hevc|640x480|30|1|60|${COUNTER_HEVC_RAW}"
    )
    # AV1 only where the command line has an encoder for it; without one the probe names the fixture as
    # not generated and skips. counter_tiny.obu drops to 160x120, below AV1's 128x128 decode minimum on
    # this GPU in height; counter_grow.obu grows past the images ffmpeg made for its first size.
    execute_process(COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -hide_banner -encoders
                    OUTPUT_VARIABLE WALLPAPERX_FFMPEG_ENCODERS ERROR_QUIET)
    set(WALLPAPERX_SIZE_CHANGE_JOINS "")
    set(WALLPAPERX_AV1_START_RECIPES "")
    if(WALLPAPERX_FFMPEG_ENCODERS MATCHES "libaom-av1")
        # An AV1 file with key frames part way in, for a start on the device; 320x240 because AV1 decodes
        # nothing under 128 pictures high here.
        set(COUNTER_AV1 "-c:v libaom-av1 -cpu-used 8 -g 24 -keyint_min 24")
        set(WALLPAPERX_AV1_START_RECIPES "counter_av1.mp4|320x240|30|4|0|${COUNTER_AV1}")
        set(COUNTER_AV1_RAW "${COUNTER_AV1} -f obu")
        list(APPEND WALLPAPERX_SIZE_CHANGE_PARTS
            "counter_big_0.obu|640x480|30|1|0|${COUNTER_AV1_RAW}"
            "counter_big_30.obu|320x240|30|1|30|${COUNTER_AV1_RAW}"
            "counter_big_60.obu|640x480|30|1|60|${COUNTER_AV1_RAW}"
            "counter_tiny_30.obu|160x120|30|1|30|${COUNTER_AV1_RAW}"
            "counter_av1_small_0.obu|320x240|30|1|0|${COUNTER_AV1_RAW}"
            "counter_av1_large_30.obu|640x480|30|1|30|${COUNTER_AV1_RAW}")
        list(APPEND WALLPAPERX_SIZE_CHANGE_JOINS "counter_big.obu|counter_big_0.obu|counter_big_30.obu|counter_big_60.obu"
             "counter_tiny.obu|counter_big_0.obu|counter_tiny_30.obu|counter_big_60.obu"
             "counter_grow.obu|counter_av1_small_0.obu|counter_av1_large_30.obu")
    else()
        message(STATUS "  ffmpeg CLI: no libaom-av1 encoder -- the AV1 size-change fixture is not generated")
    endif()
    # VP9, whose decoder applies no skip level, for the deepest level the decoder offers it.
    set(WALLPAPERX_VP9_RECIPES "")
    if(WALLPAPERX_FFMPEG_ENCODERS MATCHES "libvpx-vp9")
        set(WALLPAPERX_VP9_RECIPES "counter_vp9.webm|128x96|30|1|0|-c:v libvpx-vp9 -deadline realtime -cpu-used 8 -g 24")
    else()
        message(STATUS "  ffmpeg CLI: no libvpx-vp9 encoder -- the VP9 fixture is not generated")
    endif()
    # name|size|pictures per second|seconds|offset|encoder arguments
    set(WALLPAPERX_COUNTER_RECIPES
        ${WALLPAPERX_SIZE_CHANGE_PARTS}
        "counter_long.mp4|320x240|30|10.667|0|${COUNTER_H264} -bf 3"
        # The first 100 pictures of counter_long.mp4, encoded alike: a file replaced in place by a shorter
        # one, which a position from the longer file lies past the end of.
        "counter_long_cut.mp4|320x240|30|3.334|0|${COUNTER_H264} -bf 3"
        "counter_short.mp4|320x240|10|2|0|${COUNTER_H264} -bf 3"
        "counter_bframes.h264|320x240|30|3|0|${COUNTER_H264} -bf 3 -bsf:v h264_mp4toannexb -f h264"
        "counter_seg.ts|320x240|30|4|0|${COUNTER_H264} -bf 3 -f mpegts"
        "counter_jump_a.ts|320x240|30|2|0|${COUNTER_H264} -bf 0 -f mpegts"
        "counter_jump_b.ts|320x240|30|2|1000|${COUNTER_H264} -bf 0 -f mpegts"
        # The same jump with B pictures, which the frame-rate grid can leave out: thinning starts in the first
        # half, whose timestamps rise, and goes on past the jump back.
        "counter_jump_bf_a.ts|320x240|30|2|0|${COUNTER_H264} -bf 3 -f mpegts"
        "counter_jump_bf_b.ts|320x240|30|2|1000|${COUNTER_H264} -bf 3 -f mpegts"
        # 120 a second with B pictures nothing references; the second has every other packet's timestamp moved
        # 1.5 pictures later, so decoded pictures' timestamps fall out of order and ffmpeg times them by their
        # decode times instead. Judged by packet timestamps, the 60 a second grid would then leave out B
        # pictures it shows by those times.
        "counter_rate120.mp4|320x240|120|4|0|${COUNTER_H264} -bf 3 -b-pyramid none"
        "counter_rate120_moved.mp4|320x240|120|4|0|${COUNTER_H264} -bf 3 -b-pyramid none -bsf:v setts=pts=PTS+(N-2*trunc(N/2))*DURATION*3/2"
        "counter_repeat.mkv|320x240|30|2|0|${COUNTER_H264} -bf 0 -bsf:v setts=pts=2*trunc(N/2)+2:dts=N -f matroska"
        "counter_resize_large.h264|320x240|30|1|0|${COUNTER_H264} -bf 3 -bsf:v h264_mp4toannexb -f h264"
        "counter_resize_small.h264|160x120|30|1|30|${COUNTER_H264} -bf 3 -bsf:v h264_mp4toannexb -f h264"
        "counter_bf2.mkv|320x240|30|2|0|${COUNTER_H264} -bf 2 -f matroska"
        # Open GOP: keyframes after the first do not reset the decoder (H.264 non-IDR I pictures with a
        # recovery point, HEVC CRA pictures), and the B pictures after each in decode order are shown
        # before it. A fixed B pattern and a 48-picture interval, so a seek moved a second early still
        # lands inside the group before a keyframe; the probe asserts the layout. The MP4s index those
        # keyframes as sync samples, so their seeks land on them directly.
        "counter_opengop.ts|320x240|30|6.4|0|${COUNTER_H264_OPENGOP} -f mpegts"
        "counter_opengop_hevc.ts|320x240|30|6.4|0|${COUNTER_HEVC_OPENGOP} -f mpegts"
        "counter_opengop.mp4|320x240|30|6.4|0|${COUNTER_H264_OPENGOP}"
        "counter_opengop_hevc.mp4|320x240|30|6.4|0|${COUNTER_HEVC_OPENGOP} -tag:v hvc1"
        # For the device start's catch-up budget of 250 pictures: an open-GOP file whose only IDR is its
        # first picture, 320 pictures long; and one with IDRs forced at pictures 120 and 132, close enough
        # that one search window holds both, then open GOP for 287 pictures. The probe asserts both layouts.
        "counter_opengop_long.mp4|128x96|30|10.667|0|${COUNTER_H264_OPENGOP}"
        "counter_two_idr.mp4|128x96|30|14|0|${COUNTER_H264_OPENGOP} -force_key_frames 4,4.4 -forced-idr 1"
        # The same open GOP for 1200 pictures, so a start can lie several search windows past the budget.
        "counter_opengop_xlong.mp4|128x96|30|40|0|${COUNTER_H264_OPENGOP}"
        # MPEG-2, which decodes in software everywhere, with keyframes 600 pictures apart: a software
        # start whose seeks land past their target must give up within the budget.
        "counter_onekey_m2.ts|128x96|30|42|0|-c:v mpeg2video -g 600 -bf 0 -q:v 2 -f mpegts"
        # Keyframes far apart, for a start past the budget from the keyframe before it: H.264 with IDRs 900
        # pictures apart (decoded on the device), and MPEG-2 600 apart in Matroska, whose index lands a
        # software seek on the keyframe at or before its target. The probe asserts both layouts.
        "counter_sparse_h264.mp4|128x96|30|62|0|-c:v libx264 -threads 1 -crf 18 -g 900 -sc_threshold 0 -bf 3"
        "counter_sparse_m2.mkv|128x96|30|62|0|-c:v mpeg2video -g 600 -bf 0 -q:v 2 -sc_threshold 1000000000 -f matroska"
        ${WALLPAPERX_AV1_START_RECIPES}
        ${WALLPAPERX_VP9_RECIPES}
        # Pairs that differ only in length, 20 and 3000 pictures, for a loop boundary's cost. 128x96
        # still decodes on the GPU and keeps 3000 pictures quick.
        "counter_loop_short.mp4|128x96|30|0.65|0|${COUNTER_H264} -bf 3"
        "counter_loop_long.mp4|128x96|30|100|0|${COUNTER_H264} -bf 3"
        "counter_loop_short.ts|128x96|30|0.65|0|${COUNTER_H264} -bf 3 -f mpegts"
        "counter_loop_long.ts|128x96|30|100|0|${COUNTER_H264} -bf 3 -f mpegts"
        "counter_loop_short.h264|128x96|30|0.65|0|${COUNTER_H264} -bf 3 -bsf:v h264_mp4toannexb -f h264"
        "counter_loop_long.h264|128x96|30|100|0|${COUNTER_H264} -bf 3 -bsf:v h264_mp4toannexb -f h264"
        # Damaged: a reference packet dropped from the bitstream, so the next picture needs a stand-in. The
        # dropped picture draws its predecessor's number, so ffmpeg's stand-in (a copy of the previous
        # reference) holds the right content and every picture left still names itself once. One gap at
        # 99 with IDRs every 30; a gap in every group at 10, 40, 70 ...
        "counter_gap.mp4|128x96|30|10|0-not(N-99)|${COUNTER_GAP} -bsf:v noise=drop=not(n-99)"
        "counter_gap_every.mp4|128x96|30|10|0-not(N-10-30*trunc(N/30))|${COUNTER_GAP} -bsf:v noise=drop=not(n-10-30*trunc(n/30))"
        # Parameter sets beyond the extradata: a second part whose SPS/PPS use id 1, joined after the first,
        # then a gap at 159 inside it (counter_ps_gap.mp4, below).
        "counter_ps_a.h264|128x96|30|4|0|${COUNTER_GAP} -f h264"
        "counter_ps_b.h264|128x96|30|6|120-not(N-39)|${COUNTER_GAP} -x264-params sps-id=1 -f h264"
        # B pictures, pyramid (P98, then the reference B96, then B95 and B97), one reference picture: packets
        # 96-98 (B96, B95, B97) dropped, so P102 meets a frame-number gap. Its stand-in copies P98, the one
        # reference P102 predicts from, so every picture left decodes right; 95-97 are never shown.
        "counter_gap_bf.mp4|128x96|30|10|0|${COUNTER_GAP_BF} -bsf:v noise=drop=not(trunc(abs(n-97)/2))"
        # Parameter sets on every packet, so a stream cut before them still decodes (counter_cut_start.ts).
        "counter_cut_src.ts|128x96|30|10|0|${COUNTER_GAP_BF} -flags +global_header -bsf:v dump_extra=freq=all -f mpegts"
        # Healthy, for cutting at a non-IDR I (48) with a forced IDR at 150 (counter_cut_nonidr.mp4).
        "counter_nonidr_src.mp4|128x96|30|10|0|${COUNTER_H264_OPENGOP} -force_key_frames 5 -forced-idr 1"
        # Healthy HEVC (320x240: at 128x96 this card decoded HEVC in software), CRAs every 48, then a second
        # encode from 180 whose first picture is an IDR; x265 writes a forced keyframe as a CRA, not an IDR.
        "counter_cra_a.mp4|320x240|30|6|0|${COUNTER_HEVC_OPENGOP}:frame-threads=1 -tag:v hvc1"
        "counter_cra_b.mp4|320x240|30|4|180|${COUNTER_HEVC_OPENGOP}:frame-threads=1 -tag:v hvc1"
    )
    foreach(RECIPE ${WALLPAPERX_COUNTER_RECIPES})
        string(REPLACE "|" ";" RECIPE_PARTS "${RECIPE}")
        list(GET RECIPE_PARTS 0 ASSET_NAME)
        list(GET RECIPE_PARTS 1 COUNTER_SIZE)
        list(GET RECIPE_PARTS 2 COUNTER_RATE)
        list(GET RECIPE_PARTS 3 COUNTER_SECONDS)
        list(GET RECIPE_PARTS 4 COUNTER_OFFSET)
        list(GET RECIPE_PARTS 5 ASSET_ENCODE)
        string(REPLACE "OFFSET" "${COUNTER_OFFSET}" COUNTER_EXPRESSION "${COUNTER_BITS}")
        separate_arguments(ASSET_ENCODE UNIX_COMMAND "${ASSET_ENCODE}")
        add_custom_command(
            OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/${ASSET_NAME}
            COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error -f lavfi
                    -i color=size=${COUNTER_SIZE}:rate=${COUNTER_RATE}:duration=${COUNTER_SECONDS}
                    -vf format=yuv420p,geq=lum=${COUNTER_EXPRESSION}:cb=128:cr=128,setparams=${BT709}
                    ${ASSET_ENCODE} ${WALLPAPERX_VIDEO_ASSET_DIR}/${ASSET_NAME}
            COMMENT "Generating video fixture ${ASSET_NAME}"
            VERBATIM
        )
        list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/${ASSET_NAME})
    endforeach()
    # Joined byte for byte: two transport streams whose timestamps both start at the same value, so
    # the second half's jump backwards; and pictures that change size part way through, which raw
    # bitstreams and transport streams carry in band. A transport stream join restarts its timestamps.
    list(APPEND WALLPAPERX_SIZE_CHANGE_JOINS
        "counter_resize.h264|counter_resize_large.h264|counter_resize_small.h264"
        "counter_grow.h264|counter_grow_small.h264|counter_grow_large.h264"
        "counter_shrink_grow.h264|counter_resize_large.h264|counter_resize_small.h264|counter_back_large.h264"
        "counter_big.h264|counter_big_0.h264|counter_big_30.h264|counter_big_60.h264"
        "counter_shrink_grow.ts|counter_sg_0.ts|counter_sg_30.ts|counter_sg_60.ts"
        "counter_shrink_grow.hevc|counter_sg_0.hevc|counter_sg_30.hevc|counter_sg_60.hevc"
        "counter_big.hevc|counter_big_0.hevc|counter_big_30.hevc|counter_big_60.hevc"
        "counter_ps.h264|counter_ps_a.h264|counter_ps_b.h264")
    foreach(JOIN "counter_jump.ts|counter_jump_a.ts|counter_jump_b.ts" "counter_jump_bf.ts|counter_jump_bf_a.ts|counter_jump_bf_b.ts"
                 ${WALLPAPERX_SIZE_CHANGE_JOINS})
        string(REPLACE "|" ";" JOIN_PARTS "${JOIN}")
        list(POP_FRONT JOIN_PARTS JOIN_NAME)
        list(TRANSFORM JOIN_PARTS PREPEND ${WALLPAPERX_VIDEO_ASSET_DIR}/)
        add_custom_command(
            OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/${JOIN_NAME}
            COMMAND ${CMAKE_COMMAND} -DOUTPUT=${WALLPAPERX_VIDEO_ASSET_DIR}/${JOIN_NAME}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/concat_files.cmake -- ${JOIN_PARTS}
            DEPENDS ${JOIN_PARTS} tests/support/concat_files.cmake
            COMMENT "Generating video fixture ${JOIN_NAME}"
            VERBATIM
        )
        list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/${JOIN_NAME})
    endforeach()
    # Matroska cannot be joined byte for byte: ffmpeg's concat demuxer remuxes the transport stream
    # parts, whose parameter sets stay in band, and its timestamps rise across the join.
    set(SG_MKV_PARTS ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_sg_0.ts ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_sg_30.ts
                     ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_sg_60.ts)
    set(SG_MKV_LIST ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_shrink_grow_mkv.txt)
    # The list's own quoting: a ' in a path is written '\''.
    list(TRANSFORM SG_MKV_PARTS REPLACE "'" "'\\\\''" OUTPUT_VARIABLE SG_MKV_LINES)
    list(TRANSFORM SG_MKV_LINES PREPEND "file '")
    list(TRANSFORM SG_MKV_LINES APPEND "'")
    list(JOIN SG_MKV_LINES "\n" SG_MKV_TEXT)
    file(WRITE ${SG_MKV_LIST} "${SG_MKV_TEXT}\n")
    add_custom_command(
        OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_shrink_grow.mkv
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error -f concat -safe 0 -i ${SG_MKV_LIST} -c copy -f matroska
                ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_shrink_grow.mkv
        DEPENDS ${SG_MKV_PARTS}
        COMMENT "Generating video fixture counter_shrink_grow.mkv"
        VERBATIM
    )
    list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_shrink_grow.mkv)
    add_custom_command(
        OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_ps_gap.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error -framerate 30 -f h264 -i ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_ps.h264
                -c copy -bsf:v "noise=drop=not(n-159)" ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_ps_gap.mp4
        DEPENDS ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_ps.h264
        COMMENT "Generating video fixture counter_ps_gap.mp4"
        VERBATIM
    )
    list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_ps_gap.mp4)
    # The same stream with its parameter sets moved out of the packets: the change at 120 reaches the decoder only as
    # NEW_EXTRADATA side data, which FLV carries.
    add_custom_command(
        OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_ps_gap.flv
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error -framerate 30 -f h264 -i ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_ps.h264
                -c copy -bsf:v "extract_extradata=remove=1,noise=drop=not(n-159)" ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_ps_gap.flv
        DEPENDS ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_ps.h264
        COMMENT "Generating video fixture counter_ps_gap.flv"
        VERBATIM
    )
    list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_ps_gap.flv)
    # HEVC with a reference dropped: x265 open GOP with pyramid Bs, so packet 97 is the P showing 99. That
    # picture is flat mid-grey, which is what ffmpeg's HEVC stand-in holds, so its dependents still decode.
    string(REPLACE "OFFSET" "0" HEVC_GAP_BITS "${COUNTER_BITS}")
    add_custom_command(
        OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_hevc_src.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error -f lavfi -i color=size=320x240:rate=30:duration=10
                -vf "format=yuv420p,geq=lum=if(eq(N\\,99)\\,128\\,${HEVC_GAP_BITS}):cb=128:cr=128,setparams=${BT709}"
                -c:v libx265 -x265-params log-level=error:open-gop=1:keyint=60:min-keyint=60:bframes=2:b-pyramid=1:b-adapt=0:scenecut=0:frame-threads=1
                -tag:v hvc1 ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_hevc_src.mp4
        COMMENT "Generating video fixture counter_hevc_src.mp4"
        VERBATIM
    )
    list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_hevc_src.mp4)
    # Derived by stream copy: output|input options|input|output options. A cut start drops the first 45
    # packets, so the stream begins inside a group; -copyinkf keeps the non-key packets that lead it.
    # counter_lead_then_i.mp4 starts on P and B pictures (packets 0-39 dropped) that end at the non-IDR I 48, with
    # every SEI removed, so no recovery point marks it: a lead-in ffmpeg may show, through to the IDR at 150.
    foreach(DERIVED
            "counter_cut_start.ts||counter_cut_src.ts|-copyinkf -bsf:v noise=drop=not(trunc(n/45)) -f mpegts"
            "counter_lead_then_i.mp4||counter_nonidr_src.mp4|-bsf:v noise=drop=not(trunc(n/40)),filter_units=remove_types=6"
            "counter_hevc_gap.mp4||counter_hevc_src.mp4|-bsf:v noise=drop=not(n-97)"
            "counter_cut_nonidr.mp4|-ss 1.6|counter_nonidr_src.mp4|"
            "counter_cra_a_cut.mp4|-ss 1.6|counter_cra_a.mp4|"
            # Open GOP whose only IDR is its first picture, cut at the non-IDR I 48: no IDR anywhere.
            "counter_cut_noidr.mp4|-ss 1.6|counter_opengop_long.mp4|")
        string(REPLACE "|" ";" DERIVED_PARTS "${DERIVED}")
        list(GET DERIVED_PARTS 0 DERIVED_NAME)
        list(GET DERIVED_PARTS 1 DERIVED_IN)
        list(GET DERIVED_PARTS 2 DERIVED_SOURCE)
        list(GET DERIVED_PARTS 3 DERIVED_OUT)
        separate_arguments(DERIVED_IN UNIX_COMMAND "${DERIVED_IN}")
        separate_arguments(DERIVED_OUT UNIX_COMMAND "${DERIVED_OUT}")
        add_custom_command(
            OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/${DERIVED_NAME}
            COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error ${DERIVED_IN} -i ${WALLPAPERX_VIDEO_ASSET_DIR}/${DERIVED_SOURCE}
                    -c copy ${DERIVED_OUT} ${WALLPAPERX_VIDEO_ASSET_DIR}/${DERIVED_NAME}
            DEPENDS ${WALLPAPERX_VIDEO_ASSET_DIR}/${DERIVED_SOURCE}
            COMMENT "Generating video fixture ${DERIVED_NAME}"
            VERBATIM
        )
        list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/${DERIVED_NAME})
    endforeach()
    # An HEVC stream starting at a CRA (48) that reaches an IDR at 180: the cut part, then the IDR part.
    set(CRA_LIST ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_cut_cra.txt)
    file(WRITE ${CRA_LIST} "file 'counter_cra_a_cut.mp4'\nfile 'counter_cra_b.mp4'\n")
    add_custom_command(
        OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_cut_cra.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error -f concat -safe 0 -i ${CRA_LIST} -c copy -tag:v hvc1
                ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_cut_cra.mp4
        DEPENDS ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_cra_a_cut.mp4 ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_cra_b.mp4
        COMMENT "Generating video fixture counter_cut_cra.mp4"
        VERBATIM
    )
    list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/counter_cut_cra.mp4)
    # A refused second sequence header before the first picture: two 8-bit High pictures the decoder holds back
    # for reordering, then 10-bit High 10, as two transport streams joined end to end.
    add_custom_command(
        OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/sps_late_a.ts
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error -f lavfi -i testsrc2=size=320x240:rate=30 -frames:v 2
                -c:v libx264 -pix_fmt yuv420p -profile:v high -bf 2 -f mpegts ${WALLPAPERX_VIDEO_ASSET_DIR}/sps_late_a.ts
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error -f lavfi -i testsrc2=size=320x240:rate=30:duration=2
                -c:v libx264 -pix_fmt yuv420p10le -profile:v high10 -output_ts_offset 0.2 -f mpegts
                ${WALLPAPERX_VIDEO_ASSET_DIR}/sps_late_b.ts
        COMMENT "Generating video fixture parts sps_late_a.ts, sps_late_b.ts"
        VERBATIM
    )
    add_custom_command(
        OUTPUT ${WALLPAPERX_VIDEO_ASSET_DIR}/sps_late.ts
        COMMAND ${CMAKE_COMMAND} -E cat ${WALLPAPERX_VIDEO_ASSET_DIR}/sps_late_a.ts ${WALLPAPERX_VIDEO_ASSET_DIR}/sps_late_b.ts
                > ${WALLPAPERX_VIDEO_ASSET_DIR}/sps_late.ts
        DEPENDS ${WALLPAPERX_VIDEO_ASSET_DIR}/sps_late_a.ts
        COMMENT "Generating video fixture sps_late.ts"
    )
    list(APPEND WALLPAPERX_VIDEO_ASSETS ${WALLPAPERX_VIDEO_ASSET_DIR}/sps_late.ts)
    add_custom_target(wallpaperx-video-fixtures DEPENDS ${WALLPAPERX_VIDEO_ASSETS})
else()
    message(STATUS "  ffmpeg CLI: not found -- video decoder fixtures are not generated and "
                   "video_decoder_probe entries will report a skip")
endif()

# The one door every wallpaper file is opened through, asked with no Vulkan anywhere: which kinds of
# path are refused, that a refusal leaks no descriptor, and that a pipe nobody writes to does not
# park the caller. No Device, which is the point twice over: it runs on a host with no GPU (the
# defect it grades is a kernel wait, not a GPU one), and the parking case needs a worker thread with
# a deadline, which a Device's thread affinity would forbid.
add_executable(wallpaperx-wallpaper-file-probe tests/wallpaper_file_probe.cpp)
target_link_libraries(wallpaperx-wallpaper-file-probe PRIVATE wallpaperx-renderer)

# The ffmpeg bridge: every path state, the refusal-versus-fault classifier, and the frame's
# semaphore protocol. Interposes av_hwframe_ctx_init, vkQueueSubmit and
# vkEnumerateDeviceExtensionProperties -- the first two so a failure that no available file can
# produce is produced anyway, the third so "this device has no decoder at all" is answerable on a
# GPU that has one. Its fixtures are its own directory, so it shares no RESOURCE_LOCK with the
# probes that write into test_assets.
add_executable(wallpaperx-video-decoder-probe tests/video_decoder_probe.cpp)
target_link_libraries(wallpaperx-video-decoder-probe PRIVATE wallpaperx-renderer)
target_compile_definitions(wallpaperx-video-decoder-probe PRIVATE
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_VIDEO_ASSET_DIR}")
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-video-decoder-probe wallpaperx-video-fixtures)
endif()

# Drawing decoded video, graded against libswscale told the matrix and range explicitly.
# libswscale is a test-only dependency and optional: without it the entries that need a reference
# exit 77 with the reason. Replaces operator new to count allocations, which a sanitizer's
# allocator cannot coexist with, so the counter compiles out there and its entry skips.
pkg_check_modules(SWSCALE IMPORTED_TARGET libswscale)
add_executable(wallpaperx-video-draw-probe tests/video_draw_probe.cpp)
target_link_libraries(wallpaperx-video-draw-probe PRIVATE wallpaperx-renderer)
target_compile_definitions(wallpaperx-video-draw-probe PRIVATE
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_VIDEO_ASSET_DIR}"
    WALLPAPERX_SHADER_DIR="${SHADER_OUTPUT_DIR}")
add_dependencies(wallpaperx-video-draw-probe wallpaperx-shaders)
if(SWSCALE_FOUND)
    target_link_libraries(wallpaperx-video-draw-probe PRIVATE PkgConfig::SWSCALE)
    target_compile_definitions(wallpaperx-video-draw-probe PRIVATE WALLPAPERX_HAVE_SWSCALE)
else()
    message(STATUS "  libswscale: not found -- video_draw colour entries will report a skip")
endif()
if(WALLPAPERX_SANITIZE)
    target_compile_definitions(wallpaperx-video-draw-probe PRIVATE WALLPAPERX_ALLOCATION_INSTRUMENT=0)
endif()
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-video-draw-probe wallpaperx-video-fixtures)
endif()
# static_renderer_probe draws each still's video twin through the production video draw.
target_compile_definitions(wallpaperx-static-renderer-probe PRIVATE
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_VIDEO_ASSET_DIR}")
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-static-renderer-probe wallpaperx-video-fixtures)
endif()

# VideoPipeline, and VideoDecoder's resume after a mid-stream hardware failure, graded by the frame
# number each counter fixture draws into its pictures. Interposes ffmpeg's decode, seek and open
# entry points to inject the failure and count what the resume costs, and Vulkan's create and wait
# entry points to count what a steady picture costs. It replaces operator new only outside
# AddressSanitizer and ThreadSanitizer builds, where its decode-thread-alloc mode reports itself not
# answerable; it exports its symbols so that mode can name the functions on an allocating stack.
set(WALLPAPERX_CATCH_UP_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/catch_up_budget.h)
add_custom_command(
    OUTPUT ${WALLPAPERX_CATCH_UP_HEADER}
    COMMAND ${CMAKE_COMMAND} -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/video/video_decoder.cpp
            -DOUTPUT=${WALLPAPERX_CATCH_UP_HEADER} -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/catch_up_budget.cmake
    DEPENDS video/video_decoder.cpp tests/support/catch_up_budget.cmake
    COMMENT "Reading the decoder's catch-up budget"
    VERBATIM
)
add_executable(wallpaperx-video-pipeline-probe tests/video_pipeline_probe.cpp ${WALLPAPERX_CATCH_UP_HEADER})
target_include_directories(wallpaperx-video-pipeline-probe PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(wallpaperx-video-pipeline-probe PRIVATE wallpaperx-renderer)
set_target_properties(wallpaperx-video-pipeline-probe PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(wallpaperx-video-pipeline-probe PRIVATE
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_VIDEO_ASSET_DIR}"
    WALLPAPERX_SHADER_DIR="${SHADER_OUTPUT_DIR}"
    WALLPAPERX_HAVE_VP9_FIXTURE=$<IF:$<BOOL:${WALLPAPERX_VP9_RECIPES}>,1,0>)
add_dependencies(wallpaperx-video-pipeline-probe wallpaperx-shaders)
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-video-pipeline-probe wallpaperx-video-fixtures)
endif()

# Grades resetsDecoder() packet by packet against an independent reading of the H.264, HEVC and AV1
# specifications in tests/support/reset_point_reference.h. Bytes only, no Device.
add_executable(wallpaperx-reset-point-probe tests/reset_point_probe.cpp)
target_link_libraries(wallpaperx-reset-point-probe PRIVATE wallpaperx-renderer)
target_compile_definitions(wallpaperx-reset-point-probe PRIVATE
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_VIDEO_ASSET_DIR}")
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-reset-point-probe wallpaperx-video-fixtures)
endif()
# Every entry below is registered through wallpaperx_add_test(), never add_test(): it runs the
# entry with a private HOME and XDG directories, a network of its own, no live display and a private
# bus that can start no service, so a suite run from a desktop session cannot reach that session. The probes here
# open no bus, but a GPU driver writes its shader cache under XDG_CACHE_HOME.
include(${CMAKE_CURRENT_SOURCE_DIR}/tests/support/isolated_test.cmake)
enable_testing()
# test_isolation_wrapper's listener, client and crashing test; built here so the backend's copy of
# that entry has it too.
add_executable(wallpaperx-wrapper-probe tests/support/wrapper_probe.cpp)
wallpaperx_add_test(NAME reset_point_detector COMMAND wallpaperx-reset-point-probe)
# The AV1 fixture needs libaom and skips without it, apart from the fixtures that are always there.
wallpaperx_add_test(NAME reset_point_detector_av1 COMMAND wallpaperx-reset-point-probe av1)
set_tests_properties(reset_point_detector reset_point_detector_av1 PROPERTIES SKIP_RETURN_CODE 77 LABELS "novulkan")

# The Device's creation record and its video-decode surface. Interposes vkCreateInstance,
# vkCreateDevice and vkGetPhysicalDeviceQueueFamilyProperties2, so it can compare what an
# accessor reports against the argument the driver was actually given -- the only way to grade
# that without a test-only seam in a production header. Replaces Vulkan entry points and not the
# allocator, so it needs no WALLPAPERX_SANITIZE opt-out. No shaders and no PNG fixture.
add_executable(wallpaperx-device-video-probe tests/device_video_probe.cpp)
target_link_libraries(wallpaperx-device-video-probe PRIVATE wallpaperx-renderer)

add_executable(wallpaperx-handle-type-env-test tests/handle_type_env_test.cpp)
target_link_libraries(wallpaperx-handle-type-env-test PRIVATE wallpaperx-renderer)

add_executable(wallpaperx-validation-grade-probe tests/validation_grade_probe.cpp)
target_link_libraries(wallpaperx-validation-grade-probe PRIVATE wallpaperx-renderer)

wallpaperx_add_test(NAME tier_selection COMMAND wallpaperx-tier-selection-test)
wallpaperx_add_test(NAME memory_export COMMAND wallpaperx-memory-export-test)
wallpaperx_add_test(NAME gpu_fault COMMAND wallpaperx-gpu-fault-test)

# SKIP_RETURN_CODE because a host that cannot make a temporary directory has no FIFO, directory or
# symlink to offer openWallpaperFile, and an inconclusive run must not read as a verified one.
wallpaperx_add_test(NAME wallpaper_file_probe COMMAND wallpaperx-wallpaper-file-probe)
set_tests_properties(wallpaper_file_probe PROPERTIES SKIP_RETURN_CODE 77)

# The two-argument externalMemoryHandleType() caches WALLPAPERX_FORCE_HANDLE_TYPE in a
# function-local static, so one process can only ever observe one value of it. Three
# processes, three environments -- a single binary looping over setenv would test the
# first value three times and report the other two as passing.
wallpaperx_add_test(NAME handle_type_env_default COMMAND wallpaperx-handle-type-env-test "")
wallpaperx_add_test(NAME handle_type_env_opaque COMMAND wallpaperx-handle-type-env-test opaque)
wallpaperx_add_test(NAME handle_type_env_dmabuf COMMAND wallpaperx-handle-type-env-test dmabuf)
set_tests_properties(handle_type_env_opaque PROPERTIES ENVIRONMENT "WALLPAPERX_FORCE_HANDLE_TYPE=opaque")
set_tests_properties(handle_type_env_dmabuf PROPERTIES ENVIRONMENT "WALLPAPERX_FORCE_HANDLE_TYPE=dmabuf")
# Explicitly unset for the default case: ctest inherits the caller's environment, so a
# developer who exported the variable would otherwise silently turn this into a fourth
# copy of whichever case they happened to have set.
set_tests_properties(handle_type_env_default PROPERTIES ENVIRONMENT "WALLPAPERX_FORCE_HANDLE_TYPE=")

# Labelled so the TSan tier can tell "never loads an ICD" apart from "not a lavapipe
# entry". None of these six constructs a Device or calls a vk* entry point, so the
# proprietary-driver SEGV that forces that tier to lavapipe-only cannot reach them.
# backend/CMakeLists.txt previously keyed its disable on the *absence* of a lavapipe
# label, which swept all five out and left tier selection and the handle-type cache
# unexercised under the sanitizer -- while the run still reported green.
set_tests_properties(tier_selection memory_export gpu_fault
                     handle_type_env_default handle_type_env_opaque handle_type_env_dmabuf
                     wallpaper_file_probe
                     PROPERTIES LABELS "novulkan")

wallpaperx_add_test(NAME device_probe COMMAND wallpaperx-device-probe)
wallpaperx_add_test(NAME device_affinity_probe COMMAND wallpaperx-device-affinity-probe)
wallpaperx_add_test(NAME static_renderer_probe COMMAND wallpaperx-static-renderer-probe)
wallpaperx_add_test(NAME image_bounds_probe COMMAND wallpaperx-image-bounds-probe)
wallpaperx_add_test(NAME descriptor_allocator_probe COMMAND wallpaperx-descriptor-allocator-probe)
# Three entries, one binary. The three descriptor tiers protect different things and can be
# asked on different hardware, so they cannot share a verdict: on Lavapipe the heap entry
# genuinely cannot be answered (that driver completes outstanding work inside the descriptor
# write, see the probe's header), while the buffer and classic entries are answered there and
# are the only place the whole-set rule is graded in CI. One entry would report all three as a
# skip, which is the wrong answer for two of them.
wallpaperx_add_test(NAME descriptor_inflight_heap COMMAND wallpaperx-descriptor-inflight-probe heap)
wallpaperx_add_test(NAME descriptor_inflight_buffer COMMAND wallpaperx-descriptor-inflight-probe buffer)
wallpaperx_add_test(NAME descriptor_inflight_classic COMMAND wallpaperx-descriptor-inflight-probe classic)
wallpaperx_add_test(NAME frame_export_probe COMMAND wallpaperx-frame-export-probe)
# Two entries, one binary. The probe makes two claims that are verifiable on different
# hardware: the round trip needs one usable DRM modifier, while modifier *sensitivity*
# needs two, so a wrong one can be substituted. Lavapipe offers exactly one (LINEAR), so
# it verifies the first and cannot verify the second. Reporting both as a single verdict
# means either claiming the control ran when it did not, or marking the whole probe
# unverified when the round trip demonstrably passed.
wallpaperx_add_test(NAME modifier_roundtrip_probe COMMAND wallpaperx-modifier-roundtrip-probe roundtrip)
wallpaperx_add_test(NAME modifier_sensitivity_probe COMMAND wallpaperx-modifier-roundtrip-probe sensitivity)
wallpaperx_add_test(NAME ownership_transfer_probe COMMAND wallpaperx-ownership-transfer-probe)
wallpaperx_add_test(NAME consumer_modifier_probe COMMAND wallpaperx-consumer-modifier-probe)
wallpaperx_add_test(NAME frame_acquire_probe COMMAND wallpaperx-frame-acquire-probe)
wallpaperx_add_test(NAME target_ring_probe COMMAND wallpaperx-target-ring-probe)
wallpaperx_add_test(NAME modifier_filter_probe COMMAND wallpaperx-modifier-filter-probe)
# 77 when the host has no Vulkan device at all.
wallpaperx_add_test(NAME device_lost_probe COMMAND wallpaperx-device-lost-probe)
set_tests_properties(device_lost_probe PROPERTIES SKIP_RETURN_CODE 77)

# Six entries, one binary, because they answer different questions on different configurations.
# `enabled` is registered three times so the feature chain is walked once per descriptor tier:
# which structs are linked is a function of the tier, and the default entry only ever sees
# whichever tier this GPU resolves to, leaving the other two shapes ungraded. `decode` grades the
# invariants that hold with and without a hardware decoder, plus the family shape where there is
# one. `shared-decode-queue` manufactures a queue-family report in which the graphics family also
# decodes -- neither driver here does -- and exits 77 where the driver enables no video extension
# at all, since the report cannot be manufactured onto a device that has none.
wallpaperx_add_test(NAME device_video_enabled COMMAND wallpaperx-device-video-probe enabled)
wallpaperx_add_test(NAME device_video_enabled_buffer COMMAND wallpaperx-device-video-probe enabled)
wallpaperx_add_test(NAME device_video_enabled_classic COMMAND wallpaperx-device-video-probe enabled)
wallpaperx_add_test(NAME device_video_decode COMMAND wallpaperx-device-video-probe decode)
wallpaperx_add_test(NAME device_video_waits COMMAND wallpaperx-device-video-probe waits)
wallpaperx_add_test(NAME device_video_shared_queue COMMAND wallpaperx-device-video-probe shared-decode-queue)
set_tests_properties(device_video_enabled_buffer PROPERTIES ENVIRONMENT "WALLPAPERX_FORCE_TIER=buffer")
set_tests_properties(device_video_enabled_classic PROPERTIES ENVIRONMENT "WALLPAPERX_FORCE_TIER=classic")
# Explicitly cleared, like handle_type_env_default: ctest inherits the caller's environment, so a
# developer who exported the override would otherwise turn this into a fourth copy of it.
set_tests_properties(device_video_enabled PROPERTIES ENVIRONMENT "WALLPAPERX_FORCE_TIER=")
set_tests_properties(device_video_shared_queue PROPERTIES SKIP_RETURN_CODE 77)

# Six entries, one binary. Each needs a different device or a different injected failure, and a
# single verdict would report states that were never reached as verified: `hardware`, `refused`,
# `refused-after-setup` and `fault` all need a GPU that actually decodes and skip where there is
# none, while `no-decoder` and `content` build a device with the video extensions stripped and
# answer everywhere. `refused-after-setup` and `fault` are each other's control -- the same
# injected ffmpeg failure, differing only in whether the device still answers -- so they must be
# separate entries or one of the two outcomes goes ungraded.
#
# SKIP_RETURN_CODE on all six: without a hardware decoder, or without the ffmpeg command line at
# configure time, these exit 0 and would be indistinguishable from a run that established
# something.
wallpaperx_add_test(NAME video_decoder_hardware COMMAND wallpaperx-video-decoder-probe hardware)
wallpaperx_add_test(NAME video_decoder_refused COMMAND wallpaperx-video-decoder-probe refused)
wallpaperx_add_test(NAME video_decoder_no_decoder COMMAND wallpaperx-video-decoder-probe no-decoder)
wallpaperx_add_test(NAME video_decoder_refused_after_setup COMMAND wallpaperx-video-decoder-probe refused-after-setup)
wallpaperx_add_test(NAME video_decoder_fault COMMAND wallpaperx-video-decoder-probe fault)
wallpaperx_add_test(NAME video_decoder_content COMMAND wallpaperx-video-decoder-probe content)
set_tests_properties(video_decoder_hardware video_decoder_refused video_decoder_no_decoder
                     video_decoder_refused_after_setup video_decoder_fault video_decoder_content
                     PROPERTIES SKIP_RETURN_CODE 77)

# One entry per mode: each builds a different device -- video extensions stripped for the host-path
# entries, a feature hidden, a plane format made unfilterable -- and one verdict would report
# unreached states as verified. The device-path, gate, no-ycbcr and shape-fallback entries need a
# hardware decoder and skip without one. shader_read opens no driver. SKIP_RETURN_CODE throughout:
# a missing ffmpeg command line, libswscale or decoder must not read as a pass.
wallpaperx_add_test(NAME video_draw_colour_host COMMAND wallpaperx-video-draw-probe colour-host)
wallpaperx_add_test(NAME video_draw_colour_device COMMAND wallpaperx-video-draw-probe colour-device)
wallpaperx_add_test(NAME video_draw_edges_host COMMAND wallpaperx-video-draw-probe edges-host)
wallpaperx_add_test(NAME video_draw_edges_device COMMAND wallpaperx-video-draw-probe edges-device)
wallpaperx_add_test(NAME video_draw_siting COMMAND wallpaperx-video-draw-probe siting)
wallpaperx_add_test(NAME video_draw_refusal COMMAND wallpaperx-video-draw-probe refusal)
wallpaperx_add_test(NAME video_draw_allocation COMMAND wallpaperx-video-draw-probe allocation)
wallpaperx_add_test(NAME video_draw_gate COMMAND wallpaperx-video-draw-probe gate)
wallpaperx_add_test(NAME video_draw_no_ycbcr COMMAND wallpaperx-video-draw-probe no-ycbcr)
wallpaperx_add_test(NAME video_draw_shape_resize COMMAND wallpaperx-video-draw-probe shape-resize)
wallpaperx_add_test(NAME video_draw_shape_tags COMMAND wallpaperx-video-draw-probe shape-tags)
wallpaperx_add_test(NAME video_draw_shape_fallback COMMAND wallpaperx-video-draw-probe shape-fallback)
wallpaperx_add_test(NAME video_draw_shader_read COMMAND wallpaperx-video-draw-probe shader-read)
wallpaperx_add_test(NAME video_draw_pipeline_colour_host COMMAND wallpaperx-video-draw-probe pipeline-colour-host)
wallpaperx_add_test(NAME video_draw_pipeline_colour_device COMMAND wallpaperx-video-draw-probe pipeline-colour-device)
wallpaperx_add_test(NAME video_draw_placement COMMAND wallpaperx-video-draw-probe placement)
set_tests_properties(video_draw_pipeline_colour_host video_draw_pipeline_colour_device
                     PROPERTIES SKIP_RETURN_CODE 77)
set_tests_properties(video_draw_colour_host video_draw_colour_device video_draw_edges_host
                     video_draw_edges_device video_draw_siting video_draw_refusal
                     video_draw_allocation video_draw_gate
                     video_draw_no_ycbcr video_draw_shape_resize video_draw_shape_tags
                     video_draw_shape_fallback
                     video_draw_shader_read video_draw_placement
                     PROPERTIES SKIP_RETURN_CODE 77)
set_tests_properties(video_draw_shader_read PROPERTIES LABELS "novulkan")

# One entry per mode. The resume entries and the _device entries need a hardware decoder and skip
# without one; the _host entries and shape build a device with the video extensions stripped.
# shape-device, loop-device, release-device and retire-device decode size changes on the hardware and
# run in forked children, so a crash is reported rather than ending the probe.
# SKIP_RETURN_CODE throughout: a missing ffmpeg command line or decoder must not read as a pass.
set(WALLPAPERX_PIPELINE_MODES sequence-device sequence-host resume-timestamps resume-no-timestamps
    resume-late-seek resume-end resume-seek-failure resume-drop-count shape shape-device steady-device
    steady-host loop-device loop-host loop-cost-device loop-cost-host loop-resume release-device retire-device
    retire-unanswered halves-device halves-host timing-device timing-host start-at-device start-at-device-ts start-at-host
    start-at-device-open-gop start-at-device-open-gop-hevc start-at-device-open-gop-mp4 start-at-host-open-gop
    start-at-device-budget start-at-device-av1 bounded-decode-device bounded-decode-host
    decode-thread-depth decode-thread-pending decode-thread-failure decode-thread-catch-up decode-thread-hidden
    decode-thread-software decode-thread-alloc decode-thread-left-running decode-thread-pools decode-thread-resume
    decode-thread-start-read device-completed-off-thread device-queue-flags damaged-device damaged-device-no-inline damaged-host opening-report)
foreach(MODE ${WALLPAPERX_PIPELINE_MODES})
    string(REPLACE "-" "_" MODE_NAME "${MODE}")
    wallpaperx_add_test(NAME video_pipeline_${MODE_NAME} COMMAND wallpaperx-video-pipeline-probe ${MODE})
    set_tests_properties(video_pipeline_${MODE_NAME} PROPERTIES SKIP_RETURN_CODE 77)
endforeach()

# 77 means this driver cannot export an opaque-fd binary semaphore at all, so there is no acquire
# descriptor to wait on -- Lavapipe. That run still grades what such a driver must do (hand back
# no descriptor rather than fail the export) and says the rest was not exercised. Its own PNG
# fixture, so its two entries share a lock of their own.
set_tests_properties(frame_acquire_probe PROPERTIES
                     RESOURCE_LOCK frame_acquire_probe_test_image SKIP_RETURN_CODE 77)

# 77 means the driver has no dma_buf with a describable layout, or offers only one usable
# modifier so narrowing cannot be observed. Its own PNG fixture, hence its own lock.
set_tests_properties(consumer_modifier_probe PROPERTIES
                     RESOURCE_LOCK consumer_modifier_probe_test_image SKIP_RETURN_CODE 77)

# 77 means the driver could not export at all, so no ownership transfer was ever issued
# and the pairing rule was not exercised. Its own PNG fixture, so its two entries share a
# lock of their own.
set_tests_properties(ownership_transfer_probe PROPERTIES
                     RESOURCE_LOCK ownership_transfer_probe_test_image SKIP_RETURN_CODE 77)

# 77 means the tier could not be put in the state the entry grades: the tier is absent on
# this driver, or nothing kept a batch in flight across the descriptor write. Without
# SKIP_RETURN_CODE such a run exits 0 and is indistinguishable from one that established the
# rule -- the same wrong-green this probe exists to close.
set_tests_properties(descriptor_inflight_heap descriptor_inflight_buffer descriptor_inflight_classic
                     PROPERTIES SKIP_RETURN_CODE 77)

# 77 means the driver could not be put in the state the modifier entry grades: no DRM format
# modifiers at all, none usable for a target-shaped image, or -- the Lavapipe case -- only one,
# so no feature splits the set and a filter that keeps the advertisers cannot be told from one
# that drops everything. Without SKIP_RETURN_CODE that run exits 0 and reads as a verified
# filter.
set_tests_properties(modifier_filter_probe PROPERTIES SKIP_RETURN_CODE 77)

# Two entries, one binary, and they cannot share a process. The probe asks the loader
# whether the validation layer exists at all, that answer is cached for the life of the
# process, and the two directions it grades need opposite answers. The binary sets the
# loader's layer filter itself (see its main()) rather than taking it from an ENVIRONMENT
# property here, so it means the same thing run by hand and an edit to this file cannot
# turn the "absent" entry into a second copy of "installed".
wallpaperx_add_test(NAME validation_grade_installed COMMAND wallpaperx-validation-grade-probe installed)
wallpaperx_add_test(NAME validation_grade_absent COMMAND wallpaperx-validation-grade-probe absent)

# 77 means the host could not be put in the state the entry grades: no validation-layer
# package for the installed direction, or a loader too old for the layer filter for the
# absent one. Without SKIP_RETURN_CODE such a run exits 0, and "the split was verified"
# becomes indistinguishable from "the question could not be asked" -- which is the exact
# confusion this probe exists to remove.
set_tests_properties(validation_grade_installed validation_grade_absent PROPERTIES SKIP_RETURN_CODE 77)

# Its own four ring_*.png fixtures, and like the others it is one binary registered twice,
# so both entries share a lock. No SKIP_RETURN_CODE: nothing it grades depends on a driver
# capability -- an offscreen image, a render pass and a device-side copy are available
# wherever a Device comes up at all, so an inconclusive outcome has no way to arise.
set_tests_properties(target_ring_probe PROPERTIES RESOURCE_LOCK target_ring_probe_test_image)

# static_renderer_probe and its _lavapipe twin run the same binary and both
# read/write the same WALLPAPERX_TEST_IMAGE_DIR path -- lock them to the same
# resource so ctest never runs them concurrently (e.g. under `ctest -jN`),
# which would otherwise risk one process reading a half-written PNG from
# the other.
#
# SKIP_RETURN_CODE 77 because a descriptor tier can be absent on a given driver: the probe walks
# all three in one process, and a tier it could not put in the state its phases grade exits 77 with
# a printed reason. Without this, that run exits 0 and a tier nothing was drawn on is
# indistinguishable from one that graded the crop.
set_tests_properties(static_renderer_probe PROPERTIES
                     RESOURCE_LOCK static_renderer_probe_test_image SKIP_RETURN_CODE 77)

# descriptor_allocator_probe grades the heap tier in four phases and skips them, with a printed
# reason, on a driver that has no heap tier -- so the same 77 applies. Without it those skipped
# phases exit 0 beside the phases that did run, and the entry reads as having graded the heap tier.
set_tests_properties(descriptor_allocator_probe PROPERTIES SKIP_RETURN_CODE 77)

# image_bounds_probe writes bounds_*.png under the same WALLPAPERX_TEST_IMAGE_DIR and,
# like the others, is one binary registered twice -- so its two entries share a lock of
# their own. Its measurement is an allocation *count*, not a timing, so it does not need
# to be serialised against the rest of the suite.
#
# SKIP_RETURN_CODE 77 because a build with a sanitizer runtime cannot host the probe's
# malloc interposition -- any allocator-replacing sanitizer, not only TSan/ASan -- and the
# probe says so and exits 77 there (see the WALLPAPERX_SANITIZE block above the target).
# Without this, that run would exit 0 and a tier that verified nothing about the
# decoded-size bound would be indistinguishable from one that verified it.
set_tests_properties(image_bounds_probe PROPERTIES
                     RESOURCE_LOCK image_bounds_probe_test_image SKIP_RETURN_CODE 77)

# Same hazard for frame_export_probe, which writes its own gradient PNG: the probe and
# its _lavapipe twin are one binary run twice, so they share the file regardless of it
# being named differently from static_renderer_probe's.
set_tests_properties(frame_export_probe PROPERTIES RESOURCE_LOCK frame_export_probe_test_image)

# 77 means "this driver could not answer the question": no dma_buf/modifier support at
# all for either entry, or -- for the sensitivity entry only -- no second modifier to
# substitute. Without SKIP_RETURN_CODE such a run exits 0 and is indistinguishable from
# one that actually verified something, so a regression making the importer
# modifier-blind would ship under a green tick.
#
# All four entries share the lock: they are one binary writing one PNG path, so `ctest
# -jN` would otherwise have one process reading a file another is still emitting.
set_tests_properties(modifier_roundtrip_probe modifier_sensitivity_probe
                     PROPERTIES RESOURCE_LOCK modifier_roundtrip_probe_test_image SKIP_RETURN_CODE 77)

if(WALLPAPERX_LAVAPIPE_ICD)
    wallpaperx_add_test(NAME device_probe_lavapipe COMMAND wallpaperx-device-probe)
    wallpaperx_add_test(NAME device_affinity_probe_lavapipe COMMAND wallpaperx-device-affinity-probe)
    wallpaperx_add_test(NAME static_renderer_probe_lavapipe COMMAND wallpaperx-static-renderer-probe)
    wallpaperx_add_test(NAME image_bounds_probe_lavapipe COMMAND wallpaperx-image-bounds-probe)
    wallpaperx_add_test(NAME descriptor_allocator_probe_lavapipe COMMAND wallpaperx-descriptor-allocator-probe)
    wallpaperx_add_test(NAME descriptor_inflight_heap_lavapipe COMMAND wallpaperx-descriptor-inflight-probe heap)
    wallpaperx_add_test(NAME descriptor_inflight_buffer_lavapipe COMMAND wallpaperx-descriptor-inflight-probe buffer)
    wallpaperx_add_test(NAME descriptor_inflight_classic_lavapipe COMMAND wallpaperx-descriptor-inflight-probe classic)
    # Unlike the Heap tier, frame export needs no capability-skip under Lavapipe:
    # Lavapipe advertises both VK_KHR_external_memory_fd and
    # VK_EXT_external_memory_dma_buf, so exportFrame() takes the DMA_BUF path and
    # succeeds here (verified: distinct fds, correct size, zero validation
    # warnings). This is the only place the DMA_BUF branch runs in CI, since the
    # owner's real GPU is NVIDIA (OPAQUE_FD).
    wallpaperx_add_test(NAME frame_export_probe_lavapipe COMMAND wallpaperx-frame-export-probe)
    wallpaperx_add_test(NAME modifier_roundtrip_probe_lavapipe COMMAND wallpaperx-modifier-roundtrip-probe roundtrip)
    wallpaperx_add_test(NAME modifier_sensitivity_probe_lavapipe COMMAND wallpaperx-modifier-roundtrip-probe sensitivity)
    wallpaperx_add_test(NAME ownership_transfer_probe_lavapipe COMMAND wallpaperx-ownership-transfer-probe)
    wallpaperx_add_test(NAME consumer_modifier_probe_lavapipe COMMAND wallpaperx-consumer-modifier-probe)
    wallpaperx_add_test(NAME frame_acquire_probe_lavapipe COMMAND wallpaperx-frame-acquire-probe)
    wallpaperx_add_test(NAME target_ring_probe_lavapipe COMMAND wallpaperx-target-ring-probe)
    wallpaperx_add_test(NAME modifier_filter_probe_lavapipe COMMAND wallpaperx-modifier-filter-probe)
    wallpaperx_add_test(NAME device_lost_probe_lavapipe COMMAND wallpaperx-device-lost-probe)
    # The software driver is where "a device with no hardware decoder reports none and still
    # builds, submits and tears down" is actually answered -- the real GPU cannot show it. The
    # other three entries grade properties that hold on any driver and are registered here so CI,
    # which selects by this label, runs them at all.
    wallpaperx_add_test(NAME device_video_enabled_lavapipe COMMAND wallpaperx-device-video-probe enabled)
    wallpaperx_add_test(NAME device_video_decode_lavapipe COMMAND wallpaperx-device-video-probe decode)
    wallpaperx_add_test(NAME device_video_waits_lavapipe COMMAND wallpaperx-device-video-probe waits)
    wallpaperx_add_test(NAME device_video_shared_queue_lavapipe COMMAND wallpaperx-device-video-probe shared-decode-queue)
    # Only the two entries that need no hardware decoder. The other four would report a skip here
    # and say nothing the real-GPU entries do not already say; these two exercise the software
    # decode path and the content classifier, which are what CI can actually answer.
    wallpaperx_add_test(NAME video_decoder_no_decoder_lavapipe COMMAND wallpaperx-video-decoder-probe no-decoder)
    wallpaperx_add_test(NAME video_decoder_content_lavapipe COMMAND wallpaperx-video-decoder-probe content)
    # Registered here for the label, not for the ICD: what this probe grades is loader- and
    # driver-independent. CI selects by the lavapipe label and has no GPU, so without these two
    # the only check of how a missing validator is reported never runs there.
    wallpaperx_add_test(NAME validation_grade_installed_lavapipe COMMAND wallpaperx-validation-grade-probe installed)
    wallpaperx_add_test(NAME validation_grade_absent_lavapipe COMMAND wallpaperx-validation-grade-probe absent)
    set_tests_properties(
        device_probe_lavapipe
        device_affinity_probe_lavapipe
        static_renderer_probe_lavapipe
        image_bounds_probe_lavapipe
        descriptor_allocator_probe_lavapipe
        descriptor_inflight_heap_lavapipe
        descriptor_inflight_buffer_lavapipe
        descriptor_inflight_classic_lavapipe
        frame_export_probe_lavapipe
        modifier_roundtrip_probe_lavapipe
        modifier_sensitivity_probe_lavapipe
        ownership_transfer_probe_lavapipe
        consumer_modifier_probe_lavapipe
        frame_acquire_probe_lavapipe
        target_ring_probe_lavapipe
        modifier_filter_probe_lavapipe
        device_lost_probe_lavapipe
        device_video_enabled_lavapipe
        device_video_decode_lavapipe
        device_video_waits_lavapipe
        device_video_shared_queue_lavapipe
        video_decoder_no_decoder_lavapipe
        video_decoder_content_lavapipe
        validation_grade_installed_lavapipe
        validation_grade_absent_lavapipe
        PROPERTIES
            # WALLPAPERX_ALLOW_NO_HEAP_TIER tells descriptor_allocator_probe's
            # Heap-tier tests that resolving to a non-Heap tier here is expected
            # (Lavapipe doesn't implement VK_EXT_descriptor_heap) rather than a
            # regression -- see heapTierGuard() in descriptor_allocator_probe.cpp.
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD};WALLPAPERX_ALLOW_NO_HEAP_TIER=1"
            LABELS "lavapipe"
    )
    # 77 here is the expected outcome wherever this driver has no heap tier: see the non-lavapipe
    # entry. Both entries need it, or the skip reads as a failure.
    set_tests_properties(static_renderer_probe_lavapipe PROPERTIES
                         RESOURCE_LOCK static_renderer_probe_test_image SKIP_RETURN_CODE 77)
    set_tests_properties(descriptor_allocator_probe_lavapipe PROPERTIES SKIP_RETURN_CODE 77)
    set_tests_properties(image_bounds_probe_lavapipe PROPERTIES
                         RESOURCE_LOCK image_bounds_probe_test_image SKIP_RETURN_CODE 77)
    set_tests_properties(descriptor_inflight_heap_lavapipe descriptor_inflight_buffer_lavapipe
                         descriptor_inflight_classic_lavapipe PROPERTIES SKIP_RETURN_CODE 77)
    set_tests_properties(frame_export_probe_lavapipe PROPERTIES RESOURCE_LOCK frame_export_probe_test_image)
    set_tests_properties(modifier_roundtrip_probe_lavapipe modifier_sensitivity_probe_lavapipe
                         PROPERTIES RESOURCE_LOCK modifier_roundtrip_probe_test_image SKIP_RETURN_CODE 77)
    set_tests_properties(ownership_transfer_probe_lavapipe PROPERTIES
                         RESOURCE_LOCK ownership_transfer_probe_test_image SKIP_RETURN_CODE 77)
    set_tests_properties(consumer_modifier_probe_lavapipe PROPERTIES
                         RESOURCE_LOCK consumer_modifier_probe_test_image SKIP_RETURN_CODE 77)
    set_tests_properties(frame_acquire_probe_lavapipe PROPERTIES
                         RESOURCE_LOCK frame_acquire_probe_test_image SKIP_RETURN_CODE 77)
    set_tests_properties(validation_grade_installed_lavapipe validation_grade_absent_lavapipe
                         PROPERTIES SKIP_RETURN_CODE 77)
    # Lavapipe offers one modifier, so this entry is expected to report the split half as
    # unverified and exit 77 there -- see the comment on the non-lavapipe entry.
    set_tests_properties(modifier_filter_probe_lavapipe PROPERTIES SKIP_RETURN_CODE 77)
    # Expected to skip here: no video extension means no decode family to manufacture one onto.
    set_tests_properties(device_video_shared_queue_lavapipe PROPERTIES SKIP_RETURN_CODE 77)
    # 77 here means the ffmpeg command line was missing at configure time and no fixture exists.
    set_tests_properties(video_decoder_no_decoder_lavapipe video_decoder_content_lavapipe
                         PROPERTIES SKIP_RETURN_CODE 77)
    # The video draw entries that need no hardware decoder. On this driver every stream is decoded
    # in software, so these are its host path; the device path is graded on the real GPU only.
    wallpaperx_add_test(NAME video_draw_colour_host_lavapipe COMMAND wallpaperx-video-draw-probe colour-host)
    wallpaperx_add_test(NAME video_draw_edges_host_lavapipe COMMAND wallpaperx-video-draw-probe edges-host)
    wallpaperx_add_test(NAME video_draw_siting_lavapipe COMMAND wallpaperx-video-draw-probe siting)
    wallpaperx_add_test(NAME video_draw_refusal_lavapipe COMMAND wallpaperx-video-draw-probe refusal)
    wallpaperx_add_test(NAME video_draw_allocation_lavapipe COMMAND wallpaperx-video-draw-probe allocation)
    wallpaperx_add_test(NAME video_draw_shape_resize_lavapipe COMMAND wallpaperx-video-draw-probe shape-resize)
    wallpaperx_add_test(NAME video_draw_shape_tags_lavapipe COMMAND wallpaperx-video-draw-probe shape-tags)
    wallpaperx_add_test(NAME video_draw_pipeline_colour_host_lavapipe
             COMMAND wallpaperx-video-draw-probe pipeline-colour-host)
    wallpaperx_add_test(NAME video_draw_placement_lavapipe COMMAND wallpaperx-video-draw-probe placement)
    set_tests_properties(video_draw_colour_host_lavapipe video_draw_edges_host_lavapipe
                         video_draw_siting_lavapipe video_draw_refusal_lavapipe
                         video_draw_allocation_lavapipe
                         video_draw_shape_resize_lavapipe video_draw_shape_tags_lavapipe
                         video_draw_pipeline_colour_host_lavapipe video_draw_placement_lavapipe
                         PROPERTIES ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
                                    LABELS "lavapipe" SKIP_RETURN_CODE 77)
    # The pipeline's entries that need no hardware decoder.
    foreach(MODE sequence-host shape steady-host loop-host loop-cost-host halves-host timing-host start-at-host
                 start-at-host-open-gop bounded-decode-host damaged-host)
        string(REPLACE "-" "_" MODE_NAME "${MODE}")
        wallpaperx_add_test(NAME video_pipeline_${MODE_NAME}_lavapipe COMMAND wallpaperx-video-pipeline-probe ${MODE})
        set_tests_properties(video_pipeline_${MODE_NAME}_lavapipe
                             PROPERTIES ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
                                        LABELS "lavapipe" SKIP_RETURN_CODE 77)
    endforeach()
endif()

# That every entry above really runs isolated, read from ctest's own listing. Only when this is the
# top-level project: under backend/ the backend's entry lists these too.
if(PROJECT_IS_TOP_LEVEL)
    # A configure and fixture build from a path holding shell syntax (X.33). Slow, so its own label.
    if(WALLPAPERX_FFMPEG_EXECUTABLE)
        wallpaperx_add_test(NAME renderer_odd_path_build
                            COMMAND ${CMAKE_COMMAND} -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}
                                    -DWORK=${CMAKE_CURRENT_BINARY_DIR}/odd_path_build
                                    -DGENERATOR=${CMAKE_GENERATOR} -DCXX=${CMAKE_CXX_COMPILER}
                                    -DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}
                                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/odd_path_build_test.cmake)
        set_tests_properties(renderer_odd_path_build PROPERTIES LABELS "oddpath" TIMEOUT 900)
    else()
        wallpaperx_tests_not_registered("ffmpeg CLI not found -- renderer_odd_path_build (X.33) is not registered")
    endif()
    wallpaperx_add_isolation_wrapper_tests()
    wallpaperx_add_isolation_registry()
endif()
