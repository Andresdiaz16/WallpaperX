// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QDBusConnection>
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>
#include <QWindow>
#include <QtQml/qqmlregistration.h>

namespace wallpaperx {

// The desktop's own window for choosing files, asked of the desktop portal (org.freedesktop.portal.FileChooser), as a
// child of one of the app's. One at a time. Nothing here waits for an answer.
class FilePicker : public QObject {
    Q_OBJECT
    QML_ELEMENT
    // From open() until the user chose, closed it, or unavailable().
    Q_PROPERTY(bool isOpen READ isOpen NOTIFY isOpenChanged)
    // Whether several files may be chosen at once, from the next open() on.
    Q_PROPERTY(bool multiple MEMBER m_multiple)

public:
    explicit FilePicker(QObject* parent = nullptr) : FilePicker(QDBusConnection::sessionBus(), parent) {}
    explicit FilePicker(QDBusConnection bus, QObject* parent = nullptr);
    ~FilePicker() override;

    bool isOpen() const { return m_step != Step::Closed; }

    // Opens it over `over`, for one or, if `multiple`, more files. `nameFilters` as QML's FileDialog takes them, "Videos (*.mp4 *.webm)",
    // the first one chosen. While one is open does nothing, but for one asked for 30 s ago or more that has never had the
    // focus: that is closed, seen or not, as nothing tells the two apart, and unavailable() said.
    Q_INVOKABLE void open(QWindow* over, const QString& title, const QStringList& nameFilters);

signals:
    void isOpenChanged();
    void chosen(const QList<QUrl>& files);
    // The desktop's window did not open, as far as can be told: another way of choosing is needed.
    void unavailable();

private:
    enum class Step {
        Closed,
        // The compositor is naming the window for the portal.
        NamingWindow,
        // The portal has been asked, and the app has had the focus ever since.
        Asked,
        // It has been asked, and the app was without the focus then or has lost it since: to the portal's window, as far
        // as can be told.
        Showing,
    };

    bool isAsked() const { return m_step == Step::Asked || m_step == Step::Showing; }
    void ask(const QString& parentWindow, const QString& title, const QStringList& nameFilters);
    // Has the portal's answer to the request at `path` come to onResponse(), or no longer.
    void listen(const QString& path, bool on);
    // Has the portal close the window of the request at that path, or never open it.
    void withdraw(const QString& request);
    // Waits no longer for the request under way: withdraws it, and gives up.
    void abandon();
    void close();
    void giveUp();

private slots:
    void onResponse(uint response, const QVariantMap& results);

private:
    QDBusConnection m_bus;
    bool m_multiple = true;
    Step m_step = Step::Closed;
    // The request under way: its number, so an answer to one given up is known, and its object on the bus.
    int m_turn = 0;
    QString m_request;
    // Since the portal was asked.
    QElapsedTimer m_asked;
    // Runs while the portal has not answered the call.
    QTimer m_unanswered;
    // The window named to the compositor, until the portal's is closed.
    QPointer<QWindow> m_over;
};

} // namespace wallpaperx
