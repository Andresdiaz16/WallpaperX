// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QHash>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>

#include <functional>

class QDBusMessage;
class QTimer;

namespace wallpaperx {

class DaemonClient;

// Whether the running plasmashell has a WallpaperX plugin loaded that does not work with the daemon
// since an update, and restarting it, which only restart() does. The daemon says so (GetPlasmaPlugin);
// shared/plugin_compatibility.h says when. An older plugin that still works waits for the next login.
//
// Read when something may have changed it, never on a timer: the caller calls check() at its start,
// after installing the plugin and when the user comes back to the window; a daemon or a plasmashell
// that starts is noticed here. `daemon` must outlive this.
class PlasmaUpdate : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Created by the application with the bus it should use.")
    Q_PROPERTY(State state READ state NOTIFY changed)
    Q_PROPERTY(QString message READ message NOTIFY changed)
    Q_PROPERTY(QString command READ command NOTIFY changed)

public:
    // UpToDate: nothing to do, or nothing known. Failed: the restart failed, until another plasmashell
    // starts, the plugin loaded works with the daemon, or a restart would no longer help.
    enum class State { UpToDate, OutOfDate, Restarting, Failed };
    Q_ENUM(State)

    static constexpr const char* kPlasmaUnit = "plasma-plasmashell.service";
    // The unit may take 40 s to stop and 40 s to start before systemd gives up on it.
    static constexpr int kRestartMs = 90000;

    PlasmaUpdate(QDBusConnection bus, DaemonClient& daemon, int restartMs = kRestartMs, QObject* parent = nullptr);

    State state() const { return m_state; }
    // While Failed: why, as a sentence, and what to run by hand instead.
    QString message() const { return m_message; }
    QString command() const { return m_command; }

public slots:
    void check();
    // Restarts plasmashell through systemd; nothing while one is under way.
    void restart();

signals:
    void changed();

private slots:
    void onJobRemoved(uint id, const QDBusObjectPath& job, const QString& unit, const QString& result);

private:
    void setState(State state, const QString& message = {}, const QString& command = {});
    void onShellStarted();
    // `done` gets the reply or error, unless the restart it belongs to has ended.
    void callSystemd(const QString& method, const QVariantList& arguments, std::function<void(const QDBusMessage&)> done);
    void requestRestart();
    void endRestart();
    void fail(const QString& message, const QString& command);

    QDBusConnection m_bus;
    DaemonClient& m_daemon;
    State m_state = State::UpToDate;
    QString m_message;
    QString m_command;
    // Counts checks and restarts: an answer to an earlier one is ignored.
    quint64 m_turn = 0;
    // The restart's job, empty until systemd has named it, and the jobs that ended before it did.
    QString m_job;
    QHash<QString, QString> m_endedJobs;
    QTimer* m_deadline = nullptr;
};

} // namespace wallpaperx
