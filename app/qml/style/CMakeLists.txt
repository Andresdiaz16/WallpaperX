# SPDX-License-Identifier: GPL-3.0-or-later
#
# The app's own look: a Qt Quick Controls style, which main.cpp selects, and the theme it and the app's screens
# read. A library of its own because one target holds one QML module; the tests' modules link it to load the
# screens. Next to the app's module in the build tree, where qmlcachegen looks for imports.

set(style_files Theme.qml AccentMark.qml ApplicationWindow.qml BusyIndicator.qml Button.qml Caption.qml ColorPicker.qml ComboBox.qml
                Dialog.qml DialogButtonBox.qml FocusRing.qml Glyph.qml IconButton.qml InfoNote.qml ItemDelegate.qml Label.qml Note.qml
                Popup.qml ScrollBar.qml ScrollView.qml SegmentedChoice.qml Slider.qml Switch.qml TextField.qml ToolTip.qml)
set_source_files_properties(Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# The logos Theme names, beside it in the module: white and grey for the app's window, in colour for the first run's.
set(logos ${CMAKE_CURRENT_SOURCE_DIR}/../../icons/logo-app.svg ${CMAKE_CURRENT_SOURCE_DIR}/../../icons/logo.svg)
foreach(logo ${logos})
    get_filename_component(name ${logo} NAME)
    set_source_files_properties(${logo} PROPERTIES QT_RESOURCE_ALIAS ${name})
endforeach()

qt_add_library(wallpaperx-style STATIC)
qt_add_qml_module(wallpaperx-style
    URI WallpaperXStyle
    VERSION 1.0
    NO_PLUGIN
    OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/WallpaperXStyle
    # Whatever this style does not draw itself, Basic does.
    IMPORTS QtQuick.Controls.Basic
    QML_FILES ${style_files}
    RESOURCES ${logos}
)
target_link_libraries(wallpaperx-style PRIVATE Qt6::Quick Qt6::QuickControls2)
