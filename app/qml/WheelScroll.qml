// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// A column of controls, scrolled where it does not fit. The wheel moves the view at once, as a desktop list does, and
// nothing under the pointer.
ScrollView {
    id: root

    default property alias entries: column.data

    contentWidth: root.availableWidth

    Item {
        width: root.availableWidth
        implicitHeight: column.implicitHeight

        ColumnLayout {
            id: column

            width: parent.width
            spacing: 8
        }
        // Above the controls, since the desktop's own styles have a closed selector and a slider take the wheel to change
        // their value, whatever wheelEnabled says. Left to the view, each notch sets it gliding, and a press while it
        // glides only stops it: the first click on a control just scrolled to was lost.
        Item {
            anchors.fill: parent
            z: 1

            WheelHandler {
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                onWheel: event => {
                    const flickable = root.contentItem;
                    const step = event.pixelDelta.y !== 0 ? event.pixelDelta.y
                                                          : event.angleDelta.y / 120 * Qt.styleHints.wheelScrollLines * 20;
                    flickable.contentY = Math.max(0, Math.min(flickable.contentHeight - flickable.height, flickable.contentY - step));
                    event.accepted = true;
                }
            }
            // Nothing scrolls sideways, but the desktop style's slider takes that wheel too.
            WheelHandler {
                orientation: Qt.Horizontal
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                onWheel: event => event.accepted = true
            }
        }
    }
}
