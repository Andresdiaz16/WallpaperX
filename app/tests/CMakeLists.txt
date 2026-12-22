# SPDX-License-Identifier: GPL-3.0-or-later
#
# The app's tests. Every entry is labelled `novulkan` because none opens a GPU driver, but hosted
# CI does not run them: .github/workflows/ci.yml builds only renderer/ and backend/, and the app
# needs Qt 6.8 or newer, which the hosted runner's packages do not provide. They run locally only.
#
# The code under test comes from the app's own static libraries (../CMakeLists.txt), whose headers each
# test lists for moc. The sanitized tests compile it themselves, and app_pause_mode_link_* does, whose
# subject is the order its objects are linked in.

# Every entry is registered through wallpaperx_add_test (isolated_run.sh): a private HOME, XDG
# directories and TMPDIR, a network of its own, no live display, and a private bus that cannot
# start services. test_isolation_registry at the end fails for any entry that is not.
include(${CMAKE_CURRENT_SOURCE_DIR}/../../renderer/tests/support/isolated_test.cmake)

# This folder, for the functions below: CMAKE_CURRENT_SOURCE_DIR inside a function is the
# caller's, and library_view/ calls them too.
set(WALLPAPERX_APP_TESTS_DIR ${CMAKE_CURRENT_SOURCE_DIR})

function(wallpaperx_app_library_test_target target)
    target_include_directories(${target} PRIVATE ${WALLPAPERX_APP_TESTS_DIR}/../library ${WALLPAPERX_APP_TESTS_DIR}/../../shared)
    target_link_libraries(${target} PRIVATE Qt6::Concurrent Qt6::Gui nlohmann_json::nlohmann_json PkgConfig::LIBZIP PkgConfig::LIBAV)
endfunction()

function(wallpaperx_app_test_target target)
    target_include_directories(${target} PRIVATE
        ${WALLPAPERX_APP_TESTS_DIR}
        ${WALLPAPERX_APP_TESTS_DIR}/../kde
        ${WALLPAPERX_APP_TESTS_DIR}/../daemon
        ${WALLPAPERX_APP_TESTS_DIR}/../../shared
        # tests/test_report.h: the pass / fail / skip contract every test binary here shares.
        ${WALLPAPERX_APP_TESTS_DIR}/../../backend
        # support/forked_child.h: the children's preamble and core suppression, shared with the daemon's tests.
        ${WALLPAPERX_APP_TESTS_DIR}/../../renderer/tests)
    target_compile_definitions(${target} PRIVATE
        WALLPAPERX_APP_TEST_DATA="${WALLPAPERX_APP_TESTS_DIR}/data")
    target_link_libraries(${target} PRIVATE Qt6::Core Qt6::DBus Qt6::Qml)
endfunction()

# The views the app ships, from its own list (WALLPAPERX_APP_QML_VIEWS), for a test's QML module of its own: a view added
# to the app reaches every test that loads one. Not Setup, a window apart whose type only the app registers.
# CONTROL: control_batch.sh 2026-12-20, reverted: SwitchRow taken out of WALLPAPERX_APP_QML_VIEWS in app/CMakeLists.txt ->
#       app_library_view red, "SwitchRow is not a type".
function(wallpaperx_app_views out)
    set(files)
    foreach(view ${WALLPAPERX_APP_QML_VIEWS})
        if(NOT view STREQUAL "Setup")
            set(file ${WALLPAPERX_APP_TESTS_DIR}/../qml/${view}.qml)
            # Of the caller's folder, whose target reads it.
            set_source_files_properties(${file} PROPERTIES QT_RESOURCE_ALIAS ${view}.qml)
            list(APPEND files ${file})
        endif()
    endforeach()
    set(${out} ${files} PARENT_SCOPE)
endfunction()

# What several tests link beside the code under test: objects and not archives, so that a stand-in for a
# libc call is always linked in. daemon_rules: the validator's rules as the daemon's own code has them.
add_library(wallpaperx-test-openat2-shim OBJECT openat2_shim.cpp)
add_library(wallpaperx-test-open-counter OBJECT open_counter.cpp)
add_library(wallpaperx-test-daemon-rules OBJECT daemon_rules.cpp
            ${WALLPAPERX_APP_TESTS_DIR}/../../backend/daemon/wallpaper_properties.cpp)
foreach(shared openat2-shim open-counter daemon-rules)
    wallpaperx_app_test_target(wallpaperx-test-${shared})
    set_target_properties(wallpaperx-test-${shared} PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
endforeach()

# S15.970: kscreen_client.h declares no D-Bus constructor and does not pull in the D-Bus source.
# Compiled by its test entry, not by the build, so a header that breaks it fails one entry; and by
# the compiler directly, syntax only, from a response file, so the entry never builds -- and so never
# regenerates -- the tree other entries are running from.
set(header_check_includes ${WALLPAPERX_APP_TESTS_DIR}/../kde)
set(header_check_defines)
foreach(qt Qt6::Core Qt6::DBus Qt6::Qml)
    list(APPEND header_check_includes "$<TARGET_PROPERTY:${qt},INTERFACE_INCLUDE_DIRECTORIES>")
    list(APPEND header_check_defines "$<TARGET_PROPERTY:${qt},INTERFACE_COMPILE_DEFINITIONS>")
endforeach()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/kscreen_client_header_check.rsp
     CONTENT "-std=c++${CMAKE_CXX_STANDARD}\n-fsyntax-only\n-fPIC\n-I$<JOIN:$<REMOVE_DUPLICATES:${header_check_includes}>,\n-I>\n-D$<JOIN:$<REMOVE_DUPLICATES:${header_check_defines}>,\n-D>\n")
wallpaperx_add_test(NAME app_kscreen_client_header
                    COMMAND ${CMAKE_CXX_COMPILER} @${CMAKE_CURRENT_BINARY_DIR}/kscreen_client_header_check.rsp
                            ${CMAKE_CURRENT_SOURCE_DIR}/kscreen_client_header_check.cpp)
set_tests_properties(app_kscreen_client_header PROPERTIES LABELS "novulkan" TIMEOUT 120)

# S15.1-S15.5, S15.21, S15.22, S15.25: the reply parser and the EDID reader. Uses no bus.
qt_add_executable(wallpaperx-kscreen-config-test kscreen_config_test.cpp ${WALLPAPERX_APP_KDE_SOURCES} ${WALLPAPERX_APP_KDE_HEADERS})
wallpaperx_app_test_target(wallpaperx-kscreen-config-test)
# S15.335: a double converted out of int's range ends the run with the sanitizer's report.
target_compile_options(wallpaperx-kscreen-config-test PRIVATE -fsanitize=float-cast-overflow -fno-sanitize-recover=float-cast-overflow)
target_link_options(wallpaperx-kscreen-config-test PRIVATE -fsanitize=float-cast-overflow)
wallpaperx_add_test(NAME app_kscreen_config COMMAND wallpaperx-kscreen-config-test)
set_tests_properties(app_kscreen_config PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 60)

# S15.254: the app's pause-mode table and the daemon's stay two arrays in one program. Built twice,
# the objects linked in each order, since which of two merged definitions survives follows the order.
foreach(order app_first daemon_first)
    if(order STREQUAL "app_first")
        set(link_sources ${CMAKE_CURRENT_SOURCE_DIR}/../daemon/daemon_client.cpp pause_mode_link_daemon.cpp)
    else()
        set(link_sources pause_mode_link_daemon.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../daemon/daemon_client.cpp)
    endif()
    qt_add_executable(wallpaperx-pause-mode-link-${order} ${link_sources} pause_mode_link_test.cpp
                      ${CMAKE_CURRENT_SOURCE_DIR}/../daemon/daemon_client.h)
    wallpaperx_app_test_target(wallpaperx-pause-mode-link-${order})
    wallpaperx_add_test(NAME app_pause_mode_link_${order} COMMAND wallpaperx-pause-mode-link-${order})
    set_tests_properties(app_pause_mode_link_${order} PROPERTIES LABELS "novulkan" TIMEOUT 60)
endforeach()

find_package(Qt6 COMPONENTS Test Quick QuickTest)

# S15.31-S15.35, S15.45, S15.47, S15.48, S15.50, S15.51, S15.53, S15.55, S15.67, S15.68, S15.221-S15.225:
# one wallpaper.json, one .wpx, one wallpaper folder, one library folder, one preview address, with and
# without openat2 (openat2_shim.cpp stands in for a kernel that lacks it, or a sandbox that refuses it).
# daemon_rules.cpp and the daemon's wallpaper_properties.cpp grade the validator against the daemon.
# No bus and no event loop. TIMEOUT backs up the test's own bound on a scan blocked by a FIFO.
if(Qt6Quick_FOUND)
    qt_add_executable(wallpaperx-wpx-package-test wpx_package_test.cpp
                      ${WALLPAPERX_APP_LIBRARY_HEADERS} ${WALLPAPERX_APP_PREVIEW_HEADERS})
    wallpaperx_app_test_target(wallpaperx-wpx-package-test)
    wallpaperx_app_library_test_target(wallpaperx-wpx-package-test)
    target_link_libraries(wallpaperx-wpx-package-test PRIVATE wallpaperx-test-openat2-shim wallpaperx-test-daemon-rules
                          wallpaperx-app-preview wallpaperx-app-library Qt6::Quick)
    wallpaperx_add_test(NAME app_wpx_package COMMAND wallpaperx-wpx-package-test)
    set_tests_properties(app_wpx_package PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 60)
else()
    wallpaperx_tests_not_registered("Qt6 Quick not found -- app_wpx_package (S15.31-S15.35, S15.45, S15.47, S15.48, S15.50, S15.51, "
                    "S15.53, S15.55, S15.67, S15.68) is not registered")
endif()

# S15.36-S15.44, S15.48, S15.49, S15.57, S15.69: LibraryManager against real library folders of
# wallpaper folders, watched through inotify. No bus.
# openat2_shim.cpp counts the wallpaper files read (each through openat2), so an idle library is
# shown to read none.
qt_add_executable(wallpaperx-library-manager-test library_manager_test.cpp ${WALLPAPERX_APP_LIBRARY_HEADERS})
wallpaperx_app_test_target(wallpaperx-library-manager-test)
wallpaperx_app_library_test_target(wallpaperx-library-manager-test)
target_link_libraries(wallpaperx-library-manager-test PRIVATE wallpaperx-test-open-counter wallpaperx-test-openat2-shim wallpaperx-app-library)
wallpaperx_add_test(NAME app_library_manager COMMAND wallpaperx-library-manager-test)
set_tests_properties(app_library_manager PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 90)

# S15.52, S15.56, S15.59-S15.66, S15.70-S15.74, S15.86-S15.88: LibraryManager following a library as
# it changes -- folders read once no file in them is open for writing, rewrites and holds, polling,
# an overflowing event queue, the watch limit and a file system where a lease says nothing (each in
# a user namespace of its own, through unshare) -- and its list model under Qt's model tester. No bus.
if(Qt6Test_FOUND)
    qt_add_executable(wallpaperx-library-changes-test library_changes_test.cpp ${WALLPAPERX_APP_LIBRARY_HEADERS})
    wallpaperx_app_test_target(wallpaperx-library-changes-test)
    wallpaperx_app_library_test_target(wallpaperx-library-changes-test)
    target_link_libraries(wallpaperx-library-changes-test PRIVATE wallpaperx-test-open-counter wallpaperx-test-openat2-shim
                          wallpaperx-app-library Qt6::Test)
    wallpaperx_add_test(NAME app_library_changes COMMAND wallpaperx-library-changes-test)
    # Six namespace children, each bounded at 10 s (kNamespaceChildMs), plus about 16 s for the
    # rest: every verdict prints before this TIMEOUT, even with all six hung.
    set_tests_properties(app_library_changes PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 120)
else()
    wallpaperx_tests_not_registered("Qt6 Test not found -- app_library_changes (S15.52, S15.56, S15.59-S15.66, S15.70-S15.74, S15.86-S15.88) is not registered")
endif()

# Wallpaper Engine's Workshop items: Steam's library list, project.json, and LibraryManager listing
# and watching a fake Steam folder in the test's scratch folder. No bus.
qt_add_executable(wallpaperx-wallpaper-engine-test wallpaper_engine_test.cpp ${WALLPAPERX_APP_LIBRARY_HEADERS})
wallpaperx_app_test_target(wallpaperx-wallpaper-engine-test)
wallpaperx_app_library_test_target(wallpaperx-wallpaper-engine-test)
target_link_libraries(wallpaperx-wallpaper-engine-test PRIVATE wallpaperx-app-library)
wallpaperx_add_test(NAME app_wallpaper_engine COMMAND wallpaperx-wallpaper-engine-test)
set_tests_properties(app_wallpaper_engine PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 90)
# Every condition in the user's own items (read only) through the real parser; skips without them.
set(WALLPAPERX_TEST_STEAMAPPS "" CACHE PATH "A steamapps folder holding Wallpaper Engine items, read (never written)")
wallpaperx_add_test(NAME app_wallpaper_engine_real_items COMMAND wallpaperx-wallpaper-engine-test real-items)
set_tests_properties(app_wallpaper_engine_real_items PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 90
                     ENVIRONMENT "WALLPAPERX_TEST_STEAMAPPS=${WALLPAPERX_TEST_STEAMAPPS}")

# S15.58, S15.75-S15.81, S15.89-S15.93: unpacking a .wpx into a wallpaper folder, and the Importer's
# drop folder (links in it included) and explicit imports. The free-space case runs in a user and
# mount namespace of its own, through unshare. No bus.
qt_add_executable(wallpaperx-importer-test importer_test.cpp ${WALLPAPERX_APP_LIBRARY_HEADERS})
wallpaperx_app_test_target(wallpaperx-importer-test)
wallpaperx_app_library_test_target(wallpaperx-importer-test)
target_link_libraries(wallpaperx-importer-test PRIVATE wallpaperx-test-open-counter wallpaperx-app-library)
wallpaperx_add_test(NAME app_importer COMMAND wallpaperx-importer-test)
# One namespace child, bounded at 10 s (kNamespaceChildMs), plus about 30 s for the rest.
set_tests_properties(app_importer PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 120)

# S15.1330-S15.1340: videos, pictures and Wallpaper Engine folders imported, each made by the test itself. Stored pictures are
# read as the daemon reads them, with stb_image. No bus.
find_path(STB_INCLUDE_DIR NAMES stb_image.h PATH_SUFFIXES stb)
if(STB_INCLUDE_DIR)
    qt_add_executable(wallpaperx-import-media-test import_media_test.cpp ${WALLPAPERX_APP_LIBRARY_HEADERS})
    wallpaperx_app_test_target(wallpaperx-import-media-test)
    wallpaperx_app_library_test_target(wallpaperx-import-media-test)
    target_include_directories(wallpaperx-import-media-test SYSTEM PRIVATE ${STB_INCLUDE_DIR})
    target_link_libraries(wallpaperx-import-media-test PRIVATE wallpaperx-app-library ${CMAKE_DL_LIBS})
    wallpaperx_add_test(NAME app_import_media COMMAND wallpaperx-import-media-test)
    set_tests_properties(app_import_media PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 120
                         ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
else()
    wallpaperx_tests_not_registered("stb_image.h not found -- app_import_media (S15.1330-S15.1340) is not registered")
endif()

# S15.1341-S15.1343: a wallpaper's colour. No bus.
if(Qt6Quick_FOUND)
    qt_add_executable(wallpaperx-preview-color-test preview_color_test.cpp ${WALLPAPERX_APP_LIBRARY_HEADERS} ${WALLPAPERX_APP_PREVIEW_HEADERS})
    wallpaperx_app_test_target(wallpaperx-preview-color-test)
    wallpaperx_app_library_test_target(wallpaperx-preview-color-test)
    target_link_libraries(wallpaperx-preview-color-test PRIVATE wallpaperx-app-preview wallpaperx-app-library Qt6::Quick)
    wallpaperx_add_test(NAME app_preview_color COMMAND wallpaperx-preview-color-test)
    set_tests_properties(app_preview_color PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 60
                         ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
else()
    wallpaperx_tests_not_registered("Qt6 Quick not found -- app_preview_color (S15.1341-S15.1343) is not registered")
endif()

# S15.1346: the files the app keeps its state in. No bus.
qt_add_executable(wallpaperx-state-file-test state_file_test.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../state_file.cpp)
wallpaperx_app_test_target(wallpaperx-state-file-test)
target_include_directories(wallpaperx-state-file-test PRIVATE ${WALLPAPERX_APP_TESTS_DIR}/..)
target_link_libraries(wallpaperx-state-file-test PRIVATE Qt6::Gui nlohmann_json::nlohmann_json PkgConfig::LIBZIP)
wallpaperx_add_test(NAME app_state_file COMMAND wallpaperx-state-file-test)
set_tests_properties(app_state_file PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 30)

# The bus tests use the wrapper's private bus, which has no service directories, so nothing can be
# auto-started on it (app_kscreen_launcher adds a bus of its own that can start only its test
# stand-ins); dbus-run-session's default would let the real KScreen launcher start and read the
# live compositor. The binaries prove both (refuseUnlessPrivateBus in fake_kscreen.h). Registered
# on the same lookup of dbus-run-session the wrapper's --bus comes from (isolated_test.cmake), so
# the two cannot disagree. Each has a bus, HOME and network of its own, so they run in parallel.
set(picker_goals "S15.13, S15.17, S15.24, S15.26, S15.55, S15.1257-S15.1259, S15.1321")
set(library_view_goals "S15.45, S15.46, S15.52, S15.55, S15.82, S15.1250-S15.1256, S15.1260, S15.1261, S15.1273, S15.1310-S15.1313, S15.1318-S15.1320")
set(main_window_goals "S15.54, S15.55, S15.82, S15.243, S15.245, S15.248-S15.250, S15.483-S15.486, S15.913, S15.1262-S15.1272, S15.1274, S15.1275, P4.382-P4.384")
if(WALLPAPERX_DBUS_RUN_SESSION)
    # S15.6-S15.12, S15.14, S15.16, S15.18-S15.20, S15.23, S15.25, S15.26, S15.28: KScreenClient
    # against a fake KScreen.
    qt_add_executable(wallpaperx-kscreen-client-test kscreen_client_test.cpp ${WALLPAPERX_APP_KDE_HEADERS})
    wallpaperx_app_test_target(wallpaperx-kscreen-client-test)
    target_link_libraries(wallpaperx-kscreen-client-test PRIVATE wallpaperx-app-kde)
    wallpaperx_add_test(NAME app_kscreen_client COMMAND wallpaperx-kscreen-client-test)
    set_tests_properties(app_kscreen_client PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 60)

    # S15.27, S15.29, S15.30: KScreenClient when the launcher leaves and D-Bus activation starts it
    # again. Its bus can start exactly the stand-ins below (this binary run with --stand-in), from a
    # service directory generated here and listed by no other config. AddressSanitizer, so a
    # callback that outlives a destroyed client aborts the run (S15.29).
    set(WALLPAPERX_STANDINS ColdStart:healthy Crashy:crashy ExitOnce:healthy ExitEvery:healthy
                            StaysUp:healthy LaterReady:healthy Destroyed:healthy Probe:healthy)
    set(WALLPAPERX_APP_TEST_SERVICE_DIR ${CMAKE_CURRENT_BINARY_DIR}/launcher_services)
    file(REMOVE_RECURSE ${WALLPAPERX_APP_TEST_SERVICE_DIR})
    qt_add_executable(wallpaperx-kscreen-launcher-test kscreen_launcher_test.cpp ${WALLPAPERX_APP_KDE_SOURCES} ${WALLPAPERX_APP_KDE_HEADERS})
    wallpaperx_app_test_target(wallpaperx-kscreen-launcher-test)
    target_compile_options(wallpaperx-kscreen-launcher-test PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(wallpaperx-kscreen-launcher-test PRIVATE -fsanitize=address)
    set(standin_names "")
    foreach(standin IN LISTS WALLPAPERX_STANDINS)
        string(REPLACE ":" ";" parts ${standin})
        list(GET parts 0 suffix)
        list(GET parts 1 behaviour)
        set(standin_name io.wallpaperx.test.Launcher.${suffix})
        list(APPEND standin_names ${standin_name})
        # Exec= is split like a shell line, so the path is single-quoted, which leaves only a quote
        # in it to refuse.
        file(GENERATE OUTPUT ${WALLPAPERX_APP_TEST_SERVICE_DIR}/${standin_name}.service
             CONTENT "[D-BUS Service]\nName=${standin_name}\nExec='$<TARGET_FILE:wallpaperx-kscreen-launcher-test>' --stand-in ${behaviour} ${standin_name}\n")
    endforeach()
    if(CMAKE_CURRENT_BINARY_DIR MATCHES "'")
        message(FATAL_ERROR "app_kscreen_launcher's stand-ins cannot be started from a build directory whose path holds a "
                            "single quote: ${CMAKE_CURRENT_BINARY_DIR}")
    endif()
    string(REPLACE ";" "\\;" standin_define "${standin_names}")
    target_compile_definitions(wallpaperx-kscreen-launcher-test PRIVATE "WALLPAPERX_STANDIN_NAMES=\"${standin_define}\"")
    wallpaperx_xml_text(WALLPAPERX_APP_TEST_SERVICE_DIR_XML "${WALLPAPERX_APP_TEST_SERVICE_DIR}")
    wallpaperx_xml_text(WALLPAPERX_ISOLATED_SESSION_CONF_XML "${WALLPAPERX_ISOLATED_SESSION_CONF}")
    configure_file(activating_session.conf.in ${CMAKE_CURRENT_BINARY_DIR}/activating_session.conf @ONLY)
    # A second private bus inside the wrapper's: this one must activate the stand-ins, which the
    # wrapper's bus never does. Started through private_bus.sh, which puts its socket in the
    # entry's private runtime directory.
    wallpaperx_add_test(NAME app_kscreen_launcher
                        COMMAND /bin/sh ${WALLPAPERX_ISOLATION_SUPPORT_DIR}/private_bus.sh ${WALLPAPERX_DBUS_RUN_SESSION}
                                ${CMAKE_CURRENT_BINARY_DIR}/activating_session.conf
                                -- $<TARGET_FILE:wallpaperx-kscreen-launcher-test>)
    set_tests_properties(app_kscreen_launcher PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 120
                         ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")

    # S15.15: the app installed to a temporary prefix starts from outside the build tree. It
    # installs whatever this tree last built, so it is only meaningful after a build. Its bus is
    # the wrapper's configuration, through the same private_bus.sh.
    # `cmake --install` writes install_manifest.txt into the build tree, as app_desktop_integration's
    # does: the lock keeps the two from writing it at once.
    wallpaperx_add_test(NAME app_installed_starts
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/installed_app_test.sh ${CMAKE_COMMAND}
                     ${PROJECT_BINARY_DIR} ${WALLPAPERX_DBUS_RUN_SESSION} ${WALLPAPERX_ISOLATED_SESSION_CONF}
                     ${WALLPAPERX_ISOLATION_SUPPORT_DIR}/private_bus.sh)
    set_tests_properties(app_installed_starts PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77
                         TIMEOUT 90 RESOURCE_LOCK wallpaperx_app_install_manifest)

    # S15.83, S15.84, S15.93-S15.95: the app this tree built, run as separate processes on the private bus -- a
    # second launch hands its files to the first over org.freedesktop.Application and exits.
    qt_add_executable(wallpaperx-single-instance-test single_instance_test.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../single_instance.h
                      ${CMAKE_CURRENT_SOURCE_DIR}/../daemon/daemon_client.h ${CMAKE_CURRENT_SOURCE_DIR}/../kde/kscreen_config.h
                      ${WALLPAPERX_APP_LIBRARY_HEADERS})
    wallpaperx_app_test_target(wallpaperx-single-instance-test)
    wallpaperx_app_library_test_target(wallpaperx-single-instance-test)
    target_link_libraries(wallpaperx-single-instance-test PRIVATE wallpaperx-app-control wallpaperx-app-library wallpaperx-app-kde)
    target_include_directories(wallpaperx-single-instance-test PRIVATE ${WALLPAPERX_APP_TESTS_DIR}/..)
    target_compile_definitions(wallpaperx-single-instance-test PRIVATE WALLPAPERX_APP_BINARY="$<TARGET_FILE:wallpaperx>"
        WALLPAPERX_APP_HAS_BUNDLE=$<BOOL:${WALLPAPERX_BACKEND_BUILD_DIR}>)
    add_dependencies(wallpaperx-single-instance-test wallpaperx)
    wallpaperx_add_test(NAME app_single_instance COMMAND wallpaperx-single-instance-test)
    set_tests_properties(app_single_instance PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 120)

    # S15.226-S15.253, S15.256-S15.264: Apply, live edits and the pause setting, against stand-ins for the daemon and
    # for plasmashell (which runs the activation script against a model of Plasma 6.7.5's scripting
    # API), with a fake KScreen and a real library. daemon_rules.cpp grades against the daemon's own
    # pause_mode.h. AddressSanitizer, so a reply reaching a destroyed caller aborts the run (S15.247).
    qt_add_executable(wallpaperx-apply-test apply_test.cpp daemon_rules.cpp
                      ${WALLPAPERX_APP_TESTS_DIR}/../../backend/daemon/wallpaper_properties.cpp
                      ${WALLPAPERX_APP_KDE_SOURCES} ${WALLPAPERX_APP_APPLY_SOURCES} ${WALLPAPERX_APP_LIBRARY_SOURCES}
                      ${WALLPAPERX_APP_KDE_HEADERS} ${WALLPAPERX_APP_APPLY_HEADERS} ${WALLPAPERX_APP_LIBRARY_HEADERS})
    wallpaperx_app_test_target(wallpaperx-apply-test)
    wallpaperx_app_library_test_target(wallpaperx-apply-test)
    target_compile_definitions(wallpaperx-apply-test PRIVATE
        WALLPAPERX_PLUGIN_METADATA="${WALLPAPERX_APP_TESTS_DIR}/../../backend/kde/kpackage/metadata.json")
    target_compile_options(wallpaperx-apply-test PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(wallpaperx-apply-test PRIVATE -fsanitize=address)
    wallpaperx_add_test(NAME app_apply COMMAND wallpaperx-apply-test)
    set_tests_properties(app_apply PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 120
                         ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")

    # S15.1344, S15.1345: the desktop's own file window, against a stand-in for the portal. GuiPrivate has the call by which a
    # platform tells Qt that the focus went.
    find_package(Qt6 REQUIRED COMPONENTS GuiPrivate)
    qt_add_executable(wallpaperx-file-picker-test file_picker_test.cpp
                      ${WALLPAPERX_APP_KDE_HEADERS} ${WALLPAPERX_APP_APPLY_HEADERS} ${WALLPAPERX_APP_LIBRARY_HEADERS})
    wallpaperx_app_test_target(wallpaperx-file-picker-test)
    wallpaperx_app_library_test_target(wallpaperx-file-picker-test)
    target_include_directories(wallpaperx-file-picker-test PRIVATE ${WALLPAPERX_APP_TESTS_DIR}/..)
    target_link_libraries(wallpaperx-file-picker-test PRIVATE Qt6::GuiPrivate wallpaperx-app-control wallpaperx-app-library wallpaperx-app-kde)
    wallpaperx_add_test(NAME app_file_picker COMMAND wallpaperx-file-picker-test)
    set_tests_properties(app_file_picker PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 90
                         ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    # P4.419-P4.421: whether Plasma still runs the plugin of before an update, and its restart, against
    # stand-ins for the daemon, plasmashell and systemd.
    qt_add_executable(wallpaperx-plasma-update-test plasma_update_test.cpp
                      ${WALLPAPERX_APP_KDE_HEADERS} ${WALLPAPERX_APP_APPLY_HEADERS} ${WALLPAPERX_APP_LIBRARY_HEADERS})
    wallpaperx_app_test_target(wallpaperx-plasma-update-test)
    wallpaperx_app_library_test_target(wallpaperx-plasma-update-test)
    target_link_libraries(wallpaperx-plasma-update-test PRIVATE wallpaperx-app-control wallpaperx-app-library wallpaperx-app-kde)
    wallpaperx_add_test(NAME app_plasma_update COMMAND wallpaperx-plasma-update-test)
    set_tests_properties(app_plasma_update PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 90)

    # S15.1314-S15.1317: the library's orders and what is kept of it between starts, against a stand-in for the daemon.
    qt_add_executable(wallpaperx-library-shelf-test library_shelf_test.cpp
                      ${WALLPAPERX_APP_KDE_HEADERS} ${WALLPAPERX_APP_APPLY_HEADERS} ${WALLPAPERX_APP_LIBRARY_HEADERS})
    wallpaperx_app_test_target(wallpaperx-library-shelf-test)
    wallpaperx_app_library_test_target(wallpaperx-library-shelf-test)
    target_include_directories(wallpaperx-library-shelf-test PRIVATE ${WALLPAPERX_APP_TESTS_DIR}/..)
    target_link_libraries(wallpaperx-library-shelf-test PRIVATE wallpaperx-app-control wallpaperx-app-library wallpaperx-app-kde)
    wallpaperx_add_test(NAME app_library_shelf COMMAND wallpaperx-library-shelf-test)
    set_tests_properties(app_library_shelf PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 60)

    # S15.959-S15.964, S15.967: the monitor list read through libKF6Screen in this process, and the
    # run-time choice of source. Only where the app builds that source; AddressSanitizer for S15.964.
    if(WALLPAPERX_KSCREEN_LIBRARY)
        qt_add_executable(wallpaperx-kscreen-library-test kscreen_library_test.cpp ${WALLPAPERX_APP_KDE_SOURCES} ${WALLPAPERX_APP_KDE_HEADERS}
                          ${CMAKE_CURRENT_SOURCE_DIR}/../kde/kscreen_source.cpp
                          ${CMAKE_CURRENT_SOURCE_DIR}/../kde/kscreen_library_source.cpp
                          ${CMAKE_CURRENT_SOURCE_DIR}/../kde/kscreen_library_source.h)
        wallpaperx_app_test_target(wallpaperx-kscreen-library-test)
        target_compile_definitions(wallpaperx-kscreen-library-test PRIVATE WALLPAPERX_HAVE_KSCREEN_LIBRARY=1)
        target_link_libraries(wallpaperx-kscreen-library-test PRIVATE Qt6::Gui KF6::Screen PkgConfig::WAYLAND_CLIENT ${CMAKE_DL_LIBS})
        target_compile_options(wallpaperx-kscreen-library-test PRIVATE -fsanitize=address -fno-omit-frame-pointer)
        target_link_options(wallpaperx-kscreen-library-test PRIVATE -fsanitize=address)
        # Two virtual outputs, changed by kscreen-doctor inside the entry's own nested KWin.
        wallpaperx_add_display_test(NAME app_kscreen_library COMMAND wallpaperx-kscreen-library-test display)
        set_tests_properties(app_kscreen_library PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 120
                             ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0;WALLPAPERX_TEST_KWIN_OUTPUTS=2")
        wallpaperx_add_test(NAME app_kscreen_library_offscreen COMMAND wallpaperx-kscreen-library-test offscreen)
        set_tests_properties(app_kscreen_library_offscreen PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 60
                             ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")
        # S15.959's older half: libKF6Screen 6.7.5, unpacked from a package, loaded in place of the
        # installed one, on a bus whose only startable service is a recording org.kde.KScreen stand-in.
        set(WALLPAPERX_OLD_KSCREEN_PACKAGE /var/cache/pacman/pkg/libkscreen-6.7.5-1-x86_64.pkg.tar.zst CACHE FILEPATH
            "A libkscreen 6.7.x package archive holding usr/lib/libKF6Screen.so.6.7.5, for app_kscreen_library_old")
        set(old_package ${WALLPAPERX_OLD_KSCREEN_PACKAGE})
        set(old_root ${CMAKE_CURRENT_BINARY_DIR}/libkscreen-6.7.5)
        set(old_library ${old_root}/usr/lib/libKF6Screen.so.6.7.5)
        if(EXISTS ${old_package} AND (NOT EXISTS ${old_library} OR ${old_package} IS_NEWER_THAN ${old_library}))
            # Unpacked beside the tree and renamed into place, so a configure that stops part-way
            # never leaves a half-written tree for the loader to fall back from.
            file(REMOVE_RECURSE ${old_root}.tmp)
            # TOUCH: without it the files keep the archive's own, older times, and the test above
            # would unpack again on every configure.
            file(ARCHIVE_EXTRACT INPUT ${old_package} DESTINATION ${old_root}.tmp PATTERNS "usr/lib/libKF6Screen.so*" TOUCH)
            if(EXISTS ${old_root}.tmp/usr/lib/libKF6Screen.so.6.7.5)
                file(REMOVE_RECURSE ${old_root})
                file(RENAME ${old_root}.tmp ${old_root})
            else()
                file(REMOVE_RECURSE ${old_root}.tmp)
            endif()
        endif()
        if(EXISTS ${old_package} AND EXISTS ${old_library})
            set(old_services ${CMAKE_CURRENT_BINARY_DIR}/kscreen_old_services)
            file(REMOVE_RECURSE ${old_services})
            file(GENERATE OUTPUT ${old_services}/org.kde.KScreen.service
                 CONTENT "[D-BUS Service]\nName=org.kde.KScreen\nExec='$<TARGET_FILE:wallpaperx-kscreen-library-test>' --stand-in\n")
            wallpaperx_xml_text(WALLPAPERX_APP_TEST_SERVICE_DIR_XML "${old_services}")
            wallpaperx_xml_text(WALLPAPERX_ISOLATED_SESSION_CONF_XML "${WALLPAPERX_ISOLATED_SESSION_CONF}")
            configure_file(activating_session.conf.in ${CMAKE_CURRENT_BINARY_DIR}/kscreen_old_session.conf @ONLY)
            wallpaperx_add_test(NAME app_kscreen_library_old
                                COMMAND /bin/sh ${WALLPAPERX_ISOLATION_SUPPORT_DIR}/private_bus.sh ${WALLPAPERX_DBUS_RUN_SESSION}
                                        ${CMAKE_CURRENT_BINARY_DIR}/kscreen_old_session.conf
                                        -- $<TARGET_FILE:wallpaperx-kscreen-library-test> oldlib)
            set_tests_properties(app_kscreen_library_old PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 60
                                 ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0;LD_LIBRARY_PATH=${old_root}/usr/lib;WALLPAPERX_KSCREEN_OLD_SERVICES=${old_services}")
        else()
            wallpaperx_tests_not_registered("${old_package} not found, or holds no usr/lib/libKF6Screen.so.6.7.5 -- "
                                            "app_kscreen_library_old (S15.959, older library) is not registered; point "
                                            "WALLPAPERX_OLD_KSCREEN_PACKAGE at a libkscreen 6.7.x package to restore it")
        endif()
    else()
        wallpaperx_tests_not_registered("KF6Screen or wayland-client not found -- app_kscreen_library (S15.959-S15.964, S15.967) is not registered")
    endif()

    if(Qt6Test_FOUND AND Qt6Quick_FOUND)
        # ${picker_goals}: the picker's tiles, offscreen. Its own QML module under the app's URI, built from
        # the app's own MonitorPicker.qml and C++ types, because the app's module lives inside the
        # app executable and cannot be loaded from outside it.
        qt_add_executable(wallpaperx-monitor-picker-test monitor_picker_test.cpp)
        set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/../qml/MonitorPicker.qml
                                    PROPERTIES QT_RESOURCE_ALIAS MonitorPicker.qml)
        qt_add_qml_module(wallpaperx-monitor-picker-test
            URI WallpaperX
            VERSION 1.0
            SOURCES ${WALLPAPERX_APP_KDE_HEADERS}
            QML_FILES ${CMAKE_CURRENT_SOURCE_DIR}/../qml/MonitorPicker.qml
        )
        wallpaperx_app_test_target(wallpaperx-monitor-picker-test)
        target_link_libraries(wallpaperx-monitor-picker-test PRIVATE wallpaperx-app-kde wallpaperx-style Qt6::Quick Qt6::Test)
        wallpaperx_add_test(NAME app_monitor_picker COMMAND wallpaperx-monitor-picker-test)
        set_tests_properties(app_monitor_picker PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 60
                             ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

        # ${library_view_goals}: LibraryView.qml and WallpaperPanel.qml; ${main_window_goals}:
        # Main.qml. In subdirectories because two modules with one URI in one build
        # folder share its generated qmake_WallpaperX.qrc (the qmldir), so the last one generated
        # would replace the picker's.
        if(Qt6QuickTest_FOUND)
            add_subdirectory(library_view)
            add_subdirectory(main_window)
        else()
            wallpaperx_tests_not_registered("Qt6 QuickTest not found -- app_library_view (${library_view_goals}) and "
                            "app_main_window (${main_window_goals}) are not registered")
        endif()
    else()
        wallpaperx_tests_not_registered("Qt6 Test or Quick not found -- app_monitor_picker (${picker_goals}), "
                        "app_library_view (${library_view_goals}) and app_main_window (${main_window_goals}) are not registered")
    endif()
else()
    wallpaperx_tests_not_registered("dbus-run-session not found -- app_kscreen_client (S15.6-S15.12, S15.14, S15.16, S15.18-S15.20, "
                    "S15.23, S15.25, S15.26, S15.28), app_kscreen_launcher (S15.27, S15.29, S15.30), app_installed_starts "
                    "(S15.15), app_single_instance (S15.83, S15.84, S15.93-S15.95), app_apply (S15.226-S15.253, S15.256-S15.264), "
                    "app_file_picker (S15.1344, S15.1345), "
                    "app_monitor_picker (${picker_goals}), app_library_view (${library_view_goals}) and app_main_window "
                    "(${main_window_goals}) are not registered")
endif()

# S15.85: the MIME type and desktop entry, installed with the app's own rules into a scratch prefix
# and their databases built there, never on this system. No bus.
qt_add_executable(wallpaperx-desktop-integration-test desktop_integration_test.cpp)
wallpaperx_app_test_target(wallpaperx-desktop-integration-test)
wallpaperx_app_library_test_target(wallpaperx-desktop-integration-test)
add_dependencies(wallpaperx-desktop-integration-test wallpaperx)
wallpaperx_add_test(NAME app_desktop_integration COMMAND wallpaperx-desktop-integration-test ${CMAKE_COMMAND} ${PROJECT_BINARY_DIR})
set_tests_properties(app_desktop_integration PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 90
                     RESOURCE_LOCK wallpaperx_app_install_manifest)

# S15.966: the app configured without KF6Screen builds and holds only the D-Bus path. Opt-in, since it
# configures and builds a second copy of the app.
option(WALLPAPERX_TEST_NO_KSCREEN_BUILD "Register app_no_kscreen_library_build (builds the app again without KF6Screen)" OFF)
if(WALLPAPERX_TEST_NO_KSCREEN_BUILD)
    # The outer tree's choices go through an initial-cache script, so a list-valued prefix path
    # survives the trip into the test's command line.
    file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/no_kscreen_build_cache.cmake
         CONTENT "set(CMAKE_PREFIX_PATH [==[${CMAKE_PREFIX_PATH}]==] CACHE STRING \"\")
set(CMAKE_CXX_COMPILER [==[${CMAKE_CXX_COMPILER}]==] CACHE FILEPATH \"\")
set(CMAKE_BUILD_TYPE [==[${CMAKE_BUILD_TYPE}]==] CACHE STRING \"\")
set(KF6Screen_DIR [==[${KF6Screen_DIR}]==] CACHE PATH \"\")
")
    wallpaperx_add_test(NAME app_no_kscreen_library_build
                        COMMAND /bin/sh ${CMAKE_CURRENT_SOURCE_DIR}/no_kscreen_library_build.sh ${CMAKE_COMMAND}
                                ${CMAKE_CURRENT_SOURCE_DIR}/.. ${CMAKE_CURRENT_BINARY_DIR}/no_kscreen_build
                                -G ${CMAKE_GENERATOR} -C ${CMAKE_CURRENT_BINARY_DIR}/no_kscreen_build_cache.cmake)
    set_tests_properties(app_no_kscreen_library_build PROPERTIES LABELS "novulkan" TIMEOUT 900)
endif()

# First-run setup end to end in a private home, against a stand-in systemd that owns its name on the
# private bus (which can start nothing). Takes the unit template from the backend, as the app does.
qt_add_executable(wallpaperx-first-run-setup-test first_run_setup_test.cpp
                  ${CMAKE_CURRENT_SOURCE_DIR}/../setup/first_run_setup.h ${WALLPAPERX_APP_LIBRARY_HEADERS})
wallpaperx_app_test_target(wallpaperx-first-run-setup-test)
wallpaperx_app_library_test_target(wallpaperx-first-run-setup-test)
target_link_libraries(wallpaperx-first-run-setup-test PRIVATE wallpaperx-app-control wallpaperx-app-library)
target_include_directories(wallpaperx-first-run-setup-test PRIVATE ${WALLPAPERX_APP_TESTS_DIR}/.. ${WALLPAPERX_APP_TESTS_DIR}/../setup)
wallpaperx_add_setup_template(wallpaperx-first-run-setup-test)
wallpaperx_add_test(NAME app_first_run_setup COMMAND wallpaperx-first-run-setup-test)
# Five phases each wait out setup's 30-second daemon limit on purpose.
set_tests_properties(app_first_run_setup PROPERTIES LABELS "novulkan" SKIP_RETURN_CODE 77 TIMEOUT 400)

# S16.11: the bundle's build ids.
set(build_id_bundle "")
if(WALLPAPERX_BACKEND_BUILD_DIR)
    set(build_id_bundle "-DBUNDLE=${CMAKE_BINARY_DIR}")
endif()
wallpaperx_add_test(NAME app_build_id
                    COMMAND ${CMAKE_COMMAND} -DCONTENT_ID=${WALLPAPERX_APP_TESTS_DIR}/../../backend/packaging/content_id.cmake
                            -DSCRATCH=${CMAKE_CURRENT_BINARY_DIR} ${build_id_bundle} -P ${CMAKE_CURRENT_SOURCE_DIR}/build_id_test.cmake)
set_tests_properties(app_build_id PROPERTIES LABELS "novulkan" TIMEOUT 120)

# That every entry in this tree runs through isolated_run.sh, read from ctest's own listing, so an
# entry registered with a bare add_test() -- here or in a subdirectory -- is caught. The floor is
# what this configure registered, so a host lacking an optional dependency is not failed for the
# entries it never had; WALLPAPERX_REQUIRE_ALL_TESTS turns such a host into a failed configure.
# CONTROL: test-side, control_batch, 2026-10-04: `add_test(NAME control_bare_entry COMMAND true)` in
#       main_window/ -> "FAIL: control_bare_entry does not run through .../isolated_run.sh ...", and
#       the same just before the call below. In wallpaperx_add_isolation_registry
#       (renderer/tests/support/isolated_test.cmake), -DBUILD_DIR made ${CMAKE_BINARY_DIR}/CMakeFiles
#       (an empty listing) -> "FAIL: ctest's listing of .../CMakeFiles does not include
#       test_isolation_registry itself" and "FAIL: only 0 entries were listed, fewer than the 17 this
#       tree registers at the least" (control_batch, 2026-10-04, here and in the backend and renderer
#       trees). By hand, 2026-10-04: WALLPAPERX_DBUS_RUN_SESSION=OFF registers 9 entries and the
#       registry passes; with WALLPAPERX_REQUIRE_ALL_TESTS=ON the same configure fails.
wallpaperx_add_isolation_registry()
