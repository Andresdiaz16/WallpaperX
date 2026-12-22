# SPDX-License-Identifier: GPL-3.0-or-later
#
# app/qml/LibraryView.qml and app/qml/WallpaperPanel.qml offscreen (the goals are named in library_view_test.cpp), in
# their own module under the app's URI like the picker, with every view of the app and the app's style module. On the
# private bus: a QGuiApplication's platform theme may connect to the session bus, and the panel's screens and daemon are
# stand-ins there. QuickTest for qWaitForPolish: the views use Layouts, which place nothing until the window is polished.
qt_add_executable(wallpaperx-library-view-test ${WALLPAPERX_APP_TESTS_DIR}/library_view_test.cpp)
wallpaperx_app_views(view_files)
qt_add_qml_module(wallpaperx-library-view-test
    URI WallpaperX
    VERSION 1.0
    SOURCES ${WALLPAPERX_APP_LIBRARY_HEADERS} ${WALLPAPERX_APP_PREVIEW_HEADERS} ${WALLPAPERX_APP_KDE_HEADERS}
            ${WALLPAPERX_APP_APPLY_HEADERS} ${WALLPAPERX_APP_TESTS_DIR}/../window_settings.h
    QML_FILES ${view_files}
)
target_include_directories(wallpaperx-library-view-test PRIVATE ${WALLPAPERX_APP_TESTS_DIR}/..)
wallpaperx_app_test_target(wallpaperx-library-view-test)
wallpaperx_app_library_test_target(wallpaperx-library-view-test)
target_link_libraries(wallpaperx-library-view-test PRIVATE wallpaperx-app-control wallpaperx-app-preview wallpaperx-app-library
                      wallpaperx-app-kde wallpaperx-style Qt6::Quick Qt6::Test Qt6::QuickTest)
wallpaperx_add_test(NAME app_library_view COMMAND wallpaperx-library-view-test)
set_tests_properties(app_library_view PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 90
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
