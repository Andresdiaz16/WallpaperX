# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.25)
project(wallpaperx VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BUILD_TESTING "Build the tests and everything only they use" ON)

# --------------------------------------------------------------------------- #
# Dependencies
# --------------------------------------------------------------------------- #

# Svg only at run time: its image plugin draws the logo.
find_package(Qt6 6.12 REQUIRED COMPONENTS Core Concurrent DBus Quick Qml QuickControls2 Svg)
# 6.12 for tooltips that wait as long as the desktop's do: before it an attached one shows at once. 6.9 has the
# screens' shadow (RectangularShadow) and the text fields' menu (ContextMenu). It also sets QTP0001 and QTP0004 to
# NEW. QTP0001 puts the QML module under qrc:/qt/qml, which is on the engine's default import path; without it the
# installed binary finds no module, since only the build tree has a WallpaperX/qmldir beside it.
qt_standard_project_setup(REQUIRES 6.12)

find_package(sdbus-c++ REQUIRED CONFIG)
find_package(nlohmann_json REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBZIP REQUIRED IMPORTED_TARGET libzip)
# To tell whether a video has sound, and to check one being imported and draw its preview, with the FFmpeg the daemon
# plays it with.
pkg_check_modules(LIBAV REQUIRED IMPORTED_TARGET libavformat>=61 libavcodec>=61 libavutil>=59 libswscale>=8)
# KDE's window library (LGPL), for the desktop's own file window to open as a child of the app's; without it that
# window stands on its own. 6.28 has exportToplevel().
find_package(KF6WindowSystem 6.28 CONFIG QUIET)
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
# The app's code, shared with its tests
# --------------------------------------------------------------------------- #

# Each source is compiled once, into a static library the app and the tests link. The headers go to
# each executable instead, as its own sources: QML registers the types moc finds there, in the one
# module that executable holds. A test with a compile of its own, under a sanitizer, takes _SOURCES.

# Monitors, as KScreen lists them.
set(WALLPAPERX_APP_KDE_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/kscreen_config.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/kscreen_client.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/kscreen_dbus_source.cpp
)
set(WALLPAPERX_APP_KDE_HEADERS
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/kscreen_config.h
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/kscreen_client.h
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/kscreen_dbus_source.h
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/kscreen_source.h
)

# The library: wallpaper folders, .wpx archives, Steam's items, and watching them.
set(WALLPAPERX_APP_LIBRARY_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/library/audio_probe.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/library/frame_look.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/library/media_file.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/library/wpx_package.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/json_document.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/wallpaper_manifest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/refused_filesystem.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/steam_libraries.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_note_addresses.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_project.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_read_object.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_settings_page.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_unmet.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/library/wallpaper_engine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/library/folder_watcher.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/library/library_manager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/library/importer.cpp
)
set(WALLPAPERX_APP_LIBRARY_HEADERS
    ${CMAKE_CURRENT_SOURCE_DIR}/library/audio_probe.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library/frame_look.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/preview_start.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library/media_file.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library/wpx_package.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/json_document.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/wallpaper_manifest.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/refused_filesystem.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/steam_libraries.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_note_addresses.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_project.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_read_object.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_settings_page.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_unmet.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library/wallpaper_engine.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library/folder_watcher.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library/library_manager.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library/importer.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/we_numbers.h
)

# The library's previews, apart because they need Qt Quick.
set(WALLPAPERX_APP_PREVIEW_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/library/preview_image_provider.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/library/animated_preview.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/library/preview_color.cpp
)
set(WALLPAPERX_APP_PREVIEW_HEADERS
    ${CMAKE_CURRENT_SOURCE_DIR}/library/background_read.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library/preview_image_provider.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library/animated_preview.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library/preview_color.h
)

# Applying: the daemon and Plasma clients, and what drives them from the picker and the library. state_file is here
# because remembered_settings needs it; window_settings, in none of these lists, keeps its own file by it too.
set(WALLPAPERX_APP_APPLY_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/daemon/daemon_client.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/daemon/apply_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/daemon/refresh_rate_reporter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/daemon/remembered_settings.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/state_file.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/library_shelf.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/file_picker.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/plasma_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/plasma_update.cpp
)
set(WALLPAPERX_APP_APPLY_HEADERS
    ${CMAKE_CURRENT_SOURCE_DIR}/daemon/daemon_client.h
    ${CMAKE_CURRENT_SOURCE_DIR}/daemon/apply_controller.h
    ${CMAKE_CURRENT_SOURCE_DIR}/daemon/refresh_rate_reporter.h
    ${CMAKE_CURRENT_SOURCE_DIR}/daemon/remembered_settings.h
    ${CMAKE_CURRENT_SOURCE_DIR}/state_file.h
    ${CMAKE_CURRENT_SOURCE_DIR}/library_shelf.h
    ${CMAKE_CURRENT_SOURCE_DIR}/file_picker.h
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/plasma_controller.h
    ${CMAKE_CURRENT_SOURCE_DIR}/kde/plasma_update.h
)

add_library(wallpaperx-app-kde STATIC ${WALLPAPERX_APP_KDE_SOURCES})
target_link_libraries(wallpaperx-app-kde PRIVATE Qt6::Core Qt6::DBus Qt6::Qml)

add_library(wallpaperx-app-library STATIC ${WALLPAPERX_APP_LIBRARY_SOURCES})
target_link_libraries(wallpaperx-app-library PRIVATE
    Qt6::Core Qt6::Concurrent Qt6::Gui Qt6::Qml nlohmann_json::nlohmann_json PkgConfig::LIBZIP PkgConfig::LIBAV)

add_library(wallpaperx-app-preview STATIC ${WALLPAPERX_APP_PREVIEW_SOURCES})
target_link_libraries(wallpaperx-app-preview PRIVATE wallpaperx-app-library Qt6::Quick)

add_library(wallpaperx-app-control STATIC ${WALLPAPERX_APP_APPLY_SOURCES} single_instance.cpp window_settings.cpp setup/first_run_setup.cpp)
target_link_libraries(wallpaperx-app-control PRIVATE
    wallpaperx-app-kde wallpaperx-app-library Qt6::Core Qt6::Concurrent Qt6::Gui Qt6::DBus Qt6::Qml)
if(KF6WindowSystem_FOUND)
    target_link_libraries(wallpaperx-app-control PRIVATE KF6::WindowSystem)
    target_compile_definitions(wallpaperx-app-control PRIVATE WALLPAPERX_HAVE_KWINDOWSYSTEM=1)
endif()

foreach(library kde library preview control)
    target_include_directories(wallpaperx-app-${library} PRIVATE . kde library daemon setup ../shared)
    set_target_properties(wallpaperx-app-${library} PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
endforeach()

add_subdirectory(qml/style)

# --------------------------------------------------------------------------- #
# wallpaperx GUI
# --------------------------------------------------------------------------- #

qt_add_executable(wallpaperx
    main.cpp
    single_instance.h
    window_settings.h
    kde/dbus_reply.h
    # Not in a library: which sources of the monitor list it holds is this build's choice (below).
    kde/kscreen_source.cpp
    setup/first_run_setup.h
    library/current_exception.h
    ../shared/unique_fd.h
    ../shared/audio_streams.h
    ../shared/property_rules.h
    ${WALLPAPERX_APP_KDE_HEADERS}
    ${WALLPAPERX_APP_LIBRARY_HEADERS}
    ${WALLPAPERX_APP_PREVIEW_HEADERS}
    ${WALLPAPERX_APP_APPLY_HEADERS}
)
target_link_libraries(wallpaperx PRIVATE
    wallpaperx-app-control wallpaperx-app-preview wallpaperx-app-library wallpaperx-app-kde wallpaperx-style)

if(WALLPAPERX_KSCREEN_LIBRARY)
    target_sources(wallpaperx PRIVATE kde/kscreen_library_source.cpp kde/kscreen_library_source.h)
    target_link_libraries(wallpaperx PRIVATE KF6::Screen PkgConfig::WAYLAND_CLIENT ${CMAKE_DL_LIBS})
    target_compile_definitions(wallpaperx PRIVATE WALLPAPERX_HAVE_KSCREEN_LIBRARY=1)
endif()

# The generated QML type registration includes these headers by bare name.
target_include_directories(wallpaperx PRIVATE . kde library daemon setup)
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

# The app's views by name, which the main window's test module loads too.
set(WALLPAPERX_APP_QML_VIEWS Main WindowButtons WindowHandle WindowState WindowEdges MessageBar ScreenStage MonitorPicker
                             LibraryView HeartButton PreviewPicture WallpaperPanel PanelRow ScreenSettings FrameRateChoice SettingChoice
                             SwitchRow ViewWheel WheelScroll SettingsView Setup)
set(_wx_qml_files ${WALLPAPERX_APP_QML_VIEWS})
list(TRANSFORM _wx_qml_files PREPEND qml/)
list(TRANSFORM _wx_qml_files APPEND .qml)
qt_add_qml_module(wallpaperx
    URI WallpaperX
    VERSION 1.0
    QML_FILES ${_wx_qml_files}
)

# The theme's fonts, inside the app so it looks the same on any machine; main.cpp registers them. Their licence
# texts sit beside them and are installed with the app's.
set(WALLPAPERX_FONTS fonts/Inter-Regular.ttf fonts/Inter-Medium.ttf fonts/Inter-SemiBold.ttf
                     fonts/BricolageGrotesque-Variable.ttf fonts/JetBrainsMono-Variable.ttf)
qt_add_resources(wallpaperx "fonts" PREFIX "/wallpaperx/fonts" BASE fonts FILES ${WALLPAPERX_FONTS})

# The app's icon at each size drawn, inside the app for its windows, and installed under its desktop id.
set(WALLPAPERX_ICON_SIZES 16 22 24 32 48 64 128 256 512)
set(_wx_icons ${WALLPAPERX_ICON_SIZES})
list(TRANSFORM _wx_icons PREPEND icons/wallpaperx-)
list(TRANSFORM _wx_icons APPEND .png)
qt_add_resources(wallpaperx "icon" PREFIX "/wallpaperx/icon" BASE icons FILES ${_wx_icons})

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
install(FILES icons/wallpaperx.svg DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/apps
        RENAME com.wallpaperx.app.svg)
foreach(size ${WALLPAPERX_ICON_SIZES})
    install(FILES icons/wallpaperx-${size}.png DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/${size}x${size}/apps
            RENAME com.wallpaperx.app.png)
endforeach()
# The desktop entry opens .wpx files by this type; nothing here runs update-mime-database.
install(FILES com.wallpaperx.app.xml
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/mime/packages)
# The licence, and the notices of the one library and the fonts built into the app. Not the backend's folder: the two are
# installed and removed each on its own.
set(_wx_license_dir ${CMAKE_INSTALL_DATADIR}/licenses/wallpaperx-app)
install(FILES ../LICENSE DESTINATION ${_wx_license_dir})
install(DIRECTORY ../shared/licenses/nlohmann-json DESTINATION ${_wx_license_dir})
install(FILES fonts/Inter-OFL.txt fonts/BricolageGrotesque-OFL.txt fonts/JetBrainsMono-OFL.txt
        DESTINATION ${_wx_license_dir}/fonts)

if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()

message(STATUS "wallpaperx configured")
message(STATUS "  Qt6: ${Qt6_VERSION}")
if(WALLPAPERX_KSCREEN_LIBRARY)
    message(STATUS "  KF6Screen: ${KF6Screen_VERSION} -- monitors listed through it when its backend runs in-process (Plasma 6.8+), else through KScreen's D-Bus service")
elseif(KF6Screen_FOUND)
    message(STATUS "  KF6Screen: ${KF6Screen_VERSION} found, but wayland-client not in the system's pkg-config path -- monitors listed only through KScreen's D-Bus service, which Plasma 6.8 and later do not have")
else()
    message(STATUS "  KF6Screen: not found -- monitors listed only through KScreen's D-Bus service, which Plasma 6.8 and later do not have")
endif()
if(KF6WindowSystem_FOUND)
    message(STATUS "  KF6WindowSystem: ${KF6WindowSystem_VERSION} -- the desktop's file window opens as a child of the app's")
else()
    message(STATUS "  KF6WindowSystem: no 6.28 or later -- the desktop's file window opens on its own")
endif()
