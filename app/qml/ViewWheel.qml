// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick

// The wheel over `view`, moving it at once as a desktop list does, and reaching nothing under the pointer. Left to the
// view, each notch sets it gliding, and a press while it glides only stops it: the first click on a control just
// scrolled to was lost.
Item {
    id: root

    required property Flickable view

    z: 1

    WheelHandler {
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        onWheel: event => {
            const view = root.view;
            const step = event.pixelDelta.y !== 0 ? event.pixelDelta.y
                                                  : event.angleDelta.y / 120 * Qt.styleHints.wheelScrollLines * 20;
            const top = view.originY - view.topMargin;
            const bottom = Math.max(top, view.originY + view.contentHeight + view.bottomMargin - view.height);
            view.contentY = Math.max(top, Math.min(bottom, view.contentY - step));
            event.accepted = true;
        }
    }
}
