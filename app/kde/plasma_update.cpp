// SPDX-License-Identifier: GPL-3.0-or-later

#include "plasma_update.h"

#include "daemon_client.h"
#include "dbus_reply.h"
#include "plasma_activation.h"

#include <QDBusError>
#include <QDBusMessage>
#include <QDBusServiceWatcher>
#include <QTimer>

#include <expected>
#include <utility>

namespace wallpaperx {

namespace {

constexpr const char* kSystemd = "org.freedesktop.systemd1";
constexpr const char* kManagerPath = "/org/freedesktop/systemd1";
constexpr const char* kManager = "org.freedesktop.systemd1.Manager";
// kPlasmaUnit's object, as systemd escapes a unit's name.
constexpr const char* kPlasmaUnitPath = "/org/freedesktop/systemd1/unit/plasma_2dplasmashell_2eservice";
constexpr int kCallMs = 25000;

QString systemdCommand()
{
    return QStringLiteral("systemctl --user restart %1").arg(QLatin1StringView(PlasmaUpdate::kPlasmaUnit));
}

// For a Plasma session systemd does not run.
QString shellCommand()
{
    return QStringLiteral("kquitapp6 plasmashell; kstart plasmashell");
}

} // namespace

PlasmaUpdate::PlasmaUpdate(QDBusConnection bus, DaemonClient& daemon, int restartMs, QObject* parent)
    : QObject(parent)
    , m_bus(std::move(bus))
    , m_daemon(daemon)
    , m_deadline(new QTimer(this))
{
    m_deadline->setSingleShot(true);
    m_deadline->setInterval(restartMs);
    connect(m_deadline, &QTimer::timeout, this, [this] {
        fail(QStringLiteral("Plasma did not restart within %1 seconds.").arg(m_deadline->interval() / 1000), systemdCommand());
    });
    connect(&daemon, &DaemonClient::serviceStarted, this, &PlasmaUpdate::check);
    auto* watcher = new QDBusServiceWatcher(QString::fromLatin1(kPlasmaShellService), m_bus,
                                            QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(watcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString&, const QString&, const QString& newOwner) {
                if (newOwner.isEmpty()) {
                    check();
                } else if (m_state != State::Restarting) {
                    onShellStarted();
                }
            });
}

void PlasmaUpdate::setState(State state, const QString& message, const QString& command)
{
    if (m_state == state && m_message == message && m_command == command) {
        return;
    }
    m_state = state;
    m_message = message;
    m_command = command;
    emit changed();
}

// What was said of the plasmashell before holds for this one no more, whether or not the daemon answers.
void PlasmaUpdate::onShellStarted()
{
    setState(State::UpToDate);
    check();
}

void PlasmaUpdate::check()
{
    if (m_state == State::Restarting) {
        return;
    }
    m_daemon.readPlasmaPlugin(this, [this, turn = ++m_turn](std::expected<QString, QString> loaded) {
        if (turn != m_turn || !loaded) {
            return;
        }
        // "unknown", like no answer, leaves what was said before: the daemon could not find out.
        if (*loaded == u"current" || *loaded == u"mismatched") {
            setState(State::UpToDate);
        } else if (m_state == State::Failed) {
            // A restart that left no plasmashell running has "none" loaded, and still failed.
            return;
        } else if (*loaded == u"outdated") {
            setState(State::OutOfDate);
        } else if (*loaded == u"none") {
            setState(State::UpToDate);
        }
    });
}

void PlasmaUpdate::callSystemd(const QString& method, const QVariantList& arguments,
                               std::function<void(const QDBusMessage&)> done)
{
    QDBusMessage call = QDBusMessage::createMethodCall(QString::fromLatin1(kSystemd), QString::fromLatin1(kManagerPath),
                                                       QString::fromLatin1(kManager), method);
    call.setArguments(arguments);
    whenAnswered(this, m_bus.asyncCall(call, kCallMs), [this, turn = m_turn, done = std::move(done)](const QDBusMessage& reply) {
        if (turn == m_turn) {
            done(reply);
        }
    });
}

void PlasmaUpdate::restart()
{
    if (m_state == State::Restarting) {
        return;
    }
    ++m_turn;
    setState(State::Restarting);
    QDBusMessage ask = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
                                                      QStringLiteral("org.freedesktop.DBus"), QStringLiteral("GetConnectionUnixProcessID"));
    ask.setArguments({QString::fromLatin1(kPlasmaShellService)});
    whenAnswered(this, m_bus.asyncCall(ask, kCallMs), [this, turn = m_turn](const QDBusMessage& owner) {
        if (turn != m_turn) {
            return;
        }
        if (owner.type() == QDBusMessage::ErrorMessage) {
            // No plasmashell: one that ended since the message was shown. Starting it is what is left to do.
            if (isUnreachable(QDBusError(owner))) {
                requestRestart();
            } else {
                fail(QStringLiteral("The session bus did not say which process runs Plasma, so Plasma was not restarted: %1")
                         .arg(clamped(owner.errorMessage())), systemdCommand());
            }
            return;
        }
        // Restarting the unit while plasmashell runs outside it would start a second one, which gives way
        // to the first and changes nothing.
        callSystemd(QStringLiteral("GetUnitByPID"), {owner.arguments().value(0).toUInt()}, [this](const QDBusMessage& unit) {
            const bool inNoUnit = unit.errorName() == u"org.freedesktop.systemd1.NoUnitForPID";
            if (unit.type() == QDBusMessage::ErrorMessage && !inNoUnit) {
                fail(QStringLiteral("systemd did not say which service runs Plasma, so Plasma was not restarted: %1")
                         .arg(clamped(unit.errorMessage())), systemdCommand());
            } else if (inNoUnit || unit.arguments().value(0).value<QDBusObjectPath>().path() != QLatin1StringView(kPlasmaUnitPath)) {
                fail(QStringLiteral("Plasma was not started by systemd in this session, so WallpaperX cannot restart it."),
                     shellCommand());
            } else {
                requestRestart();
            }
        });
    });
}

void PlasmaUpdate::requestRestart()
{
    m_job.clear();
    m_endedJobs.clear();
    m_bus.connect(QString::fromLatin1(kSystemd), QString::fromLatin1(kManagerPath), QString::fromLatin1(kManager),
                  QStringLiteral("JobRemoved"), this, SLOT(onJobRemoved(uint, QDBusObjectPath, QString, QString)));
    m_deadline->start();
    const QString unit = QString::fromLatin1(kPlasmaUnit);
    // Without it a unit restarted three times in a minute is stopped and then refused its start. An
    // error here is no reason to stop.
    callSystemd(QStringLiteral("ResetFailedUnit"), {unit}, [this, unit](const QDBusMessage&) {
        // Job signals are sent only while some client has subscribed, and they alone end the restart.
        callSystemd(QStringLiteral("Subscribe"), {}, [this, unit](const QDBusMessage& subscribed) {
            if (!isSubscribed(subscribed)) {
                fail(QStringLiteral("systemd would not report on its jobs, so Plasma was not restarted: %1")
                         .arg(clamped(subscribed.errorMessage())), systemdCommand());
                return;
            }
            callSystemd(QStringLiteral("RestartUnit"), {unit, QStringLiteral("replace")}, [this](const QDBusMessage& reply) {
                if (reply.type() == QDBusMessage::ErrorMessage) {
                    fail(QStringLiteral("systemd could not restart Plasma: %1").arg(clamped(reply.errorMessage())), systemdCommand());
                    return;
                }
                m_job = reply.arguments().value(0).value<QDBusObjectPath>().path();
                if (const auto ended = m_endedJobs.constFind(m_job); ended != m_endedJobs.cend()) {
                    onJobRemoved(0, QDBusObjectPath(m_job), QString::fromLatin1(kPlasmaUnit), *ended);
                }
            });
        });
    });
}

// The unit is Type=dbus, so a start job is done once the new plasmashell holds its bus name.
void PlasmaUpdate::onJobRemoved(uint, const QDBusObjectPath& job, const QString& unit, const QString& result)
{
    if (m_state != State::Restarting || unit != QLatin1StringView(kPlasmaUnit)) {
        return;
    }
    if (m_job.isEmpty()) {
        m_endedJobs.insert(job.path(), result);
    } else if (job.path() != m_job) {
        return;
    } else if (result == u"done") {
        endRestart();
        onShellStarted();
    } else {
        fail(QStringLiteral("systemd could not restart Plasma (%1). `journalctl --user -u plasma-plasmashell` says why.").arg(result),
             systemdCommand());
    }
}

void PlasmaUpdate::endRestart()
{
    ++m_turn;
    m_deadline->stop();
    m_bus.disconnect(QString::fromLatin1(kSystemd), QString::fromLatin1(kManagerPath), QString::fromLatin1(kManager),
                     QStringLiteral("JobRemoved"), this, SLOT(onJobRemoved(uint, QDBusObjectPath, QString, QString)));
}

void PlasmaUpdate::fail(const QString& message, const QString& command)
{
    endRestart();
    qWarning("wallpaperx: Plasma was not restarted: %s", qUtf8Printable(message));
    setState(State::Failed, message, command);
}

} // namespace wallpaperx
