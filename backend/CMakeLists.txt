# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.25)
project(wallpaperx-backend VERSION 0.1.0 LANGUAGES CXX)

# Optimised with debug info unless the caller chose; the sanitizer tree below passes its own.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# --------------------------------------------------------------------------- #
# Sanitizers (opt-in, separate build tree)
# --------------------------------------------------------------------------- #

# Set before add_subdirectory so the renderer is instrumented too -- a ThreadSanitizer
# build that misses the renderer would see the daemon's locks but none of the GPU-side
# state they protect, which is the half worth checking.
#
# TSan is the reason this exists. The daemon has two threads and a documented lock
# order, and TSan tests that order better than any hand-written test could: it flags an
# inversion the first time the two paths interleave, rather than on the run where the
# timing happens to be bad. Use a separate build tree:
#
#   cmake -S backend -B backend/build-tsan -DWALLPAPERX_SANITIZE=thread \
#         -DWALLPAPERX_BUILD_KDE_PLUGIN=OFF
#   ctest --test-dir backend/build-tsan
#
# No TSAN_OPTIONS on that command line, deliberately. The suppressions file and the
# validation waiver are attached to each test as an ENVIRONMENT property further down,
# and a per-test ENVIRONMENT overrides the same variable exported by the caller -- so a
# hand-set TSAN_OPTIONS here would be silently discarded while appearing to take effect.
# Tests that would load the proprietary ICD are disabled rather than left to fail: under
# TSan that driver SEGVs inside its own uninstrumented code, which is red for a reason
# unrelated to this project. Watch the configure output for the "TSan tier:" line -- if
# it warns that every test was disabled, a green ctest run here means nothing.
set(WALLPAPERX_SANITIZE "" CACHE STRING "Build with a sanitizer: thread, address, undefined, or empty")
if(WALLPAPERX_SANITIZE)
    add_compile_options(-fsanitize=${WALLPAPERX_SANITIZE} -g -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${WALLPAPERX_SANITIZE})
    message(STATUS "  Sanitizer: ${WALLPAPERX_SANITIZE}")
endif()

# --------------------------------------------------------------------------- #
# wallpaperx-renderer (subproject)
# --------------------------------------------------------------------------- #

# Off, neither this project nor the renderer builds a test, a probe or a test's tool: what is installed
# and bundled is the same.
option(BUILD_TESTING "Build the tests and everything only they use" ON)

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../renderer
                 ${CMAKE_CURRENT_BINARY_DIR}/renderer)

# --------------------------------------------------------------------------- #
# Dependencies
# --------------------------------------------------------------------------- #

find_package(PkgConfig REQUIRED)

# The daemon and its tests use no Qt and no KDE Frameworks -- they talk DBus through
# sdbus-c++. Only the Plasma wallpaper plugin and wpxctl do. Making that split explicit
# lets a headless machine (CI above all) configure and test the daemon without pulling
# in Qt6 + ECM + Plasma + KF6, which is what kept the DBus tests -- including the only
# coverage of the DMA_BUF wire fields -- out of CI entirely.
option(WALLPAPERX_BUILD_KDE_PLUGIN "Build the Plasma wallpaper plugin and wpxctl (needs Qt6/ECM/Plasma/KF6)" ON)

if(WALLPAPERX_BUILD_KDE_PLUGIN)
    # Qt6 — required for KDE plugin
    find_package(Qt6 REQUIRED COMPONENTS Core DBus Network Quick Qml)
    qt_standard_project_setup()

    # ECM + KDE — required for KDE plugin
    find_package(ECM REQUIRED NO_MODULE)
    set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH} ${CMAKE_MODULE_PATH})
    include(KDEInstallDirs6)
    # Only enable_testing(), the BUILD_TESTING option and ECM's `appstreamtest` entry, a bare
    # add_test() outside the isolation wrapper. This project enables testing itself, and that entry
    # checks the installed files' metadata, which a ctest run never installs.
    set(KDE_SKIP_TEST_SETTINGS TRUE)
    include(KDECMakeSettings)

    find_package(Plasma REQUIRED)
    find_package(KF6 REQUIRED COMPONENTS Package)
    # The plugin learns from it which displays are asleep; without it all count as awake. Plasma's screen locker
    # needs the same library, so the plugin asks for nothing a Plasma desktop lacks.
    find_package(KF6Screen CONFIG QUIET)
endif()

# sdbus-c++
find_package(sdbus-c++ REQUIRED CONFIG)
# libsystemd: the battery watch drives its system bus handshake itself (sdbus-c++ would block on it).
pkg_check_modules(WALLPAPERX_LIBSYSTEMD REQUIRED IMPORTED_TARGET libsystemd)

# nlohmann/json
find_package(nlohmann_json REQUIRED)

# libzip
pkg_check_modules(LIBZIP REQUIRED libzip)

# cpp-httplib — vendored header-only
set(HTTPLIB_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
if(NOT EXISTS "${HTTPLIB_INCLUDE_DIR}/httplib.h")
    message(FATAL_ERROR
        "cpp-httplib not found at third_party/httplib.h\n"
        "Download: https://github.com/yhirose/cpp-httplib/releases\n"
        "Copy httplib.h into backend/third_party/"
    )
endif()

# daemon/log_escape.h and daemon/ring_depth.h, header-only. A target rather than a bare
# include path because the plugin needs both: it logs text that arrived over the bus exactly
# as the daemon does, and it sizes its import cache against the daemon's ring depth.
add_library(wallpaperx-log-escape INTERFACE)
target_include_directories(wallpaperx-log-escape INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

# --------------------------------------------------------------------------- #
# wallpaperx-daemon (placeholder — sources added in later steps)
# --------------------------------------------------------------------------- #

# Daemon logic lives in a static lib so both the executable and the tests link it
# (mirrors the renderer lib + probes layout).
add_library(wallpaperx-daemon-lib STATIC
    daemon/album_picture.cpp
    daemon/chosen_picture.cpp
    daemon/battery_watch.cpp
    daemon/config_preserve.cpp
    daemon/config_store.cpp
    daemon/config_writer.cpp
    daemon/crash_record.cpp
    daemon/decode_load.cpp
    daemon/dbus_service.cpp
    daemon/ffmpeg_log.cpp
    daemon/kept_rows.cpp
    daemon/http_server.cpp
    daemon/log_pump.cpp
    daemon/media_watch.cpp
    daemon/plasma_plugin.cpp
    daemon/processor_check.cpp
    daemon/record_file.cpp
    daemon/pass_breaks.cpp
    daemon/render_worker.cpp
    daemon/resume_record.cpp
    daemon/scan_record.cpp
    daemon/scene_preparer.cpp
    daemon/scene_storage.cpp
    daemon/scene_wallpaper.cpp
    daemon/sound_spectrum.cpp
    daemon/sound_watch.cpp
    daemon/wallpaper_label.cpp
    daemon/wallpaper_manager.cpp
    daemon/wallpaper_manager_scenes.cpp
    daemon/wallpaper_properties.cpp
    daemon/watch_bus.cpp
    ../shared/steam_libraries.cpp
)

target_include_directories(wallpaperx-daemon-lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    # The headers the app includes too.
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared
    ${HTTPLIB_INCLUDE_DIR}
)

# What the daemon and the shader compiler program both hold of a compiled Wallpaper Engine program. Apart
# from the rest, as every source here retires the cached shaders when it changes (below).
add_library(wallpaperx-we-program STATIC
    daemon/we_compat/shader_annotations.cpp
    daemon/we_compat/shader_program.cpp
    ../shared/json_document.cpp
)
target_include_directories(wallpaperx-we-program PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../shared)
target_link_libraries(wallpaperx-we-program PRIVATE nlohmann_json::nlohmann_json)

# shared/'s wallpaper.json and project.json rules, for the daemon and wpxctl.
add_library(wallpaperx-manifest STATIC
    ../shared/wallpaper_manifest.cpp
    ../shared/we_note_addresses.cpp
    ../shared/we_project.cpp
    ../shared/we_read_object.cpp
    ../shared/we_settings_page.cpp
    ../shared/we_unmet.cpp
)
target_include_directories(wallpaperx-manifest PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../shared)
target_link_libraries(wallpaperx-manifest PUBLIC wallpaperx-we-program PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(wallpaperx-manifest PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# Wallpaper Engine scene packages, textures and scene descriptions (docs/phase4): bytes in, CPU-side
# descriptions out. Its own library with no Vulkan and no bus, so its tests run anywhere. shared/'s
# JSON reader and folder-confined opener come with it.
pkg_check_modules(LZ4 REQUIRED IMPORTED_TARGET liblz4)
include(${CMAKE_CURRENT_SOURCE_DIR}/third_party/bc7enc.cmake)
add_library(wallpaperx-we-compat STATIC
    daemon/we_compat/compiler_client.cpp
    daemon/we_compat/helper_process.cpp
    daemon/we_compat/package.cpp
    daemon/we_compat/particle_bones.cpp
    daemon/we_compat/particle_copies.cpp
    daemon/we_compat/particle_motion.cpp
    daemon/we_compat/particle_flock.cpp
    daemon/we_compat/particle_noise.cpp
    daemon/we_compat/particle_path.cpp
    daemon/we_compat/particle_picture.cpp
    daemon/we_compat/particle_reader.cpp
    daemon/we_compat/particle_steps.cpp
    daemon/we_compat/puppet.cpp
    daemon/we_compat/puppet_swing.cpp
    daemon/we_compat/unmet_said.cpp
    daemon/we_compat/picture_copy.cpp
    daemon/we_compat/scene.cpp
    daemon/we_compat/scene_files.cpp
    daemon/we_compat/scene_values.cpp
    daemon/we_compat/sha256.cpp
    daemon/we_compat/shader_cache.cpp
    daemon/we_compat/shader_compiler.cpp
    daemon/we_compat/shader_settings.cpp
    daemon/we_compat/texture.cpp
    daemon/we_compat/texture_plan.cpp
)
target_include_directories(wallpaperx-we-compat
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../shared
    PRIVATE ${STB_INCLUDE_DIR})
target_link_libraries(wallpaperx-we-compat PUBLIC wallpaperx-manifest wallpaperx-we-program
                      PRIVATE PkgConfig::LZ4 nlohmann_json::nlohmann_json wallpaperx-bc7enc Threads::Threads)
# Part of every compressed copy's key, so another encoder's copies are made again.
set_source_files_properties(daemon/we_compat/picture_copy.cpp PROPERTIES
    COMPILE_DEFINITIONS "WALLPAPERX_BC7ENC_SHA256=\"${WALLPAPERX_BC7ENC_SHA256}\"")

# Shader translation runs shaderc on untrusted text, so it lives in a process of its own,
# wallpaperx-shader-compiler, which the daemon starts and which forks a child per program
# (compiler_server.h); nothing above calls shaderc. Linked shared: the cache key covers the libraries
# it loads, so a system update to shaderc, glslang or SPIRV-Tools retires old answers.
#
# The key also covers every source of the libraries this program links and how they are built (below), so
# it links the translation and the process's mechanics, whose limits can make a compile fail, and not
# we-compat, whose sources decide no answer. Its one own source names the two to each other.
pkg_check_modules(WX_SHADERC REQUIRED IMPORTED_TARGET shaderc)
add_library(wallpaperx-we-shader-translate STATIC
    daemon/we_compat/shader_conversions.cpp
    daemon/we_compat/shader_translate.cpp)
target_link_libraries(wallpaperx-we-shader-translate
    PUBLIC wallpaperx-we-program
    PRIVATE PkgConfig::WX_SHADERC Threads::Threads nlohmann_json::nlohmann_json)
add_library(wallpaperx-we-compiler-server STATIC daemon/we_compat/compiler_server.cpp daemon/we_compat/confinement.cpp
            daemon/we_compat/sha256.cpp)
target_link_libraries(wallpaperx-we-compiler-server PUBLIC wallpaperx-we-program)
add_executable(wallpaperx-shader-compiler daemon/we_compat/shader_compiler_main.cpp)
target_link_libraries(wallpaperx-shader-compiler PRIVATE wallpaperx-we-shader-translate wallpaperx-we-compiler-server)
set_target_properties(wallpaperx-we-program wallpaperx-we-shader-translate wallpaperx-we-compiler-server wallpaperx-shader-compiler
                      PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# Scene scripts are strangers' programs, so they run in a process of their own, wallpaperx-scene-scripts, one for
# a scene (script_protocol.h); nothing else links the engine. we-scripts is the daemon's side of it.
include(${CMAKE_CURRENT_SOURCE_DIR}/third_party/quickjs.cmake)
add_library(wallpaperx-we-scripts STATIC daemon/we_scripts/scene_scripts.cpp daemon/we_scripts/script_store.cpp)
target_link_libraries(wallpaperx-we-scripts PUBLIC wallpaperx-we-compat PRIVATE nlohmann_json::nlohmann_json)
set(_wx_script_library "${CMAKE_CURRENT_BINARY_DIR}/we_scripts/script_library.h")
add_custom_command(OUTPUT "${_wx_script_library}"
    COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/daemon/we_scripts/script_library.js
            -DOUT=${_wx_script_library} -P ${CMAKE_CURRENT_SOURCE_DIR}/daemon/we_scripts/embed_library.cmake
    DEPENDS daemon/we_scripts/script_library.js daemon/we_scripts/embed_library.cmake
    VERBATIM)
add_executable(wallpaperx-scene-scripts daemon/we_scripts/script_host.cpp daemon/we_scripts/asked_members.cpp daemon/we_compat/confinement.cpp
               "${_wx_script_library}")
target_include_directories(wallpaperx-scene-scripts PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} "${CMAKE_CURRENT_BINARY_DIR}/we_scripts")
target_link_libraries(wallpaperx-scene-scripts PRIVATE wallpaperx-quickjs)
set_target_properties(wallpaperx-we-scripts wallpaperx-scene-scripts PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_compile_options(wallpaperx-we-scripts PRIVATE -Werror=switch)
target_compile_options(wallpaperx-scene-scripts PRIVATE -Werror=switch)

# An album picture is a stranger's file, so it is decoded in a process of its own too (album_picture.h).
add_executable(wallpaperx-album-picture daemon/album_picture_main.cpp daemon/we_compat/confinement.cpp ../renderer/wallpaper_file.cpp
               ../shared/refused_filesystem.cpp)
target_include_directories(wallpaperx-album-picture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../shared
                           ${CMAKE_CURRENT_SOURCE_DIR}/../renderer ${STB_INCLUDE_DIR})
set_target_properties(wallpaperx-album-picture PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# translation_digest.h, this build's part of the key, from whatever the compiler program turns out to
# link. Run once this file has been read, so that a library linked or a source added further down counts.
# A linked thing it cannot tell to be covered stops the build: our own code is, through its sources, a
# shared library is, as the running compiler hashes it, and a flag is, by its text, unless it brings in
# code that the text only names.
function(_wx_add_translation_digest)
    set(pending wallpaperx-shader-compiler)
    set(libraries "")
    # How our code is built and linked, but for the compile flags, which the listing of the headers needs apart.
    set(how "$<CONFIG>")
    set(brings_code "(^|,)(-l|--library|--?static|-Bstatic)|\\.[ao](,|$)|^@")
    while(pending)
        list(POP_FRONT pending target)
        set(linked "")
        foreach(property LINK_LIBRARIES INTERFACE_LINK_LIBRARIES LINK_OPTIONS INTERFACE_LINK_OPTIONS)
            get_target_property(names ${target} ${property})
            if(names)
                list(APPEND linked ${names})
            endif()
        endforeach()
        foreach(name IN LISTS linked)
            string(REGEX REPLACE "^\\$<LINK_ONLY:(.*)>$" "\\1" name "${name}")
            set(covered FALSE)
            if(TARGET "${name}")
                get_target_property(imported ${name} IMPORTED)
                get_target_property(type ${name} TYPE)
                if(NOT imported OR type MATCHES "^(INTERFACE|SHARED)_LIBRARY$")
                    set(covered TRUE)
                endif()
                if(covered AND NOT name IN_LIST libraries)
                    list(APPEND libraries ${name})
                    list(APPEND pending ${name})
                endif()
            elseif(name MATCHES "^/.*\\.so[.0-9]*$")
                set(covered TRUE)
            elseif(name MATCHES "^-" AND NOT name MATCHES "${brings_code}|\\$<")
                set(covered TRUE)
                string(APPEND how " ${name}")
            endif()
            if(NOT covered)
                message(FATAL_ERROR "${target} links ${name} into the shader compiler: the cached shaders' key covers "
                                    "this project's libraries and shared ones, so it could miss a change to it")
            endif()
        endforeach()
    endwhile()

    # The flags no target carries. The link takes the compile flags as well.
    separate_arguments(options NATIVE_COMMAND "${CMAKE_CXX23_STANDARD_COMPILE_OPTION} ${CMAKE_CXX_FLAGS}")
    set(configurations ${CMAKE_CONFIGURATION_TYPES})
    if(NOT configurations)
        set(configurations "${CMAKE_BUILD_TYPE}")
    endif()
    foreach(configuration IN LISTS configurations)
        string(TOUPPER "${configuration}" suffix)
        separate_arguments(compile_flags NATIVE_COMMAND "${CMAKE_CXX_FLAGS_${suffix}}")
        list(APPEND options "$<$<CONFIG:${configuration}>:${compile_flags}>")
        set(link_flags "${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_EXE_LINKER_FLAGS_${suffix}} ${CMAKE_CXX_STANDARD_LIBRARIES}")
        foreach(property LINK_FLAGS LINK_FLAGS_${suffix})
            get_property(value TARGET wallpaperx-shader-compiler PROPERTY ${property})
            string(APPEND link_flags " ${value}")
        endforeach()
        string(APPEND how "$<$<CONFIG:${configuration}>: ${link_flags}>")
        separate_arguments(words NATIVE_COMMAND "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${suffix}} ${link_flags}")
        foreach(word IN LISTS words)
            if(word MATCHES "${brings_code}")
                message(FATAL_ERROR "The flag ${word} brings code into the shader compiler that the cached shaders' key does "
                                    "not cover, so it could miss a change to it")
            endif()
        endforeach()
    endforeach()
    set(sources "")
    set(includes "")
    set(definitions "")
    foreach(library IN LISTS libraries)
        get_target_property(imported ${library} IMPORTED)
        if(imported)
            continue()
        endif()
        foreach(property CXX_STANDARD CXX_EXTENSIONS COMPILE_FLAGS INTERPROCEDURAL_OPTIMIZATION)
            get_target_property(value ${library} ${property})
            string(APPEND how " ${value}")
        endforeach()
        list(APPEND options "$<TARGET_PROPERTY:${library},COMPILE_OPTIONS>")
        get_target_property(folder ${library} SOURCE_DIR)
        get_target_property(names ${library} SOURCES)
        foreach(source IN LISTS names)
            cmake_path(ABSOLUTE_PATH source BASE_DIRECTORY "${folder}" NORMALIZE)
            list(APPEND sources "${source}")
        endforeach()
        list(APPEND includes "$<TARGET_PROPERTY:${library},INCLUDE_DIRECTORIES>")
        list(APPEND definitions "$<TARGET_PROPERTY:${library},COMPILE_DEFINITIONS>")
    endforeach()

    # One for each configuration of a generator that builds several in one tree.
    set(folder "${CMAKE_CURRENT_BINARY_DIR}/translation_digest/$<CONFIG>")
    set(script "${CMAKE_CURRENT_SOURCE_DIR}/daemon/we_compat/translation_digest.cmake")
    cmake_path(SET root NORMALIZE "${CMAKE_CURRENT_SOURCE_DIR}/..")
    file(GENERATE OUTPUT "${folder}/arguments.cmake" CONTENT
"set(OUT \"${folder}/translation_digest.h\")
set(DEPFILE \"${folder}/translation_digest.d\")
set(ROOT \"${root}\")
set(COMPILER \"${CMAKE_CXX_COMPILER}\")
set(OPTIONS \"${options}\")
set(HOW \"${how}\")
set(SOURCES \"${sources}\")
set(INCLUDES \"$<REMOVE_DUPLICATES:${includes}>\")
set(DEFINITIONS \"$<REMOVE_DUPLICATES:${definitions}>\")
")
    add_custom_command(OUTPUT "${folder}/translation_digest.h"
        COMMAND ${CMAKE_COMMAND} "-DARGUMENTS=${folder}/arguments.cmake" -P "${script}"
        DEPENDS ${sources} "${script}" "${folder}/arguments.cmake" "${CMAKE_CXX_COMPILER}"
        DEPFILE "${folder}/translation_digest.d"
        COMMENT "Identifying the shader translation's sources"
        VERBATIM)
    target_sources(wallpaperx-shader-compiler PRIVATE "${folder}/translation_digest.h")
    target_include_directories(wallpaperx-shader-compiler PRIVATE "${folder}")
endfunction()
cmake_language(DEFER CALL _wx_add_translation_digest)

# Text layers' words into pictures: apart from we-compat, which draws nothing.
pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
pkg_check_modules(HARFBUZZ REQUIRED IMPORTED_TARGET harfbuzz)
pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
pkg_check_modules(FRIBIDI REQUIRED IMPORTED_TARGET fribidi)
add_library(wallpaperx-we-text STATIC daemon/we_render/text_picture.cpp)
target_link_libraries(wallpaperx-we-text
    PUBLIC wallpaperx-we-compat
    PRIVATE PkgConfig::FREETYPE PkgConfig::HARFBUZZ PkgConfig::FONTCONFIG PkgConfig::FRIBIDI)
# Drawing a scene: the one part of the Wallpaper Engine support that needs a device.
add_library(wallpaperx-we-render STATIC daemon/we_render/scene_renderer.cpp daemon/we_render/scene_sharing.cpp daemon/we_render/scene_sounds.cpp daemon/we_render/scene_video.cpp)
target_link_libraries(wallpaperx-we-render PUBLIC wallpaperx-we-compat wallpaperx-we-scripts wallpaperx-we-text wallpaperx-renderer)
# Its own shaders, held in the program: GLSLC_EXECUTABLE is renderer/CMakeLists.txt's.
foreach(_wx_shader still.vert still.frag gathered.vert gathered.frag)
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/we_render/${_wx_shader}.inc"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/we_render"
        COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.3 -mfmt=num -o "${CMAKE_CURRENT_BINARY_DIR}/we_render/${_wx_shader}.inc"
                "${CMAKE_CURRENT_SOURCE_DIR}/daemon/we_render/shaders/${_wx_shader}"
        DEPENDS "daemon/we_render/shaders/${_wx_shader}"
        VERBATIM)
    target_sources(wallpaperx-we-render PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/we_render/${_wx_shader}.inc")
endforeach()
target_include_directories(wallpaperx-we-render PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/we_render")
set_target_properties(wallpaperx-we-text wallpaperx-we-render PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
# The Wallpaper Engine targets check their enums by exhaustive switches; this makes a missed enumerator a build error.
target_compile_options(wallpaperx-we-program PRIVATE -Werror=switch)
target_compile_options(wallpaperx-manifest PRIVATE -Werror=switch)
target_compile_options(wallpaperx-we-compat PRIVATE -Werror=switch)
target_compile_options(wallpaperx-we-shader-translate PRIVATE -Werror=switch)
target_compile_options(wallpaperx-we-compiler-server PRIVATE -Werror=switch)
target_compile_options(wallpaperx-we-text PRIVATE -Werror=switch)
target_compile_options(wallpaperx-we-render PRIVATE -Werror=switch)
# The one daemon source that switches over their enums.
set_source_files_properties(daemon/scene_wallpaper.cpp PROPERTIES COMPILE_OPTIONS -Werror=switch)

# Threads::Threads for the render worker. Current glibc folds pthread into libc so this
# links either way here, but relying on that makes the build silently platform-specific.
find_package(Threads REQUIRED)

# --------------------------------------------------------------------------- #
# Frame import (Step 12)
# --------------------------------------------------------------------------- #
#
# The half of frame sharing that runs in the compositor: an fd the daemon exported becomes a GL
# texture. Its own library, with no Qt in it, so a probe can drive it against a real daemon with
# no scene graph, no window and no Plasma -- the import is where the driver-specific failures
# live, and mixing it into the QQuickItem would make those reachable only through plasmashell.
#
# buffer_claims.cpp apart from it: which of the daemon's images this process still has a live import
# of is decided with no Qt, no EGL and no GPU, so it is graded without them.
add_library(wallpaperx-buffer-claims STATIC kde/buffer_claims.cpp)
# This and the importer end up inside the QML plugin's shared object.
set_target_properties(wallpaperx-buffer-claims PROPERTIES POSITION_INDEPENDENT_CODE ON AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
pkg_check_modules(EGL QUIET IMPORTED_TARGET egl)
find_package(OpenGL QUIET COMPONENTS OpenGL)
if(EGL_FOUND AND OpenGL_OpenGL_FOUND)
    add_library(wallpaperx-frame-import STATIC kde/frame_import.cpp)
    set_target_properties(wallpaperx-frame-import PROPERTIES POSITION_INDEPENDENT_CODE ON)
    # The renderer's directory is on the path for vulkan/drm_formats.h alone -- fourcc constants
    # with no Vulkan in them, shared so the exporter and this importer cannot drift apart.
    target_include_directories(wallpaperx-frame-import PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/kde
                               ${CMAKE_CURRENT_SOURCE_DIR}/../renderer)
    # The imported target carries EGL's include dirs, library dir and -lEGL together; PUBLIC
    # hands all three to the probe and the plugin, which include <EGL/egl.h> themselves.
    target_link_libraries(wallpaperx-frame-import PUBLIC wallpaperx-buffer-claims PkgConfig::EGL OpenGL::GL)
    set(WALLPAPERX_HAVE_FRAME_IMPORT ON)
else()
    # Named rather than silently skipped: without this the plugin cannot display anything, so a
    # build missing it is not a smaller build, it is one that cannot do the step's whole job.
    message(WARNING
        "EGL or OpenGL not found -- the frame importer is not built, and with it the only path "
        "from a rendered frame to the desktop. Install the EGL and OpenGL development packages.")
    set(WALLPAPERX_HAVE_FRAME_IMPORT OFF)
endif()

target_link_libraries(wallpaperx-daemon-lib PUBLIC
    wallpaperx-renderer
    wallpaperx-log-escape
    wallpaperx-we-compat
    wallpaperx-we-render
    wallpaperx-we-scripts
    SDBusCpp::sdbus-c++
    nlohmann_json::nlohmann_json
    Threads::Threads
    ${LIBZIP_LIBRARIES}
)
target_link_libraries(wallpaperx-daemon-lib PRIVATE PkgConfig::WALLPAPERX_LIBSYSTEMD)

include(GNUInstallDirs)
# The renderer module's URI, and the folder inside the wallpaper package its QML imports it from.
set(WALLPAPERX_PLUGIN_MODULE WallpaperXPlugin)
# The package as assembled in this tree, renderer module inside (see the KDE plugin section).
set(WALLPAPERX_PACKAGE_BUILD_DIR ${CMAKE_CURRENT_BINARY_DIR}/bundle/plasma/wallpapers/com.wallpaperx.wallpaper)
set(WALLPAPERX_INSTALL_SHADER_DIR "${CMAKE_INSTALL_DATADIR}/wallpaperx/shaders")
# Relative to the executable, so the daemon finds its shaders under whatever prefix it was
# installed to. The install below refuses a prefix under which this path no longer holds.
cmake_path(ABSOLUTE_PATH CMAKE_INSTALL_BINDIR BASE_DIRECTORY "${CMAKE_INSTALL_PREFIX}" NORMALIZE
           OUTPUT_VARIABLE _wx_configured_bindir)
cmake_path(ABSOLUTE_PATH WALLPAPERX_INSTALL_SHADER_DIR BASE_DIRECTORY "${CMAKE_INSTALL_PREFIX}" NORMALIZE
           OUTPUT_VARIABLE _wx_configured_shader_dir)
file(RELATIVE_PATH WALLPAPERX_SHADER_DIR_FROM_BINDIR "${_wx_configured_bindir}" "${_wx_configured_shader_dir}")

# Where StaticRenderer looks for compiled SPIR-V when nothing overrides it: the build tree's
# shaders for an executable that is in the build tree, and the installed ones, found relative to
# the executable, for any other.
target_compile_definitions(wallpaperx-daemon-lib PRIVATE
    WALLPAPERX_DEFAULT_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}"
    WALLPAPERX_BUILD_RUNTIME_DIR="$<TARGET_FILE_DIR:wallpaperx-daemon>"
    WALLPAPERX_INSTALLED_SHADER_DIR_FROM_BINDIR="${WALLPAPERX_SHADER_DIR_FROM_BINDIR}"
    # /health reports this. Taken from project(... VERSION) rather than written into the
    # source, so the string a user quotes in a bug report cannot be a version the build
    # stopped being. http_server.cpp #errors if it is missing rather than defaulting.
    WALLPAPERX_VERSION="${PROJECT_VERSION}"
)

# The .spv files are produced by a custom target, so nothing links them in -- without
# this the daemon builds fine and then fails at the first SetWallpaper.
add_dependencies(wallpaperx-daemon-lib wallpaperx-shaders)
# Started by the daemon to compile a scene's shaders (shader_compiler.h) and looked for beside
# whatever executable holds the daemon library, so it is built wherever that library is.
add_dependencies(wallpaperx-daemon-lib wallpaperx-shader-compiler)
# And to run a scene's scripts (scene_scripts.h), and to read an album picture (album_picture.h).
add_dependencies(wallpaperx-daemon-lib wallpaperx-scene-scripts wallpaperx-album-picture)

# The daemon talks DBus through sdbus-c++ (via wallpaperx-daemon-lib), not Qt --
# Qt is reserved for the separate WallpaperX KDE plugin .so below.
add_executable(wallpaperx-daemon daemon/main.cpp)
target_link_libraries(wallpaperx-daemon PRIVATE wallpaperx-daemon-lib)
# No Qt here, and qt_standard_project_setup() turned AUTOMOC on for every target.
set_target_properties(wallpaperx-we-compat wallpaperx-daemon-lib wallpaperx-daemon PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# `cmake --install <build> --prefix ~/.local --component daemon` yields a runnable daemon.

# share/, not lib/: systemd --user searches $XDG_DATA_HOME/systemd/user, so a ~/.local prefix
# works as /usr does, and ~/.config/systemd/user stays the user's own place to override it.
set(WALLPAPERX_SYSTEMD_USER_UNIT_DIR "${CMAKE_INSTALL_DATADIR}/systemd/user"
    CACHE STRING "Where the systemd user unit is installed, relative to the prefix or absolute")
# Before anything is copied, so a refused install leaves nothing behind. The unit is generated
# here, not at configure time, because ExecStart names the binary under the prefix the install
# actually uses; and written straight to its destination, since the build tree may not be the
# installing user's to write.
install(CODE "
    set(_wx_bindir \"${CMAKE_INSTALL_BINDIR}\")
    set(_wx_shader_dir \"${WALLPAPERX_INSTALL_SHADER_DIR}\")
    set(_wx_shader_dir_from_bindir \"${WALLPAPERX_SHADER_DIR_FROM_BINDIR}\")
    set(_wx_unit_dir \"${WALLPAPERX_SYSTEMD_USER_UNIT_DIR}\")
    set(_wx_unit_template \"${CMAKE_CURRENT_SOURCE_DIR}/packaging/wallpaperx-daemon.service.in\")
" COMPONENT daemon)
install(CODE [[
    # A relative prefix is taken from the directory the install runs in, as CMake's own rules
    # below take it; the unit needs the absolute path.
    cmake_path(ABSOLUTE_PATH CMAKE_INSTALL_PREFIX NORMALIZE OUTPUT_VARIABLE _wx_prefix)
    cmake_path(ABSOLUTE_PATH _wx_bindir BASE_DIRECTORY "${_wx_prefix}" NORMALIZE
               OUTPUT_VARIABLE _wx_bin)
    cmake_path(ABSOLUTE_PATH _wx_shader_dir BASE_DIRECTORY "${_wx_prefix}" NORMALIZE
               OUTPUT_VARIABLE _wx_shaders)
    # The daemon applies its compiled-in path to /proc/self/exe, which the kernel has resolved
    # through every symbolic link, so the comparison is between resolved paths. Under DESTDIR it is
    # between the paths as written: links in a staging tree say nothing about the target system.
    # A directory the install has yet to create resolves as the part of it that exists, plus the rest.
    function(_wx_resolve path out)
        if(NOT "$ENV{DESTDIR}" STREQUAL "")
            set(${out} "${path}" PARENT_SCOPE)
            return()
        endif()
        set(_head "${path}")
        set(_tail "")
        while(NOT EXISTS "${_head}")
            cmake_path(GET _head FILENAME _name)
            cmake_path(GET _head PARENT_PATH _head)
            if(_tail STREQUAL "")
                set(_tail "${_name}")
            else()
                set(_tail "${_name}/${_tail}")
            endif()
        endwhile()
        file(REAL_PATH "${_head}" _real)
        if(NOT _tail STREQUAL "")
            cmake_path(APPEND _real "${_tail}")
            cmake_path(NORMAL_PATH _real)
        endif()
        set(${out} "${_real}" PARENT_SCOPE)
    endfunction()
    _wx_resolve("${_wx_bin}" _wx_found)
    cmake_path(APPEND _wx_found "${_wx_shader_dir_from_bindir}")
    cmake_path(NORMAL_PATH _wx_found)
    _wx_resolve("${_wx_found}" _wx_found)
    _wx_resolve("${_wx_shaders}" _wx_real_shaders)
    if(NOT _wx_found STREQUAL _wx_real_shaders)
        message(FATAL_ERROR "cannot install to ${_wx_prefix}: the daemon installed to ${_wx_bin} "
                            "would look for its shaders in ${_wx_found}, but they are installed to "
                            "${_wx_shaders}. Install with the configured prefix, configure with "
                            "CMAKE_INSTALL_BINDIR and CMAKE_INSTALL_DATADIR both relative, and do "
                            "not make the bin directory a symbolic link to another place.")
    endif()

    set(_wx_exe "${_wx_bin}/wallpaperx-daemon")
    # systemd refuses these in an executable path however they are escaped ("Executable path
    # contains special characters"), so the unit could never load. * ? [ are its glob characters.
    set(_wx_refused 34 39 42 63 91 92 127)
    foreach(_wx_code RANGE 1 31)
        list(APPEND _wx_refused ${_wx_code})
    endforeach()
    foreach(_wx_code IN LISTS _wx_refused)
        string(ASCII ${_wx_code} _wx_char)
        string(FIND "${_wx_exe}" "${_wx_char}" _wx_at)
        if(NOT _wx_at EQUAL -1)
            message(FATAL_ERROR "systemd cannot run an executable whose path contains a quote, a "
                                "backslash, a control character or one of * ? [: ${_wx_exe}")
        endif()
    endforeach()
    # systemd ignores a unit line that is not valid UTF-8, and counts noncharacters as invalid.
    # Checked on the bytes spelled out in hex, one "xx " per byte, which CMake's regex can match.
    string(HEX "${_wx_exe}" _wx_hex)
    string(REGEX REPLACE "(..)" "\\1 " _wx_hex "${_wx_hex}")
    set(_wx_cont "[89ab][0-9a-f] ")
    string(CONCAT _wx_utf8 "^([0-7][0-9a-f] |c[2-9a-f] ${_wx_cont}|d[0-9a-f] ${_wx_cont}"
           "|e0 [ab][0-9a-f] ${_wx_cont}|e[1-9a-cef] ${_wx_cont}${_wx_cont}|ed [89][0-9a-f] ${_wx_cont}"
           "|f0 [9ab][0-9a-f] ${_wx_cont}${_wx_cont}|f[1-3] ${_wx_cont}${_wx_cont}${_wx_cont}"
           "|f4 8[0-9a-f] ${_wx_cont}${_wx_cont})*$")
    set(_wx_nonchar " (ef b7 [9a][0-9a-f]|ef bf b[ef]|f[0-4] [89ab]f bf b[ef]) ")
    if(NOT _wx_hex MATCHES "${_wx_utf8}" OR " ${_wx_hex}" MATCHES "${_wx_nonchar}")
        message(FATAL_ERROR "systemd cannot load a unit whose executable path is not valid UTF-8: ${_wx_exe}")
    endif()
    # A condition's path is taken whole, unquoted; only its specifiers need escaping.
    string(REPLACE "%" "%%" WALLPAPERX_DAEMON_EXECUTABLE "${_wx_exe}")
    # Anything else is quoted, with % doubled (specifiers are expanded inside quotes too) and
    # the ":" prefix, which stops $ in the path being taken for a variable in argv[0].
    if(_wx_exe MATCHES "^[A-Za-z0-9/._+,:=@~-]+$")
        set(WALLPAPERX_DAEMON_EXEC_START "${_wx_exe}")
    else()
        string(REPLACE "%" "%%" _wx_exe "${_wx_exe}")
        set(WALLPAPERX_DAEMON_EXEC_START ":\"${_wx_exe}\"")
    endif()
    file(READ "${_wx_unit_template}" _wx_unit_text)
    string(CONFIGURE "${_wx_unit_text}" _wx_unit_text @ONLY)

    # What install(FILES) would do: written under DESTDIR, recorded in the manifest without it,
    # 0644 whatever the umask.
    cmake_path(ABSOLUTE_PATH _wx_unit_dir BASE_DIRECTORY "${_wx_prefix}" NORMALIZE)
    set(_wx_unit "${_wx_unit_dir}/wallpaperx-daemon.service")
    set(_wx_staged_unit "$ENV{DESTDIR}${_wx_unit}")
    message(STATUS "Installing: ${_wx_staged_unit}")
    file(WRITE "${_wx_staged_unit}" "${_wx_unit_text}")
    file(CHMOD "${_wx_staged_unit}" PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
    list(APPEND CMAKE_INSTALL_MANIFEST_FILES "${_wx_unit}")
]] COMPONENT daemon)
install(TARGETS wallpaperx-daemon wallpaperx-shader-compiler wallpaperx-scene-scripts wallpaperx-album-picture RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT daemon)
install(DIRECTORY ${WALLPAPERX_SHADER_OUTPUT_DIR}/ DESTINATION ${WALLPAPERX_INSTALL_SHADER_DIR}
        COMPONENT daemon FILES_MATCHING PATTERN "*.spv")
# The licence, and the notices of what is built into the daemon and the programs beside it rather than linked as a shared
# library: all of shared/licenses, and the two that come unpacked with their sources. pipewire is there for its SPA headers,
# whose functions are all inline.
set(WALLPAPERX_INSTALL_LICENSE_DIR "${CMAKE_INSTALL_DATADIR}/licenses/wallpaperx")
set(WALLPAPERX_LICENSE_FILE ${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE)
set(WALLPAPERX_NOTICES_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../shared/licenses)
install(FILES ${WALLPAPERX_LICENSE_FILE} DESTINATION ${WALLPAPERX_INSTALL_LICENSE_DIR} COMPONENT daemon)
install(DIRECTORY ${WALLPAPERX_NOTICES_DIR}/ DESTINATION ${WALLPAPERX_INSTALL_LICENSE_DIR} COMPONENT daemon)
install(FILES ${WALLPAPERX_BC7ENC_LICENSE} DESTINATION ${WALLPAPERX_INSTALL_LICENSE_DIR}/bc7enc COMPONENT daemon)
install(FILES ${WALLPAPERX_QUICKJS_LICENSE} DESTINATION ${WALLPAPERX_INSTALL_LICENSE_DIR}/quickjs-ng COMPONENT daemon)
# Only to make the bundle again when a notice is added or changed.
file(GLOB_RECURSE _wx_notice_files CONFIGURE_DEPENDS ${WALLPAPERX_NOTICES_DIR}/*)

# What the app's first-run setup copies, laid out as it expects beside the app (app/CMakeLists.txt
# stages it there): daemon/bin and the shaders where the daemon looks from bin, and the wallpaper
# package with the renderer module inside (below, with the plugin).
set(WALLPAPERX_BUNDLE_DIR ${CMAKE_CURRENT_BINARY_DIR}/bundle)
add_custom_command(OUTPUT ${WALLPAPERX_BUNDLE_DIR}/daemon.stamp
    COMMAND ${CMAKE_COMMAND}
        -DDAEMON_FILE=$<TARGET_FILE:wallpaperx-daemon>
        -DCOMPILER_FILE=$<TARGET_FILE:wallpaperx-shader-compiler>
        -DSCRIPTS_FILE=$<TARGET_FILE:wallpaperx-scene-scripts>
        -DALBUMS_FILE=$<TARGET_FILE:wallpaperx-album-picture>
        -DSHADER_DIR=${WALLPAPERX_SHADER_OUTPUT_DIR}
        -DSHADER_DIR_FROM_BINDIR=${WALLPAPERX_SHADER_DIR_FROM_BINDIR}
        -DOUT_DIR=${WALLPAPERX_BUNDLE_DIR}/daemon
        -DLICENSE_FILE=${WALLPAPERX_LICENSE_FILE}
        -DNOTICES_DIR=${WALLPAPERX_NOTICES_DIR}
        -DBC7ENC_LICENSE=${WALLPAPERX_BC7ENC_LICENSE}
        -DQUICKJS_LICENSE=${WALLPAPERX_QUICKJS_LICENSE}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/packaging/assemble_daemon.cmake
    COMMAND ${CMAKE_COMMAND} -E touch ${WALLPAPERX_BUNDLE_DIR}/daemon.stamp
    # The target orders the shaders' build; only the files make a changed shader re-run this.
    DEPENDS wallpaperx-daemon wallpaperx-shader-compiler wallpaperx-scene-scripts wallpaperx-album-picture wallpaperx-shaders ${WALLPAPERX_SHADER_SPV_FILES}
            ${CMAKE_CURRENT_SOURCE_DIR}/packaging/assemble_daemon.cmake
            ${CMAKE_CURRENT_SOURCE_DIR}/packaging/content_id.cmake
            ${WALLPAPERX_LICENSE_FILE} ${WALLPAPERX_BC7ENC_LICENSE} ${WALLPAPERX_QUICKJS_LICENSE} ${_wx_notice_files}
    VERBATIM)
add_custom_target(wallpaperx-daemon-bundle ALL DEPENDS ${WALLPAPERX_BUNDLE_DIR}/daemon.stamp)

# --------------------------------------------------------------------------- #
# KDE plugin — wpxctl, the wallpaperxplugin QML module, KDE package install
# --------------------------------------------------------------------------- #

if(WALLPAPERX_BUILD_KDE_PLUGIN)
    add_executable(wpxctl
        wpxctl/main.cpp
        ../shared/property_rules.h
    )
    # The daemon's header-only bus names and setting tables, and shared/: the wallpaper.json and
    # project.json rules the app uses.
    target_include_directories(wpxctl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../shared)
    # Qt Core for its MIME database only: what a plain file holds, image or video.
    target_link_libraries(wpxctl PRIVATE
        wallpaperx-manifest
        Qt6::Core
        SDBusCpp::sdbus-c++
        nlohmann_json::nlohmann_json
    )
    set_target_properties(wpxctl PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

    plasma_install_package(kde/kpackage com.wallpaperx.wallpaper wallpapers wallpaper)
    set(_wx_installed_package_dir
        ${KDE_INSTALL_DATADIR}/${PLASMA_RELATIVE_DATA_INSTALL_DIR}/wallpapers/com.wallpaperx.wallpaper)
    install(FILES ${WALLPAPERX_LICENSE_FILE} DESTINATION ${_wx_installed_package_dir})

    # The renderer module, which the package's WallpaperSurface.qml and ConfigWatch.qml import by
    # relative directory, so it travels inside the package and Plasma needs no import path for it.
    # Its name must never be one an older install left on Qt's import path (com.wallpaperx did).
    #
    # qt_add_qml_module rather than a hand-written qmldir beside a QQmlExtensionPlugin: it
    # generates the qmldir and, the part that matters, the type information. qmllint resolves a
    # module's types only from that -- with a hand-written qmldir it reported WallpaperXRenderer
    # as "not found" even with the module on its import path, which left the file that draws the
    # wallpaper unlintable and the lint suite's own completeness check red.
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        file(GLOB_RECURSE _wx_package_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/kde/kpackage/*)

        # The plugin's file name carries the number shared/plugin_compatibility.h explains.
        set(_wx_compatibility_header ${CMAKE_CURRENT_SOURCE_DIR}/../shared/plugin_compatibility.h)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_wx_compatibility_header})
        file(READ ${_wx_compatibility_header} _wx_compatibility)
        if(NOT _wx_compatibility MATCHES "kPluginCompatibility = ([0-9]+);")
            message(FATAL_ERROR "${_wx_compatibility_header} does not set kPluginCompatibility to a number")
        endif()
        set(_wx_compatibility ${CMAKE_MATCH_1})
        set(_wx_plugin_module_dir ${CMAKE_CURRENT_BINARY_DIR}/qml/${WALLPAPERX_PLUGIN_MODULE})
        # Made before its module, which writes the name into the qmldir. The QML engine loads only
        # lib<that name>.so, and without the prefix the import resolves but the plugin is never loaded.
        qt_add_qml_plugin(wallpaperxplugin
            URI ${WALLPAPERX_PLUGIN_MODULE}
            OUTPUT_DIRECTORY ${_wx_plugin_module_dir})
        set_target_properties(wallpaperxplugin PROPERTIES
            PREFIX "lib" OUTPUT_NAME wallpaperxplugin-${_wx_compatibility})

        qt_add_qml_module(wallpaperxplugin
            URI ${WALLPAPERX_PLUGIN_MODULE}
            VERSION 1.0
            PLUGIN_TARGET wallpaperxplugin
            # Without this the generated qmldir says `optional plugin`, and Qt then declines to
            # load it: the type information alone looks sufficient, so the import resolves but
            # WallpaperXRenderer never gets registered and nothing instantiates.
            NO_PLUGIN_OPTIONAL
            SOURCES kde/wallpaperx_item.cpp kde/wallpaperx_item.h kde/config_read.cpp kde/config_read.h
                    kde/desktop_picture.cpp kde/desktop_picture.h kde/buffer_claims.h
            OUTPUT_DIRECTORY ${_wx_plugin_module_dir})
        target_include_directories(wallpaperxplugin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../shared)
        target_link_libraries(wallpaperxplugin PRIVATE
            wallpaperx-frame-import wallpaperx-log-escape Qt6::Core Qt6::DBus Qt6::Network Qt6::Quick Qt6::Qml)
        if(TARGET KF6::ScreenDpms)
            target_link_libraries(wallpaperxplugin PRIVATE KF6::ScreenDpms)
            target_compile_definitions(wallpaperxplugin PRIVATE WALLPAPERX_HAVE_DPMS=1)
        endif()

        # The same sources give the same plugin, byte for byte, in whatever folder they are built: setup
        # tells by its bytes whether there is anything to install. Hence the path maps, on every library
        # compiled here that is linked into it (the build tree may lie in the source tree, and the last match
        # is the one applied; in gdb: set substitute-path /wallpaperx <the source folder>),
        # SOURCE_DATE_EPOCH, as rcc writes the qmldir's time into the plugin otherwise (it ignores 0), and no
        # run path, whose padding follows the build and install folders. The plugin needs only system
        # libraries, and glibc reads an empty entry in a run path as plasmashell's working directory.
        cmake_path(GET CMAKE_CURRENT_SOURCE_DIR PARENT_PATH _wx_source_root)
        foreach(_wx_target wallpaperxplugin wallpaperx-frame-import wallpaperx-buffer-claims)
            target_compile_options(${_wx_target} PRIVATE
                -ffile-prefix-map=${_wx_source_root}=/wallpaperx
                -ffile-prefix-map=${CMAKE_CURRENT_BINARY_DIR}=/wallpaperx-build)
        endforeach()
        set_target_properties(wallpaperxplugin PROPERTIES
            RULE_LAUNCH_CUSTOM "${CMAKE_COMMAND} -E env SOURCE_DATE_EPOCH=1"
            SKIP_BUILD_RPATH ON
            INSTALL_RPATH ""
            INSTALL_RPATH_USE_LINK_PATH OFF)

        set(_wx_installed_module_dir ${_wx_installed_package_dir}/contents/ui/${WALLPAPERX_PLUGIN_MODULE})
        install(TARGETS wallpaperxplugin LIBRARY DESTINATION ${_wx_installed_module_dir})
        install(FILES
            ${_wx_plugin_module_dir}/qmldir
            ${_wx_plugin_module_dir}/wallpaperxplugin.qmltypes
            DESTINATION ${_wx_installed_module_dir})

        # The package as the app's first-run setup installs it, module inside: the bundle's half
        # beside the daemon's, and what the tests that load the package's QML load.
        add_custom_command(OUTPUT ${WALLPAPERX_BUNDLE_DIR}/package.stamp
            COMMAND ${CMAKE_COMMAND}
                -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/kde/kpackage
                -DMODULE_DIR=${_wx_plugin_module_dir}
                -DPLUGIN_FILE=$<TARGET_FILE:wallpaperxplugin>
                -DMODULE_NAME=${WALLPAPERX_PLUGIN_MODULE}
                -DLICENSE_FILE=${WALLPAPERX_LICENSE_FILE}
                -DPACKAGE_DIR=${WALLPAPERX_PACKAGE_BUILD_DIR}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/packaging/assemble_package.cmake
            COMMAND ${CMAKE_COMMAND} -E touch ${WALLPAPERX_BUNDLE_DIR}/package.stamp
            DEPENDS wallpaperxplugin ${_wx_package_sources} ${WALLPAPERX_LICENSE_FILE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/assemble_package.cmake
                    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/content_id.cmake
            VERBATIM)
        add_custom_target(wallpaperx-plasma-package ALL DEPENDS ${WALLPAPERX_BUNDLE_DIR}/package.stamp)
    else()
        message(WARNING
            "The frame importer is not built, so the QML module that draws wallpapers is not "
            "installed either -- the package will load and report itself, but show nothing.")
    endif()
endif()

message(STATUS "wallpaperx-backend configured")
if(WALLPAPERX_BUILD_KDE_PLUGIN)
    message(STATUS "  Qt6:     ${Qt6_VERSION}")
    message(STATUS "  ECM:     ${ECM_VERSION}")
    if(TARGET KF6::ScreenDpms)
        message(STATUS "  KF6Screen: ${KF6Screen_VERSION}")
    else()
        message(STATUS "  KF6Screen: not found -- the plugin cannot tell that a display is asleep")
    endif()
else()
    message(STATUS "  KDE plugin: disabled (WALLPAPERX_BUILD_KDE_PLUGIN=OFF) -- daemon only")
endif()
message(STATUS "  sdbus:   ${SDBusCpp_VERSION}")

# --------------------------------------------------------------------------- #
# Tests
# --------------------------------------------------------------------------- #

# Nothing a build without tests needs may come below this line.
if(NOT BUILD_TESTING)
    return()
endif()

enable_testing()

# Every ctest entry here is registered through wallpaperx_add_test() or
# wallpaperx_add_display_test(), never add_test(): they run it with a private HOME and XDG
# directories, a network of its own, no live display and a private bus that can start no service. Run from a desktop
# session, a bare entry inherits that session -- and a bus that can activate services starts real
# desktop daemons as the user. test_isolation and test_isolation_registry check both halves.
include(${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests/support/isolated_test.cmake)

if(WALLPAPERX_HAVE_FRAME_IMPORT)
    # The probe lives here rather than beside the renderer's, because it is the importer that is
    # under test and the importer is this repo's. It borrows the renderer's shader and asset
    # directories through the cache variables that module exports.
    add_executable(wallpaperx-frame-import-probe tests/frame_import_probe.cpp)
    target_link_libraries(wallpaperx-frame-import-probe PRIVATE
        wallpaperx-frame-import wallpaperx-renderer)
    add_dependencies(wallpaperx-frame-import-probe wallpaperx-shaders)
    target_include_directories(wallpaperx-frame-import-probe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    # Generated fixtures go to tests/test_image_dir.h's folder, private to each ctest entry.
    target_compile_definitions(wallpaperx-frame-import-probe PRIVATE
        WALLPAPERX_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}")

    # Registered even though it currently skips on this host: an unregistered probe is one
    # nobody runs, and the pairing it needs (a GL context on the same driver the Vulkan device
    # used) is a property of the machine that can change without this file changing. It reports
    # 77 with the reason when it cannot import, which ctest reads as a skip; the probe itself
    # needs no Qt.
    # One entry per import path, each PINNING the one it covers rather than letting the device
    # decide -- a host that resolves to one vendor would otherwise leave the other path covered by
    # nothing. Both are registered unconditionally so the gap is a named skip rather than an
    # absent entry; the lavapipe twin below only adds a second device for the dma_buf path.
    # no-tsan on both: the label says "needs no lavapipe ICD", not "opens no driver" -- these two
    # take whichever GL and Vulkan drivers the host resolves to, which here is the proprietary
    # one. Under TSan its OpenGL library takes a SEGV inside libtsan's own calloc interceptor on
    # a thread that library started, and the runtime aborts with "nested bug in the same thread"
    # before any check runs. A crash inside the sanitizer is not a report, so no suppression can
    # reach it. What that costs: under TSan the lavapipe twin below is the only import path left,
    # so the opaque one is graded in the unsanitized trees only.
    wallpaperx_add_test(NAME frame_import_probe COMMAND wallpaperx-frame-import-probe)
    set_tests_properties(frame_import_probe PROPERTIES
        ENVIRONMENT "WALLPAPERX_FORCE_HANDLE_TYPE=opaque"
        LABELS "novulkan;no-tsan"
        SKIP_RETURN_CODE 77)

    wallpaperx_add_test(NAME frame_import_probe_dmabuf COMMAND wallpaperx-frame-import-probe)
    set_tests_properties(frame_import_probe_dmabuf PROPERTIES
        ENVIRONMENT "WALLPAPERX_FORCE_HANDLE_TYPE=dmabuf"
        LABELS "novulkan;no-tsan"
        SKIP_RETURN_CODE 77)

    # Descriptor growth across hundreds of imports, successful and refused. It opens the host's Vulkan
    # driver, so no `novulkan`; unlabelled, the TSan block disables it, which the proprietary GL
    # library's crash under TSan (above) requires anyway. The lavapipe twin below covers the dma_buf
    # branch in CI.
    add_executable(wallpaperx-frame-import-fd-test tests/frame_import_fd_test.cpp)
    target_link_libraries(wallpaperx-frame-import-fd-test PRIVATE wallpaperx-frame-import wallpaperx-renderer)
    add_dependencies(wallpaperx-frame-import-fd-test wallpaperx-shaders)
    target_include_directories(wallpaperx-frame-import-fd-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-frame-import-fd-test PRIVATE
        WALLPAPERX_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}")
    wallpaperx_add_test(NAME frame_import_fds COMMAND wallpaperx-frame-import-fd-test)
    set_tests_properties(frame_import_fds PROPERTIES
        ENVIRONMENT "WALLPAPERX_FORCE_HANDLE_TYPE=opaque"
        SKIP_RETURN_CODE 77)

    # The generation rules are pure functions, so this needs no GPU and no daemon -- but it does
    # need the item, hence the KDE plugin guard.
    if(WALLPAPERX_BUILD_KDE_PLUGIN)
        add_executable(wallpaperx-frame-generation-test tests/frame_generation_test.cpp)
        # By its file: CMake links no target to a module library.
        target_link_libraries(wallpaperx-frame-generation-test PRIVATE
            $<TARGET_FILE:wallpaperxplugin> Qt6::Core Qt6::Quick Qt6::Qml)
        add_dependencies(wallpaperx-frame-generation-test wallpaperxplugin)
        target_include_directories(wallpaperx-frame-generation-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        wallpaperx_add_test(NAME frame_generation COMMAND wallpaperx-frame-generation-test)
        set_tests_properties(frame_generation PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77)
    endif()

    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_test(NAME frame_import_probe_lavapipe COMMAND wallpaperx-frame-import-probe)
        set_tests_properties(frame_import_probe_lavapipe PROPERTIES
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD};WALLPAPERX_FORCE_HANDLE_TYPE=dmabuf"
            LABELS "lavapipe"
            SKIP_RETURN_CODE 77)
        wallpaperx_add_test(NAME frame_import_fds_lavapipe COMMAND wallpaperx-frame-import-fd-test)
        set_tests_properties(frame_import_fds_lavapipe PROPERTIES
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD};WALLPAPERX_FORCE_HANDLE_TYPE=dmabuf"
            LABELS "lavapipe"
            SKIP_RETURN_CODE 77)
    endif()
endif()

add_executable(wallpaperx-dbus-service-test tests/dbus_service_test.cpp)
target_link_libraries(wallpaperx-dbus-service-test PRIVATE wallpaperx-daemon-lib)
# The test defines sd_bus_send to fail one reply on demand; exported, or libsdbus-c++ binds
# libsystemd's.
target_link_options(wallpaperx-dbus-service-test PRIVATE "LINKER:--export-dynamic-symbol=sd_bus_send")
# Header-only test scaffolding shared with the renderer's probes (support/), for
# reading an exported frame's bytes back through its fd. Not part of the renderer
# library: nothing WallpaperX ships CPU-maps an exported frame, only a test does.
target_include_directories(wallpaperx-dbus-service-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
# The GL importer, to read an opaque-fd frame's pixels on the GPU that exported it
# (tests/served_pixels.h); without it such a frame's contents are reported NOT VERIFIED.
if(WALLPAPERX_HAVE_FRAME_IMPORT)
    target_link_libraries(wallpaperx-dbus-service-test PRIVATE wallpaperx-frame-import)
    target_compile_definitions(wallpaperx-dbus-service-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
endif()

# Step 7's HTTP config server. In-process, like dbus_service_test, and for the same
# reason: half of what it must establish is that /config and GetStatus agree, which needs
# both channels live at once. It binds only ephemeral ports -- never the shipped 18462 --
# so a developer's running daemon and a parallel ctest entry cannot turn a port conflict
# into a failure that looks like a defect.
add_executable(wallpaperx-http-server-test tests/http_server_test.cpp)
target_link_libraries(wallpaperx-http-server-test PRIVATE wallpaperx-daemon-lib)
target_include_directories(wallpaperx-http-server-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
target_compile_definitions(wallpaperx-http-server-test PRIVATE
    # /health reports a version, and it must be the one this build actually is. Taken
    # from the same project(... VERSION) the daemon library compiles in, so a check that
    # http_server.cpp stopped deriving it from the build -- a hardcoded literal, say --
    # fails here.
    WALLPAPERX_EXPECTED_VERSION="${PROJECT_VERSION}"
)

# S7.9's only lever is a failed allocation inside a handler, and it gets there by replacing
# ::operator new/delete in the test binary. A sanitized runtime owns those two functions:
# its versions carry the shadow-memory bookkeeping the tool reasons from, and a replacement
# that forwards to malloc/free silently removes it. Measured under -fsanitize=thread: 90
# "data race in operator delete" reports against threads that were correctly synchronised,
# which is a gate that is red when the code is right. So the instrument is compiled out
# here and the S7.9 phase reports itself as unexercised, which SKIP_RETURN_CODE turns into
# a ctest Skip -- the same trade renderer/CMakeLists.txt makes for image_bounds_probe.
# Any non-empty value counts: an allowlist of sanitizer names is the maintenance burden
# that produced a bug there, and over-skipping announces itself in the test's output.
if(WALLPAPERX_SANITIZE)
    target_compile_definitions(wallpaperx-http-server-test PRIVATE WALLPAPERX_ALLOCATION_INSTRUMENT=0)
endif()

# S7.19, on its own because sanitizeForLog is a pure function of bytes: no bus, no GPU, no
# port. Folding it into either tier above would put an exhaustive byte sweep behind a daemon
# startup and make a pure-function regression unreachable on a host without Vulkan. No
# SKIP_RETURN_CODE and no RESOURCE_LOCK -- nothing here can be inconclusive, and it competes
# with nothing.
add_executable(wallpaperx-log-escape-test tests/log_escape_test.cpp)
target_link_libraries(wallpaperx-log-escape-test PRIVATE wallpaperx-daemon-lib)

# S15.905-S15.907: DecodeLoad (daemon/decode_load.cpp) driven with plain values, no bus, GPU or port.
add_executable(wallpaperx-decode-load-test tests/decode_load_test.cpp)
target_link_libraries(wallpaperx-decode-load-test PRIVATE wallpaperx-daemon-lib)

# The sound's levels as scenes are given them (daemon/sound_spectrum.cpp), from made-up samples.
add_executable(wallpaperx-sound-spectrum-test tests/sound_spectrum_test.cpp)
target_link_libraries(wallpaperx-sound-spectrum-test PRIVATE wallpaperx-daemon-lib)
set_target_properties(wallpaperx-sound-spectrum-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
wallpaperx_add_test(NAME sound_spectrum COMMAND $<TARGET_FILE:wallpaperx-sound-spectrum-test>)
set_tests_properties(sound_spectrum PROPERTIES LABELS "novulkan")

# Step 8's persistence layer, and on its own for the reason above: ConfigStore is a file
# and a parser, and WallpaperManager's save path is GPU-free, so none of it needs a bus, a
# port or a device. It does carry SKIP_RETURN_CODE -- a process running as root cannot make
# a write fail, and that phase must report itself unexercised rather than pass.
add_executable(wallpaperx-config-store-test tests/config_store_test.cpp)
target_link_libraries(wallpaperx-config-store-test PRIVATE wallpaperx-daemon-lib)

# Each caller's share of the render worker's queue, on the manager's record alone.
add_executable(wallpaperx-request-share-test tests/request_share_test.cpp)
target_link_libraries(wallpaperx-request-share-test PRIVATE wallpaperx-daemon-lib)

# The processor-decoding check below the bus: its states, reuse of saved answers, forget() and the
# scan record. Counts open() of its own scratch copies of the renderer's video fixtures.
add_executable(wallpaperx-processor-check-test tests/processor_check_test.cpp)
target_link_libraries(wallpaperx-processor-check-test PRIVATE wallpaperx-daemon-lib)
# renderer/tests for LoadedRange, which keeps the open() hook out of ThreadSanitizer's own calls.
target_include_directories(wallpaperx-processor-check-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
target_compile_definitions(wallpaperx-processor-check-test PRIVATE
    WALLPAPERX_RENDERER_VIDEO_ASSET_DIR="${CMAKE_CURRENT_BINARY_DIR}/renderer/video_assets")
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-processor-check-test wallpaperx-video-fixtures)
endif()

# The same trade the http-server test makes above, for the same measured reason. S10.16's
# allocation half has one lever -- std::thread's constructor allocates before it asks the kernel
# for anything -- and reaching it means replacing ::operator new/delete in this binary. A
# sanitized runtime owns those two, so under a sanitizer the instrument is compiled out, the
# phase reports itself unexercised, and SKIP_RETURN_CODE turns that into a ctest Skip.
if(WALLPAPERX_SANITIZE)
    target_compile_definitions(wallpaperx-config-store-test PRIVATE WALLPAPERX_ALLOCATION_INSTRUMENT=0)
endif()

# The crash-loop breaker's on-disk half: the record the render thread holds while a wallpaper
# is being applied, and what the fatal-signal handler does to it. Its own binary because every
# signal case is a forked child that dies on purpose, and folding those into a tier that also
# holds a Vulkan device or a bus connection means forking a process that owns both.
#
# It needs renderer/tests on the include path for support/forked_child.h, which is where the
# PR_SET_PDEATHSIG preamble and the core-dump suppression live -- shared with the renderer's
# own forking probe rather than copied.
# log_writer_fault.cpp replaces libc's memrchr in this binary, to fault on the log writer's thread.
add_executable(wallpaperx-crash-record-test tests/crash_record_test.cpp tests/log_writer_fault.cpp)
target_link_libraries(wallpaperx-crash-record-test PRIVATE wallpaperx-daemon-lib)
target_include_directories(wallpaperx-crash-record-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
# Nothing here is a QObject, and with WALLPAPERX_BUILD_KDE_PLUGIN=ON KDECMakeSettings turns
# AUTOMOC on for every target in this directory.
set_target_properties(wallpaperx-crash-record-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# Under a sanitizer the runtime installs its own SIGSEGV/SIGABRT handlers and chooses the
# process's exit status, so "the child still died of that signal" grades the sanitizer rather
# than the daemon. The checks that read the death signal report themselves unexercised there
# instead of accusing the handler; the record checks, which run before the chain reaches the
# sanitizer's handler, are unaffected and still run.
if(WALLPAPERX_SANITIZE)
    target_compile_definitions(wallpaperx-crash-record-test PRIVATE WALLPAPERX_SIGNAL_EXIT_IS_THE_SIGNAL=false)
else()
    # A stand-in for a sanitizer's death-callback registration, which a sanitized build has for real.
    target_sources(wallpaperx-crash-record-test PRIVATE tests/sanitizer_death_fake.cpp)
    target_compile_definitions(wallpaperx-crash-record-test PRIVATE WALLPAPERX_FAKE_SANITIZER_DEATH=1)
endif()

# The log writer against a destination that refuses a write or has lost its reader, in forked
# children. log_pump_write_fault.cpp replaces libc's write(2) in this binary to stage the refusal.
add_executable(wallpaperx-log-pump-test tests/log_pump_test.cpp tests/log_pump_write_fault.cpp)
target_link_libraries(wallpaperx-log-pump-test PRIVATE wallpaperx-daemon-lib)
target_include_directories(wallpaperx-log-pump-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
set_target_properties(wallpaperx-log-pump-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# The refusal half of the same feature: what a start does with a record it finds. Separate
# from the binary above because this one drives a WallpaperManager and renders on the GPU,
# while that one forks children that die on purpose -- and forking a process that owns a
# Vulkan device is not a thing to do for convenience.
add_executable(wallpaperx-crash-quarantine-test tests/crash_quarantine_test.cpp)
target_link_libraries(wallpaperx-crash-quarantine-test PRIVATE wallpaperx-daemon-lib)
# The shared children aim their death inside a turn (the test's `aim` namespace); the daemon's code is unchanged.
target_link_options(wallpaperx-crash-quarantine-test PRIVATE
    "LINKER:--wrap=_ZN10wallpaperx12PlayingBlameC1ERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE")
# renderer/tests for support/test_image.h, the shared PNG fixture writer.
target_include_directories(wallpaperx-crash-quarantine-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
set_target_properties(wallpaperx-crash-quarantine-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# RenderWorker's stop for a lost device, in process: interposes vkQueueSubmit to lose the device
# and count what is submitted after the worker reports it.
add_executable(wallpaperx-device-loss-worker-test tests/device_loss_worker_test.cpp)
target_link_libraries(wallpaperx-device-loss-worker-test PRIVATE wallpaperx-daemon-lib)
target_include_directories(wallpaperx-device-loss-worker-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
set_target_properties(wallpaperx-device-loss-worker-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# Step 9's Plasma wallpaper package (kde/kpackage), checked as text: that its metadata
# parses, declares the structure Plasma looks for, and agrees with the install rule below
# and with the plugin id the app's activation script will ask for.
#
# Deliberately outside the if(WALLPAPERX_BUILD_KDE_PLUGIN) guard, unlike everything else
# that concerns the KDE plugin. Nothing here needs Qt, ECM, Plasma or kpackagetool6 -- it
# reads files -- and the sanitizer tree is configured with that option OFF, so putting it
# inside would leave the one tier most likely to be run after an edit blind to a package
# that had stopped installing under the id metadata.json declares.
#
# It links nlohmann_json alone rather than wallpaperx-daemon-lib: the daemon library drags
# in the renderer and the compiled shaders, none of which a text check needs, and the
# lighter target keeps this runnable wherever the source tree is.
add_executable(wallpaperx-kpackage-metadata-test tests/kpackage_metadata_test.cpp)
target_link_libraries(wallpaperx-kpackage-metadata-test PRIVATE nlohmann_json::nlohmann_json)
# Stated here rather than inherited. The targets that link wallpaperx-daemon-lib get this
# directory from its PUBLIC include list; this one deliberately does not link it, and with
# WALLPAPERX_BUILD_KDE_PLUGIN=ON it still compiled because KDECMakeSettings turns on
# CMAKE_INCLUDE_CURRENT_DIR. With the option OFF -- the hosted runner and the sanitizer tree,
# the two configurations this target exists to survive -- KDE's settings are never included
# and `#include "tests/test_report.h"` does not resolve, which fails the whole backend build.
target_include_directories(wallpaperx-kpackage-metadata-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# The files under test are source, not build output, and ctest runs in the build tree. This
# is the only way the test can find them; without it there is nothing to look at.
target_compile_definitions(wallpaperx-kpackage-metadata-test PRIVATE
    WALLPAPERX_BACKEND_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    # The install rules as CMake evaluated them for this tree. A rule sealed inside an if() no build
    # satisfies still reads as live in the source text, and is absent here. Meaningful only where the
    # plugin is built: elsewhere the package rule is rightly absent.
    WALLPAPERX_INSTALL_SCRIPT="${CMAKE_CURRENT_BINARY_DIR}/cmake_install.cmake"
    WALLPAPERX_KDE_PLUGIN_BUILT=$<BOOL:${WALLPAPERX_BUILD_KDE_PLUGIN}>
)

# The QML the wallpaper package ships (kde/kpackage/contents/ui/) put through Qt's QML linter.
# Nothing else in this tree ever compiles those files -- Plasma loads them -- so a property
# named wrongly in a binding or read back under the wrong name is accepted at load time and
# silently shows nothing. What qmllint does *not* catch is written out in the test's own
# header: a name reached through a `var`, and every read and write in a file where a nested
# function declares a `const` or `let`, as main.qml's request handler does.
#
# Outside the if(WALLPAPERX_BUILD_KDE_PLUGIN) guard for the reason kpackage_metadata is: the
# sanitizer tree and the hosted runner both configure with that option OFF.
add_executable(wallpaperx-qml-lint-test tests/qml_lint_test.cpp)
target_link_libraries(wallpaperx-qml-lint-test PRIVATE nlohmann_json::nlohmann_json)
# Same reason as the kpackage_metadata target above: this links no daemon library, so nothing
# else puts backend/ on the include path. The renderer's tests directory is on it for
# support/forked_child.h, which arms the qmllint child against this test dying without
# unwinding (X.8); that header is POSIX-only and pulls in no renderer code.
target_include_directories(wallpaperx-qml-lint-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
# WallpaperSurface.qml imports the project's own QML module, and qmllint can only resolve a
# module's types from the type information the build generates. Passed as the module's parent
# directory because that is what an import path means: the module resolves to a folder of its name
# beneath it. The files themselves are linted in the package assembled in this tree, whose folder
# beside them is what their directory import names. Left undefined when this build produces no
# module, and the entry then reports the file as unlintable rather than failing it.
if(WALLPAPERX_BUILD_KDE_PLUGIN AND WALLPAPERX_HAVE_FRAME_IMPORT)
    target_compile_definitions(wallpaperx-qml-lint-test PRIVATE
        WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
        WALLPAPERX_PACKAGE_BUILD_DIR="${WALLPAPERX_PACKAGE_BUILD_DIR}")
    # The type information the -I path points at is generated by this target.
    add_dependencies(wallpaperx-qml-lint-test wallpaperxplugin wallpaperx-plasma-package)
endif()

# The Plasma wallpaper QML's own behaviour, as against whether it parses: Qt Quick Test loads
# main.qml headless and drives the states it can show (S10.10). Outside the KDE plugin guard for
# the reason the lint test is, and QUIET rather than REQUIRED so a host without Qt's test module
# -- the hosted runner installs no Qt at all -- configures exactly as before and simply does not
# register the entry.
find_package(Qt6 QUIET COMPONENTS QuickTest Qml Network DBus)
if(Qt6QuickTest_FOUND AND Qt6Network_FOUND AND Qt6DBus_FOUND)
    # main.qml's reads go through the plugin's own ConfigRead, compiled in rather than loaded as the
    # module, because this harness keeps the renderer module unloadable on purpose. It needs no plugin
    # build, so every tree with this entry drives the shipped read. AUTOMOC: as for the test below.
    add_library(wallpaperx-test-config-read OBJECT kde/config_read.cpp kde/config_read.h)
    target_link_libraries(wallpaperx-test-config-read PRIVATE Qt6::Qml Qt6::Network Qt6::DBus wallpaperx-log-escape)
    target_include_directories(wallpaperx-test-config-read PRIVATE ${HTTPLIB_INCLUDE_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(wallpaperx-test-config-read PROPERTIES AUTOMOC ON)
    add_executable(wallpaperx-qml-states-test tests/qml_states_test.cpp)
    target_link_libraries(wallpaperx-qml-states-test PRIVATE
        wallpaperx-test-config-read wallpaperx-buffer-claims
        Qt6::QuickTest Qt6::Qml Qt6::Network Qt6::DBus wallpaperx-log-escape Threads::Threads)
    # The stub daemon in that file answers on the daemon's port, where the plugin's read asks.
    target_include_directories(wallpaperx-qml-states-test PRIVATE ${HTTPLIB_INCLUDE_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
    # Explicit, not inherited: qt_standard_project_setup() -- which turns AUTOMOC on globally --
    # is inside the KDE-plugin guard, so a -DWALLPAPERX_BUILD_KDE_PLUGIN=OFF tree (the sanitizer
    # tier's) would otherwise fail to link the Q_OBJECT stub this target now contains.
    set_target_properties(wallpaperx-qml-states-test PROPERTIES AUTOMOC ON)
    # Where the tst_*.qml files live, compiled in rather than passed at run time so the entry
    # cannot be registered against a directory that moved.
    target_compile_definitions(wallpaperx-qml-states-test PRIVATE
        QUICK_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/qml")
    # ConfigRead::ending() called directly: inputs a network case reaches only when Qt happens to
    # report them. No server, no bus, no window.
    add_executable(wallpaperx-config-read-ending-test tests/config_read_ending_test.cpp)
    target_link_libraries(wallpaperx-config-read-ending-test PRIVATE
        wallpaperx-test-config-read wallpaperx-buffer-claims
        Qt6::Qml Qt6::Network Qt6::DBus wallpaperx-log-escape Threads::Threads)
    target_include_directories(wallpaperx-config-read-ending-test PRIVATE ${HTTPLIB_INCLUDE_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(wallpaperx-config-read-ending-test PROPERTIES AUTOMOC ON)
    # The settings page in the dialog Plasma itself opens it in, from the package as built, with a stub on the daemon's port.
    if(WALLPAPERX_BUILD_KDE_PLUGIN AND WALLPAPERX_HAVE_FRAME_IMPORT)
        find_package(PlasmaQuick QUIET)
    endif()
    if(PlasmaQuick_FOUND)
        add_executable(wallpaperx-config-pane-desktop-test tests/config_pane_desktop_test.cpp)
        target_link_libraries(wallpaperx-config-pane-desktop-test PRIVATE
            Plasma::Plasma Plasma::PlasmaQuick KF6::Package Qt6::Quick Qt6::Qml Qt6::DBus Threads::Threads ${CMAKE_DL_LIBS})
        target_include_directories(wallpaperx-config-pane-desktop-test PRIVATE ${HTTPLIB_INCLUDE_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(wallpaperx-config-pane-desktop-test PRIVATE
            WALLPAPERX_PACKAGE_BUILD_DIR="${WALLPAPERX_PACKAGE_BUILD_DIR}")
        # Its own QQuickItem::grabToImage() and QScreen::model() are what Qt Quick and the plugin are to call.
        set_target_properties(wallpaperx-config-pane-desktop-test PROPERTIES ENABLE_EXPORTS ON)
        add_dependencies(wallpaperx-config-pane-desktop-test wallpaperxplugin wallpaperx-plasma-package)
    endif()
else()
    message(STATUS "  QML state tests: disabled (no Qt6 QuickTest module) -- S10.10 stays uncovered here")
endif()

# Qt is asked where it keeps its tools before any directory is guessed; a hand-written list can
# only ever describe layouts someone thought of. Not REQUIRED and not a link dependency, so a
# host with no Qt configures exactly as before. The literal hints stay for the other direction
# -- a host with qmllint but no Qt CMake package -- and because Arch keeps Qt 6's tools in
# /usr/lib/qt6/bin, off PATH.
if(NOT QT6_INSTALL_PREFIX)
    find_package(Qt6 QUIET COMPONENTS Qml)
endif()
set(WALLPAPERX_QMLLINT_HINTS /usr/lib/qt6/bin /usr/lib64/qt6/bin /usr/lib/x86_64-linux-gnu/qt6/bin)
if(QT6_INSTALL_PREFIX AND QT6_INSTALL_BINS)
    list(PREPEND WALLPAPERX_QMLLINT_HINTS "${QT6_INSTALL_PREFIX}/${QT6_INSTALL_BINS}")
endif()
find_program(WALLPAPERX_QMLLINT_EXECUTABLE
    NAMES qmllint qmllint-qt6
    HINTS ${WALLPAPERX_QMLLINT_HINTS}
    DOC "Qt's QML linter, used by the qml_lint test to grade the Plasma wallpaper QML")

# find_program establishes a name; the test needs a capability. A qmllint predating Qt 6's
# --json writes usage text to stderr and nothing to stdout, so accepting it unprobed skips the
# test forever while the warning below -- the one signal that says this coverage is absent --
# stays silent, suppressed by exactly the case that needs it.
#
# The verdict goes in a plain variable and the cache entry is never cleared: it may have been
# set with -D, and clearing it replaces a developer's chosen linter with a fresh system search
# on the next configure -- silently, and it is how the test's stand-in linters are supplied.
set(WALLPAPERX_QMLLINT_FOR_TEST "${WALLPAPERX_QMLLINT_EXECUTABLE}")
if(WALLPAPERX_QMLLINT_EXECUTABLE)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/qmllint_probe.qml" "import QtQml\nQtObject {}\n")
    execute_process(
        COMMAND "${WALLPAPERX_QMLLINT_EXECUTABLE}" --json - "${CMAKE_CURRENT_BINARY_DIR}/qmllint_probe.qml"
        OUTPUT_VARIABLE WALLPAPERX_QMLLINT_PROBE_OUT
        # Captured only to keep an old qmllint's usage text out of the configure log.
        ERROR_VARIABLE WALLPAPERX_QMLLINT_PROBE_ERR
        RESULT_VARIABLE WALLPAPERX_QMLLINT_PROBE_RESULT
        TIMEOUT 15)
    file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/qmllint_probe.qml")
    # The exit status is deliberately not consulted for the accept/reject decision: a working
    # qmllint exits nonzero for a file with findings and still emits the report, so the output
    # is the only usable answer -- the same reason the test itself grades the JSON body rather
    # than the status. A substring, not parsed JSON: the weakest property the test's own reader
    # needs, so this stays strictly more permissive than the test and a tool accepted here but
    # rejected there still ends in that test's named skip rather than a false pass.
    string(FIND "${WALLPAPERX_QMLLINT_PROBE_OUT}" "\"files\"" WALLPAPERX_QMLLINT_PROBE_FILES)
    if(WALLPAPERX_QMLLINT_PROBE_FILES LESS 0)
        # Only to name the cause: empty output arrives equally from a pre---json qmllint, one
        # that could not start, and one killed at the TIMEOUT. CMake stores a number for a
        # process that ran and a message for one that did not.
        if(WALLPAPERX_QMLLINT_PROBE_RESULT MATCHES "^[0-9]+$")
            set(WALLPAPERX_QMLLINT_WHY "it did not answer --json with a \"files\" report")
        else()
            set(WALLPAPERX_QMLLINT_WHY "it could not be run to completion (${WALLPAPERX_QMLLINT_PROBE_RESULT})")
        endif()
        message(STATUS "Rejecting ${WALLPAPERX_QMLLINT_EXECUTABLE}: ${WALLPAPERX_QMLLINT_WHY}")
        set(WALLPAPERX_QMLLINT_FOR_TEST "")
    endif()
endif()

if(NOT WALLPAPERX_QMLLINT_FOR_TEST)
    message(WARNING
        "no usable qmllint that understands --json -- the qml_lint test cannot lint the Plasma wallpaper QML "
        "(the lint half of S10.9/S10.12) and will report itself to ctest as SKIPPED, not passed. If a STATUS line "
        "above says one was rejected, it names the cause; -UWALLPAPERX_QMLLINT_EXECUTABLE searches again. Otherwise "
        "install Qt 6's qmllint to get that coverage.")
endif()

# The files under test are source, not build output, and ctest runs in the build tree. The
# linter path is resolved here so a host without it produces a named skip, not an exec failure
# inside a fork.
target_compile_definitions(wallpaperx-qml-lint-test PRIVATE
    WALLPAPERX_BACKEND_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    WALLPAPERX_QMLLINT_EXECUTABLE="${WALLPAPERX_QMLLINT_FOR_TEST}"
)
# Qt's own QML directory, so the linter can be run with only it and the build tree's module on its
# import path: its default path would otherwise find whatever system-wide QML modules it holds first.
if(QT6_INSTALL_PREFIX AND QT6_INSTALL_QML)
    target_compile_definitions(wallpaperx-qml-lint-test PRIVATE
        WALLPAPERX_QT_QML_IMPORT_DIR="${QT6_INSTALL_PREFIX}/${QT6_INSTALL_QML}")
endif()

# The system-level tier: spawns the real wallpaperx-daemon executable and drives it over
# the bus. It links the daemon library only for the DBus name/interface constants and
# the client-side test scaffolding -- deliberately not to call into the daemon's code,
# since the point of this tier is that the daemon under test is a separate program.
add_executable(wallpaperx-daemon-system-test tests/daemon_system_test.cpp)
target_link_libraries(wallpaperx-daemon-system-test PRIVATE wallpaperx-daemon-lib)
target_include_directories(wallpaperx-daemon-system-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
# S6.35 needs a session bus it is allowed to destroy under a running daemon, which the
# one dbus-run-session hands the test is not: the test's own connection lives on it.
# Located here rather than found at runtime so a host without dbus-daemon produces a
# named skip in the test's output instead of an exec failure inside a fork.
find_program(DBUS_DAEMON_EXECUTABLE dbus-daemon)
if(NOT DBUS_DAEMON_EXECUTABLE)
    # This warning is emitted once and then cached, so it must not be the only signal --
    # and it no longer is: the test itself now exits 77 when it cannot start a private bus,
    # and SKIP_RETURN_CODE below turns that into a ctest SKIP. A host without dbus-daemon
    # therefore reports daemon_system as skipped rather than passed, every run, which is
    # the difference between "S6.35 held" and "S6.35 never ran".
    message(WARNING
        "dbus-daemon not found -- daemon_system_test cannot exercise the connection-loss goal (S6.35) "
        "and will report itself to ctest as SKIPPED, not passed. Install dbus to get that coverage.")
    set(DBUS_DAEMON_EXECUTABLE "")
endif()

target_compile_definitions(wallpaperx-daemon-system-test PRIVATE
    WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
    WALLPAPERX_DBUS_DAEMON_BINARY="${DBUS_DAEMON_EXECUTABLE}"
    # The configuration every entry's bus runs on; the nested bus this test starts uses it too.
    WALLPAPERX_ISOLATED_SESSION_CONF="${WALLPAPERX_ISOLATED_SESSION_CONF}"
)
# Baking the path in is not enough -- without this the test can be built and run against
# a stale or missing daemon binary, and would report the daemon's absence as a bus
# timeout thirty seconds later.
add_dependencies(wallpaperx-daemon-system-test wallpaperx-daemon)
# As dbus_service_test: reads the real daemon's opaque-fd frame through the plugin's GL importer.
if(WALLPAPERX_HAVE_FRAME_IMPORT)
    target_link_libraries(wallpaperx-daemon-system-test PRIVATE wallpaperx-frame-import)
    target_compile_definitions(wallpaperx-daemon-system-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
endif()

# --------------------------------------------------------------------------- #
# Step 13 Stage E1: a video wallpaper drawn by the daemon
# --------------------------------------------------------------------------- #
#
# Its own binary rather than another phase of dbus_service_test, for one reason. On this GPU
# ffmpeg's Vulkan decoder raises VUID-VkVideoBeginCodingInfoKHR-flags-07244 on every decode, so
# any process that draws a video stops being able to grade "zero validation warnings" the way
# that file does. This binary excuses that one message id -- by id, through the validation
# layer's own filter, announced on every run -- and keeping it separate leaves dbus_service_test's
# oracle exactly as strict as it was.
set(WALLPAPERX_BACKEND_VIDEO_ASSET_DIR ${CMAKE_CURRENT_BINARY_DIR}/video_assets)
find_program(WALLPAPERX_FFMPEG_EXECUTABLE ffmpeg)
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    file(MAKE_DIRECTORY ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR})
    # Four vertical bands over 320x120, drawn against a 64x48 monitor. Covering that monitor
    # crops to the middle half, so a correct draw shows green then yellow and no red or blue at
    # all: a stretch, a letterbox, an off-centre crop and a mirrored draw each put a band where
    # the check does not expect one. Tagged with setparams rather than -color_*, which libx264
    # drops silently -- the same trap renderer/CMakeLists.txt records for its own fixtures.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_bands.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i color=c=black:size=320x240:rate=10:duration=1
                -vf "drawbox=x=0:y=0:w=320:h=60:color=0xFF0000@1:t=fill,drawbox=x=0:y=60:w=320:h=60:color=0x00FF00@1:t=fill,drawbox=x=0:y=120:w=320:h=60:color=0xFFFF00@1:t=fill,drawbox=x=0:y=180:w=320:h=60:color=0x0000FF@1:t=fill,format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"
                -c:v libx264 -profile:v baseline -g 5 -pix_fmt yuv420p
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_bands.mp4
        COMMENT "Generating video wallpaper fixture wallpaper_bands.mp4"
        VERBATIM
    )
    # The same bands in a file that holds exactly one picture. A session opened on it parks after
    # its first picture and decodes no more, which is what lets the phases that count opens and
    # decodes inside one render pass attribute every count to that pass: with a file that keeps
    # playing, the clock decodes on the same thread between the counter reset and the read, and no
    # counter can say which of the two did it. Also the fixture for "a one-picture video is shown
    # once and never decoded again".
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_one_picture.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i color=c=black:size=320x240:rate=10:duration=1
                -vf "drawbox=x=0:y=0:w=320:h=60:color=0xFF0000@1:t=fill,drawbox=x=0:y=60:w=320:h=60:color=0x00FF00@1:t=fill,drawbox=x=0:y=120:w=320:h=60:color=0xFFFF00@1:t=fill,drawbox=x=0:y=180:w=320:h=60:color=0x0000FF@1:t=fill,format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"
                -frames:v 1 -c:v libx264 -profile:v baseline -g 5 -pix_fmt yuv420p
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_one_picture.mp4
        COMMENT "Generating video wallpaper fixture wallpaper_one_picture.mp4"
        VERBATIM
    )
    # The same bands again, at one picture every two seconds. The gap is the point: it is longer --
    # by more than twice -- than the interval after which video_wallpaper_test's daemon decides
    # nothing is collecting a monitor's pictures (750 ms there; production's two seconds is not what
    # that test runs with),
    # so a daemon that measured that interval from the last HAND-OVER -- rather than from the oldest
    # picture nobody has taken -- would call its own consumer gone between two pictures of this file
    # and freeze it. Every other fixture here plays ten pictures a second, where the two rules agree.
    # Three pictures, so the check crosses the gap twice without the entry taking a minute.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_slow.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i color=c=black:size=320x240:rate=1/2:duration=6
                -vf "drawbox=x=0:y=0:w=320:h=60:color=0xFF0000@1:t=fill,drawbox=x=0:y=60:w=320:h=60:color=0x00FF00@1:t=fill,drawbox=x=0:y=120:w=320:h=60:color=0xFFFF00@1:t=fill,drawbox=x=0:y=180:w=320:h=60:color=0x0000FF@1:t=fill,format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"
                -c:v libx264 -profile:v baseline -g 1 -pix_fmt yuv420p -r 1/2
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_slow.mp4
        COMMENT "Generating video wallpaper fixture wallpaper_slow.mp4"
        VERBATIM
    )
    # A file that declares a rate no screen can show: 240 pictures timed at 1000 a second. The
    # daemon's floor on the gap between pictures caps it at 120 a second, so this plays in full and
    # slower than its author meant. Without a floor near what a display can do, a file like this one
    # -- and wallpapers are exactly the thing this project plans to take from a workshop -- drives
    # the single GPU thread at whatever rate it asks for, which the QA pass measured as 688 renders
    # a second and a twelvefold rise in every other client's frame-fetch latency.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_fast.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i color=c=black:size=320x240:rate=1000:duration=0.24
                -vf "drawbox=x=0:y=0:w=320:h=120:color=0xFF0000@1:t=fill,drawbox=x=0:y=120:w=320:h=120:color=0x00FF00@1:t=fill,format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"
                -c:v libx264 -profile:v baseline -g 30 -pix_fmt yuv420p -r 1000
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_fast.mp4
        COMMENT "Generating video wallpaper fixture wallpaper_fast.mp4"
        VERBATIM
    )
    # The film we_render_test plays inside scenes: 40 pictures at ten a second, the first alone a key picture, so the way to
    # any of them leads through all before it. Top left red, green, blue or yellow by its second; below that white; the
    # right half the grey 6 n, n being the picture's number. No edit list, so that the lengths it states are its only ones.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/scene_count.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i color=c=black:size=64x64:rate=10:duration=4
                -vf "format=gbrp,geq=r='if(gte(X,32),6*N,if(gte(Y,32),255,255*(lt(N,10)+gte(N,30))))':g='if(gte(X,32),6*N,if(gte(Y,32),255,255*(between(N,10,19)+gte(N,30))))':b='if(gte(X,32),6*N,if(gte(Y,32),255,255*between(N,20,29)))',scale=out_color_matrix=bt709:out_range=tv,format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"
                -c:v libx264 -profile:v main -bf 0 -crf 6 -g 1000 -keyint_min 1000 -sc_threshold 0 -pix_fmt yuv420p -use_editlist 0
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/scene_count.mp4
        COMMENT "Generating video wallpaper fixture scene_count.mp4"
        VERBATIM
    )
    # The other end of the same clamp: three pictures eight seconds apart, which is past the
    # five-second ceiling on one picture's interval. A gap that long is read as a discontinuity
    # rather than a pause, so the wallpaper advances after five seconds instead of eight -- which is
    # what keeps a timestamp jump from freezing a wallpaper for as long as the jump says.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_gap.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i color=c=black:size=320x240:rate=1/8:duration=24
                -vf "drawbox=x=0:y=0:w=320:h=120:color=0xFF0000@1:t=fill,drawbox=x=0:y=120:w=320:h=120:color=0x00FF00@1:t=fill,format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"
                -c:v libx264 -profile:v baseline -g 1 -pix_fmt yuv420p -r 1/8
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_gap.mp4
        COMMENT "Generating video wallpaper fixture wallpaper_gap.mp4"
        VERBATIM
    )
    # A 120 a second file whose container rounds timestamps to whole milliseconds -- Matroska does
    # -- so its gaps read 8, 9, 8 ms. The floor held on each gap alone raises every 8 to 8.33 and
    # leaves the 9, and plays the file at 116 a second; held between due times it plays at 120.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate120_ms.mkv
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i color=c=black:size=320x240:rate=120:duration=3
                -vf "drawbox=x=0:y=0:w=320:h=120:color=0xFF0000@1:t=fill,format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"
                -c:v libx264 -profile:v baseline -g 30 -pix_fmt yuv420p
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate120_ms.mkv
        COMMENT "Generating video wallpaper fixture wallpaper_rate120_ms.mkv"
        VERBATIM
    )
    # Four seconds at 120 pictures a second, moving, in each codec the frame-rate setting thins differently:
    # H.264 and H.265 (each encoder's defaults, so B pictures nothing references) and AV1.
    foreach(codec "h264@libx264" "hevc@libx265" "av1@libsvtav1")
        string(REPLACE "@" ";" codec "${codec}")
        list(GET codec 0 codec_name)
        list(GET codec 1 codec_encoder)
        add_custom_command(
            OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate120_${codec_name}.mp4
            COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                    -f lavfi -i testsrc2=size=320x240:rate=120:duration=4
                    -vf "format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"
                    -c:v ${codec_encoder} -pix_fmt yuv420p
                    ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate120_${codec_name}.mp4
            COMMENT "Generating video wallpaper fixture wallpaper_rate120_${codec_name}.mp4"
            VERBATIM
        )
    endforeach()
    # 240 pictures a second with regular timestamps, twice the cap at speed 1: the file whose own time
    # trails the capped drawing time by design, which is where the schedule's late test and the lag it
    # banks are graded.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate240.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i color=c=black:size=320x240:rate=240:duration=3
                -vf "drawbox=x=0:y=0:w=320:h=120:color=0xFF0000@1:t=fill,format=yuv420p,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"
                -c:v libx264 -profile:v baseline -g 30 -pix_fmt yuv420p -r 240
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate240.mp4
        COMMENT "Generating video wallpaper fixture wallpaper_rate240.mp4"
        VERBATIM
    )
    # Twelve seconds of 4K whose only keyframe is its first: a video resumed 150 pictures in decodes
    # them all to catch up, which is what makes a catch-up that holds the GPU in one piece visible.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_4k_long_gop.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i testsrc2=size=3840x2160:rate=30:duration=12
                -c:v libx264 -preset ultrafast -crf 32 -g 1000 -keyint_min 1000 -sc_threshold 0 -pix_fmt yuv420p
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_4k_long_gop.mp4
        COMMENT "Generating video wallpaper fixture wallpaper_4k_long_gop.mp4"
        VERBATIM
    )
    # Two seconds of 160x120 pictures at 30 a second with an AAC stereo sound track at 48 kHz, for
    # audio_playback_test. `beeps`: a 40 ms 1 kHz beep at 0.5 amplitude every half second, so each
    # beep's heard time can be set against the picture at its timestamp; `tone`: a 440 Hz tone, a whole
    # number of cycles long, so a loop that plays correctly has no gap and no dip; `beeps_short_audio`:
    # the beeps with the sound ending 50 ms before the pictures; `beeps_long`: twelve seconds, the beeps on
    # the left and a 440 Hz tone at 0.3 on the right, for checks that must finish before a loop could
    # re-anchor the sound and that need a stretch with no sound told from a quiet one; `tone_slow`: the
    # tone under one picture every two seconds, so a round runs only when something wakes the worker;
    # `beeps_slow`: beeps_long's sound under those slow pictures, so a beep can be set against a picture
    # that stays on screen for two seconds; `tone_rate240` and `tone_rate120`: the tone under pictures
    # above and at the daemon's 120-a-second cap; `one_picture_tone`: one picture and three seconds of
    # the tone, a file that plays its sound alone; `beeps_rate240`: the beeps under 240 pictures a second.
    # Quoted so the commas stay in the filter. Fields, '@'-separated: name, sound, sound length,
    # picture length, pictures a second.
    foreach(sound
            "wallpaper_beeps.mp4@0.5*sin(2*PI*1000*t)*lt(mod(t,0.5),0.04)@2@2@30"
            "wallpaper_tone.mp4@0.5*sin(2*PI*440*t)@2@2@30"
            "wallpaper_beeps_short_audio.mp4@0.5*sin(2*PI*1000*t)*lt(mod(t,0.5),0.04)@1.95@2@30"
            "wallpaper_beeps_long.mp4@0.5*sin(2*PI*1000*t)*lt(mod(t,0.5),0.04)|0.3*sin(2*PI*440*t)@12@12@30"
            "wallpaper_tone_slow.mp4@0.5*sin(2*PI*440*t)@10@10@0.5"
            "wallpaper_beeps_slow.mp4@0.5*sin(2*PI*1000*t)*lt(mod(t,0.5),0.04)|0.3*sin(2*PI*440*t)@10@10@0.5"
            "wallpaper_tone_rate240.mp4@0.5*sin(2*PI*440*t)@4@4@240"
            "wallpaper_tone_rate120.mp4@0.5*sin(2*PI*440*t)@4@4@120"
            "wallpaper_one_picture_tone.mp4@0.5*sin(2*PI*440*t)@3@1@1"
            "wallpaper_beeps_rate240.mp4@0.5*sin(2*PI*1000*t)*lt(mod(t,0.5),0.04)@2@2@240"
            # One beep in a 0.3 s loop, under kShortestHandedPass: every loop is handed on as its first picture waits.
            "wallpaper_beeps_300ms.mp4@0.5*sin(2*PI*1000*t)*lt(mod(t,0.5),0.04)@0.3@0.3@30")
        string(REPLACE "@" ";" sound "${sound}")
        list(GET sound 0 sound_name)
        list(GET sound 1 sound_expr)
        list(GET sound 2 sound_length)
        list(GET sound 3 picture_length)
        list(GET sound 4 picture_rate)
        add_custom_command(
            OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/${sound_name}
            COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                    -f lavfi -i color=c=gray:size=160x120:rate=${picture_rate}:duration=${picture_length}
                    -f lavfi -i "aevalsrc=exprs='${sound_expr}':s=48000:d=${sound_length}"
                    -c:v libx264 -profile:v baseline -g 30 -pix_fmt yuv420p
                    -c:a aac -b:a 128k -ar 48000 -ac 2
                    ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/${sound_name}
            COMMENT "Generating video wallpaper fixture ${sound_name}"
            VERBATIM
        )
        list(APPEND WALLPAPERX_BACKEND_SOUND_ASSETS ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/${sound_name})
    endforeach()
    # Lossless sound whose left channel is a ramp naming each frame's place in the file (0.4 s sawtooth,
    # +-0.1) and whose right is a 440 Hz tone, so audio_playback_test can read where a speed change's join
    # lands. pcm_f32le: a lossy codec would blur the ramp past the 1 ms the join is graded to.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_ramp.mkv
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i color=c=gray:size=160x120:rate=10:duration=10
                -f lavfi -i "aevalsrc=exprs='0.1*(2*mod(t,0.4)/0.4-1)|0.5*sin(2*PI*440*t)':s=48000:d=10"
                -c:v libx264 -profile:v baseline -g 30 -pix_fmt yuv420p
                -c:a pcm_f32le -ar 48000 -ac 2
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_ramp.mkv
        COMMENT "Generating video wallpaper fixture wallpaper_ramp.mkv"
        VERBATIM
    )
    list(APPEND WALLPAPERX_BACKEND_SOUND_ASSETS ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_ramp.mkv)
    # beeps_long's sound under twelve seconds of a moving pattern in main-profile H.264 with two B-frames
    # between references, never themselves referenced (b-pyramid none, no adaptive placement): two of every
    # three pictures are ones a decoder may skip, for audio_playback_test's picture-skipping phases.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_beeps_bframes.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i testsrc2=size=160x120:rate=30:duration=12
                -f lavfi -i "aevalsrc=exprs='0.5*sin(2*PI*1000*t)*lt(mod(t,0.5),0.04)|0.3*sin(2*PI*440*t)':s=48000:d=12"
                -c:v libx264 -profile:v main -preset veryfast -g 30 -sc_threshold 0 -bf 2
                -x264-params b-pyramid=none:b-adapt=0 -pix_fmt yuv420p
                -c:a aac -b:a 128k -ar 48000 -ac 2
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_beeps_bframes.mp4
        COMMENT "Generating video wallpaper fixture wallpaper_beeps_bframes.mp4"
        VERBATIM
    )
    list(APPEND WALLPAPERX_BACKEND_SOUND_ASSETS ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_beeps_bframes.mp4)
    # The beeps (beeps_long's two channels) under baseline H.264 with three key-picture layouts, for
    # audio_playback_test's skip-level phases: `allkey`, every picture a key picture, so no level skips
    # anything; `allkey10`, the same at 10 a second, so a pass's few pictures add little time of their own
    # past their decode, and each decode can take longer than the sound's hand-over lead;
    # `onekey`, one key picture a pass; `farkeys`, key pictures 6 s apart, past the daemon's 5 s ceiling on
    # one gap. Fields, '@'-separated: name, length, pictures a second, x264 arguments.
    foreach(keyed
            "wallpaper_beeps_allkey.mp4@2@30@-g 1"
            "wallpaper_beeps_allkey10.mp4@2@10@-g 1"
            "wallpaper_beeps_onekey.mp4@2@30@-g 1000 -keyint_min 1000 -sc_threshold 0"
            "wallpaper_beeps_farkeys.mp4@18@30@-g 1000 -keyint_min 1000 -sc_threshold 0 -force_key_frames 0,6,12 -forced-idr 1")
        string(REPLACE "@" ";" keyed "${keyed}")
        list(GET keyed 0 keyed_name)
        list(GET keyed 1 keyed_length)
        list(GET keyed 2 keyed_rate)
        list(GET keyed 3 keyed_args)
        separate_arguments(keyed_args UNIX_COMMAND "${keyed_args}")
        add_custom_command(
            OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/${keyed_name}
            COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                    -f lavfi -i color=c=gray:size=160x120:rate=${keyed_rate}:duration=${keyed_length}
                    -f lavfi -i "aevalsrc=exprs='0.5*sin(2*PI*1000*t)*lt(mod(t,0.5),0.04)|0.3*sin(2*PI*440*t)':s=48000:d=${keyed_length}"
                    -c:v libx264 -profile:v baseline ${keyed_args} -pix_fmt yuv420p
                    -c:a aac -b:a 128k -ar 48000 -ac 2
                    ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/${keyed_name}
            COMMENT "Generating video wallpaper fixture ${keyed_name}"
            VERBATIM
        )
        list(APPEND WALLPAPERX_BACKEND_SOUND_ASSETS ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/${keyed_name})
    endforeach()
    # No sound; 30 pictures a second, with one timestamp jump of 6.03 s after the first second (pictures at
    # 0 to 0.967 s, then 7 to 7.967 s): one gap past the daemon's 5 s ceiling between two packets in a row.
    # MPEG-TS, which stores no sample durations, so the picture before the jump keeps its own 1/30 s.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_jump.ts
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i "color=c=gray:size=160x120:rate=30:duration=2,settb=1/30,setpts='if(lt(N,30),N,N+180)'"
                -fps_mode passthrough -c:v libx264 -profile:v baseline -g 30 -pix_fmt yuv420p -f mpegts
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_jump.ts
        COMMENT "Generating video wallpaper fixture wallpaper_jump.ts"
        VERBATIM
    )
    list(APPEND WALLPAPERX_BACKEND_SOUND_ASSETS ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_jump.ts)
    # The beeps at 30 pictures a second up to 1.9 s, then pictures at 1.91 s and 1.92 s, the last shown
    # 63 ms: a pass of 1.9833 s whose last picture is on screen longer than the one before. The short steps
    # put the point 100 ms before the pass's end before the 1.91 s picture is decoded, which on a constant
    # rate it would follow (audio_playback_test's longLastLoop). MP4 keeps the last sample's duration only
    # as the step to a following picture, so one more picture is encoded and cut off by a stream copy,
    # which keeps it; the sound is muxed after, since the cut also shortens a stream copied beside it. The
    # encoder is given the filter's 1/600 s time base, or the steps are rounded to a 30th of a second.
    set(_wx_last_long_video ${CMAKE_CURRENT_BINARY_DIR}/beeps_last_long_video.mp4)
    set(_wx_last_long_cut ${CMAKE_CURRENT_BINARY_DIR}/beeps_last_long_cut.mp4)
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_beeps_last_long.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i "color=c=gray:size=160x120:rate=30:duration=2.0333,settb=1/600,setpts='if(lt(N,58),20*N,if(eq(N,58),1146,if(eq(N,59),1152,1190)))'"
                -fps_mode passthrough -enc_time_base 1/600 -frames:v 61
                -c:v libx264 -profile:v baseline -g 30 -pix_fmt yuv420p ${_wx_last_long_video}
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error -i ${_wx_last_long_video} -c copy -frames:v 60 ${_wx_last_long_cut}
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error -i ${_wx_last_long_cut}
                -f lavfi -i "aevalsrc=exprs='0.5*sin(2*PI*1000*t)*lt(mod(t,0.5),0.04)':s=48000:d=1.9833"
                -map 0:v -map 1:a -c:v copy -c:a aac -b:a 128k -ar 48000 -ac 2
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_beeps_last_long.mp4
        COMMENT "Generating video wallpaper fixture wallpaper_beeps_last_long.mp4"
        VERBATIM
    )
    list(APPEND WALLPAPERX_BACKEND_SOUND_ASSETS ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_beeps_last_long.mp4)
    # Two seconds of the tone in the other containers a wallpaper's sound may come in, for
    # audio_playback_test's seek to the start. Fields, '@'-separated: name, picture codec, sound codec.
    foreach(container
            "wallpaper_seek_mp3.avi@mpeg4@libmp3lame"
            "wallpaper_seek_aac.flv@libx264@aac"
            "wallpaper_seek_aac.mkv@libx264@aac"
            "wallpaper_seek_aac.ts@libx264@aac"
            "wallpaper_seek_opus.webm@libvpx-vp9@libopus"
            "wallpaper_seek_vorbis.webm@libvpx-vp9@libvorbis"
            "wallpaper_seek_vorbis.ogv@libtheora@libvorbis")
        string(REPLACE "@" ";" container "${container}")
        list(GET container 0 container_name)
        list(GET container 1 picture_codec)
        list(GET container 2 sound_codec)
        add_custom_command(
            OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/${container_name}
            COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                    -f lavfi -i color=c=gray:size=160x120:rate=30:duration=2
                    -f lavfi -i "aevalsrc=exprs='0.5*sin(2*PI*440*t)':s=48000:d=2"
                    -c:v ${picture_codec} -pix_fmt yuv420p -c:a ${sound_codec} -ac 2
                    ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/${container_name}
            COMMENT "Generating video wallpaper fixture ${container_name}"
            VERBATIM
        )
        list(APPEND WALLPAPERX_BACKEND_SOUND_ASSETS ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/${container_name})
    endforeach()
    # Two seconds of a moving pattern with B-frames (-bf 3), over twice ffmpeg's 32 KiB read buffer, so a
    # read after a seek reaches the file. B-frames give its first packet a presentation time apart from
    # its decode time, so a rewind has a second seek to try, and its pass ends on a read that fails at
    # the end of the file. Not noise: on noise x264 makes no B-frames however it is asked. No sound track.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_reads_bframes.mp4
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i testsrc2=s=320x240:r=30:d=2
                -c:v libx264 -pix_fmt yuv420p -preset veryfast -bf 3
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_reads_bframes.mp4
        COMMENT "Generating video wallpaper fixture wallpaper_reads_bframes.mp4"
        VERBATIM
    )
    list(APPEND WALLPAPERX_BACKEND_SOUND_ASSETS ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_reads_bframes.mp4)
    # Exactly 16384 frames of 48 kHz stereo, one fill of the sound engine: the first fill takes it whole
    # without meeting its end.
    add_custom_command(
        OUTPUT ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/sound_16384_frames.wav
        COMMAND ${WALLPAPERX_FFMPEG_EXECUTABLE} -y -v error
                -f lavfi -i "sine=f=440:r=48000" -af "atrim=end_sample=16384,volume=2" -ac 2 -c:a pcm_s16le
                ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/sound_16384_frames.wav
        COMMENT "Generating sound fixture sound_16384_frames.wav"
        VERBATIM
    )
    list(APPEND WALLPAPERX_BACKEND_SOUND_ASSETS ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/sound_16384_frames.wav)
    add_custom_target(wallpaperx-backend-video-fixtures
                      DEPENDS ${WALLPAPERX_BACKEND_SOUND_ASSETS}
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/scene_count.mp4
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_4k_long_gop.mp4
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate240.mp4
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_bands.mp4
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_one_picture.mp4
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_slow.mp4
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_fast.mp4
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_gap.mp4
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate120_ms.mkv
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate120_h264.mp4
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate120_hevc.mp4
                              ${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}/wallpaper_rate120_av1.mp4)
else()
    message(STATUS "  ffmpeg CLI: not found -- the video wallpaper fixture is not generated, and "
                   "video_wallpaper will report itself to ctest as a skip rather than a pass")
endif()

add_executable(wallpaperx-video-wallpaper-test tests/video_wallpaper_test.cpp)
target_link_libraries(wallpaperx-video-wallpaper-test PRIVATE wallpaperx-daemon-lib PkgConfig::FONTCONFIG)
# renderer/tests for the shared probe scaffolding: the frame mapper, the cover-crop
# expectation, the PNG fixture writer and the validation grade.
target_include_directories(wallpaperx-video-wallpaper-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
target_compile_definitions(wallpaperx-video-wallpaper-test PRIVATE
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
# The scene phases build Wallpaper Engine scenes in this process, which runs the shader compiler.
target_compile_definitions(wallpaperx-video-wallpaper-test PRIVATE
    WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
    WALLPAPERX_SCENE_SCRIPTS_PATH="$<TARGET_FILE:wallpaperx-scene-scripts>")
add_dependencies(wallpaperx-video-wallpaper-test wallpaperx-shader-compiler wallpaperx-scene-scripts)
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-video-wallpaper-test wallpaperx-backend-video-fixtures)
endif()
# The renderer's counter fixture, which draws its frame number into every picture: what lets the
# resume phases say which picture a served frame is. Its directory is the renderer's binary directory,
# which this file names when it adds that subproject.
target_compile_definitions(wallpaperx-video-wallpaper-test PRIVATE
    WALLPAPERX_COUNTER_VIDEO="${CMAKE_CURRENT_BINARY_DIR}/renderer/video_assets/counter_long.mp4")
if(TARGET wallpaperx-video-fixtures)
    add_dependencies(wallpaperx-video-wallpaper-test wallpaperx-video-fixtures)
endif()
# The GL importer, to read an opaque-fd frame's pixels back on the driver that exported it; a dma_buf
# frame is mapped instead. Without it the resume phases report the opaque path as not answerable.
if(WALLPAPERX_HAVE_FRAME_IMPORT)
    target_link_libraries(wallpaperx-video-wallpaper-test PRIVATE wallpaperx-frame-import)
    target_compile_definitions(wallpaperx-video-wallpaper-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
endif()

# A video's sound (Step 15 chunk 5c): the decoder alone, the output against a private PipeWire the
# test starts in its entry's own runtime directory, the manager's steering of it, and fatal signals
# on the sound thread. It interposes pw_stream_new/connect/queue_buffer, swr_convert/swr_free and
# av_find_best_stream, so
# it needs libpipewire's headers and dlsym. Without a pipewire binary the sound phases skip.
find_program(WALLPAPERX_PIPEWIRE_EXECUTABLE pipewire DOC "The private sound server audio_playback_test starts")
pkg_check_modules(WALLPAPERX_TEST_PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
add_executable(wallpaperx-audio-playback-test tests/audio_playback_test.cpp)
# libswresample comes with the renderer, through wallpaperx-daemon-lib.
target_link_libraries(wallpaperx-audio-playback-test PRIVATE wallpaperx-daemon-lib
    PkgConfig::WALLPAPERX_TEST_PIPEWIRE ${CMAKE_DL_LIBS})
# The test's own view of clock rounds and session turns (its `turns` namespace); the daemon's code is unchanged.
target_link_options(wallpaperx-audio-playback-test PRIVATE
    "LINKER:--wrap=_ZN10wallpaperx16WallpaperManager12advanceVideoENSt6chrono10time_pointINS1_3_V212steady_clockENS1_8durationIlSt5ratioILl1ELl1000000000EEEEEE"
    "LINKER:--wrap=_ZN10wallpaperx12PlayingBlameC1ERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"
    "LINKER:--wrap=_ZN10wallpaperx10AudioTrack4playERKNS0_6AnchorE")
target_include_directories(wallpaperx-audio-playback-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests ${CMAKE_CURRENT_SOURCE_DIR}/../renderer)
set_target_properties(wallpaperx-audio-playback-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
if(WALLPAPERX_PIPEWIRE_EXECUTABLE)
    set(_wx_pipewire "${WALLPAPERX_PIPEWIRE_EXECUTABLE}")
else()
    set(_wx_pipewire "")
endif()
target_compile_definitions(wallpaperx-audio-playback-test PRIVATE
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}"
    WALLPAPERX_PIPEWIRE_BINARY="${_wx_pipewire}"
    WALLPAPERX_PRIVATE_PIPEWIRE_CONF="${CMAKE_CURRENT_SOURCE_DIR}/tests/private_pipewire.conf")
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-audio-playback-test wallpaperx-backend-video-fixtures)
endif()

# The HTTP tier reads the same clip, for the one thing only it can answer: what /health says about a
# monitor showing a video. Attached here rather than at that target's own definition because the
# fixture directory is not known until this point in the file.
target_compile_definitions(wallpaperx-http-server-test PRIVATE
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-http-server-test wallpaperx-backend-video-fixtures)
endif()

# Step 13 Stage E5's shutdown watchdog needs a stop that genuinely cannot finish, in the real daemon:
# a library preloaded into it that parks the manager's teardown inside a decoder free. Test-only --
# nothing shipped links it, and it does nothing unless the test sets its variable.
add_library(wallpaperx-test-wedge-shim SHARED tests/wedge_shim.cpp)
# ffmpeg's headers only: the shim tells the daemon's own decoder context from the ones ffmpeg opens
# while probing a file, which is a field of AVCodecContext. It calls through dlsym, never by link.
pkg_check_modules(WALLPAPERX_SHIM_LIBAV REQUIRED IMPORTED_TARGET libavcodec libavutil)
target_link_libraries(wallpaperx-test-wedge-shim PRIVATE ${CMAKE_DL_LIBS} PkgConfig::WALLPAPERX_SHIM_LIBAV)
target_include_directories(wallpaperx-test-wedge-shim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
set_target_properties(wallpaperx-test-wedge-shim PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_compile_definitions(wallpaperx-daemon-system-test PRIVATE
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}"
    WALLPAPERX_WEDGE_SHIM="$<TARGET_FILE:wallpaperx-test-wedge-shim>")
add_dependencies(wallpaperx-daemon-system-test wallpaperx-test-wedge-shim)
# The renderer's damaged and refused fixtures, for the processor-decoding state over the bus.
target_compile_definitions(wallpaperx-daemon-system-test PRIVATE
    WALLPAPERX_RENDERER_VIDEO_ASSET_DIR="${CMAKE_CURRENT_BINARY_DIR}/renderer/video_assets")
# Whether the renderer generates the VP9 fixture (ffmpeg with libvpx-vp9): its row is dropped only when the
# build left it out, so a fixture missing despite the recipe still reports NOT VERIFIED.
get_directory_property(_wx_vp9_recipes DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/../renderer
                       DEFINITION WALLPAPERX_VP9_RECIPES)
if(_wx_vp9_recipes)
    target_compile_definitions(wallpaperx-daemon-system-test PRIVATE WALLPAPERX_HAVE_VP9_FIXTURE=1)
else()
    target_compile_definitions(wallpaperx-daemon-system-test PRIVATE WALLPAPERX_HAVE_VP9_FIXTURE=0)
endif()
if(TARGET wallpaperx-video-fixtures)
    add_dependencies(wallpaperx-daemon-system-test wallpaperx-video-fixtures)
endif()

# daemon_system_test's frameAllocationFailure phase fails one chosen allocation on the daemon's
# frame-reply thread (tests/alloc_fail_shim.cpp). Test-only, and inert unless the test names the
# control file it arms.
add_library(wallpaperx-test-alloc-fail-shim SHARED tests/alloc_fail_shim.cpp)
target_link_libraries(wallpaperx-test-alloc-fail-shim PRIVATE ${CMAKE_DL_LIBS})
target_include_directories(wallpaperx-test-alloc-fail-shim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
                           ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
set_target_properties(wallpaperx-test-alloc-fail-shim PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_compile_definitions(wallpaperx-daemon-system-test PRIVATE
    WALLPAPERX_ALLOC_FAIL_SHIM="$<TARGET_FILE:wallpaperx-test-alloc-fail-shim>")
add_dependencies(wallpaperx-daemon-system-test wallpaperx-test-alloc-fail-shim)

# The device-loss exit needs a lost device in the real daemon, and hanging a real GPU takes
# the desktop with it: a library preloaded into it that fails the daemon's queue submissions as
# VK_ERROR_DEVICE_LOST once a trigger file exists. Test-only, like the wedge shim; Vulkan's headers
# only, since it reaches the loader through dlsym.
add_library(wallpaperx-test-device-lost-shim SHARED tests/device_lost_shim.cpp)
# Found again here: the renderer's find_package() is scoped to its own directory.
find_package(Vulkan REQUIRED)
target_link_libraries(wallpaperx-test-device-lost-shim PRIVATE ${CMAKE_DL_LIBS} Vulkan::Headers)
target_include_directories(wallpaperx-test-device-lost-shim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
set_target_properties(wallpaperx-test-device-lost-shim PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
# daemon_system_test holds a render at its submission, and loses the device, during a failed start.
target_compile_definitions(wallpaperx-daemon-system-test PRIVATE
    WALLPAPERX_DEVICE_LOST_SHIM="$<TARGET_FILE:wallpaperx-test-device-lost-shim>")
add_dependencies(wallpaperx-daemon-system-test wallpaperx-test-device-lost-shim)

# What that library's one line does to the stream it lands on. Links the Vulkan loader only for the
# entry point the shim interposes; the fake submit never reaches a driver.
add_executable(wallpaperx-device-lost-shim-test tests/device_lost_shim_test.cpp)
target_link_libraries(wallpaperx-device-lost-shim-test PRIVATE Vulkan::Vulkan)
target_include_directories(wallpaperx-device-lost-shim-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
                           ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
set_target_properties(wallpaperx-device-lost-shim-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_compile_definitions(wallpaperx-device-lost-shim-test PRIVATE
    WALLPAPERX_DEVICE_LOST_SHIM="$<TARGET_FILE:wallpaperx-test-device-lost-shim>")
add_dependencies(wallpaperx-device-lost-shim-test wallpaperx-test-device-lost-shim)
# AddressSanitizer refuses to start unless its runtime is first in the initial library list, and
# the children of this entry and of daemon_system preload shims; each test keeps an inherited
# LD_PRELOAD ahead of them. Set after the wrapper's `--`, through env, so it reaches the test alone:
# in the entry's environment it would reach /bin/sh and the bus as well, whose exit the leak checker
# reports.
set(_wx_asan_preload "")
if(WALLPAPERX_SANITIZE STREQUAL "address")
    execute_process(COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libasan.so
                    OUTPUT_VARIABLE _wx_asan_runtime OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(IS_ABSOLUTE "${_wx_asan_runtime}" AND EXISTS "${_wx_asan_runtime}")
        set(_wx_asan_preload env "LD_PRELOAD=${_wx_asan_runtime}")
    else()
        message(WARNING "No AddressSanitizer runtime found to preload; device_lost_shim and daemon_system's "
                        "preloading phases will not start here")
    endif()
endif()
wallpaperx_add_test(NAME device_lost_shim COMMAND ${_wx_asan_preload} $<TARGET_FILE:wallpaperx-device-lost-shim-test>)
# no-tsan: preloading an uninstrumented library into a sanitized binary is untried.
set_tests_properties(device_lost_shim PROPERTIES LABELS "novulkan;no-tsan" SKIP_RETURN_CODE 77)

# The planned-restart phases: a resume record that cannot be written, and the restart held at a chosen
# point for an outside stop to land in. Test-only; inert unless the test sets its variables.
add_library(wallpaperx-test-restart-hold-shim SHARED tests/restart_hold_shim.cpp)
target_link_libraries(wallpaperx-test-restart-hold-shim PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(wallpaperx-test-restart-hold-shim PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# The real daemon losing its device, exiting 75, and being started again on the same HOME.
add_executable(wallpaperx-device-loss-restart-test tests/device_loss_restart_test.cpp)
target_link_libraries(wallpaperx-device-loss-restart-test PRIVATE wallpaperx-daemon-lib)
target_include_directories(wallpaperx-device-loss-restart-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
set_target_properties(wallpaperx-device-loss-restart-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_compile_definitions(wallpaperx-device-loss-restart-test PRIVATE
    WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
    WALLPAPERX_DEVICE_LOST_SHIM="$<TARGET_FILE:wallpaperx-test-device-lost-shim>"
    WALLPAPERX_WEDGE_SHIM="$<TARGET_FILE:wallpaperx-test-wedge-shim>"
    WALLPAPERX_RESTART_HOLD_SHIM="$<TARGET_FILE:wallpaperx-test-restart-hold-shim>"
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
add_dependencies(wallpaperx-device-loss-restart-test wallpaperx-daemon wallpaperx-test-device-lost-shim
                 wallpaperx-test-wedge-shim wallpaperx-test-restart-hold-shim)
# The planned-restart phase reads which picture a served frame is: the renderer's counter fixture, and
# the GL importer for an opaque-fd frame, as video_wallpaper_test does.
target_compile_definitions(wallpaperx-device-loss-restart-test PRIVATE
    WALLPAPERX_COUNTER_VIDEO="${CMAKE_CURRENT_BINARY_DIR}/renderer/video_assets/counter_long.mp4")
if(TARGET wallpaperx-video-fixtures)
    add_dependencies(wallpaperx-device-loss-restart-test wallpaperx-video-fixtures)
endif()
if(WALLPAPERX_HAVE_FRAME_IMPORT)
    target_link_libraries(wallpaperx-device-loss-restart-test PRIVATE wallpaperx-frame-import)
    target_compile_definitions(wallpaperx-device-loss-restart-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
endif()

# The install: runs `cmake --install` on this build tree into scratch prefixes and starts the copy.
find_program(SYSTEMD_ANALYZE_EXECUTABLE systemd-analyze)
if(NOT SYSTEMD_ANALYZE_EXECUTABLE)
    set(SYSTEMD_ANALYZE_EXECUTABLE "")
endif()
add_executable(wallpaperx-daemon-install-test tests/daemon_install_test.cpp)
target_link_libraries(wallpaperx-daemon-install-test PRIVATE wallpaperx-daemon-lib)
target_include_directories(wallpaperx-daemon-install-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
set_target_properties(wallpaperx-daemon-install-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_compile_definitions(wallpaperx-daemon-install-test PRIVATE
    WALLPAPERX_CMAKE_COMMAND="${CMAKE_COMMAND}"
    WALLPAPERX_BUILD_DIR="${CMAKE_BINARY_DIR}"
    WALLPAPERX_SHADER_OUTPUT_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}"
    # The layout this tree installs, so an overridden one is not graded as a broken install.
    WALLPAPERX_TEST_UNIT_DIR="${WALLPAPERX_SYSTEMD_USER_UNIT_DIR}"
    WALLPAPERX_TEST_BINDIR="${CMAKE_INSTALL_BINDIR}"
    WALLPAPERX_TEST_SHADER_DIR="${WALLPAPERX_INSTALL_SHADER_DIR}"
    # Both archives as this tree keeps them, so that no test needs the network for one.
    WALLPAPERX_TEST_BC7ENC_ARCHIVE="${WALLPAPERX_BC7ENC_KEPT_ARCHIVE}"
    WALLPAPERX_TEST_QUICKJS_ARCHIVE="${WALLPAPERX_QUICKJS_KEPT_ARCHIVE}"
    WALLPAPERX_TEST_BUNDLE_DIR="${WALLPAPERX_BUNDLE_DIR}"
    WALLPAPERX_SYSTEMD_ANALYZE="${SYSTEMD_ANALYZE_EXECUTABLE}"
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}"
    # For a scratch configure of this project, which must succeed on whatever host built this one.
    WALLPAPERX_BACKEND_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    WALLPAPERX_CMAKE_GENERATOR="${CMAKE_GENERATOR}"
    WALLPAPERX_BUILD_KDE_PLUGIN_SETTING="${WALLPAPERX_BUILD_KDE_PLUGIN}")
add_dependencies(wallpaperx-daemon-install-test wallpaperx-daemon wallpaperx-daemon-bundle)
# P4.453: the encoder's archive is refused unless it is the one named.
wallpaperx_add_test(NAME encoder_archive COMMAND ${CMAKE_COMMAND}
    -DMODULE=${CMAKE_CURRENT_SOURCE_DIR}/third_party/bc7enc.cmake
    -DARCHIVE=${WALLPAPERX_BC7ENC_KEPT_ARCHIVE}
    -DSCRATCH=${CMAKE_CURRENT_BINARY_DIR}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder_archive_test.cmake)
set_tests_properties(encoder_archive PROPERTIES LABELS "novulkan" TIMEOUT 60 SKIP_REGULAR_EXPRESSION "NOT VERIFIED:")

if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-daemon-system-test wallpaperx-backend-video-fixtures)
    add_dependencies(wallpaperx-device-loss-restart-test wallpaperx-backend-video-fixtures)
    add_dependencies(wallpaperx-daemon-install-test wallpaperx-backend-video-fixtures)
endif()

# These targets have no Q_OBJECT / Qt usage; AUTOMOC is on globally via
# qt_standard_project_setup(), so turn it off here to skip a pointless moc step.
if(WALLPAPERX_BUILD_KDE_PLUGIN)
    set_target_properties(wallpaperx-dbus-service-test
                          wallpaperx-daemon-system-test wallpaperx-http-server-test
                          wallpaperx-log-escape-test wallpaperx-decode-load-test wallpaperx-config-store-test wallpaperx-request-share-test
                          wallpaperx-kpackage-metadata-test wallpaperx-qml-lint-test
                          wallpaperx-video-wallpaper-test
        PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
endif()

# Not through wallpaperx-frame-import, which carries EGL and OpenGL: this decides which images the
# process still holds with neither, and stays registered on a host that has no EGL.
add_executable(wallpaperx-buffer-claims-test tests/buffer_claims_test.cpp)
target_link_libraries(wallpaperx-buffer-claims-test PRIVATE wallpaperx-buffer-claims)
target_include_directories(wallpaperx-buffer-claims-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(wallpaperx-buffer-claims-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# `novulkan` claims the test opens no Vulkan driver. CI and the TSan block are allow-lists
# keyed on it, so attaching it is also how a test gets selected -- never attach it for that
# reason. Verify with VK_LOADER_DEBUG=driver: no ICD load line.
#
# Registered outside the dbus-run-session guard below: this one talks to nothing.
wallpaperx_add_test(NAME log_escape COMMAND $<TARGET_FILE:wallpaperx-log-escape-test>)

# Outside the guard for the strongest version of log_escape's reason: no bus, no window, no
# driver, no filesystem. `novulkan` because the sanitizer block below selects by label and an
# unlabelled entry is disabled there.
wallpaperx_add_test(NAME buffer_claims COMMAND $<TARGET_FILE:wallpaperx-buffer-claims-test>)
# The other way out of the ledger's startup lifetime, which a process leaves only once.
wallpaperx_add_test(NAME buffer_claims_departure_first
         COMMAND $<TARGET_FILE:wallpaperx-buffer-claims-test> departure-first)
set_tests_properties(buffer_claims_departure_first PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77)

# Reads the linked daemon binary for calls that copy a decoded picture into system memory (S13.9).
# Opens no driver, hence `novulkan`.
wallpaperx_add_test(NAME no_host_readback
         COMMAND ${CMAKE_COMMAND} -DBINARY=$<TARGET_FILE:wallpaperx-daemon>
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/no_host_readback.cmake)
set_tests_properties(no_host_readback PROPERTIES LABELS "novulkan")
set_tests_properties(buffer_claims PROPERTIES LABELS "novulkan"
                     SKIP_RETURN_CODE 77)
# `novulkan`, for the same reason the five renderer entries carry it: the TSan block below
# is an allow-list on labels, so an unlabelled test is DISABLED there. sanitizeForLog is a
# pure function of bytes and opens no driver, so the proprietary-ICD SEGV that forces that
# tier to lavapipe-only cannot reach it -- and the documented manual fallback
# `ctest -L 'lavapipe|novulkan'` needs the label to select it too.
set_tests_properties(log_escape PROPERTIES LABELS "novulkan")
# Outside the guard and `novulkan` for log_escape's reasons: plain values, nothing opened.
wallpaperx_add_test(NAME decode_load COMMAND $<TARGET_FILE:wallpaperx-decode-load-test>)
set_tests_properties(decode_load PROPERTIES LABELS "novulkan")

# Also outside the guard: it talks to no bus either, and every check it makes is
# deterministic, so it needs no RESOURCE_LOCK. `novulkan` for the same reason log_escape
# carries it: the TSan block below is an allow-list on labels, and nothing here opens a
# driver.
wallpaperx_add_test(NAME config_store COMMAND $<TARGET_FILE:wallpaperx-config-store-test>)
set_tests_properties(config_store PROPERTIES LABELS "novulkan"
                     SKIP_RETURN_CODE 77)

# Each caller's share of the render worker's queue, on the manager's own record: no bus, no device.
# Outside the guard and `novulkan` for config_store's reasons. One phase sleeps out the manager's
# fixed ten-second quiet period, so the entry takes about eleven seconds.
wallpaperx_add_test(NAME request_share COMMAND $<TARGET_FILE:wallpaperx-request-share-test>)
set_tests_properties(request_share PROPERTIES LABELS "novulkan")
# The package reader and texture decoder on synthetic files; and, in the second entry, when
# WALLPAPERX_TEST_STEAMAPPS names a Steam library's steamapps folder, on every scene package and
# built-in texture in it, which skips without one. Plain files only, hence `novulkan`.
set(WALLPAPERX_TEST_STEAMAPPS "" CACHE PATH
    "A steamapps folder holding Wallpaper Engine items, read (never written) by the we_compat entry")
add_executable(wallpaperx-we-compat-test tests/we_compat_test.cpp)
target_link_libraries(wallpaperx-we-compat-test PRIVATE wallpaperx-we-compat)
target_include_directories(wallpaperx-we-compat-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${STB_INCLUDE_DIR})
target_link_libraries(wallpaperx-we-compat-test PRIVATE PkgConfig::LZ4)
set_target_properties(wallpaperx-we-compat-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
wallpaperx_add_test(NAME we_compat COMMAND $<TARGET_FILE:wallpaperx-we-compat-test>)
set_tests_properties(we_compat PROPERTIES LABELS "novulkan")
wallpaperx_add_test(NAME we_compat_real_items COMMAND $<TARGET_FILE:wallpaperx-we-compat-test> real-items)
set_tests_properties(we_compat_real_items PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77
                     ENVIRONMENT "WALLPAPERX_TEST_STEAMAPPS=${WALLPAPERX_TEST_STEAMAPPS}")
# The scene file lookup and scene reader, the same way: synthetic packages and assets folders, then the
# user's items under WALLPAPERX_TEST_STEAMAPPS in an entry of its own that skips without them.
add_executable(wallpaperx-we-scene-test tests/we_scene_test.cpp)
target_link_libraries(wallpaperx-we-scene-test PRIVATE wallpaperx-we-compat nlohmann_json::nlohmann_json)
target_include_directories(wallpaperx-we-scene-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(wallpaperx-we-scene-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
wallpaperx_add_test(NAME we_scene COMMAND $<TARGET_FILE:wallpaperx-we-scene-test>)
set_tests_properties(we_scene PROPERTIES LABELS "novulkan")
wallpaperx_add_test(NAME we_scene_real_items COMMAND $<TARGET_FILE:wallpaperx-we-scene-test> real-items)
set_tests_properties(we_scene_real_items PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77
                     ENVIRONMENT "WALLPAPERX_TEST_STEAMAPPS=${WALLPAPERX_TEST_STEAMAPPS}")
# Particle systems read and run on the processor. A TIMEOUT, as a frame that never ends is one of the faults it looks for.
add_executable(wallpaperx-we-particles-test tests/we_particles_test.cpp)
target_link_libraries(wallpaperx-we-particles-test PRIVATE wallpaperx-we-compat nlohmann_json::nlohmann_json)
target_include_directories(wallpaperx-we-particles-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(wallpaperx-we-particles-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
wallpaperx_add_test(NAME we_particles COMMAND $<TARGET_FILE:wallpaperx-we-particles-test>)
set_tests_properties(we_particles PROPERTIES LABELS "novulkan" TIMEOUT 300)
# The bones of puppets that swing, on the processor.
add_executable(wallpaperx-we-swing-test tests/we_swing_test.cpp)
target_link_libraries(wallpaperx-we-swing-test PRIVATE wallpaperx-we-compat)
target_include_directories(wallpaperx-we-swing-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(wallpaperx-we-swing-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
wallpaperx_add_test(NAME we_swing COMMAND $<TARGET_FILE:wallpaperx-we-swing-test>)
set_tests_properties(we_swing PROPERTIES LABELS "novulkan")
# Shader translation in process on shaders written for the test, then through the compiler process
# and its cache; and every real image-layer pass, in an entry that skips without the items. No device.
add_executable(wallpaperx-we-shader-test tests/we_shader_test.cpp)
target_link_libraries(wallpaperx-we-shader-test PRIVATE wallpaperx-we-shader-translate wallpaperx-we-compat)
target_include_directories(wallpaperx-we-shader-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
# A compiler that does as it is told, and the library it loads in two versions, each with the linker's
# build id and without; the test lays them out side by side as it needs them.
foreach(version 1 2)
    foreach(id build-id no-id)
        set(_wx_library wallpaperx-test-stand-in-library-${version}-${id})
        add_library(${_wx_library} SHARED tests/compiler_stand_in_library.cpp)
        target_compile_definitions(${_wx_library} PRIVATE STAND_IN_LIBRARY_NUMBER=${version})
        set_target_properties(${_wx_library} PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF
            LIBRARY_OUTPUT_NAME standin LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/stand-in/$<CONFIG>/${version}-${id}")
        target_link_options(${_wx_library} PRIVATE $<IF:$<STREQUAL:${id},no-id>,-Wl$<COMMA>--build-id=none,-Wl$<COMMA>--build-id=sha1>)
        add_dependencies(wallpaperx-we-shader-test ${_wx_library})
    endforeach()
endforeach()
add_executable(wallpaperx-test-compiler-stand-in tests/compiler_stand_in.cpp)
target_link_libraries(wallpaperx-test-compiler-stand-in PRIVATE wallpaperx-we-compiler-server wallpaperx-test-stand-in-library-1-build-id)
set_target_properties(wallpaperx-test-compiler-stand-in PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF
    BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN")
# The shader compiler itself but for its translation digest. Links what wallpaperx-shader-compiler does: were the
# libraries to differ, they alone would tell the two apart.
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/other-digest/translation_digest.h" CONTENT
"#pragma once\n#include <string_view>\ninline constexpr std::string_view kTranslationDigest = \"other sources\";\n")
add_executable(wallpaperx-test-compiler-other-digest daemon/we_compat/shader_compiler_main.cpp)
target_include_directories(wallpaperx-test-compiler-other-digest PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/other-digest")
target_link_libraries(wallpaperx-test-compiler-other-digest PRIVATE wallpaperx-we-shader-translate wallpaperx-we-compiler-server)
set_target_properties(wallpaperx-test-compiler-other-digest PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_compile_definitions(wallpaperx-we-shader-test PRIVATE
    WALLPAPERX_OTHER_DIGEST_COMPILER_PATH="$<TARGET_FILE:wallpaperx-test-compiler-other-digest>"
    WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
    WALLPAPERX_COMPILER_STAND_IN_PATH="$<TARGET_FILE:wallpaperx-test-compiler-stand-in>"
    WALLPAPERX_STAND_IN_LIBRARIES="${CMAKE_CURRENT_BINARY_DIR}/stand-in/$<CONFIG>")
add_dependencies(wallpaperx-we-shader-test wallpaperx-shader-compiler wallpaperx-test-compiler-stand-in
                 wallpaperx-test-compiler-other-digest)
wallpaperx_add_test(NAME translation_digest COMMAND ${CMAKE_COMMAND}
    -DARGUMENTS=${CMAKE_CURRENT_BINARY_DIR}/translation_digest/$<CONFIG>/arguments.cmake
    -DBC7ENC_ARCHIVE=${WALLPAPERX_BC7ENC_KEPT_ARCHIVE}
    -DQUICKJS_ARCHIVE=${WALLPAPERX_QUICKJS_KEPT_ARCHIVE}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/translation_digest_test.cmake)
set_tests_properties(translation_digest PROPERTIES LABELS "novulkan")
# An entry of its own: it needs ninja, and an entry that skips hides what else it checked.
wallpaperx_add_test(NAME translation_digest_multi_config COMMAND ${CMAKE_COMMAND}
    -DARGUMENTS=${CMAKE_CURRENT_BINARY_DIR}/translation_digest/$<CONFIG>/arguments.cmake -DMULTI_CONFIG=ON
    -DBC7ENC_ARCHIVE=${WALLPAPERX_BC7ENC_KEPT_ARCHIVE}
    -DQUICKJS_ARCHIVE=${WALLPAPERX_QUICKJS_KEPT_ARCHIVE}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/translation_digest_test.cmake)
set_tests_properties(translation_digest_multi_config PROPERTIES LABELS "novulkan" SKIP_REGULAR_EXPRESSION "NOT VERIFIED:")
set_target_properties(wallpaperx-we-shader-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
wallpaperx_add_test(NAME we_shader COMMAND $<TARGET_FILE:wallpaperx-we-shader-test>)
set_tests_properties(we_shader PROPERTIES LABELS "novulkan")
wallpaperx_add_test(NAME we_shader_real_items COMMAND $<TARGET_FILE:wallpaperx-we-shader-test> real-items)
set_tests_properties(we_shader_real_items PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77
                     ENVIRONMENT "WALLPAPERX_TEST_STEAMAPPS=${WALLPAPERX_TEST_STEAMAPPS}")

# A scripts' process that says something new without end, for we_render_cpu.
add_executable(wallpaperx-test-script-notes tests/script_notes_stand_in.cpp)
target_include_directories(wallpaperx-test-script-notes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(wallpaperx-test-script-notes PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

# Scene drawing: synthetic scenes drawn on the device and read back, on the default device and on
# lavapipe; the budget, block decoder and still values, which need no device; and every real scene,
# in an entry that skips without the items.
add_executable(wallpaperx-we-render-test tests/we_render_test.cpp)
target_link_libraries(wallpaperx-we-render-test PRIVATE wallpaperx-we-render PkgConfig::FONTCONFIG)
target_include_directories(wallpaperx-we-render-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
                           ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests ${STB_INCLUDE_DIR})
target_compile_definitions(wallpaperx-we-render-test PRIVATE
    WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
    WALLPAPERX_SCENE_SCRIPTS_PATH="$<TARGET_FILE:wallpaperx-scene-scripts>"
    WALLPAPERX_SCRIPT_NOTES_STAND_IN_PATH="$<TARGET_FILE:wallpaperx-test-script-notes>"
    WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}"
    WALLPAPERX_TEST_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}")
add_dependencies(wallpaperx-we-render-test wallpaperx-shader-compiler wallpaperx-scene-scripts wallpaperx-test-script-notes)
if(WALLPAPERX_FFMPEG_EXECUTABLE)
    add_dependencies(wallpaperx-we-render-test wallpaperx-backend-video-fixtures)
endif()
set_target_properties(wallpaperx-we-render-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
wallpaperx_add_test(NAME we_render COMMAND $<TARGET_FILE:wallpaperx-we-render-test>)
set_tests_properties(we_render PROPERTIES SKIP_RETURN_CODE 77)
if(WALLPAPERX_LAVAPIPE_ICD)
    wallpaperx_add_test(NAME we_render_lavapipe COMMAND $<TARGET_FILE:wallpaperx-we-render-test>)
    set_tests_properties(we_render_lavapipe PROPERTIES
        ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
        LABELS "lavapipe"
        SKIP_RETURN_CODE 77)
endif()
# Scenes with videos, apart from the rest as ffmpeg's decoder raises a validation message of its own on NVIDIA; and the
# installed Cursor Ripple, which skips without Wallpaper Engine.
foreach(_wx_mode videos cursor-ripple)
    if(_wx_mode STREQUAL "videos" AND NOT WALLPAPERX_FFMPEG_EXECUTABLE)
        continue()
    endif()
    string(REPLACE "-" "_" _wx_entry "we_render_${_wx_mode}")
    wallpaperx_add_test(NAME ${_wx_entry} COMMAND $<TARGET_FILE:wallpaperx-we-render-test> ${_wx_mode})
    set_tests_properties(${_wx_entry} PROPERTIES SKIP_RETURN_CODE 77
                         ENVIRONMENT "WALLPAPERX_TEST_STEAMAPPS=${WALLPAPERX_TEST_STEAMAPPS}")
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_test(NAME ${_wx_entry}_lavapipe COMMAND $<TARGET_FILE:wallpaperx-we-render-test> ${_wx_mode})
        set_tests_properties(${_wx_entry}_lavapipe PROPERTIES LABELS "lavapipe" SKIP_RETURN_CODE 77
                             ENVIRONMENT "WALLPAPERX_TEST_STEAMAPPS=${WALLPAPERX_TEST_STEAMAPPS};VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}")
    endif()
endforeach()
wallpaperx_add_test(NAME we_render_cpu COMMAND $<TARGET_FILE:wallpaperx-we-render-test> cpu)
set_tests_properties(we_render_cpu PROPERTIES LABELS "novulkan")
wallpaperx_add_test(NAME we_render_real_items COMMAND $<TARGET_FILE:wallpaperx-we-render-test> real-items)
set_tests_properties(we_render_real_items PROPERTIES SKIP_RETURN_CODE 77
                     ENVIRONMENT "WALLPAPERX_TEST_STEAMAPPS=${WALLPAPERX_TEST_STEAMAPPS}")
# Every real scene with a Wallpaper Engine preview drawn at the preview's shape and scored against it,
# on the default device; skips without the items. Labelled so it is never taken for a CI entry.
# WALLPAPERX_TEST_PREVIEW_DIFFS, when set in the environment, names a folder for each scene as drawn and the
# worst ten's difference pictures.
wallpaperx_add_test(NAME we_render_previews COMMAND $<TARGET_FILE:wallpaperx-we-render-test> previews)
set_tests_properties(we_render_previews PROPERTIES SKIP_RETURN_CODE 77 LABELS "realitems"
                     ENVIRONMENT "WALLPAPERX_TEST_STEAMAPPS=${WALLPAPERX_TEST_STEAMAPPS}")

# The work each scene's frames take at 2560x1440 (passes, draws, copies, pixels) and the GPU memory it
# holds, against the baseline file WALLPAPERX_GPU_BASELINE names in the environment
# (WALLPAPERX_GPU_BASELINE_WRITE=1 rewrites it instead; WALLPAPERX_GPU_COST_CSV names a file for today's
# figures). Skips without the items or a baseline of this format.
wallpaperx_add_test(NAME we_render_gpu_cost COMMAND $<TARGET_FILE:wallpaperx-we-render-test> gpu-cost)
set_tests_properties(we_render_gpu_cost PROPERTIES SKIP_RETURN_CODE 77 LABELS "realitems"
                     ENVIRONMENT "WALLPAPERX_TEST_STEAMAPPS=${WALLPAPERX_TEST_STEAMAPPS}")

wallpaperx_add_test(NAME processor_check COMMAND $<TARGET_FILE:wallpaperx-processor-check-test>)
set_tests_properties(processor_check PROPERTIES SKIP_RETURN_CODE 77 LABELS "novulkan")

# Outside the guard too: forked children, signals and files, with no bus, port or driver.
# `novulkan` because the sanitizer block below selects by label and an unlabelled entry is
# disabled there. SKIP_RETURN_CODE because a host that cannot make a scratch directory, or a
# filesystem with no symlinks, is this test failing to set up rather than the breaker being
# wrong. No RESOURCE_LOCK: it competes for nothing and measures no timing.
wallpaperx_add_test(NAME crash_record COMMAND $<TARGET_FILE:wallpaperx-crash-record-test>)
set_tests_properties(crash_record PROPERTIES LABELS "novulkan"
                     SKIP_RETURN_CODE 77)
# The same reasons as crash_record: forked children and files only. Its CPU-time bound is a quarter
# of the window, far from a correct writer's few milliseconds, so it takes no timing lock.
wallpaperx_add_test(NAME log_pump COMMAND $<TARGET_FILE:wallpaperx-log-pump-test>)
set_tests_properties(log_pump PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77)

# Its companion needs a device, so it is registered the way the other GPU entries are: no
# label on the default-ICD run, which is what disables it in the TSan tree (the proprietary
# driver SEGVs there inside its own uninstrumented code), and a labelled lavapipe run that
# survives both that tree and the hosted CI runner. SKIP_RETURN_CODE because a host with no
# working device must report the render-dependent goals unexercised rather than green. No
# RESOURCE_LOCK: it measures no timing and writes its fixtures into a scratch directory of
# its own, so it competes with nothing.
wallpaperx_add_test(NAME crash_quarantine COMMAND $<TARGET_FILE:wallpaperx-crash-quarantine-test>)
set_tests_properties(crash_quarantine PROPERTIES SKIP_RETURN_CODE 77)
if(WALLPAPERX_LAVAPIPE_ICD)
    wallpaperx_add_test(NAME crash_quarantine_lavapipe COMMAND $<TARGET_FILE:wallpaperx-crash-quarantine-test>)
    set_tests_properties(crash_quarantine_lavapipe PROPERTIES
        ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
        LABELS "lavapipe"
        SKIP_RETURN_CODE 77)
endif()

# Registered as crash_quarantine is, for the same reasons: a device, a scratch directory of its
# own, and no timing measured.
wallpaperx_add_test(NAME device_loss_worker COMMAND $<TARGET_FILE:wallpaperx-device-loss-worker-test>)
set_tests_properties(device_loss_worker PROPERTIES SKIP_RETURN_CODE 77)
if(WALLPAPERX_LAVAPIPE_ICD)
    wallpaperx_add_test(NAME device_loss_worker_lavapipe COMMAND $<TARGET_FILE:wallpaperx-device-loss-worker-test>)
    set_tests_properties(device_loss_worker_lavapipe PROPERTIES
        ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
        LABELS "lavapipe"
        SKIP_RETURN_CODE 77)
endif()

# Outside the guard as well, and for the strongest version of the reason: this one opens no
# bus, no port and no driver, and reads only files. `novulkan` because the TSan block below
# selects tests by label and an unlabelled test is disabled there. SKIP_RETURN_CODE because
# a source tree that is not where the build recorded it is this test failing to set up, not
# the package being wrong, and must not print as a package defect.
wallpaperx_add_test(NAME kpackage_metadata COMMAND $<TARGET_FILE:wallpaperx-kpackage-metadata-test>)
set_tests_properties(kpackage_metadata PROPERTIES LABELS "novulkan"
                     SKIP_RETURN_CODE 77)

# Outside the guard for the same reason as kpackage_metadata, with the same two properties:
# `novulkan` so the sanitizer block below selects it, and SKIP_RETURN_CODE because a host that
# cannot look -- the hosted runner installs no Qt -- has not established the lint half of
# S10.9/S10.12 and must not report that it has. Why it is a separate entry rather than a phase
# of kpackage_metadata is in that test's own header.
wallpaperx_add_test(NAME qml_lint COMMAND $<TARGET_FILE:wallpaperx-qml-lint-test>)
set_tests_properties(qml_lint PROPERTIES LABELS "novulkan"
                     SKIP_RETURN_CODE 77)

# The one file importing this project's own QML module, as its own entry: folded into the one
# above, a build with no module withholds main.qml's and config.qml's verdicts too. Registered
# unconditionally, because this row also carries checks that need no module at all -- that the
# package still ships the file, and that it has no lint directives -- and guarding the entry on
# the module took those away too. Without a module the binary reports a named skip.
wallpaperx_add_test(NAME qml_lint_surface COMMAND $<TARGET_FILE:wallpaperx-qml-lint-test> surface)
set_tests_properties(qml_lint_surface PROPERTIES LABELS "novulkan"
                     SKIP_RETURN_CODE 77)

# Registered only where Qt's test module exists. The offscreen platform is set here rather than
# left to the environment: with a real display the plugin would open a window on the developer's
# desktop, and on a host with none the run would fail for a reason unrelated to the checks.
if(TARGET wallpaperx-qml-states-test)
    # One entry for each file under tests/qml: the settings page, and the wallpaper itself.
    wallpaperx_add_test(NAME qml_states COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/qml_phase_entry.sh
                        $<TARGET_FILE:wallpaperx-qml-states-test> ${CMAKE_CURRENT_SOURCE_DIR}/tests/qml/tst_wallpaper_states.qml)
    wallpaperx_add_test(NAME qml_config_pane COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/qml_phase_entry.sh
                        $<TARGET_FILE:wallpaperx-qml-states-test> ${CMAKE_CURRENT_SOURCE_DIR}/tests/qml/tst_config_pane.qml)
    # No lock although it binds 127.0.0.1:18462, the daemon's port, which the plugin's read asks: every
    # entry runs in a network namespace of its own, so no other entry's port can collide with it.
    #
    # SKIP_REGULAR_EXPRESSION rather than SKIP_RETURN_CODE: Qt Quick Test exits 0 when cases
    # skip, so a host where something else already holds 18462 would otherwise show green for a
    # run in which the redirect and body-size cases never happened. The trade-off is deliberate
    # and worth stating: on such a host the whole entry reads Skipped, including the twenty-odd
    # cases that did run and pass. Inconclusive is not green, and the sentinel is printed only
    # when the stub could not be brought up at all.
    #
    # no-tsan: loading the second .qml file starts another QQmlThread, and ThreadSanitizer's
    # own thread registry aborts on the reused pthread handle -- "CHECK failed:
    # sanitizer_thread_registry.cpp:186" inside QThread::start, reproducibly, after the first
    # file's cases pass. That is the runtime dying, not a report, so nothing in tsan.supp can
    # reach it; and because it lands after one file, the sanitizer tier was already grading
    # only that file. The entry runs in full in the unsanitized trees.
    # Drawn by the processor, whatever graphics card the host has.
    set_tests_properties(qml_states qml_config_pane PROPERTIES LABELS "novulkan;no-tsan"
                         ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software"
                         SKIP_REGULAR_EXPRESSION "wallpaperx-qml-states: NO STUB DAEMON --")
endif()
if(TARGET wallpaperx-config-read-ending-test)
    wallpaperx_add_test(NAME config_read_ending COMMAND $<TARGET_FILE:wallpaperx-config-read-ending-test>)
    set_tests_properties(config_read_ending PROPERTIES LABELS "novulkan")
endif()
if(TARGET wallpaperx-config-pane-desktop-test)
    wallpaperx_add_test(NAME config_pane_desktop COMMAND $<TARGET_FILE:wallpaperx-config-pane-desktop-test>)
    # no-tsan: Qt Quick, for the reason qml_states gives.
    set_tests_properties(config_pane_desktop PROPERTIES LABELS "novulkan;no-tsan" TIMEOUT 240)
endif()

# The entries below need a session bus, which wallpaperx_add_test() gives each run through
# dbus-run-session: private, unable to activate anything, and working headless in CI. If it isn't
# installed, skip registering them rather than fail the build.
if(WALLPAPERX_DBUS_RUN_SESSION)
    wallpaperx_add_test(NAME dbus_service
             COMMAND $<TARGET_FILE:wallpaperx-dbus-service-test>)
    # Explicitly cleared, for the same reason handle_type_env_default clears its own
    # override: ctest merges each test's ENVIRONMENT into the caller's, so a developer
    # who exported WALLPAPERX_FORCE_TIER while debugging the Classic path would
    # otherwise turn this entry -- and the lavapipe twin below -- into further copies of
    # dbus_service_classic. All three would pass, the tier assertion included, while
    # Heap and Buffer went entirely unexercised through the daemon.
    set_tests_properties(dbus_service PROPERTIES ENVIRONMENT "WALLPAPERX_FORCE_TIER=")

    # The test now renders and exports a real frame, so it exercises the export path
    # end to end -- and on the owner's NVIDIA GPU that path is OPAQUE_FD only. The
    # Lavapipe twin is the only place the DMA_BUF branch (and its DRM modifier
    # metadata) crosses the DBus wire, which is the half a KDE plugin on AMD/Intel
    # will actually consume.
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_test(NAME dbus_service_lavapipe
                 COMMAND $<TARGET_FILE:wallpaperx-dbus-service-test>)
        set_tests_properties(dbus_service_lavapipe PROPERTIES
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD};WALLPAPERX_FORCE_TIER="
            LABELS "lavapipe")
    endif()

    # The dma_buf export path on the GPU this project actually targets. The default entry
    # above exports an opaque fd there, so the layout negotiation -- which layout the driver
    # picks, whether it is one the consumer reported, what a report that excludes it does --
    # was reachable only on Lavapipe, whose single usable layout cannot express most of it.
    #
    # Registered only now: it used to fail on a check that compared memory_size against
    # lseek, which S5.9 records as over-reporting on this driver's page-rounded backing
    # object. That check is an upper bound now, so this configuration is honest here.
    wallpaperx_add_test(NAME dbus_service_dmabuf
             COMMAND $<TARGET_FILE:wallpaperx-dbus-service-test>)
    set_tests_properties(dbus_service_dmabuf PROPERTIES
        ENVIRONMENT "WALLPAPERX_FORCE_HANDLE_TYPE=dmabuf;WALLPAPERX_FORCE_TIER="
        SKIP_RETURN_CODE 77)

    # DoD 12 wants the Classic descriptor tier verified end to end *through the
    # daemon*, and no machine here resolves to it on its own: NVIDIA gives Heap and
    # Lavapipe gives Buffer, so without forcing it the whole daemon-side Classic path
    # is only ever exercised by a renderer probe. Same binary, same private bus, one
    # environment variable -- and dbus_service_test asserts the reported tier really is
    # Classic, so this cannot silently degrade into a second run of the default tier.
    wallpaperx_add_test(NAME dbus_service_classic
             COMMAND $<TARGET_FILE:wallpaperx-dbus-service-test>)
    set_tests_properties(dbus_service_classic PROPERTIES
        ENVIRONMENT "WALLPAPERX_FORCE_TIER=classic")

    # The Classic tier needs a lavapipe twin of its own, and not for coverage symmetry.
    # The TSan tier can only run lavapipe entries (the proprietary driver SEGVs under
    # instrumentation), so without this the daemon-side Classic path -- the one DoD 12
    # exists to cover -- is the single descriptor tier the sanitizer never sees. A race
    # in the Classic descriptor update path would be invisible to the gate built to
    # find exactly that.
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_test(NAME dbus_service_classic_lavapipe
                 COMMAND $<TARGET_FILE:wallpaperx-dbus-service-test>)
        set_tests_properties(dbus_service_classic_lavapipe PROPERTIES
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD};WALLPAPERX_FORCE_TIER=classic"
            LABELS "lavapipe")
    endif()

    # No lock on the bus-driven entries by default. Each has its own bus, network namespace and
    # TMPDIR, and writes its generated fixtures under that TMPDIR (tests/test_image_dir.h), so no
    # entry reads a file another is writing. An entry takes a lock only for a resource it still
    # shares, named below where it is registered.

    # 77 means a goal could not be asked on this host: S6.12's unreadable-file clause under
    # root, or S6.24's content half on an export whose bytes are not CPU-addressable (this
    # GPU's OPAQUE_FD, a tiled modifier, a non-seekable or unmappable fd).
    set_tests_properties(dbus_service dbus_service_classic PROPERTIES SKIP_RETURN_CODE 77)
    if(WALLPAPERX_LAVAPIPE_ICD)
        set_tests_properties(dbus_service_lavapipe dbus_service_classic_lavapipe
                             PROPERTIES SKIP_RETURN_CODE 77)
    endif()

    # Step 7's HTTP config server. Needs a session bus for the same reason the entries
    # above do -- it compares /config against GetStatus, and GetStatus is only reachable
    # over the wire.
    wallpaperx_add_test(NAME http_config
             COMMAND $<TARGET_FILE:wallpaperx-http-server-test>)
    # 77 for the phases that cannot be exercised on a given host: no non-loopback
    # interface (S7.1), or no working Vulkan, which leaves the tier and render-window
    # goals unexercised. ctest turns that into SKIP; without it those runs would exit
    # non-zero and read as a failure of the HTTP server.
    set_tests_properties(http_config PROPERTIES
        ENVIRONMENT "WALLPAPERX_FORCE_TIER="
        SKIP_RETURN_CODE 77)

    # The lavapipe twin exists for the sanitizer tier, not for ICD coverage: the HTTP
    # behaviour does not vary by driver, but this file is the only place httplib's worker
    # threads read WallpaperManager concurrently with a writer, and under TSan only
    # lavapipe-labelled entries run. Without this the torn-read phase -- the one written
    # against a concurrency defect -- is the one thing the race detector never sees.
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_test(NAME http_config_lavapipe
                 COMMAND $<TARGET_FILE:wallpaperx-http-server-test>)
        set_tests_properties(http_config_lavapipe PROPERTIES
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD};WALLPAPERX_FORCE_TIER="
            LABELS "lavapipe"
            SKIP_RETURN_CODE 77)
    endif()

    # Same private-bus wrapper, one tier up: this one spawns the real daemon binary.
    # Its own dbus-run-session, so the daemon it starts cannot collide with the
    # in-process service above under ctest -jN -- each gets a bus of its own, and both
    # request the same well-known name.
    wallpaperx_add_test(NAME daemon_system
             COMMAND ${_wx_asan_preload} $<TARGET_FILE:wallpaperx-daemon-system-test>)
    # SKIP_RETURN_CODE, for the same reason the renderer probes carry it: the test exits 77
    # when a goal could not be exercised at all on this host (no dbus-daemon, so no private
    # bus to destroy under a running daemon -- S6.35). Without it that run exits non-zero
    # and reads as a daemon failure; with it ctest says Skipped, which is neither a pass
    # nor an accusation. A run with real failures still returns 1 and is still red.
    set_tests_properties(daemon_system PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The twin reads the cross-process frame the other way: a LINEAR dma_buf, mapped, where
    # the NVIDIA entry above imports its OPAQUE_FD through the plugin's GL importer.
    if(WALLPAPERX_LAVAPIPE_ICD)
        # Lavapipe decodes no video, so the phase grading the card's decode answers is not run here.
        wallpaperx_add_test(NAME daemon_system_lavapipe
                 COMMAND ${_wx_asan_preload} $<TARGET_FILE:wallpaperx-daemon-system-test> --no-card-decode)
        set_tests_properties(daemon_system_lavapipe PROPERTIES
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
            LABELS "lavapipe"
            SKIP_RETURN_CODE 77)
    endif()

    # A Wallpaper Engine scene as a wallpaper type: the spawned daemon given item folders in a
    # synthetic Steam library, and the user's own items in an entry that skips without them. Private
    # bus, which the binary insists on.
    add_executable(wallpaperx-scene-wallpaper-test tests/scene_wallpaper_test.cpp)
    target_link_libraries(wallpaperx-scene-wallpaper-test PRIVATE wallpaperx-daemon-lib)
    target_include_directories(wallpaperx-scene-wallpaper-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    # Tells the daemon its card has another amount of memory, for one phase.
    add_library(wallpaperx-test-card-memory-shim SHARED tests/card_memory_shim.cpp)
    target_link_libraries(wallpaperx-test-card-memory-shim PRIVATE ${CMAKE_DL_LIBS} Vulkan::Headers)
    target_include_directories(wallpaperx-test-card-memory-shim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-scene-wallpaper-test PRIVATE
        WALLPAPERX_SCENE_SCRIPTS_PATH="$<TARGET_FILE:wallpaperx-scene-scripts>"
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_CARD_MEMORY_SHIM="$<TARGET_FILE:wallpaperx-test-card-memory-shim>"
        WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
    add_dependencies(wallpaperx-scene-wallpaper-test wallpaperx-daemon wallpaperx-scene-scripts wallpaperx-test-card-memory-shim)
    if(WALLPAPERX_FFMPEG_EXECUTABLE)
        add_dependencies(wallpaperx-scene-wallpaper-test wallpaperx-backend-video-fixtures)
    endif()
    set_target_properties(wallpaperx-scene-wallpaper-test wallpaperx-test-card-memory-shim PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-scene-wallpaper-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-scene-wallpaper-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()
    wallpaperx_add_test(NAME scene_wallpaper COMMAND $<TARGET_FILE:wallpaperx-scene-wallpaper-test>)
    set_tests_properties(scene_wallpaper PROPERTIES SKIP_RETURN_CODE 77)
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_test(NAME scene_wallpaper_lavapipe
                 COMMAND ${_wx_asan_preload} $<TARGET_FILE:wallpaperx-scene-wallpaper-test>)
        set_tests_properties(scene_wallpaper_lavapipe PROPERTIES
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
            LABELS "lavapipe"
            SKIP_RETURN_CODE 77)
    endif()
    # What happens around a wallpaper while it loads: the spawned daemon, its loads held where the test
    # says by a library preloaded into it, which does nothing without the test's folder of orders.
    add_library(wallpaperx-test-load-stage-shim SHARED tests/load_stage_shim.cpp)
    target_link_libraries(wallpaperx-test-load-stage-shim PRIVATE ${CMAKE_DL_LIBS} Vulkan::Headers)
    target_include_directories(wallpaperx-test-load-stage-shim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    add_executable(wallpaperx-load-gives-way-test tests/load_gives_way_test.cpp)
    target_link_libraries(wallpaperx-load-gives-way-test PRIVATE wallpaperx-daemon-lib)
    target_include_directories(wallpaperx-load-gives-way-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-load-gives-way-test PRIVATE
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
        WALLPAPERX_LOAD_STAGE_SHIM="$<TARGET_FILE:wallpaperx-test-load-stage-shim>"
        WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
    add_dependencies(wallpaperx-load-gives-way-test wallpaperx-daemon wallpaperx-shader-compiler wallpaperx-test-load-stage-shim)
    if(WALLPAPERX_FFMPEG_EXECUTABLE)
        add_dependencies(wallpaperx-load-gives-way-test wallpaperx-backend-video-fixtures)
    endif()
    set_target_properties(wallpaperx-load-gives-way-test wallpaperx-test-load-stage-shim
        PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-load-gives-way-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-load-gives-way-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()

    wallpaperx_add_test(NAME scene_wallpaper_real_items COMMAND $<TARGET_FILE:wallpaperx-scene-wallpaper-test> real-items)
    set_tests_properties(scene_wallpaper_real_items PROPERTIES SKIP_RETURN_CODE 77
                         ENVIRONMENT "WALLPAPERX_TEST_STEAMAPPS=${WALLPAPERX_TEST_STEAMAPPS}")

    # Device loss, exit 75, and the restart that brings the wallpapers back. Private bus, which the
    # binary insists on: it refuses any other.
    wallpaperx_add_test(NAME device_loss_restart
             COMMAND $<TARGET_FILE:wallpaperx-device-loss-restart-test>)
    set_tests_properties(device_loss_restart PROPERTIES
                         SKIP_RETURN_CODE 77)
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_test(NAME device_loss_restart_lavapipe
                 COMMAND $<TARGET_FILE:wallpaperx-device-loss-restart-test>)
        set_tests_properties(device_loss_restart_lavapipe PROPERTIES
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
            LABELS "lavapipe"
            SKIP_RETURN_CODE 77)
    endif()
    # The same binary's crash phases on their own: a crash's last lines through the log writer.
    wallpaperx_add_test(NAME crash_log_flush
             COMMAND $<TARGET_FILE:wallpaperx-device-loss-restart-test> crash-flush)
    set_tests_properties(crash_log_flush PROPERTIES SKIP_RETURN_CODE 77)
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_test(NAME crash_log_flush_lavapipe
                 COMMAND $<TARGET_FILE:wallpaperx-device-loss-restart-test> crash-flush)
        set_tests_properties(crash_log_flush_lavapipe PROPERTIES
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
            LABELS "lavapipe"
            SKIP_RETURN_CODE 77)
    endif()

    # Private bus: it starts the installed daemon. A lock of their own keeps the two entries apart,
    # since every install rewrites this tree's install_manifest_daemon.txt and the test reads it
    # back. The Lavapipe entry is what puts the
    # install and unit checks, which need no GPU, in continuous integration.
    wallpaperx_add_test(NAME daemon_install
             COMMAND $<TARGET_FILE:wallpaperx-daemon-install-test>)
    set_tests_properties(daemon_install PROPERTIES RESOURCE_LOCK wallpaperx_install_manifest SKIP_RETURN_CODE 77)
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_test(NAME daemon_install_lavapipe
                 COMMAND $<TARGET_FILE:wallpaperx-daemon-install-test>)
        set_tests_properties(daemon_install_lavapipe PROPERTIES
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
            LABELS "lavapipe"
            RESOURCE_LOCK wallpaperx_install_manifest
            SKIP_RETURN_CODE 77)
    endif()

    # One entry per phase of a test binary, <BASE>.<phase>, each run with WALLPAPERX_TEST_PHASE='^<phase>$'
    # (prerequisites a phase names through phaseSelectedFor() are pulled in by the binary itself), so
    # a full ctest -j8 waits on its slowest phase rather than on a whole binary. The names are read
    # from the source at configure time: phaseSelected("x"), phaseSelectedFor("x", ...), phase("x", ...)
    # and a {"x", &run...} / {"x", [] ...} table row. <BASE> itself is phase_entry.sh, which fails
    # when the binary's offered phases and these entries differ, and runs the whole binary when the
    # caller sets WALLPAPERX_TEST_PHASE (control_run.sh --phase, test_phases.sh). SERIAL names the
    # phases that get RUN_SERIAL; each must be a phase.
    function(wallpaperx_add_phase_tests)
        cmake_parse_arguments(PARSE_ARGV 0 ARG "" "BASE;TARGET;SOURCE;TIMEOUT" "ENVIRONMENT;LABELS;SERIAL")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ARG_SOURCE}")
        file(READ "${ARG_SOURCE}" text)
        string(REGEX MATCHALL "phaseSelected(For)?\\(\"[A-Za-z0-9_]+\"|[^A-Za-z0-9_]phase\\(\"[A-Za-z0-9_]+\"" hits "${text}")
        # Table rows only inside `phases[] = { ... };`: other tables in a test have the same shape.
        # The lambda form is matched as `[]`, balanced, since a lone `[` would fuse the list's items.
        string(FIND "${text}" "phases[] = {" table_at)
        if(table_at GREATER_EQUAL 0)
            string(SUBSTRING "${text}" ${table_at} -1 table)
            string(FIND "${table}" "};" table_end)
            string(SUBSTRING "${table}" 0 ${table_end} table)
            string(REGEX MATCHALL "\\{\"[A-Za-z0-9_]+\", *(&|\\[\\])" rows "${table}")
            list(APPEND hits ${rows})
        endif()
        set(phases "")
        foreach(hit IN LISTS hits)
            string(REGEX REPLACE "^[^\"]*\"([A-Za-z0-9_]+)\".*$" "\\1" name "${hit}")
            list(APPEND phases "${name}")
        endforeach()
        list(REMOVE_DUPLICATES phases)
        if(NOT phases)
            message(FATAL_ERROR "wallpaperx_add_phase_tests: no phase names found in ${ARG_SOURCE}")
        endif()
        foreach(name IN LISTS ARG_SERIAL)
            if(NOT name IN_LIST phases)
                message(FATAL_ERROR "wallpaperx_add_phase_tests: SERIAL names ${name}, which ${ARG_SOURCE} does not offer")
            endif()
        endforeach()
        list(JOIN phases "\n" listing)
        set(list_file "${CMAKE_CURRENT_BINARY_DIR}/phases/${ARG_BASE}.txt")
        file(WRITE "${list_file}" "${listing}\n")

        set(props SKIP_RETURN_CODE 77)
        if(ARG_LABELS)
            list(APPEND props LABELS "${ARG_LABELS}")
        endif()
        if(ARG_TIMEOUT)
            list(APPEND props TIMEOUT ${ARG_TIMEOUT})
        endif()
        wallpaperx_add_test(NAME ${ARG_BASE}
                 COMMAND /bin/sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/phase_entry.sh "${list_file}"
                         $<TARGET_FILE:${ARG_TARGET}>)
        set_tests_properties(${ARG_BASE} PROPERTIES ENVIRONMENT "${ARG_ENVIRONMENT}" ${props})
        foreach(name IN LISTS phases)
            wallpaperx_add_test(NAME ${ARG_BASE}.${name} COMMAND $<TARGET_FILE:${ARG_TARGET}>)
            set(env ${ARG_ENVIRONMENT} "WALLPAPERX_TEST_PHASE=^${name}$")
            set_tests_properties(${ARG_BASE}.${name} PROPERTIES ENVIRONMENT "${env}" ${props})
            if(name IN_LIST ARG_SERIAL)
                set_tests_properties(${ARG_BASE}.${name} PROPERTIES RUN_SERIAL TRUE)
            endif()
        endforeach()
    endfunction()

    # Step 13 Stage E1: a `video` wallpaper drawn end to end. SKIP_RETURN_CODE because two things
    # it needs can be absent: the ffmpeg command line that generates its fixture, and a host whose
    # Vulkan stack comes up at all; neither may read as a pass.
    # RUN_SERIAL, not a lock, for the phases that count pictures a second against the frame-rate
    # setting, 120 or 60 a second: any neighbour's load moves that (measured at -j8: 104.7-119.0 a
    # second against 120, alone 119.99), and a lock would only keep out entries holding the same lock.
    set(_wx_video_serial scenePacing videoOwnRate capBudget capBudget60 highRate highRate60 thinRate60 thinRate120 thinShared thinSlice capShared capNoTop)
    wallpaperx_add_phase_tests(BASE video_wallpaper TARGET wallpaperx-video-wallpaper-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/video_wallpaper_test.cpp
        ENVIRONMENT "WALLPAPERX_FORCE_TIER="
        SERIAL ${_wx_video_serial})

    # The lavapipe twin grades the other export path: a LINEAR dma_buf, whose pixels are mapped,
    # where this GPU's OPAQUE_FD export is read through the plugin's GL importer. It is also a
    # software decode, which is the other half of the decoder this daemon may be handed.
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_phase_tests(BASE video_wallpaper_lavapipe TARGET wallpaperx-video-wallpaper-test
            SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/video_wallpaper_test.cpp
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}" "WALLPAPERX_FORCE_TIER="
            LABELS "lavapipe"
            SERIAL ${_wx_video_serial})
    endif()

    wallpaperx_add_phase_tests(BASE load_gives_way TARGET wallpaperx-load-gives-way-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/load_gives_way_test.cpp)
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_phase_tests(BASE load_gives_way_lavapipe TARGET wallpaperx-load-gives-way-test
            SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/load_gives_way_test.cpp
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}"
            LABELS "lavapipe")
    endif()

    # P4.417, P4.418: which plugin plasmashell has loaded, this test being plasmashell.
    add_executable(wallpaperx-plasma-plugin-test tests/plasma_plugin_test.cpp)
    target_link_libraries(wallpaperx-plasma-plugin-test PRIVATE wallpaperx-daemon-lib systemd)
    set_target_properties(wallpaperx-plasma-plugin-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    wallpaperx_add_test(NAME plasma_plugin COMMAND $<TARGET_FILE:wallpaperx-plasma-plugin-test>)
    set_tests_properties(plasma_plugin PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 120)

    # What the wallpapers do while another application is fullscreen.
    add_executable(wallpaperx-other-app-fullscreen-test tests/other_app_fullscreen_test.cpp)
    target_link_libraries(wallpaperx-other-app-fullscreen-test PRIVATE wallpaperx-daemon-lib ${CMAKE_DL_LIBS})
    target_include_directories(wallpaperx-other-app-fullscreen-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-other-app-fullscreen-test PRIVATE
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
        WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
    add_dependencies(wallpaperx-other-app-fullscreen-test wallpaperx-daemon wallpaperx-shader-compiler)
    if(WALLPAPERX_FFMPEG_EXECUTABLE)
        add_dependencies(wallpaperx-other-app-fullscreen-test wallpaperx-backend-video-fixtures)
    endif()
    set_target_properties(wallpaperx-other-app-fullscreen-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-other-app-fullscreen-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-other-app-fullscreen-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()
    wallpaperx_add_phase_tests(BASE other_app_fullscreen TARGET wallpaperx-other-app-fullscreen-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/other_app_fullscreen_test.cpp)

    # A change of the texture resolution, a screen leaving a scene it shares, the post-processing and the presets.
    add_executable(wallpaperx-texture-change-test tests/texture_change_test.cpp)
    target_link_libraries(wallpaperx-texture-change-test PRIVATE wallpaperx-daemon-lib ${CMAKE_DL_LIBS})
    target_include_directories(wallpaperx-texture-change-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-texture-change-test PRIVATE
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_CARD_MEMORY_SHIM="$<TARGET_FILE:wallpaperx-test-card-memory-shim>"
        WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
        WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
    add_dependencies(wallpaperx-texture-change-test wallpaperx-daemon wallpaperx-shader-compiler wallpaperx-test-card-memory-shim)
    set_target_properties(wallpaperx-texture-change-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-texture-change-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-texture-change-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()
    wallpaperx_add_phase_tests(BASE texture_change TARGET wallpaperx-texture-change-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/texture_change_test.cpp)

    # A second program reading a screen, also on a card with no room for it.
    add_executable(wallpaperx-second-reader-test tests/second_reader_test.cpp)
    target_link_libraries(wallpaperx-second-reader-test PRIVATE wallpaperx-daemon-lib ${CMAKE_DL_LIBS})
    target_include_directories(wallpaperx-second-reader-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-second-reader-test PRIVATE
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
        WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
    add_dependencies(wallpaperx-second-reader-test wallpaperx-shader-compiler)
    if(WALLPAPERX_FFMPEG_EXECUTABLE)
        add_dependencies(wallpaperx-second-reader-test wallpaperx-backend-video-fixtures)
    endif()
    set_target_properties(wallpaperx-second-reader-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-second-reader-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-second-reader-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()
    wallpaperx_add_phase_tests(BASE second_reader TARGET wallpaperx-second-reader-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/second_reader_test.cpp)

    # What scenes hold together: the memory of their canvases, the pictures of a package, and what goes first when memory is short.
    add_executable(wallpaperx-scene-sharing-test tests/scene_sharing_test.cpp)
    target_link_libraries(wallpaperx-scene-sharing-test PRIVATE wallpaperx-daemon-lib ${CMAKE_DL_LIBS})
    target_include_directories(wallpaperx-scene-sharing-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-scene-sharing-test PRIVATE
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
        WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
    add_dependencies(wallpaperx-scene-sharing-test wallpaperx-shader-compiler wallpaperx-daemon)
    set_target_properties(wallpaperx-scene-sharing-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-scene-sharing-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-scene-sharing-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()
    wallpaperx_add_phase_tests(BASE scene_sharing TARGET wallpaperx-scene-sharing-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_sharing_test.cpp)

    # What they do while another application plays audio, against a private PipeWire of each phase's own.
    add_executable(wallpaperx-other-app-audio-test tests/other_app_audio_test.cpp)
    target_link_libraries(wallpaperx-other-app-audio-test PRIVATE wallpaperx-daemon-lib
        PkgConfig::WALLPAPERX_TEST_PIPEWIRE ${CMAKE_DL_LIBS})
    target_include_directories(wallpaperx-other-app-audio-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-other-app-audio-test PRIVATE
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
        WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}"
        WALLPAPERX_PIPEWIRE_BINARY="${_wx_pipewire}"
        WALLPAPERX_PRIVATE_PIPEWIRE_CONF="${CMAKE_CURRENT_SOURCE_DIR}/tests/private_pipewire.conf")
    add_dependencies(wallpaperx-other-app-audio-test wallpaperx-daemon wallpaperx-shader-compiler)
    if(WALLPAPERX_FFMPEG_EXECUTABLE)
        add_dependencies(wallpaperx-other-app-audio-test wallpaperx-backend-video-fixtures)
    endif()
    set_target_properties(wallpaperx-other-app-audio-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-other-app-audio-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-other-app-audio-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()
    wallpaperx_add_phase_tests(BASE other_app_audio TARGET wallpaperx-other-app-audio-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/other_app_audio_test.cpp)

    # Scenes got ready in the background, in process; compiledAhead builds one on the default device, and
    # secondDaemon spawns the daemon.
    add_executable(wallpaperx-scene-preparer-test tests/scene_preparer_test.cpp)
    target_link_libraries(wallpaperx-scene-preparer-test PRIVATE wallpaperx-daemon-lib ${CMAKE_DL_LIBS})
    target_include_directories(wallpaperx-scene-preparer-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-scene-preparer-test PRIVATE
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>")
    add_dependencies(wallpaperx-scene-preparer-test wallpaperx-daemon wallpaperx-shader-compiler)
    set_target_properties(wallpaperx-scene-preparer-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-scene-preparer-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-scene-preparer-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()
    wallpaperx_add_phase_tests(BASE scene_preparer TARGET wallpaperx-scene-preparer-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_preparer_test.cpp TIMEOUT 120)

    # Scenes drawn from the compressed copies of their pictures, in process; overBus spawns the daemon.
    add_executable(wallpaperx-picture-copies-test tests/picture_copies_test.cpp)
    target_link_libraries(wallpaperx-picture-copies-test PRIVATE wallpaperx-daemon-lib ${CMAKE_DL_LIBS})
    target_include_directories(wallpaperx-picture-copies-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-picture-copies-test PRIVATE
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
        WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
    add_dependencies(wallpaperx-picture-copies-test wallpaperx-daemon wallpaperx-shader-compiler)
    set_target_properties(wallpaperx-picture-copies-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-picture-copies-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-picture-copies-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()
    wallpaperx_add_phase_tests(BASE picture_copies TARGET wallpaperx-picture-copies-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/picture_copies_test.cpp TIMEOUT 240)

    # Scenes with scripts on screen, in process, judged by their pictures.
    add_executable(wallpaperx-scene-scripts-test tests/scene_scripts_test.cpp)
    target_link_libraries(wallpaperx-scene-scripts-test PRIVATE wallpaperx-daemon-lib ${CMAKE_DL_LIBS})
    target_include_directories(wallpaperx-scene-scripts-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-scene-scripts-test PRIVATE
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
        WALLPAPERX_SCENE_SCRIPTS_PATH="$<TARGET_FILE:wallpaperx-scene-scripts>"
        WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}")
    add_dependencies(wallpaperx-scene-scripts-test wallpaperx-daemon wallpaperx-shader-compiler wallpaperx-scene-scripts)
    set_target_properties(wallpaperx-scene-scripts-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-scene-scripts-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-scene-scripts-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()
    wallpaperx_add_phase_tests(BASE scene_scripts TARGET wallpaperx-scene-scripts-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_scripts_test.cpp TIMEOUT 240)

    # What scenes sound like, in process, judged by what reaches a private PipeWire of each phase's own.
    add_executable(wallpaperx-scene-sound-test tests/scene_sound_test.cpp)
    target_link_libraries(wallpaperx-scene-sound-test PRIVATE wallpaperx-daemon-lib
        PkgConfig::WALLPAPERX_TEST_PIPEWIRE ${CMAKE_DL_LIBS})
    target_include_directories(wallpaperx-scene-sound-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-scene-sound-test PRIVATE
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
        WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
        WALLPAPERX_SCENE_SCRIPTS_PATH="$<TARGET_FILE:wallpaperx-scene-scripts>"
        WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}"
        WALLPAPERX_PIPEWIRE_BINARY="${_wx_pipewire}"
        WALLPAPERX_PRIVATE_PIPEWIRE_CONF="${CMAKE_CURRENT_SOURCE_DIR}/tests/private_pipewire.conf")
    add_dependencies(wallpaperx-scene-sound-test wallpaperx-daemon wallpaperx-shader-compiler wallpaperx-scene-scripts)
    set_target_properties(wallpaperx-scene-sound-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        target_link_libraries(wallpaperx-scene-sound-test PRIVATE wallpaperx-frame-import)
        target_compile_definitions(wallpaperx-scene-sound-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
    endif()
    wallpaperx_add_phase_tests(BASE scene_sound TARGET wallpaperx-scene-sound-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_sound_test.cpp TIMEOUT 240)
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_phase_tests(BASE scene_sound_lavapipe TARGET wallpaperx-scene-sound-test
            SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_sound_test.cpp TIMEOUT 240
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}" LABELS lavapipe)
    endif()

    # What Plasma's settings page is told of a screen's wallpaper, in process over HTTP with the real picture helper, and
    # what songs share with it; stopDuringPreview runs a copy of the daemon. The little that is drawn is drawn by Lavapipe.
    add_executable(wallpaperx-wallpaper-label-test tests/wallpaper_label_test.cpp)
    target_link_libraries(wallpaperx-wallpaper-label-test PRIVATE wallpaperx-daemon-lib ${CMAKE_DL_LIBS})
    target_include_directories(wallpaperx-wallpaper-label-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
    target_compile_definitions(wallpaperx-wallpaper-label-test PRIVATE
        WALLPAPERX_TEST_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}"
        WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>")
    add_dependencies(wallpaperx-wallpaper-label-test wallpaperx-daemon wallpaperx-album-picture)
    set_target_properties(wallpaperx-wallpaper-label-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_phase_tests(BASE wallpaper_label TARGET wallpaperx-wallpaper-label-test
            SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_label_test.cpp TIMEOUT 90
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}" LABELS lavapipe)
    endif()

    # What they do while on battery, against a system bus and a UPower stand-in of each phase's own. noStart's bus
    # may start services, from one build-tree directory holding a stand-in that only counts its starts.
    if(DBUS_DAEMON_EXECUTABLE)
        set(_wx_battery_services ${CMAKE_CURRENT_BINARY_DIR}/battery_services)
        file(GENERATE OUTPUT ${_wx_battery_services}/org.freedesktop.UPower.service
             CONTENT "[D-BUS Service]\nName=org.freedesktop.UPower\nExec=/bin/sh ${CMAKE_CURRENT_BINARY_DIR}/battery_upower_start.sh\n")
        file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/battery_upower_start.sh
             CONTENT "echo started >> \"$WALLPAPERX_BATTERY_STARTS\"\n")
        wallpaperx_xml_text(WALLPAPERX_APP_TEST_SERVICE_DIR_XML "${_wx_battery_services}")
        wallpaperx_xml_text(WALLPAPERX_ISOLATED_SESSION_CONF_XML "${WALLPAPERX_ISOLATED_SESSION_CONF}")
        configure_file(${CMAKE_CURRENT_SOURCE_DIR}/../app/tests/activating_session.conf.in
                       ${CMAKE_CURRENT_BINARY_DIR}/battery_activating.conf @ONLY)
        add_executable(wallpaperx-battery-test tests/battery_test.cpp)
        target_link_libraries(wallpaperx-battery-test PRIVATE wallpaperx-daemon-lib PkgConfig::WALLPAPERX_LIBSYSTEMD ${CMAKE_DL_LIBS})
        target_include_directories(wallpaperx-battery-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
        target_compile_definitions(wallpaperx-battery-test PRIVATE
            WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
            WALLPAPERX_SHADER_COMPILER_PATH="$<TARGET_FILE:wallpaperx-shader-compiler>"
            WALLPAPERX_VIDEO_ASSET_DIR="${WALLPAPERX_BACKEND_VIDEO_ASSET_DIR}"
            WALLPAPERX_DBUS_DAEMON="${DBUS_DAEMON_EXECUTABLE}"
            WALLPAPERX_ISOLATED_SESSION_CONF="${WALLPAPERX_ISOLATED_SESSION_CONF}"
            WALLPAPERX_BATTERY_ACTIVATING_CONF="${CMAKE_CURRENT_BINARY_DIR}/battery_activating.conf")
        add_dependencies(wallpaperx-battery-test wallpaperx-daemon wallpaperx-shader-compiler)
        if(WALLPAPERX_FFMPEG_EXECUTABLE)
            add_dependencies(wallpaperx-battery-test wallpaperx-backend-video-fixtures)
        endif()
        set_target_properties(wallpaperx-battery-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
        if(WALLPAPERX_HAVE_FRAME_IMPORT)
            target_link_libraries(wallpaperx-battery-test PRIVATE wallpaperx-frame-import)
            target_compile_definitions(wallpaperx-battery-test PRIVATE WALLPAPERX_HAVE_FRAME_IMPORT=1)
        endif()
        wallpaperx_add_phase_tests(BASE battery TARGET wallpaperx-battery-test
            SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/battery_test.cpp TIMEOUT 120)
    endif()

    # A video's sound. SKIP_RETURN_CODE for a host with no ffmpeg command line, no pipewire binary
    # or no Vulkan stack. The lavapipe twin is the one CI and the controls run: the sound logic does
    # not depend on the driver, and a software decode keeps the GPU free.
    # rateCap RUN_SERIAL on the graphics card: at -j8 it once heard a capped file's sound moved
    # mid-pass (1 of 3 seeks), and passed four times alone. cleanCredit likewise: its slowed run
    # needs 1500 ms of drawing, and drew 1221 ms at -j24 against 2665 ms alone.
    # dropSlice likewise: beside other daemons playing video it failed 1 run in 100, alone never in 118.
    set(_wx_audio_serial rateCap rateCap60 cleanCredit dropSlice)
    wallpaperx_add_phase_tests(BASE audio_playback TARGET wallpaperx-audio-playback-test
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/audio_playback_test.cpp
        ENVIRONMENT "WALLPAPERX_FORCE_TIER="
        TIMEOUT 600
        SERIAL ${_wx_audio_serial})
    if(WALLPAPERX_LAVAPIPE_ICD)
        wallpaperx_add_phase_tests(BASE audio_playback_lavapipe TARGET wallpaperx-audio-playback-test
            SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/audio_playback_test.cpp
            ENVIRONMENT "VK_ICD_FILENAMES=${WALLPAPERX_LAVAPIPE_ICD}" "WALLPAPERX_FORCE_TIER="
            LABELS "lavapipe"
            TIMEOUT 600)
    endif()
    # The same binary run as a caller whose environment names PipeWire servers: decoy sockets the test
    # listens on, which the wrapper must keep from it. No GPU and no sound server needed. No PulseAudio
    # decoy: the engine is a native PipeWire client, so one could never be reached.
    set(_wx_decoy "${CMAKE_CURRENT_BINARY_DIR}/sound-decoy")
    wallpaperx_add_test(NAME audio_isolation COMMAND $<TARGET_FILE:wallpaperx-audio-playback-test>)
    set_tests_properties(audio_isolation PROPERTIES
        ENVIRONMENT "WALLPAPERX_TEST_SOUND_DECOY=${_wx_decoy};PIPEWIRE_RUNTIME_DIR=${_wx_decoy};PIPEWIRE_REMOTE=${_wx_decoy}/remote"
        LABELS "novulkan"
        TIMEOUT 60
        SKIP_RETURN_CODE 77)

    # The QQuickItem driven by a stub daemon answering GetFrame with a frame the importer must
    # refuse. Here for the private bus: on the developer's real bus it would reach their daemon.
    if(WALLPAPERX_BUILD_KDE_PLUGIN AND WALLPAPERX_HAVE_FRAME_IMPORT)
        add_executable(wallpaperx-item-import-failure-test tests/item_import_failure_test.cpp)
        # The plugin is not linked: the item is reached the way Plasma reaches it, off the QML
        # path, so this also grades that the built module loads.
        target_link_libraries(wallpaperx-item-import-failure-test PRIVATE
            Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick)
        target_include_directories(wallpaperx-item-import-failure-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(wallpaperx-item-import-failure-test PRIVATE
            WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml")
        add_dependencies(wallpaperx-item-import-failure-test wallpaperxplugin)
        # The display form: a nested headless KWin of the entry's own, never the desktop's, because
        # the item imports only under OpenGL and the offscreen platform has none.
        wallpaperx_add_display_test(NAME item_import_failure
                 COMMAND $<TARGET_FILE:wallpaperx-item-import-failure-test>)
        # A fallback chain, not offscreen alone: offscreen forces the software scene graph, which
        # refuses the RHI, and the item imports only under OpenGL -- so a host with no nested
        # compositor lands on offscreen and reports the named skip. Semicolons escaped; ctest splits
        # on bare ones. Nothing is displayed: a render-control window has no native window behind it.
        #
        # QT_NO_XDG_DESKTOP_PORTAL because Qt's theme asks the portal for a colour scheme, which on a
        # bus that can activate services starts one that inherits this test's stdout -- ctest then
        # never sees the pipe close. The entry's private bus has no service directories, so it
        # cannot activate the portal; this keeps Qt from asking at all.
        set_tests_properties(item_import_failure PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
            LABELS "novulkan"
            SKIP_RETURN_CODE 77)

        # The same item again, driven by a stub that only ever REFUSES. It lives in a window --
        # an item that is not on the screen does not fetch at all -- but under a render control
        # that is never initialised, so no scene-graph pass ever runs and no GL is needed. That is
        # why the offscreen platform is fine here where the entries above cannot use it.
        add_executable(wallpaperx-item-refusal-retry-test tests/item_refusal_retry_test.cpp)
        target_link_libraries(wallpaperx-item-refusal-retry-test PRIVATE
            Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick)
        target_include_directories(wallpaperx-item-refusal-retry-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(wallpaperx-item-refusal-retry-test PRIVATE
            WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml")
        add_dependencies(wallpaperx-item-refusal-retry-test wallpaperxplugin)
        wallpaperx_add_test(NAME item_refusal_retry
                 COMMAND $<TARGET_FILE:wallpaperx-item-refusal-retry-test>)
        set_tests_properties(item_refusal_retry PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
            LABELS "novulkan"
            SKIP_RETURN_CODE 77)
        # The same binary on a bus of its own inside the entry's private one, whose policy refuses
        # GetNameOwner: what the item does when it cannot learn who owns the daemon's name. The nested
        # bus has no service directories either (deny_owner_lookup.conf.in includes the isolated one).
        pkg_check_modules(WALLPAPERX_TEST_LIBSYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
        target_link_libraries(wallpaperx-item-refusal-retry-test PRIVATE PkgConfig::WALLPAPERX_TEST_LIBSYSTEMD)
        # libdbus, for the interposer that reads (and, in the slow-lookup runs, redirects) every owner
        # lookup of the daemon's name as QtDBus hands it over; exported so QtDBus's own call lands on it.
        pkg_check_modules(WALLPAPERX_TEST_DBUS1 REQUIRED IMPORTED_TARGET dbus-1)
        target_link_libraries(wallpaperx-item-refusal-retry-test PRIVATE PkgConfig::WALLPAPERX_TEST_DBUS1)
        target_link_options(wallpaperx-item-refusal-retry-test PRIVATE
            "LINKER:--export-dynamic-symbol=dbus_connection_send_with_reply")
        configure_file(tests/deny_owner_lookup.conf.in ${CMAKE_CURRENT_BINARY_DIR}/deny_owner_lookup.conf @ONLY)
        wallpaperx_add_test(NAME item_refusal_retry_lookup
                 COMMAND /bin/sh ${WALLPAPERX_ISOLATION_SUPPORT_DIR}/private_bus.sh ${WALLPAPERX_DBUS_RUN_SESSION}
                         ${CMAKE_CURRENT_BINARY_DIR}/deny_owner_lookup.conf --
                         $<TARGET_FILE:wallpaperx-item-refusal-retry-test> lookup-failed)
        set_tests_properties(item_refusal_retry_lookup PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
            LABELS "novulkan"
            SKIP_RETURN_CODE 77)
        # The same binary's scripted runs, each a process of its own: the plugin's daemon watch, its
        # one-line latch and its timeline record are process-wide.
        foreach(refusal_run slow-lookup slow-retry-lookup stale-refusal patience refusal-runs refusal-replaced
                            refusal-log refusal-away refusal-replaced-retry refusal-monitor)
            wallpaperx_add_test(NAME item_refusal_retry_${refusal_run}
                     COMMAND $<TARGET_FILE:wallpaperx-item-refusal-retry-test> ${refusal_run})
            set_tests_properties(item_refusal_retry_${refusal_run} PROPERTIES
                ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
                LABELS "novulkan"
                SKIP_RETURN_CODE 77)
        endforeach()

        # The same item again, driven by a stub that REFUSES the plugin's import-modifier report.
        # No Vulkan: the frame it serves is a memfd with synthesized fields, because what is under
        # test is what the plugin does with the daemon's answer, not what it does with the pixels.
        #
        # wallpaperx-frame-import is linked so the test can ask this host's EGL the same question
        # the plugin asks: a driver that publishes no importable layout makes the plugin decline to
        # report at all, by design, and without that gate the run would grade the host.
        add_executable(wallpaperx-item-modifier-report-test tests/item_modifier_report_test.cpp)
        target_link_libraries(wallpaperx-item-modifier-report-test PRIVATE
            wallpaperx-frame-import Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick)
        target_include_directories(wallpaperx-item-modifier-report-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(wallpaperx-item-modifier-report-test PRIVATE
            WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml")
        add_dependencies(wallpaperx-item-modifier-report-test wallpaperxplugin)
        wallpaperx_add_display_test(NAME item_modifier_report
                 COMMAND $<TARGET_FILE:wallpaperx-item-modifier-report-test>)
        set_tests_properties(item_modifier_report PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
            LABELS "novulkan"
            SKIP_RETURN_CODE 77)

        # The same item again, driven by a stub that announces ImportModifiersChanged. Its own
        # binary rather than another phase of item_modifier_report: the plugin's report latch is
        # process-wide, so a run can be in the refused state or the accepted one, and the file
        # above ends with a withdrawal on every frame -- which would make "no further report
        # arrived" unaskable. No Vulkan, for the same reason as the file above.
        add_executable(wallpaperx-item-modifier-retry-test tests/item_modifier_retry_test.cpp)
        target_link_libraries(wallpaperx-item-modifier-retry-test PRIVATE
            wallpaperx-frame-import Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick)
        target_include_directories(wallpaperx-item-modifier-retry-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(wallpaperx-item-modifier-retry-test PRIVATE
            WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml")
        add_dependencies(wallpaperx-item-modifier-retry-test wallpaperxplugin)
        wallpaperx_add_display_test(NAME item_modifier_retry
                 COMMAND $<TARGET_FILE:wallpaperx-item-modifier-retry-test>)
        set_tests_properties(item_modifier_retry PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
            LABELS "novulkan"
            SKIP_RETURN_CODE 77)

        # The same item, driven by a stub that records SetOutputSize. The binary configures the
        # offscreen platform itself with two screens at different scales, which is the only way to
        # make a scale change headless, so it needs no GL and no display.
        add_executable(wallpaperx-item-size-report-test tests/item_size_report_test.cpp)
        target_link_libraries(wallpaperx-item-size-report-test PRIVATE
            Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick)
        target_include_directories(wallpaperx-item-size-report-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(wallpaperx-item-size-report-test PRIVATE
            WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml")
        # The only way to change an offscreen screen's refresh rate; without it that phase is not verified.
        find_package(Qt6 QUIET COMPONENTS GuiPrivate)
        if(Qt6GuiPrivate_FOUND)
            target_link_libraries(wallpaperx-item-size-report-test PRIVATE Qt6::GuiPrivate)
            target_compile_definitions(wallpaperx-item-size-report-test PRIVATE WALLPAPERX_QT_GUI_PRIVATE)
        endif()
        add_dependencies(wallpaperx-item-size-report-test wallpaperxplugin)
        wallpaperx_add_test(NAME item_size_report
                 COMMAND $<TARGET_FILE:wallpaperx-item-size-report-test>)
        set_tests_properties(item_size_report PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
            LABELS "novulkan"
            SKIP_RETURN_CODE 77)

        # Stand-ins for Plasma's task manager and KWindowSystem QML modules, for the tests below that
        # load ScreenWindows.qml with no compositor: they serve the rows a test sets and record what
        # the file asked for. Built into a directory of their own that only those tests put on their
        # import path; never installed.
        set(WALLPAPERX_STANDIN_QML_DIR ${CMAKE_CURRENT_BINARY_DIR}/test_qml)
        qt_add_qml_module(wallpaperx_taskmanager_standin
            URI org.kde.taskmanager
            VERSION 1.0
            PLUGIN_TARGET wallpaperx_taskmanager_standin
            NO_PLUGIN_OPTIONAL
            SOURCES tests/qml_standins/taskmanager_standin.h tests/qml_standins/taskmanager_standin.cpp
            OUTPUT_DIRECTORY ${WALLPAPERX_STANDIN_QML_DIR}/org/kde/taskmanager)
        qt_add_qml_module(wallpaperx_kwindowsystem_standin
            URI org.kde.kwindowsystem
            VERSION 1.0
            PLUGIN_TARGET wallpaperx_kwindowsystem_standin
            NO_PLUGIN_OPTIONAL
            SOURCES tests/qml_standins/kwindowsystem_standin.h
            OUTPUT_DIRECTORY ${WALLPAPERX_STANDIN_QML_DIR}/org/kde/kwindowsystem)
        foreach(standin wallpaperx_taskmanager_standin wallpaperx_kwindowsystem_standin)
            # lib<plugin>.so is the name the QML engine looks for, as with wallpaperxplugin.
            set_target_properties(${standin} PROPERTIES PREFIX "lib")
            target_link_libraries(${standin} PRIVATE Qt6::Core Qt6::Qml)
            # The generated type registration includes the headers by bare name.
            target_include_directories(${standin} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/qml_standins)
        endforeach()

        # The window report (SetOutputFocus) and the immediate reports at setOutput, from the item's
        # side, against tests/report_stub.h. Offscreen and no GL, like item_size_report.
        add_executable(wallpaperx-item-window-report-test tests/item_window_report_test.cpp)
        target_link_libraries(wallpaperx-item-window-report-test PRIVATE
            Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick)
        target_include_directories(wallpaperx-item-window-report-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(wallpaperx-item-window-report-test PRIVATE
            WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml")
        if(TARGET KF6::ScreenDpms)
            target_link_libraries(wallpaperx-item-window-report-test PRIVATE KF6::ScreenDpms)
            target_compile_definitions(wallpaperx-item-window-report-test PRIVATE WALLPAPERX_HAVE_DPMS=1)
        endif()
        add_dependencies(wallpaperx-item-window-report-test wallpaperxplugin)
        wallpaperx_add_test(NAME item_window_report COMMAND $<TARGET_FILE:wallpaperx-item-window-report-test>)
        # The same binary with no session bus, a process of its own: QtDBus connects once per process.
        wallpaperx_add_test(NAME item_window_report_no_bus
                 COMMAND $<TARGET_FILE:wallpaperx-item-window-report-test> no-bus)
        # Again under the lock screen's program name, which the item reads from its own executable.
        wallpaperx_add_test(NAME item_window_report_locker
                 COMMAND $<TARGET_FILE:wallpaperx-item-window-report-test> locker)
        # And as on Wayland, which displays are asleep being said by a stand-in for the compositor.
        wallpaperx_add_test(NAME item_window_report_displays
                 COMMAND $<TARGET_FILE:wallpaperx-item-window-report-test> displays)
        set_tests_properties(item_window_report item_window_report_no_bus item_window_report_locker
            item_window_report_displays PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
            LABELS "novulkan"
            SKIP_RETURN_CODE 77)

        # The packaged QML around the renderer, run for real against a stub daemon on both channels.
        # They bind 127.0.0.1:18462, main.qml's port, each in its entry's own network namespace.
        add_executable(wallpaperx-plasma-surface-test tests/plasma_surface_test.cpp)
        target_link_libraries(wallpaperx-plasma-surface-test PRIVATE
            Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick Threads::Threads)
        target_include_directories(wallpaperx-plasma-surface-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${HTTPLIB_INCLUDE_DIR})
        target_compile_definitions(wallpaperx-plasma-surface-test PRIVATE
            WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
            WALLPAPERX_STANDIN_QML_PATH="${WALLPAPERX_STANDIN_QML_DIR}"
            WALLPAPERX_PACKAGE_BUILD_DIR="${WALLPAPERX_PACKAGE_BUILD_DIR}")
        add_dependencies(wallpaperx-plasma-surface-test wallpaperxplugin wallpaperx-plasma-package
                         wallpaperx_taskmanager_standin wallpaperx_kwindowsystem_standin)
        wallpaperx_add_test(NAME plasma_surface COMMAND $<TARGET_FILE:wallpaperx-plasma-surface-test>)
        # The same binary's config-named run, a process of its own: the change watch's first owner
        # lookup answers once per process.
        wallpaperx_add_test(NAME plasma_surface_named COMMAND $<TARGET_FILE:wallpaperx-plasma-surface-test> config-named)
        # The failed-read retry, a process of its own so its stub can close and reopen the port; and
        # with no session bus, which QtDBus decides once per process.
        wallpaperx_add_test(NAME plasma_surface_retry COMMAND $<TARGET_FILE:wallpaperx-plasma-surface-test> config-retry)
        wallpaperx_add_test(NAME plasma_surface_retry_no_bus
                 COMMAND $<TARGET_FILE:wallpaperx-plasma-surface-test> config-retry-no-bus)
        set_tests_properties(plasma_surface plasma_surface_named plasma_surface_retry plasma_surface_retry_no_bus PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
            LABELS "novulkan"
            SKIP_RETURN_CODE 77)

        # The picture the settings page takes of the desktop: its two QML engines and windows, drawn by the processor on a
        # thread for each window. The test sets Qt's platform itself, for the monitors it makes up.
        add_executable(wallpaperx-desktop-picture-test tests/desktop_picture_test.cpp)
        target_link_libraries(wallpaperx-desktop-picture-test PRIVATE Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Threads::Threads)
        target_include_directories(wallpaperx-desktop-picture-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(wallpaperx-desktop-picture-test PRIVATE
            WALLPAPERX_PACKAGE_BUILD_DIR="${WALLPAPERX_PACKAGE_BUILD_DIR}")
        add_dependencies(wallpaperx-desktop-picture-test wallpaperxplugin wallpaperx-plasma-package)
        wallpaperx_add_test(NAME desktop_picture COMMAND $<TARGET_FILE:wallpaperx-desktop-picture-test>)
        # no-tsan: Qt Quick, for the reason qml_states gives.
        set_tests_properties(desktop_picture PROPERTIES LABELS "novulkan;no-tsan" TIMEOUT 120 SKIP_RETURN_CODE 77)

        # ScreenWindows.qml against Plasma's real task manager model, on the nested KWin the display
        # form starts -- with two outputs, and with KWin's permission checks off so this process may
        # read the window list as plasmashell does. Real windows come from a client process.
        add_executable(wallpaperx-screen-windows-kwin-test tests/screen_windows_kwin_test.cpp)
        target_link_libraries(wallpaperx-screen-windows-kwin-test PRIVATE
            Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick)
        target_include_directories(wallpaperx-screen-windows-kwin-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(wallpaperx-screen-windows-kwin-test PRIVATE
            WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
            WALLPAPERX_PACKAGE_BUILD_DIR="${WALLPAPERX_PACKAGE_BUILD_DIR}")
        add_dependencies(wallpaperx-screen-windows-kwin-test wallpaperxplugin wallpaperx-plasma-package)
        wallpaperx_add_display_test(NAME screen_windows_kwin COMMAND $<TARGET_FILE:wallpaperx-screen-windows-kwin-test>)
        # The same windows reported to a daemon from before SetOutputFullscreen.
        wallpaperx_add_display_test(NAME screen_windows_kwin_older
                 COMMAND $<TARGET_FILE:wallpaperx-screen-windows-kwin-test> older)
        set_tests_properties(screen_windows_kwin screen_windows_kwin_older PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=wayland;KWIN_WAYLAND_NO_PERMISSION_CHECKS=1;WALLPAPERX_TEST_KWIN_OUTPUTS=2;QT_NO_XDG_DESKTOP_PORTAL=1"
            LABELS "novulkan"
            SKIP_RETURN_CODE 77)

        # The import entries skip when their GL is not on the exporting GPU; this one fails, so a
        # nested compositor that moved clients off the real GPU cannot pass the suite quietly. No
        # label: it needs a hardware GPU, and skips on a host whose Vulkan has only CPU devices.
        add_executable(wallpaperx-display-gl-device-test tests/display_gl_device_test.cpp)
        target_link_libraries(wallpaperx-display-gl-device-test PRIVATE Qt6::Gui Vulkan::Vulkan PkgConfig::EGL OpenGL::GL)
        target_include_directories(wallpaperx-display-gl-device-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        wallpaperx_add_display_test(NAME display_gl_device COMMAND $<TARGET_FILE:wallpaperx-display-gl-device-test>)
        set_tests_properties(display_gl_device PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
            SKIP_RETURN_CODE 77)

        # ScreenWindows.qml's own logic, in Qt Quick Test against the stand-ins. Needs no bus and no
        # port; registered here only because the stand-ins are built here.
        if(Qt6QuickTest_FOUND)
            add_executable(wallpaperx-qml-screen-windows-test tests/qml_screen_windows_test.cpp)
            target_link_libraries(wallpaperx-qml-screen-windows-test PRIVATE Qt6::QuickTest Qt6::Qml)
            target_compile_definitions(wallpaperx-qml-screen-windows-test PRIVATE
                QUICK_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/qml_windows"
                WALLPAPERX_STANDIN_QML_PATH="${WALLPAPERX_STANDIN_QML_DIR}")
            add_dependencies(wallpaperx-qml-screen-windows-test
                             wallpaperx_taskmanager_standin wallpaperx_kwindowsystem_standin)
            wallpaperx_add_test(NAME qml_screen_windows COMMAND $<TARGET_FILE:wallpaperx-qml-screen-windows-test>)
            # A wide screen, not the offscreen platform's square default, which a transposed
            # geometry would pass.
            set_tests_properties(qml_screen_windows PROPERTIES
                ENVIRONMENT "QT_QPA_PLATFORM=offscreen:configfile=${CMAKE_CURRENT_SOURCE_DIR}/tests/qml_windows/offscreen_screens.json"
                LABELS "novulkan;no-tsan")
        endif()

        # The same item, driven by a stub that serves a frame the importer ACCEPTS -- a real
        # Vulkan export -- so that what the scene graph does with the imported GL objects when it
        # drops them is observable. Needs Vulkan as well as OpenGL, and needs both to resolve to
        # the SAME device: an opaque fd is importable only by the driver that produced it, so this
        # reports a named skip on a host where they differ rather than a pass.
        #
        # No LABELS, for the reason the renderer's GPU probes carry none: it cannot run on the
        # hosted CI runner, which has no Vulkan device that a GL context can be paired with.
        #
        # QuickPrivate is asked for by name because Qt only loads its private module packages on
        # request. It is needed for QQuickItemPrivate::paintNode, the only route to the QSGTexture
        # an item handed the scene graph -- Qt's private API, deliberately, so that the plugin
        # never grows a test-only accessor for it.
        find_package(Qt6 QUIET COMPONENTS QuickPrivate)
        if(Qt6QuickPrivate_FOUND)
            add_executable(wallpaperx-item-import-release-test tests/item_import_release_test.cpp)
            # wallpaperx-frame-import so the test can ask whether THIS host can import at all:
            # without it, a plugin that stopped importing and a host that never could are the
            # same observation, and the run skips green for both.
            target_link_libraries(wallpaperx-item-import-release-test PRIVATE
                wallpaperx-renderer wallpaperx-frame-import
                Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickPrivate
                PkgConfig::EGL OpenGL::GL)
            target_include_directories(wallpaperx-item-import-release-test PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
            # The shader directory: these binaries RENDER into the target their stub exports, because
            # an acquire descriptor is a hand-over of a published frame and exportFrameAcquireFd
            # refuses a target that published nothing. Their fixtures go to tests/test_image_dir.h's
            # folder, private to each ctest entry.
            target_compile_definitions(wallpaperx-item-import-release-test PRIVATE
                WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
                WALLPAPERX_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}")
            add_dependencies(wallpaperx-item-import-release-test wallpaperxplugin wallpaperx-shaders)
            wallpaperx_add_display_test(NAME item_import_release
                     COMMAND $<TARGET_FILE:wallpaperx-item-import-release-test>)
            set_tests_properties(item_import_release PROPERTIES
                ENVIRONMENT "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
                SKIP_RETURN_CODE 77)

            # The same scene again, for what the item TELLS the desktop rather than for what it
            # frees: the claim that a frame is on screen must be withdrawn when the scene graph
            # takes the node away, and must survive a monitor-id change that only invalidates the
            # staleness marks. Its own binary rather than another phase of the one above, because
            # grading the first direction means detaching the item from its window -- which
            # destroys the node and texture that file's whole check is about.
            add_executable(wallpaperx-item-frame-shown-test tests/item_frame_shown_test.cpp)
            target_link_libraries(wallpaperx-item-frame-shown-test PRIVATE
                wallpaperx-renderer wallpaperx-frame-import
                Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickPrivate
                PkgConfig::EGL OpenGL::GL)
            target_include_directories(wallpaperx-item-frame-shown-test PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
            target_compile_definitions(wallpaperx-item-frame-shown-test PRIVATE
                WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
                WALLPAPERX_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}")
            add_dependencies(wallpaperx-item-frame-shown-test wallpaperxplugin wallpaperx-shaders)
            wallpaperx_add_display_test(NAME item_frame_shown
                     COMMAND $<TARGET_FILE:wallpaperx-item-frame-shown-test>)
            set_tests_properties(item_frame_shown PROPERTIES
                ENVIRONMENT "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
                SKIP_RETURN_CODE 77)

            # The same scene once more, for what the item TELLS THE DAEMON when it lets an image
            # go. Three entries from one binary, each naming its phase, because the ledger the
            # plugin keeps is a process-wide singleton with no reset and the daemon-restart phase
            # has to be the first bus-name owner change its process ever sees -- phases sharing a
            # process would carry each other's state.
            add_executable(wallpaperx-item-release-ledger-test tests/item_release_ledger_test.cpp)
            target_link_libraries(wallpaperx-item-release-ledger-test PRIVATE
                wallpaperx-renderer wallpaperx-frame-import
                Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickPrivate
                PkgConfig::EGL OpenGL::GL)
            target_include_directories(wallpaperx-item-release-ledger-test PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
            target_compile_definitions(wallpaperx-item-release-ledger-test PRIVATE
                WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
                WALLPAPERX_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}")
            add_dependencies(wallpaperx-item-release-ledger-test wallpaperxplugin wallpaperx-shaders)
            # late-reply-alive and late-reply-replaced wait out the plugin's 25 s fetch patience, so each
            # takes about 30 s.
            foreach(release_phase repeat-import repeat-many dropped-frame in-flight-monitor-change daemon-restart
                    late-reply late-reply-alive late-reply-replaced)
                wallpaperx_add_display_test(NAME item_release_${release_phase}
                         COMMAND $<TARGET_FILE:wallpaperx-item-release-ledger-test> ${release_phase})
                set_tests_properties(item_release_${release_phase} PROPERTIES
                    ENVIRONMENT "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
                    SKIP_RETURN_CODE 77)
            endforeach()

            # The same scene once more, for what the item does when it STOPS BEING ON THE SCREEN
            # and for what it tells the daemon when the desktop stops drawing what it hands over.
            # Two entries from one binary, each naming its phase, for item_release_ledger's reason:
            # the plugin's release ledger and its record of which daemon it is talking to are
            # process-wide singletons with no reset.
            add_executable(wallpaperx-item-offscreen-test tests/item_offscreen_test.cpp)
            target_link_libraries(wallpaperx-item-offscreen-test PRIVATE
                wallpaperx-renderer wallpaperx-frame-import
                Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickPrivate
                PkgConfig::EGL OpenGL::GL)
            target_include_directories(wallpaperx-item-offscreen-test PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
            target_compile_definitions(wallpaperx-item-offscreen-test PRIVATE
                WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
                WALLPAPERX_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}")
            add_dependencies(wallpaperx-item-offscreen-test wallpaperxplugin wallpaperx-shaders)
            # Step 13 Stage F: what the item keeps imported, and that keeping it changes nothing it
            # draws or tells the daemon. One entry per phase, for item_release_ledger's reason. The
            # modifier phase forces a dma_buf export, the only kind with a layout to withdraw.
            add_executable(wallpaperx-item-import-cache-test tests/item_import_cache_test.cpp)
            target_link_libraries(wallpaperx-item-import-cache-test PRIVATE
                wallpaperx-renderer wallpaperx-frame-import wallpaperx-log-escape
                Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickPrivate
                PkgConfig::EGL OpenGL::GL)
            target_include_directories(wallpaperx-item-import-cache-test PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
            target_compile_definitions(wallpaperx-item-import-cache-test PRIVATE
                WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
                WALLPAPERX_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}")
            add_dependencies(wallpaperx-item-import-cache-test wallpaperxplugin wallpaperx-shaders)
            # tests/gl_semaphore_fault.h defines eglGetProcAddress in the executable to fail a GL
            # semaphore wait on demand; exported, or the plugin -- loaded at runtime -- binds libEGL's.
            target_link_options(wallpaperx-item-import-cache-test PRIVATE
                "LINKER:--export-dynamic-symbol=eglGetProcAddress")
            # tests/bus_monitor.h watches the private bus through sd-bus, the one view of where a call
            # was addressed.
            pkg_check_modules(WALLPAPERX_TEST_LIBSYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
            target_link_libraries(wallpaperx-item-import-cache-test PRIVATE PkgConfig::WALLPAPERX_TEST_LIBSYSTEMD)
            foreach(cache_phase counts single pixels no-acquire handover handover-reset handover-modifier
                                stale-daemon stale-monitor offscreen publish not-opengl descriptor-backoff
                                declare declare-refused declare-monitor declare-daemon unique-name lost-import
                                protocol restart-pending pending-monitor pending-offscreen no-owner no-item
                                asking-monitor startup-no-daemon late-acquire newer-reply newer-failure
                                stopped stands-still shallower-ring)
                set(cache_environment "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1")
                if(cache_phase STREQUAL "handover-modifier")
                    set(cache_environment "${cache_environment};WALLPAPERX_FORCE_HANDLE_TYPE=dmabuf")
                endif()
                # A real window, so never on a real desktop's platform, and it needs no OpenGL.
                if(cache_phase STREQUAL "not-opengl")
                    set(cache_environment "QT_QPA_PLATFORM=offscreen;QT_NO_XDG_DESKTOP_PORTAL=1")
                    wallpaperx_add_test(NAME item_cache_${cache_phase}
                             COMMAND $<TARGET_FILE:wallpaperx-item-import-cache-test> ${cache_phase})
                else()
                    wallpaperx_add_display_test(NAME item_cache_${cache_phase}
                             COMMAND $<TARGET_FILE:wallpaperx-item-import-cache-test> ${cache_phase})
                endif()
                set_tests_properties(item_cache_${cache_phase} PROPERTIES
                    ENVIRONMENT "${cache_environment}"
                    SKIP_RETURN_CODE 77)
            endforeach()

            # The acquire timeline, from the plugin's side: one entry per phase, for
            # item_release_ledger's reason -- the plugin's timeline imports and its refused-import
            # flag are process-wide. Needs GL_NV_timeline_semaphore, so every phase but three
            # reports NOT VERIFIED on Mesa.
            add_executable(wallpaperx-item-timeline-test tests/item_timeline_test.cpp)
            target_link_libraries(wallpaperx-item-timeline-test PRIVATE
                wallpaperx-renderer wallpaperx-frame-import
                Qt6::Core Qt6::DBus Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickPrivate
                PkgConfig::EGL OpenGL::GL)
            target_include_directories(wallpaperx-item-timeline-test PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
            target_compile_definitions(wallpaperx-item-timeline-test PRIVATE
                WALLPAPERX_QML_MODULE_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
                WALLPAPERX_SHADER_DIR="${WALLPAPERX_SHADER_OUTPUT_DIR}")
            target_link_options(wallpaperx-item-timeline-test PRIVATE
                "LINKER:--export-dynamic-symbol=eglGetProcAddress"
                "LINKER:--export-dynamic-symbol=glGetStringi")
            add_dependencies(wallpaperx-item-timeline-test wallpaperxplugin wallpaperx-shaders)
            foreach(timeline_phase steady old-daemon unsupported unknown-interface too-many-copies retry-busy retry-exportfailed
                                   lost-reply refused-timeline refused-binary refused-shared wait-no-trip setup-create setup-type
                                   stray-value restart restart-memory stale-value context-move late-value
                                   late-answer replaced-asking retry-replaced rebuild context-share shared-replaced
                                   shared-threads shared-stuck)
                wallpaperx_add_display_test(NAME item_timeline_${timeline_phase}
                         COMMAND $<TARGET_FILE:wallpaperx-item-timeline-test> ${timeline_phase})
                set_tests_properties(item_timeline_${timeline_phase} PROPERTIES
                    ENVIRONMENT "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
                    SKIP_RETURN_CODE 77)
            endforeach()
            # The steady phase again on the dma_buf export, the other handle type the plugin waits on.
            wallpaperx_add_display_test(NAME item_timeline_steady-dmabuf
                     COMMAND $<TARGET_FILE:wallpaperx-item-timeline-test> steady)
            set_tests_properties(item_timeline_steady-dmabuf PROPERTIES
                ENVIRONMENT "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1;WALLPAPERX_FORCE_HANDLE_TYPE=dmabuf"
                SKIP_RETURN_CODE 77)

            foreach(offscreen_phase hidden painted painted-newer)
                wallpaperx_add_display_test(NAME item_offscreen_${offscreen_phase}
                         COMMAND $<TARGET_FILE:wallpaperx-item-offscreen-test> ${offscreen_phase})
                set_tests_properties(item_offscreen_${offscreen_phase} PROPERTIES
                    ENVIRONMENT "QT_QPA_PLATFORM=wayland\;xcb\;offscreen;QT_NO_XDG_DESKTOP_PORTAL=1"
                    SKIP_RETURN_CODE 77)
            endforeach()
        else()
            # Registered anyway, as an entry that always skips. An unregistered test is one
            # nobody runs and nobody misses: ctest prints a full green run with no line for it,
            # which reads exactly like a passing check. The same reasoning registers
            # frame_import_probe unconditionally above.
            wallpaperx_add_test(NAME item_import_release
                     COMMAND ${CMAKE_COMMAND} -E echo
                     "item_import_release: NOT VERIFIED -- Qt6 QuickPrivate headers were not found at configure "
                     "time, so this check was not built. It is the only check that the GL objects imported from a "
                     "daemon frame are freed by the scene graph's own teardown, on its thread with its context "
                     "current; without it a build that leaks a screen's worth of GPU memory per unplugged monitor "
                     "is green. Install the Qt6 Quick private headers and re-configure.")
            set_tests_properties(item_import_release PROPERTIES SKIP_REGULAR_EXPRESSION "NOT VERIFIED")
            wallpaperx_add_test(NAME item_frame_shown
                     COMMAND ${CMAKE_COMMAND} -E echo
                     "item_frame_shown: NOT VERIFIED -- Qt6 QuickPrivate headers were not found at configure time, "
                     "so this check was not built. It is the only check that the plugin stops telling the desktop a "
                     "wallpaper is on screen once the scene graph has taken the node away; without it a build that "
                     "leaves a black desktop with no message on it is green. Install the Qt6 Quick private headers "
                     "and re-configure.")
            set_tests_properties(item_frame_shown PROPERTIES SKIP_REGULAR_EXPRESSION "NOT VERIFIED")
            foreach(release_phase repeat-import repeat-many dropped-frame in-flight-monitor-change daemon-restart
                    late-reply late-reply-alive late-reply-replaced)
                wallpaperx_add_test(NAME item_release_${release_phase}
                         COMMAND ${CMAKE_COMMAND} -E echo
                         "item_release_${release_phase}: NOT VERIFIED -- Qt6 QuickPrivate headers were not found at "
                         "configure time, so this check was not built. It is part of the only coverage that the "
                         "plugin tells the daemon when it stops reading an image; without it a build that never "
                         "releases -- which permanently costs every monitor two of its three images -- is green. "
                         "Install the Qt6 Quick private headers and re-configure.")
                set_tests_properties(item_release_${release_phase} PROPERTIES
                    SKIP_REGULAR_EXPRESSION "NOT VERIFIED")
            endforeach()
            message(WARNING
                "Qt6 QuickPrivate headers not found -- item_import_release and item_frame_shown are registered "
                "as permanent SKIPs rather than built. Those are the only checks that the GL objects imported "
                "from a daemon frame are freed by the scene graph's own teardown, and that the desktop says so "
                "when nothing is drawn rather than going black in silence.")
        endif()
    endif()

    # The cross-process half of the import path, and the only entry that has it: the real daemon
    # binary exports a frame in its own process, and THIS process imports it into a GL context and
    # reads the pixels back. frame_import_probe performs a genuine export and import but inside one
    # process, so no descriptor ever crosses a boundary; daemon_system_test crosses it but can only
    # read the pixels of a LINEAR dma_buf, which is precisely the path a real GPU here does not use.
    #
    # No LABELS, for the reason the renderer's GPU probes carry none: the hosted CI runner has no
    # GPU, and this needs a Vulkan device and a GL context that resolve to the same one. That also
    # makes the ThreadSanitizer block below DISABLE it, which is right -- the proprietary driver
    # SEGVs inside its own uninstrumented code there.
    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        add_executable(wallpaperx-cross-process-import-test tests/cross_process_import_test.cpp)
        target_link_libraries(wallpaperx-cross-process-import-test PRIVATE
            wallpaperx-daemon-lib wallpaperx-frame-import)
        target_include_directories(wallpaperx-cross-process-import-test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests)
        target_compile_definitions(wallpaperx-cross-process-import-test PRIVATE
            WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>")
        # Baking the path in is not enough: without this the test can be built and run against a
        # stale daemon binary, and would report an old daemon's behaviour as the current one's.
        add_dependencies(wallpaperx-cross-process-import-test wallpaperx-daemon)
        if(WALLPAPERX_BUILD_KDE_PLUGIN)
            set_target_properties(wallpaperx-cross-process-import-test PROPERTIES
                AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
        endif()
        wallpaperx_add_test(NAME cross_process_import
                 COMMAND $<TARGET_FILE:wallpaperx-cross-process-import-test>)
        # SKIP_RETURN_CODE because a host whose GL and Vulkan resolve to different drivers, or whose
        # daemon exports a dma_buf, has not exercised this and must not report that it has.
        set_tests_properties(cross_process_import PROPERTIES
            SKIP_RETURN_CODE 77)
    else()
        # Registered as a permanent skip rather than left absent, for the reason above: a missing
        # entry reads as a green run, and this is the only check that an fd exported by one
        # process imports as correct pixels in another.
        wallpaperx_add_test(NAME cross_process_import
                 COMMAND ${CMAKE_COMMAND} -E echo
                 "cross_process_import: NOT VERIFIED -- the frame importer was not built (EGL/OpenGL missing at "
                 "configure time), so nothing checked that an opaque fd exported by one process imports as "
                 "correct pixels in another.")
        set_tests_properties(cross_process_import PROPERTIES SKIP_REGULAR_EXPRESSION "NOT VERIFIED")
    endif()
else()
    wallpaperx_tests_not_registered(
        "dbus-run-session not found -- test_isolation's bus check reports not verified, and ALL bus-driven "
        "tests are unregistered: dbus_service, "
        "dbus_service_classic, dbus_service_lavapipe, dbus_service_classic_lavapipe, http_config, "
        "http_config_lavapipe, daemon_system, "
        "daemon_system_lavapipe, scene_wallpaper, scene_wallpaper_lavapipe, item_import_failure, "
        "item_import_release, item_frame_shown, cross_process_import. That "
        "removes the only coverage of the DBus wire contract, the DMA_BUF metadata, the HTTP config "
        "server, the Classic "
        "descriptor tier through the daemon, the release of GL objects imported from a daemon "
        "frame by the scene graph's own teardown, the only check that the plugin stops claiming a "
        "wallpaper is on screen once the scene graph has taken its node away, the only check that an opaque fd exported by "
        "one process imports as correct pixels in another, and the daemon's "
        "process-level behaviour (name acquisition, second-instance refusal, SIGTERM/SIGINT "
        "shutdown). A green ctest run without them means much less "
        "than it looks like. Install dbus.")
endif()

# The wrapper driven from outside with a made-up caller: a port bound inside an entry, TMPDIR in its
# home or runtime directory, home-rooted search paths and Vulkan layers, an inherited platform, a
# compositor that does not start, a test killed by a signal, a wrapper killed outright; and, on a
# private bus, what a run leaves in /tmp and the paths it accepts.
wallpaperx_add_isolation_wrapper_tests()

# Read from inside an entry registered like every other: the private HOME, XDG directories, TMPDIR
# and bus, and no display (test_isolation) or only the nested compositor's (test_isolation_display).
# Registered with or without dbus-run-session: everything but the bus check needs no bus, and with
# none the bus check reports not verified.
add_executable(wallpaperx-isolation-test tests/isolation_test.cpp)
target_link_libraries(wallpaperx-isolation-test PRIVATE SDBusCpp::sdbus-c++)
target_include_directories(wallpaperx-isolation-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(wallpaperx-isolation-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
wallpaperx_add_test(NAME test_isolation COMMAND wallpaperx-isolation-test bus)
wallpaperx_add_display_test(NAME test_isolation_display COMMAND wallpaperx-isolation-test display)
set_tests_properties(test_isolation test_isolation_display PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77)

# That every entry in this tree, the renderer's included, runs through isolated_run.sh, and that every
# one asking Qt for a display platform gets the nested compositor -- read from ctest's own listing,
# so an entry registered with a bare add_test() is caught however it got there. Last: its floor is
# what this configure registered before it (isolated_test.cmake).
wallpaperx_add_isolation_registry()

# --------------------------------------------------------------------------- #
# ThreadSanitizer tier
# --------------------------------------------------------------------------- #
#
# Without this block a bare `ctest --test-dir backend/build-tsan` is worse than useless.
# It needs two environment variables that nothing set, so every run drowned in validation
# -layer noise and reported the loader artifact as a failure -- meaning a *correct* run
# was red. A gate that is red when correct is not a gate: a real race arrives as one more
# FAIL among expected FAILs and nobody looks twice. That is very nearly what happened with
# the NameWatcher use-after-destroy, which TSan had been reporting all along.
#
# So: when this tree is built with -DWALLPAPERX_SANITIZE=thread, the suppressions file and
# the validation waiver are attached to the tests themselves, and a clean run is GREEN.
#
# The waiver is not optional here. The Khronos validation layer is uninstrumented and
# keeps concurrent state behind rwlocks TSan cannot pair, so it is by far the loudest
# source of noise -- and the shipped daemon never loads it. Waiving it costs the GPU-side
# oracle for sanitizer runs only; the non-sanitized tiers still assert it, and the tests
# announce the waiver loudly rather than degrading in silence.
if(WALLPAPERX_SANITIZE STREQUAL "thread" AND CMAKE_VERSION VERSION_LESS 3.28)
    # DIRECTORY-scoped TEST properties landed in 3.28, and this project's floor is 3.25.
    # Refusing to configure would punish everyone for an opt-in developer tier, so say
    # plainly what is missing instead of half-applying it -- a partially-wired TSan tier
    # is the red-when-correct state this block exists to remove.
    message(WARNING
        "CMake ${CMAKE_VERSION} is too old to auto-wire the TSan tier (needs 3.28 for "
        "DIRECTORY-scoped TEST properties). The tests are registered but carry neither the "
        "suppressions file nor the validation waiver, so a bare ctest here will be red for "
        "reasons unrelated to your code. Run them by hand instead:\n"
        "  WALLPAPERX_ALLOW_NO_VALIDATION=1 \\\n"
        "  TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tsan.supp:report_mutex_bugs=0 \\\n"
        "  ctest --test-dir <build> -L 'lavapipe|novulkan'\n"
        "report_mutex_bugs=0 is not optional: without it every run reports the Vulkan "
        "loader's and llvmpipe's mutex misuse as failures. The lavapipe entries set "
        "VK_ICD_FILENAMES themselves, so it does not belong on this command line.")
elseif(WALLPAPERX_SANITIZE STREQUAL "thread")
    set(_tsan_env
        "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tsan.supp:report_mutex_bugs=0")

    # The waiver goes on every test, because every test now reads it -- all of them
    # through the single wallpaperx::testing::validationWaived() in
    # renderer/tests/support/validation_grade.h: the renderer probes via ValidationGrade,
    # modifier_roundtrip_probe via its own gate, the bus tests directly.
    #
    # It used to be withheld from the renderer probes, on the stated grounds that they
    # made "a claim about warnings and not about the layer being present". Folding the
    # layer gate into the grader made that false -- a probe now fails outright when no
    # validator was listening, because a zero count from an unwatched run is
    # indistinguishable from a clean one. Withholding the waiver after that left every
    # renderer lavapipe probe red under TSan on a host without the layer package, which
    # is precisely the condition this waiver exists to accept.
    set(_tsan_waiver "WALLPAPERX_ALLOW_NO_VALIDATION=1")

    # Lavapipe only, and the NVIDIA entries are disabled rather than left to fail. Under
    # TSan the proprietary driver takes a SEGV inside its own uninstrumented code on the
    # first SetWallpaper ("nested bug in the same thread, aborting"), so the daemon dies
    # before the storm phase runs. Left enabled, those entries would be permanently red
    # for a reason that has nothing to do with this project's code -- exactly the
    # red-when-correct trap this block exists to remove.
    # Both directories, and the second one is the whole point: the renderer probes are
    # registered by renderer/CMakeLists.txt via add_subdirectory, and DIRECTORY PROPERTY
    # TESTS only ever lists the tests of the directory asked. Querying just this one left
    # every renderer probe without the suppressions file -- so the validation layer's own
    # uninstrumented races were reported as failures, which is the noise this block exists
    # to remove, and it looked like the block was working because the backend tests went
    # green.
    set(_tsan_dirs "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../renderer")
    set(_tsan_enabled 0)
    set(_tsan_lavapipe 0)
    foreach(_dir IN LISTS _tsan_dirs)
        get_property(_dir_tests DIRECTORY "${_dir}" PROPERTY TESTS)
        foreach(_t IN LISTS _dir_tests)
            # DIRECTORY-scoped, because a TEST property is only reachable from the
            # directory that registered the test (CMake >= 3.28 for this form).
            get_property(_labels TEST "${_t}" DIRECTORY "${_dir}" PROPERTY LABELS)
            # Two labels, not one, and the second is the correction: what disqualifies a
            # test here is *loading the proprietary ICD*, which the absence of a lavapipe
            # label is a bad proxy for. Keyed on that absence, this branch also disabled
            # the CPU-only tests, which never open a driver and cannot SEGV in one.
            #
            # no-tsan overrides both, and is carried by the entry rather than listed here so
            # the reason sits beside the test that has it -- what they share is a crash
            # *inside the sanitizer runtime*, reached from a third-party library, which no
            # suppression can touch. A renamed test loses the label and comes back red, which
            # is the safe direction to fail: an entry silently dropped from the tier is the
            # one nobody would notice.
            if(("lavapipe" IN_LIST _labels OR "novulkan" IN_LIST _labels)
               AND NOT "no-tsan" IN_LIST _labels)
                # APPEND rather than read-modify-write: CMake already handles the
                # empty-property case and the list quoting.
                set_property(TEST "${_t}" DIRECTORY "${_dir}"
                             APPEND PROPERTY ENVIRONMENT ${_tsan_env})
                set_property(TEST "${_t}" DIRECTORY "${_dir}"
                             APPEND PROPERTY ENVIRONMENT ${_tsan_waiver})
                math(EXPR _tsan_enabled "${_tsan_enabled} + 1")
                if("lavapipe" IN_LIST _labels)
                    math(EXPR _tsan_lavapipe "${_tsan_lavapipe} + 1")
                endif()
            else()
                set_property(TEST "${_t}" DIRECTORY "${_dir}" PROPERTY DISABLED TRUE)
            endif()
        endforeach()
    endforeach()

    # Entries that stage a SIGSEGV in a child and grade how it died. The sanitizer's own SEGV handler
    # would take the fault, print "SEGV on unknown address" and exit 66, so the child never dies of the
    # signal and the test can only report a harness fault. handle_segv=0 leaves the fault to the
    # daemon's handler, as in the shipped build; race detection is unaffected.
    set(_tsan_segv_entries crash_quarantine_lavapipe video_wallpaper_lavapipe.resumeBlame
        video_wallpaper_lavapipe.playbackBlame video_wallpaper_lavapipe.sceneBlame daemon_system_lavapipe)
    foreach(_phase Named Quarantine Outside Closing RoutineClose)
        list(APPEND _tsan_segv_entries audio_playback_lavapipe.soundFault${_phase})
    endforeach()
    get_property(_tsan_backend_tests DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" PROPERTY TESTS)
    foreach(_t IN LISTS _tsan_segv_entries)
        if(NOT _t IN_LIST _tsan_backend_tests)
            message(FATAL_ERROR "TSan tier: ${_t}, a staged-SIGSEGV entry, is not registered")
        endif()
        set_property(TEST "${_t}" APPEND PROPERTY ENVIRONMENT "${_tsan_env}:handle_segv=0")
    endforeach()

    # Checks graded on wall-clock bounds, which the sanitizer's slowdown misses with no report printed:
    # rateCap's "moved only onto a pass's start" (a mid-pass sound seek once the sound drifts past its bound)
    # and dbus_service_test's configChangedWire, whose SetMonitorOutput is refused when the config write
    # misses its wait. Left out here only; the normal build grades both, and their threads stay covered
    # by the other entries in this tier. configChangedWire is one phase of a whole-binary entry, so that
    # entry runs every other phase. dbus_service_classic_lavapipe misses the same write wait in two more
    # phases that set a monitor's choice before grading it (pauseWire, soundWire), so it leaves out all three.
    set(_tsan_timing_entries audio_playback_lavapipe.rateCap)
    foreach(_t IN LISTS _tsan_timing_entries)
        if(NOT _t IN_LIST _tsan_backend_tests)
            message(FATAL_ERROR "TSan tier: ${_t}, a timing-graded entry left out, is not registered")
        endif()
        set_property(TEST "${_t}" PROPERTY DISABLED TRUE)
    endforeach()
    foreach(_t IN ITEMS dbus_service_lavapipe dbus_service_classic_lavapipe)
        if(NOT _t IN_LIST _tsan_backend_tests)
            message(FATAL_ERROR "TSan tier: ${_t}, whose config-write-bound phases are left out, is not registered")
        endif()
    endforeach()
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/tests/dbus_service_test.cpp" _dbus_service_source)
    foreach(_phase IN ITEMS configChangedWire pauseWire soundWire)
        string(FIND "${_dbus_service_source}" "phase(\"${_phase}\"" _at)
        if(_at LESS 0)
            message(FATAL_ERROR "TSan tier: dbus_service_test.cpp no longer offers the ${_phase} phase left out here")
        endif()
    endforeach()
    set_property(TEST dbus_service_lavapipe APPEND PROPERTY ENVIRONMENT "WALLPAPERX_TEST_PHASE=^(?!configChangedWire$)")
    set_property(TEST dbus_service_classic_lavapipe APPEND PROPERTY ENVIRONMENT
                 "WALLPAPERX_TEST_PHASE=^(?!(configChangedWire|pauseWire|soundWire)$)")

    # A tier that disabled everything is the failure this block is most likely to have,
    # and the one least likely to be noticed: ctest prints "0 tests failed out of 0" and
    # exits 0, which reads exactly like a clean gate. It happens whenever the lavapipe
    # ICD is missing, since every lavapipe entry is registered under find_file. Say so at
    # configure time -- by the time ctest is green it is too late to notice.
    # Counted on the lavapipe entries specifically, not on the total. The novulkan entries
    # are single-threaded and always survive, so a nonzero total would satisfy an "anything
    # left?" check while detecting no race whatever -- every threaded path in this project
    # reaches TSan through a lavapipe entry. Without the ICD that is what the tier degrades
    # to, and it still exits 0. The live counts are in the configure-time message below,
    # which cannot go stale because it is computed.
    # The real-GPU tier: the only entries under the sanitizer that start a decode thread, which needs a
    # hardware decoder Lavapipe lacks. Labelled tsan-gpu and neither lavapipe nor novulkan, so CI (no
    # GPU) never selects them; run with `ctest -L tsan-gpu`. The shim lets the NVIDIA driver's own
    # thread be seen by the sanitizer (renderer/tests/support/tsan_dlvsym_shim.c); it is built
    # without the sanitizer, preloaded into these entries only, and linked into nothing.
    enable_language(C)
    set(_tsan_shim_dir "${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests/support")
    add_library(wallpaperx-tsan-dlvsym-shim SHARED "${_tsan_shim_dir}/tsan_dlvsym_shim.c")
    set_target_properties(wallpaperx-tsan-dlvsym-shim PROPERTIES COMPILE_OPTIONS "" LINK_OPTIONS ""
                          LINK_DEPENDS "${_tsan_shim_dir}/tsan_dlvsym_shim.map")
    target_link_options(wallpaperx-tsan-dlvsym-shim PRIVATE
                        "LINKER:--version-script=${_tsan_shim_dir}/tsan_dlvsym_shim.map")
    set(_tsan_gpu_env ${_tsan_env} ${_tsan_waiver}
        "LD_PRELOAD=$<TARGET_FILE:wallpaperx-tsan-dlvsym-shim>")

    # device_loss_restart runs every phase in one entry; only its two decode-thread phases are here.
    # The decode thread runs in the daemon child, whose exit status the test grades as its own, so a
    # sanitizer report there is caught by its relayed text instead.
    wallpaperx_add_test(NAME device_loss_restart_decode_thread_tsan
             COMMAND $<TARGET_FILE:wallpaperx-device-loss-restart-test>)
    set_tests_properties(device_loss_restart_decode_thread_tsan PROPERTIES SKIP_RETURN_CODE 77
        FAIL_REGULAR_EXPRESSION "WARNING: ThreadSanitizer"
        ENVIRONMENT "WALLPAPERX_TEST_PHASE=^(decodeThreadLeftRunning|decodeThreadStuckAtSigterm)$")

    set(_tsan_gpu_renderer "")
    foreach(_mode depth pending failure catch_up hidden software alloc left_running pools resume)
        list(APPEND _tsan_gpu_renderer video_pipeline_decode_thread_${_mode})
    endforeach()
    list(APPEND _tsan_gpu_renderer video_pipeline_device_completed_off_thread video_pipeline_device_queue_flags)
    # resumeBlame and playbackBlame are left out: they grade how a child died, and under the sanitizer
    # the child's exit status is the sanitizer's.
    set(_tsan_gpu_backend device_loss_restart_decode_thread_tsan)
    foreach(_phase sharedRelease sharedEviction sharedFailure sharedSpeed sharedGpuFault resume resumeEviction
                   resumeFallback resumeCatchUp resumeGpuFault resumeGpuFaultRender resumeHealth resumeHold resumeCredit)
        list(APPEND _tsan_gpu_backend video_wallpaper.${_phase})
    endforeach()
    set(_tsan_gpu 0)
    foreach(_pair "${CMAKE_CURRENT_SOURCE_DIR}/../renderer|${_tsan_gpu_renderer}"
                  "${CMAKE_CURRENT_SOURCE_DIR}|${_tsan_gpu_backend}")
        string(FIND "${_pair}" "|" _bar)
        string(SUBSTRING "${_pair}" 0 ${_bar} _dir)
        math(EXPR _bar "${_bar} + 1")
        string(SUBSTRING "${_pair}" ${_bar} -1 _names)
        get_property(_dir_tests DIRECTORY "${_dir}" PROPERTY TESTS)
        foreach(_t IN LISTS _names)
            # A renamed entry must fail the configure, not drop out of the tier unseen.
            if(NOT _t IN_LIST _dir_tests)
                message(FATAL_ERROR "TSan GPU tier: no entry named ${_t} in ${_dir}")
            endif()
            set_property(TEST "${_t}" DIRECTORY "${_dir}" PROPERTY DISABLED FALSE)
            set_property(TEST "${_t}" DIRECTORY "${_dir}" APPEND PROPERTY ENVIRONMENT ${_tsan_gpu_env})
            set_property(TEST "${_t}" DIRECTORY "${_dir}" APPEND PROPERTY LABELS tsan-gpu)
            math(EXPR _tsan_gpu "${_tsan_gpu} + 1")
        endforeach()
    endforeach()
    message(STATUS "  TSan tier: ${_tsan_gpu} real-GPU decode-thread test(s) labelled tsan-gpu, with the dlvsym shim")

    if(_tsan_lavapipe EQUAL 0)
        message(WARNING
            "TSan tier: no lavapipe test survived, so this tree detects no races at all "
            "-- only the ${_tsan_enabled} single-threaded CPU-only test(s) will run, and "
            "ctest will still exit 0. Almost certainly the Lavapipe ICD was not found "
            "(install vulkan-swrast / mesa-lavapipe and re-configure). Do not read a "
            "green run from this tree as a passing sanitizer gate.")
    else()
        message(STATUS "  TSan tier: ${_tsan_enabled} test(s) carry suppressions "
                       "(${_tsan_lavapipe} lavapipe) and the validation waiver; "
                       "default-ICD tests and every no-tsan entry disabled (each crashes "
                       "the sanitizer runtime from a third-party library)")
    endif()
endif()

# --------------------------------------------------------------------------- #
# wpxctl and the wallpaper package
# --------------------------------------------------------------------------- #

if(WALLPAPERX_BUILD_KDE_PLUGIN)
    # wpxctl run as its own process against the real daemon on the entry's private bus, and against a
    # stand-in for Plasma's desktop shell the test owns there.
    if(WALLPAPERX_DBUS_RUN_SESSION)
        add_executable(wallpaperx-wpxctl-test tests/wpxctl_test.cpp)
        target_link_libraries(wallpaperx-wpxctl-test PRIVATE wallpaperx-daemon-lib)
        target_include_directories(wallpaperx-wpxctl-test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../renderer/tests ${CMAKE_CURRENT_SOURCE_DIR}/../shared)
        # Shortens wpxctl's two-minute wait for a texture change.
        add_library(wallpaperx-test-bus-wait-shim SHARED tests/bus_wait_shim.cpp)
        target_link_libraries(wallpaperx-test-bus-wait-shim PRIVATE ${CMAKE_DL_LIBS})
        set_target_properties(wallpaperx-wpxctl-test wallpaperx-test-bus-wait-shim PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
        target_compile_definitions(wallpaperx-wpxctl-test PRIVATE
            WALLPAPERX_DAEMON_BINARY="$<TARGET_FILE:wallpaperx-daemon>"
            WALLPAPERX_WPXCTL_BINARY="$<TARGET_FILE:wpxctl>"
            WALLPAPERX_BUS_WAIT_SHIM="$<TARGET_FILE:wallpaperx-test-bus-wait-shim>")
        add_dependencies(wallpaperx-wpxctl-test wallpaperx-daemon wpxctl wallpaperx-test-bus-wait-shim)
        wallpaperx_add_phase_tests(BASE wpxctl TARGET wallpaperx-wpxctl-test
            SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/wpxctl_test.cpp)
    endif()

    if(WALLPAPERX_HAVE_FRAME_IMPORT)
        # S16.21: the packaged plugin carries no run path.
        wallpaperx_add_test(NAME package_no_runpath
            COMMAND ${CMAKE_COMMAND} -DPACKAGE_DIR=${WALLPAPERX_PACKAGE_BUILD_DIR} -DMODULE_NAME=${WALLPAPERX_PLUGIN_MODULE}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/package_runpath_test.cmake)
        set_tests_properties(package_no_runpath PROPERTIES LABELS "novulkan" TIMEOUT 60 SKIP_REGULAR_EXPRESSION "NOT VERIFIED:")
    endif()
endif()
