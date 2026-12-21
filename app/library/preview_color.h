// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QColor>
#include <QImage>
#include <QObject>
#include <QUrl>
#include <QVariant>
#include <QtQml/qqmlregistration.h>

#include <memory>
#include <optional>

namespace wallpaperx {

// The colour a picture is known by: the hue holding the most colour (saturation times brightness) over its
// opaque pixels, averaged within that hue; for a picture with next to none, its mean grey. Then made light
// enough to be read as text on the window's dark ground, and to carry dark text on it. Nothing for a picture
// with no opaque pixel.
std::optional<QColor> pictureColor(const QImage& picture);

// pictureColor() of a wallpaper's preview, for the window's accent. Worked out off the GUI thread from a small
// copy of the still the library shows, once per preview while the app runs; one that could not be read is read
// again the next time it is the source.
class PreviewColor : public QObject {
    Q_OBJECT
    QML_ELEMENT
    // A Wallpaper's previewSource; empty for none.
    Q_PROPERTY(QUrl source READ source WRITE setSource NOTIFY sourceChanged)
    // A color; undefined with no source, or one that cannot be read. While a new source is being read it stays
    // the previous one's, so the accent does not flash to the fallback between two pictures.
    Q_PROPERTY(QVariant color READ color NOTIFY colorChanged)

public:
    explicit PreviewColor(QObject* parent = nullptr);
    ~PreviewColor() override;

    QUrl source() const { return m_source; }
    void setSource(const QUrl& source);
    QVariant color() const { return m_color ? QVariant(*m_color) : QVariant(); }

signals:
    void sourceChanged();
    void colorChanged();

private:
    class Reading;

    void show(std::optional<QColor> color);

    QUrl m_source;
    std::optional<QColor> m_color;
    // The read for m_source, while it runs; replacing it cancels it.
    std::unique_ptr<Reading> m_reading;
};

} // namespace wallpaperx
