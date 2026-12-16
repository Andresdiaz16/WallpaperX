# SPDX-License-Identifier: GPL-3.0-or-later
#
# S15.54, S15.55, S15.82: app/qml/Main.qml offscreen, with the picker and both library views it holds, in
# a module of its own under the app's URI (a subdirectory, for the reason library_view/ gives). On
# the private bus, since it stands up the fake KScreen there. S15.243, S15.245: Apply and the pause
# selector against stand-ins for the daemon and plasmashell; daemon_rules.cpp supplies the daemon's
# own pause mode names.
set(qml_dir ${WALLPAPERX_APP_TESTS_DIR}/../qml)
qt_add_executable(wallpaperx-main-window-test ${WALLPAPERX_APP_TESTS_DIR}/main_window_test.cpp)
foreach(view Main MonitorPicker LibraryView WallpaperDetail ScreenSettings FrameRateChoice SettingRow SettingChoice
             EveryScreenSettings WheelScroll)
    set_source_files_properties(${qml_dir}/${view}.qml PROPERTIES QT_RESOURCE_ALIAS ${view}.qml)
endforeach()
qt_add_qml_module(wallpaperx-main-window-test
    URI WallpaperX
    VERSION 1.0
    SOURCES ${WALLPAPERX_APP_KDE_HEADERS} ${WALLPAPERX_APP_LIBRARY_HEADERS} ${WALLPAPERX_APP_PREVIEW_HEADERS}
            ${WALLPAPERX_APP_APPLY_HEADERS}
    QML_FILES ${qml_dir}/Main.qml ${qml_dir}/MonitorPicker.qml ${qml_dir}/LibraryView.qml ${qml_dir}/WallpaperDetail.qml
              ${qml_dir}/ScreenSettings.qml ${qml_dir}/FrameRateChoice.qml ${qml_dir}/SettingChoice.qml
              ${qml_dir}/EveryScreenSettings.qml ${qml_dir}/SettingRow.qml ${qml_dir}/WheelScroll.qml
)
wallpaperx_app_test_target(wallpaperx-main-window-test)
wallpaperx_app_library_test_target(wallpaperx-main-window-test)
target_link_libraries(wallpaperx-main-window-test PRIVATE wallpaperx-test-daemon-rules wallpaperx-app-control
                      wallpaperx-app-preview wallpaperx-app-library wallpaperx-app-kde Qt6::Quick Qt6::Test Qt6::QuickTest)
wallpaperx_add_test(NAME app_main_window COMMAND wallpaperx-main-window-test)
set_tests_properties(app_main_window PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 60
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
