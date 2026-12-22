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

// The colour a picture is known by, as it is there, however dull: the one that covers the most of it, a strong colour
// counting for more than a faint one but a small spot for less than a large tint; with no such colour, the tint the
// picture leans to; with no tint either, its grey. Lightened only as far as near-black text on it, and it as text on the
// window's dark ground, need to be read. Nothing for a picture with nothing to see in it.
std::optional<QColor> pictureColor(const QImage& picture);

// pictureColor() of a wallpaper's preview, for the window's accent. Worked out off the GUI thread from a small
// copy of the still the library shows, once per preview while the app runs; one that could not be read is read
// again the next time it is the source.
class PreviewColor : public QObject {
    Q_OBJECT
    QML_ELEMENT
    // A Wallpaper's previewSource, empty for one with no preview; undefined in QML for no wallpaper.
    Q_PROPERTY(QUrl source READ source WRITE setSource RESET resetSource NOTIFY sourceChanged)
    // What `color` is for a wallpaper with no preview, or whose picture cannot be read, or has nothing to see in it.
    Q_PROPERTY(QColor plain MEMBER m_plain NOTIFY colorChanged)
    // A color; undefined for no wallpaper. While a source is being read it stays what it was before, undefined at first,
    // so the accent does not flash to another between two pictures.
    Q_PROPERTY(QVariant color READ color NOTIFY colorChanged)

public:
    explicit PreviewColor(QObject* parent = nullptr);
    ~PreviewColor() override;

    QUrl source() const { return m_source.value_or(QUrl()); }
    void setSource(const QUrl& source) { follow(source); }
    void resetSource() { follow(std::nullopt); }
    QVariant color() const { return m_answer ? QVariant(m_answer->value_or(m_plain)) : QVariant(); }

signals:
    void sourceChanged();
    void colorChanged();

private:
    class Reading;

    // What reading a picture came to: its colour, or that it has none.
    using Answer = std::optional<QColor>;

    void follow(std::optional<QUrl> source);
    void show(std::optional<Answer> answer);

    // None for no wallpaper.
    std::optional<QUrl> m_source;
    QColor m_plain;
    std::optional<Answer> m_answer;
    // The read for m_source, while it runs; replacing it cancels it.
    std::unique_ptr<Reading> m_reading;
};

} // namespace wallpaperx
