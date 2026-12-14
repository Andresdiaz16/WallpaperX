cmake_minimum_required(VERSION 3.25)
project(wallpaperx VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# --------------------------------------------------------------------------- #
# Dependencies
# --------------------------------------------------------------------------- #

find_package(Qt6 REQUIRED COMPONENTS Core Concurrent DBus Quick Qml QuickControls2)
# 6.8 sets QTP0001 and QTP0004 to NEW. QTP0001 puts the QML module under qrc:/qt/qml, which is on
# the engine's default import path; without it the installed binary finds no module, since only
# the build tree has a WallpaperX/qmldir beside it.
qt_standard_project_setup(REQUIRES 6.8)

find_package(sdbus-c++ REQUIRED CONFIG)
find_package(nlohmann_json REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBZIP REQUIRED IMPORTED_TARGET libzip)
# Only to tell whether a video has sound, with the FFmpeg the daemon plays it with.
pkg_check_modules(LIBAV REQUIRED IMPORTED_TARGET libavformat>=61 libavcodec>=61 libavutil>=59)
# Plasma 6.8 and later list monitors only through libkscreen in-process; without it the app reads
# KScreen's D-Bus service, which those releases no longer ship.
find_package(KF6Screen CONFIG QUIET)
if(KF6Screen_FOUND)
    # The library source asks the compositor for its globals itself; libKF6Screen needs it anyway.
    # Not searched in CMAKE_PREFIX_PATH: a copy found there puts that prefix on the run path, where
    # it can shadow the libKF6Screen found above.
    pkg_check_modules(WAYLAND_CLIENT QUIET IMPORTED_TARGET NO_CMAKE_PATH NO_CMAKE_ENVIRONMENT_PATH wayland-client)
endif()
# Whether the in-process library source is built, here and in the tests.
if(KF6Screen_FOUND AND WAYLAND_CLIENT_FOUND)
    set(WALLPAPERX_KSCREEN_LIBRARY ON)
else()
    set(WALLPAPERX_KSCREEN_LIBRARY OFF)
endif()

# --------------------------------------------------------------------------- #
# wallpaperx GUI
# --------------------------------------------------------------------------- #

qt_add_executable(wallpaperx
    main.cpp
    single_instance.cpp
    single_instance.h
    kde/dbus_reply.h
    kde/kscreen_config.cpp
    kde/kscreen_config.h
    kde/kscreen_client.cpp
    kde/kscreen_client.h
    kde/kscreen_source.cpp
    kde/kscreen_source.h
    kde/kscreen_dbus_source.cpp
    kde/kscreen_dbus_source.h
    kde/plasma_controller.cpp
    kde/plasma_controller.h
    kde/plasma_update.cpp
    kde/plasma_update.h
    daemon/daemon_client.cpp
    daemon/daemon_client.h
    daemon/apply_controller.cpp
    daemon/apply_controller.h
    daemon/refresh_rate_reporter.cpp
    daemon/refresh_rate_reporter.h
    daemon/remembered_settings.cpp
    daemon/remembered_settings.h
    library/audio_probe.cpp
    library/audio_probe.h
    library/current_exception.h
    ../shared/unique_fd.h
    ../shared/audio_streams.h
    ../shared/property_rules.h
    ../shared/json_document.cpp
    ../shared/json_document.h
    ../shared/wallpaper_manifest.cpp
    ../shared/wallpaper_manifest.h
    ../shared/steam_libraries.cpp
    ../shared/steam_libraries.h
    ../shared/we_project.cpp
    ../shared/we_project.h
    ../shared/we_settings_page.cpp
    ../shared/we_settings_page.h
    ../shared/we_numbers.h
    library/wpx_package.cpp
    library/wpx_package.h
    library/wallpaper_engine.cpp
    library/wallpaper_engine.h
    library/folder_watcher.cpp
    library/folder_watcher.h
    library/library_manager.cpp
    library/library_manager.h
    library/importer.cpp
    library/importer.h
    library/preview_image_provider.cpp
    library/preview_image_provider.h
    library/animated_preview.cpp
    library/animated_preview.h
    setup/first_run_setup.cpp
    setup/first_run_setup.h
)

if(WALLPAPERX_KSCREEN_LIBRARY)
    target_sources(wallpaperx PRIVATE kde/kscreen_library_source.cpp kde/kscreen_library_source.h)
    target_link_libraries(wallpaperx PRIVATE KF6::Screen PkgConfig::WAYLAND_CLIENT ${CMAKE_DL_LIBS})
    target_compile_definitions(wallpaperx PRIVATE WALLPAPERX_HAVE_KSCREEN_LIBRARY=1)
endif()

# The generated QML type registration includes these headers by bare name.
target_include_directories(wallpaperx PRIVATE kde library daemon setup)
# The headers the daemon includes too.
target_include_directories(wallpaperx PRIVATE ../shared)

target_link_libraries(wallpaperx PRIVATE
    Qt6::Core
    Qt6::Concurrent
    Qt6::DBus
    Qt6::Quick
    Qt6::Qml
    Qt6::QuickControls2
    SDBusCpp::sdbus-c++
    nlohmann_json::nlohmann_json
    PkgConfig::LIBZIP
    PkgConfig::LIBAV
)

qt_add_qml_module(wallpaperx
    URI WallpaperX
    VERSION 1.0
    QML_FILES
        qml/Main.qml
        qml/MonitorPicker.qml
        qml/LibraryView.qml
        qml/WallpaperDetail.qml
        qml/ScreenSettings.qml
        qml/FrameRateChoice.qml
        qml/SettingRow.qml
        qml/SettingChoice.qml
        qml/WheelScroll.qml
        qml/EveryScreenSettings.qml
        qml/Setup.qml
)

# First-run setup: compares its stamp with this version, and writes the daemon's unit from the
# backend's template.
target_compile_definitions(wallpaperx PRIVATE WALLPAPERX_APP_VERSION="${PROJECT_VERSION}")
# The daemon's runtime copy is always named <version>+<daemon/build-id>. Off, a source build: the
# stamp records that name too. A release stamps the plain version.
option(WALLPAPERX_RELEASE_BUILD "Build as released (Steam): first-run setup stamps the plain version" OFF)
target_compile_definitions(wallpaperx PRIVATE WALLPAPERX_RELEASE_BUILD=$<BOOL:${WALLPAPERX_RELEASE_BUILD}>)
# The unit template, at the resource path first_run_setup.cpp reads; also for the setup test.
function(wallpaperx_add_setup_template target)
    set(packaging ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../backend/packaging)
    qt_add_resources(${target} "setup_template" PREFIX "/wallpaperx/setup"
        BASE ${packaging} FILES ${packaging}/wallpaperx-daemon.service.in)
endfunction()
wallpaperx_add_setup_template(wallpaperx)

# The bundle setup installs from, beside the app as a Steam depot carries it: daemon/ and plasma/,
# taken from a backend build tree. Without one the app finds no bundle and leaves setup to whatever
# installed the daemon and the plugin.
set(WALLPAPERX_BACKEND_BUILD_DIR "" CACHE PATH
    "A backend build tree whose bundle/ is staged beside the app for first-run setup; empty stages none")
if(WALLPAPERX_BACKEND_BUILD_DIR)
    add_custom_target(wallpaperx-stage-bundle ALL
        COMMAND ${CMAKE_COMMAND} -DBUNDLE=${WALLPAPERX_BACKEND_BUILD_DIR}/bundle -DDEST=$<TARGET_FILE_DIR:wallpaperx>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/setup/stage_bundle.cmake
        COMMENT "Staging the backend bundle from ${WALLPAPERX_BACKEND_BUILD_DIR}/bundle beside the app"
        VERBATIM)
endif()

# Nothing installed this app until now -- it was only ever run out of the build directory. The
# plugin's settings pane launches it by desktop id, so both halves have to land: the binary
# where a PATH lookup finds it, and the entry where the desktop environment does. The id in the
# file name is what the pane passes to kstart, and what puts the app in the menu and KRunner.
include(GNUInstallDirs)
install(TARGETS wallpaperx RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES com.wallpaperx.app.desktop
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/applications)
# The desktop entry opens .wpx files by this type; nothing here runs update-mime-database.
install(FILES com.wallpaperx.app.xml
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/mime/packages)

enable_testing()
add_subdirectory(tests)

message(STATUS "wallpaperx configured")
message(STATUS "  Qt6: ${Qt6_VERSION}")
if(WALLPAPERX_KSCREEN_LIBRARY)
    message(STATUS "  KF6Screen: ${KF6Screen_VERSION} -- monitors listed through it when its backend runs in-process (Plasma 6.8+), else through KScreen's D-Bus service")
elseif(KF6Screen_FOUND)
    message(STATUS "  KF6Screen: ${KF6Screen_VERSION} found, but wayland-client not in the system's pkg-config path -- monitors listed only through KScreen's D-Bus service, which Plasma 6.8 and later do not have")
else()
    message(STATUS "  KF6Screen: not found -- monitors listed only through KScreen's D-Bus service, which Plasma 6.8 and later do not have")
endif()
