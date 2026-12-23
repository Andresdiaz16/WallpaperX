// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>
#include <QPointer>
#include <QQuickItem>
#include <QQuickItemGrabResult>
#include <QQuickWindow>
#include <QSharedPointer>
#include <QSizeF>
#include <QUrl>
#include <QtQml/qqmlregistration.h>

namespace wallpaperx {

// One picture of an item as its window draws it, for config.qml, which shows the desktop's wallpaper. Not QML's own
// grabToImage(): Plasma's dialog has a QML engine of its own, and Qt refuses to call its function for an item of the
// desktop's. This is made in the page's engine and hands the desktop's nothing. GUI thread.
//
// It alone owns the picture, so the page's end is the picture's, whatever becomes of the item, its window or either engine.
class DesktopPicture : public QObject {
    Q_OBJECT
    QML_NAMED_ELEMENT(WallpaperXDesktopPicture)
    // For an Image of any engine; empty until ended(), and after it where there is no picture. Good for as long as this lives.
    Q_PROPERTY(QUrl url READ url NOTIFY ended)

public:
    using QObject::QObject;
    ~DesktopPicture() override;

    // Takes it with the next frame `item`'s window draws, `size` in that window's own units. False, and no ended(), where it
    // cannot be taken. Once for each object.
    Q_INVOKABLE bool take(QQuickItem* item, const QSizeF& size);

    QUrl url() const;

signals:
    // The picture is there, or none will be: the item left that window before it was begun. As late as the window's next frame.
    void ended();

private:
    // Drawing is from the window's next synchronizing to the end: the render thread has begun on m_result and must finish.
    enum class Stage { Unasked, Waiting, Drawing, Ended };

    void end();
    // The item leaves the window. Qt would still draw it there, with what is another window's render thread's by then.
    void callOff();

    // Written by the render thread only while it holds up the GUI thread.
    Stage m_stage = Stage::Unasked;
    QSharedPointer<QQuickItemGrabResult> m_result;
    QPointer<QQuickWindow> m_window;
};

}  // namespace wallpaperx
