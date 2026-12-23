// SPDX-License-Identifier: GPL-3.0-or-later

#include "desktop_picture.h"

#include <utility>

namespace wallpaperx {

namespace {

// Keeps a picture nobody waits for until the render thread is done with it; then, or with the window, both go.
class UnfinishedPicture : public QObject {
public:
    UnfinishedPicture(QSharedPointer<QQuickItemGrabResult> result, QQuickWindow* window)
        : QObject(window), m_result(std::move(result)) {
        connect(m_result.data(), &QQuickItemGrabResult::ready, this, &QObject::deleteLater);
    }

private:
    const QSharedPointer<QQuickItemGrabResult> m_result;
};

}  // namespace

DesktopPicture::~DesktopPicture() {
    // While it only waits, nothing has begun, and letting go of it calls it off.
    if (m_stage == Stage::Drawing && m_window) new UnfinishedPicture(std::move(m_result), m_window);
}

bool DesktopPicture::take(QQuickItem* item, const QSizeF& size) {
    if (item == nullptr || m_stage != Stage::Unasked) return false;
    m_result = item->grabToImage(size.toSize());
    if (!m_result) return false;
    m_stage = Stage::Waiting;
    m_window = item->window();
    // Direct: Qt begins the picture in this same signal, with the GUI thread held up.
    connect(m_window, &QQuickWindow::beforeSynchronizing, this,
            [this] {
                if (m_stage == Stage::Waiting) m_stage = Stage::Drawing;
            },
            static_cast<Qt::ConnectionType>(Qt::DirectConnection | Qt::SingleShotConnection));
    connect(item, &QQuickItem::windowChanged, this, &DesktopPicture::callOff);
    connect(m_result.data(), &QQuickItemGrabResult::ready, this, &DesktopPicture::end);
    connect(m_window, &QObject::destroyed, this, &DesktopPicture::end);
    return true;
}

void DesktopPicture::callOff() {
    if (m_stage != Stage::Waiting) return;
    m_stage = Stage::Ended;
    m_result.reset();
    // Later: the item is in the middle of its move, or of its destruction, and the page's code must not run there.
    QMetaObject::invokeMethod(this, &DesktopPicture::ended, Qt::QueuedConnection);
}

void DesktopPicture::end() {
    if (m_stage == Stage::Ended) return;
    m_stage = Stage::Ended;
    emit ended();
}

QUrl DesktopPicture::url() const { return m_stage == Stage::Ended && m_result ? m_result->url() : QUrl(); }

}  // namespace wallpaperx
