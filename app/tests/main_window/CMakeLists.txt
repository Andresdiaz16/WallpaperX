# SPDX-License-Identifier: GPL-3.0-or-later
#
# app/qml/Main.qml offscreen (the goals are named in main_window_test.cpp), with every view of the app, in a module of
# its own under the app's URI (a subdirectory, for the reason library_view/ gives), with the app's style module, which it
# sets as the app does (QuickControls2). On the private bus, since it stands up the fake KScreen there, and stand-ins for
# the daemon and plasmashell; daemon_rules.cpp supplies the daemon's own pause mode names.
qt_add_executable(wallpaperx-main-window-test ${WALLPAPERX_APP_TESTS_DIR}/main_window_test.cpp)
wallpaperx_app_views(view_files)
qt_add_qml_module(wallpaperx-main-window-test
    URI WallpaperX
    VERSION 1.0
    SOURCES ${WALLPAPERX_APP_KDE_HEADERS} ${WALLPAPERX_APP_LIBRARY_HEADERS} ${WALLPAPERX_APP_PREVIEW_HEADERS}
            ${WALLPAPERX_APP_APPLY_HEADERS} ${WALLPAPERX_APP_TESTS_DIR}/../window_settings.h
    QML_FILES ${view_files}
)
target_include_directories(wallpaperx-main-window-test PRIVATE ${WALLPAPERX_APP_TESTS_DIR}/..)
wallpaperx_app_test_target(wallpaperx-main-window-test)
wallpaperx_app_library_test_target(wallpaperx-main-window-test)
target_link_libraries(wallpaperx-main-window-test PRIVATE wallpaperx-test-daemon-rules wallpaperx-test-open-counter wallpaperx-app-control
                      wallpaperx-app-preview wallpaperx-app-library wallpaperx-app-kde wallpaperx-style Qt6::Quick
                      Qt6::QuickControls2 Qt6::Test Qt6::QuickTest)
wallpaperx_add_test(NAME app_main_window COMMAND wallpaperx-main-window-test)
# TIMEOUT: a window for each phase, and the waits of a run in which many of them fail.
set_tests_properties(app_main_window PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 180
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
