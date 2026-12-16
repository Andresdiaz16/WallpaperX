// SPDX-License-Identifier: GPL-3.0-or-later

// app/kde/plasma_update.cpp with the real DaemonClient, against stand-ins for the daemon, for
// plasmashell and for systemd's user manager, each on a connection of its own on the private bus, which can
// start nothing. No plasmashell and no systemd is reached. Goals P4.419 to P4.421 and P4.457.

#include "daemon_client.h"
#include "fake_kscreen.h"
#include "fake_wallpaperx.h"
#include "plasma_update.h"
#include "wpx_fixtures.h"

#include <QCoreApplication>
#include <QDir>
#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusObjectPath>
#include <QDBusServer>
#include <QSet>
#include <QTemporaryDir>
#include <QTimer>

#include <functional>
#include <memory>
#include <optional>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::notVerified;

namespace {

constexpr int kWaitMs = 5000;
const QString kShell = QStringLiteral("org.kde.plasmashell");
const QString kSystemd = QStringLiteral("org.freedesktop.systemd1");
const QString kPlasmaUnitPath = QStringLiteral("/org/freedesktop/systemd1/unit/plasma_2dplasmashell_2eservice");
// What a person is told to run, written out as the window must show it.
const QString kSystemctl = QStringLiteral("systemctl --user restart plasma-plasmashell.service");
const QString kByHand = QStringLiteral("kquitapp6 plasmashell; kstart plasmashell");

using Error = QPair<QString, QString>;

// systemd's user manager as far as a restart of Plasma goes. Like the real one it counts one subscription a
// client, refuses a second, and sends its job signals.
class StandInSystemd : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.systemd1.Manager")
public:
    StandInSystemd() : m_bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("standin-systemd"))) {}
    ~StandInSystemd() override {
        m_bus.unregisterService(kSystemd);
        QDBusConnection::disconnectFromBus(QStringLiteral("standin-systemd"));
    }
    bool own() {
        return m_bus.registerObject(QStringLiteral("/org/freedesktop/systemd1"), this,
                                    QDBusConnection::ExportAllSlots | QDBusConnection::ExportAllSignals) &&
               m_bus.registerService(kSystemd);
    }

    QStringList calls;
    QString unitPath = kPlasmaUnitPath;
    Error unitError, subscribeError, restartError;
    // The job's end: none when empty. Before it, `onRestart` runs, as the unit's processes change.
    QString jobResult = QStringLiteral("done");
    bool signalBeforeReply = false;
    std::function<void()> onRestart;
    int subscribedAgain = 0;
    int restarts() const { return int(calls.filter(QStringLiteral("RestartUnit")).size()); }

public slots:
    QDBusObjectPath GetUnitByPID(uint pid) {
        calls << QStringLiteral("GetUnitByPID ") + (pid == uint(::getpid()) ? QStringLiteral("plasmashell") : QString::number(pid));
        refuse(unitError);
        return QDBusObjectPath(unitPath);
    }
    void ResetFailedUnit(const QString& name) {
        calls << QStringLiteral("ResetFailedUnit ") + name;
        refuse({QStringLiteral("org.freedesktop.systemd1.NoSuchUnit"), QStringLiteral("not loaded")});
    }
    void Subscribe() {
        calls << QStringLiteral("Subscribe");
        if (!subscribeError.first.isEmpty()) {
            refuse(subscribeError);
        } else if (m_subscribers.contains(message().service())) {
            ++subscribedAgain;
            refuse({QStringLiteral("org.freedesktop.systemd1.AlreadySubscribed"), QStringLiteral("Client is already subscribed.")});
        } else {
            m_subscribers.insert(message().service());
        }
    }
    QDBusObjectPath RestartUnit(const QString& name, const QString& mode) {
        calls << QStringLiteral("RestartUnit %1 %2").arg(name, mode);
        const QDBusObjectPath job(QStringLiteral("/org/freedesktop/systemd1/job/%1").arg(++m_jobs));
        if (!restartError.first.isEmpty()) {
            refuse(restartError);
            return job;
        }
        const auto end = [this, job, name, id = m_jobs] {
            if (onRestart) onRestart();
            // Another unit's job and another job of this unit end first; neither is this restart.
            emit JobRemoved(900, QDBusObjectPath(QStringLiteral("/org/freedesktop/systemd1/job/900")), name, QStringLiteral("failed"));
            emit JobRemoved(id, job, QStringLiteral("other.service"), QStringLiteral("failed"));
            if (!jobResult.isEmpty()) emit JobRemoved(id, job, name, jobResult);
        };
        if (signalBeforeReply) {
            end();
        } else {
            QTimer::singleShot(0, this, end);
        }
        return job;
    }

signals:
    void JobRemoved(uint id, const QDBusObjectPath& job, const QString& unit, const QString& result);

private:
    void refuse(const Error& error) {
        if (!error.first.isEmpty()) sendErrorReply(error.first, error.second);
    }
    QDBusConnection m_bus;
    QSet<QString> m_subscribers;
    uint m_jobs = 0;
};

// A bus of this test's own, answering with an error the private one cannot be made to give: whatever one client calls
// on it arrives here, the bus itself and systemd included.
class FailingBus : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.DBus")
public:
    explicit FailingBus(StandInSystemd& systemd) {
        connect(&m_server, &QDBusServer::newConnection, this, [this, &systemd](QDBusConnection client) {
            served = client.registerObject(QStringLiteral("/org/freedesktop/DBus"), this, QDBusConnection::ExportAllSlots) &&
                     client.registerObject(QStringLiteral("/org/freedesktop/systemd1"), &systemd,
                                           QDBusConnection::ExportAllSlots | QDBusConnection::ExportAllSignals);
            m_client.emplace(client);
        });
    }
    QDBusConnection open() { return QDBusConnection::connectToPeer(m_server.address(), QStringLiteral("failing-bus")); }
    bool served = false;
    int asked = 0;

public slots:
    uint GetConnectionUnixProcessID(const QString&) {
        ++asked;
        sendErrorReply(QDBusError::LimitsExceeded, QStringLiteral("stand-in bus refuses"));
        return 0;
    }

private:
    QDBusServer m_server{QStringLiteral("unix:tmpdir=") + QDir::tempPath()};
    std::optional<QDBusConnection> m_client;
};

// Holds plasmashell's bus name, as this process, while it lives.
class StandInShell {
public:
    StandInShell() : m_bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("standin-shell"))) { start(); }
    ~StandInShell() {
        stop();
        QDBusConnection::disconnectFromBus(QStringLiteral("standin-shell"));
    }
    void start() {
        if (!m_bus.registerService(kShell)) testing::harnessFailure("the stand-in plasmashell could not take its name");
    }
    void stop() { m_bus.unregisterService(kShell); }

private:
    QDBusConnection m_bus;
};

// One app with its three counterparts, each of which a case can change first.
struct Scene {
    FakeDaemon daemonFake{QStringLiteral("io.wallpaperx.test.Daemon.update"), nullptr};
    StandInSystemd systemd;
    StandInShell shell;
    DaemonClient daemon;
    PlasmaUpdate update;
    bool up;

    explicit Scene(int restartMs = 10000, const QDBusConnection& bus = QDBusConnection::sessionBus())
        : daemon(QDBusConnection::sessionBus(), daemonFake.service(), DaemonTimeouts{2000})
        , update(bus, daemon, restartMs)
        , up(daemonFake.start().isEmpty() && systemd.own()) {
        if (!up) testing::harnessFailure("the stand-in daemon or systemd could not take its name");
        // The owner changes that came with the stand-ins are behind the app before a case starts.
        static_cast<void>(settled());
        daemonFake.calls.clear();
    }

    int asked() const { return int(daemonFake.named(QStringLiteral("GetPlasmaPlugin")).size()); }
    // Everything on its way between the app and the stand-ins has arrived: a question that goes the same way
    // as the app's, after them, has been answered.
    bool settled() {
        bool answered = false;
        daemon.readPlasmaPlugin(&update, [&answered](const std::expected<QString, QString>&) { answered = true; });
        const bool in = waitFor([&] { return answered; }, kWaitMs);
        if (!daemonFake.calls.isEmpty()) daemonFake.calls.removeLast();
        return in;
    }
    PlasmaUpdate::State after(const QString& answer) {
        daemonFake.plasmaPlugin = answer;
        update.check();
        static_cast<void>(settled());
        return update.state();
    }
    // Runs a restart to its end; false if it did not end.
    bool restarted() {
        update.restart();
        return waitFor([&] { return update.state() != PlasmaUpdate::State::Restarting; }, kWaitMs) && settled();
    }
    QString said() const { return QStringLiteral("state %1, \"%2\", \"%3\"").arg(int(update.state())).arg(update.message(), update.command()); }
};

using State = PlasmaUpdate::State;

void follows() {
    // GOAL: P4.419 -- the app has an update to finish while the daemon says "outdated", and no longer once it says
    //       "current" or "none"; "unknown", and a daemon too old to answer, start no message.
    // CONTROL: control_batch.sh 2026-12-14, reverted: the "none" branch dropped from PlasmaUpdate::check()
    //       (app/kde/plasma_update.cpp) -> "outdated, current, outdated, none gave the states 1 0 1 1".
    {
        Scene s;
        const State states[] = {s.after(QStringLiteral("outdated")), s.after(QStringLiteral("current")),
                                s.after(QStringLiteral("outdated")), s.after(QStringLiteral("none"))};
        expect(states[0] == State::OutOfDate && states[1] == State::UpToDate && states[2] == State::OutOfDate && states[3] == State::UpToDate,
               QStringLiteral("P4.419: outdated, current, outdated, none gave the states %1 %2 %3 %4")
                   .arg(int(states[0])).arg(int(states[1])).arg(int(states[2])).arg(int(states[3])));
    }
    // CONTROL: control_batch.sh 2026-12-14, reverted: every answer but "none" and "current" taken for outdated
    //       (app/kde/plasma_update.cpp) -> ""unknown" gave the state 1".
    Scene s;
    const State unknown = s.after(QStringLiteral("unknown"));
    s.daemonFake.refuse.insert(QStringLiteral("GetPlasmaPlugin"),
                               {QStringLiteral("org.freedesktop.DBus.Error.UnknownMethod"), QStringLiteral("Unknown method")});
    const State older = s.after(QStringLiteral("outdated"));
    expect(unknown == State::UpToDate && older == State::UpToDate && s.asked() == 2,
           QStringLiteral("P4.419: \"unknown\" gave the state %1, an older daemon %2, of %3 questions").arg(int(unknown)).arg(int(older)).arg(s.asked()));
}

void messageGoes() {
    // GOAL: P4.457 -- a message already shown stays while the daemon says "unknown" or does not answer, and goes at
    //       "mismatched", when a restart would no longer help; so does the one of a restart that failed.
    // WHY-THIS-SHAPE: started from "outdated": from no message, as above, an answer that takes it away looks the same as
    //       one that leaves it.
    // CONTROL: control_batch.sh 2026-12-15, each alone, reverted (bytes restored, green again), PlasmaUpdate::check()
    //       (app/kde/plasma_update.cpp): "mismatched" no longer taking the message away -> "... gave the states 1 1 1 1" and
    //       "after a failed restart (1), mismatched gave the state 3"; "unknown" taking it away -> "... the states 1 0 0 0".
    {
        Scene shown;
        const State asks = shown.after(QStringLiteral("outdated"));
        const State cannotTell = shown.after(QStringLiteral("unknown"));
        shown.daemonFake.refuse.insert(QStringLiteral("GetPlasmaPlugin"),
                                       {QStringLiteral("org.freedesktop.DBus.Error.NoReply"), QStringLiteral("no reply")});
        const State noAnswer = shown.after(QStringLiteral("outdated"));
        shown.daemonFake.refuse.clear();
        const State noHelp = shown.after(QStringLiteral("mismatched"));
        expect(asks == State::OutOfDate && cannotTell == State::OutOfDate && noAnswer == State::OutOfDate && noHelp == State::UpToDate,
               QStringLiteral("P4.457: outdated, unknown, no answer, mismatched gave the states %1 %2 %3 %4")
                   .arg(int(asks)).arg(int(cannotTell)).arg(int(noAnswer)).arg(int(noHelp)));
    }
    Scene failed;
    failed.systemd.jobResult = QStringLiteral("failed");
    static_cast<void>(failed.after(QStringLiteral("outdated")));
    const bool ended = failed.restarted() && failed.update.state() == State::Failed;
    const State after = failed.after(QStringLiteral("mismatched"));
    expect(ended && after == State::UpToDate,
           QStringLiteral("P4.457: after a failed restart (%1), mismatched gave the state %2").arg(ended).arg(int(after)));
}

void asksAgain() {
    // GOAL: P4.419 -- the app asks again when plasmashell goes, when one comes and when a daemon comes, and nothing
    //       restarts plasmashell meanwhile, though the plugin is outdated all along.
    // WHY-THIS-SHAPE: each event alone, with the questions counted before and after; a state that follows would not
    //       do, as the other events' questions would bring it up to date too.
    // CONTROL: control_batch.sh 2026-12-14, each alone, reverted (bytes restored, green again), app/kde/plasma_update.cpp: each of the
    //       three questions dropped -> "the app did not ask again when plasmashell went", "... plasmashell came", "... the daemon
    //       came".
    Scene s;
    const State before = s.after(QStringLiteral("outdated"));
    const auto asksAfter = [&](const char* what, const std::function<void()>& event) {
        const int had = s.asked();
        event();
        expect(waitFor([&] { return s.asked() > had; }, kWaitMs),
               QStringLiteral("P4.419: the app did not ask again when %1").arg(QLatin1String(what)));
    };
    asksAfter("plasmashell went", [&] { s.shell.stop(); });
    asksAfter("plasmashell came", [&] { s.shell.start(); });
    s.daemonFake.stop();
    asksAfter("the daemon came", [&] { static_cast<void>(s.daemonFake.start()); });
    const bool settled = s.settled();
    // CONTROL: control_batch.sh 2026-12-14, reverted: an outdated answer calling restart() (app/kde/plasma_update.cpp) ->
    //       "without a click (...) systemd was asked: GetUnitByPID plasmashell; ...".
    expect(settled && before == State::OutOfDate && s.update.state() == State::OutOfDate && s.systemd.calls.isEmpty(),
           QStringLiteral("P4.419: without a click (state %1, then %2) systemd was asked: %3")
               .arg(int(before)).arg(int(s.update.state())).arg(s.systemd.calls.join(u"; ")));
}

// A restart systemd carries out: a new plasmashell comes, with the installed plugin.
void restartWorks(Scene& s) {
    s.systemd.onRestart = [&s] {
        s.shell.stop();
        s.shell.start();
        s.daemonFake.plasmaPlugin = QStringLiteral("current");
    };
}

void restarts() {
    const QStringList expected{QStringLiteral("GetUnitByPID plasmashell"), QStringLiteral("ResetFailedUnit plasma-plasmashell.service"),
                               QStringLiteral("Subscribe"), QStringLiteral("RestartUnit plasma-plasmashell.service replace")};
    {
        // GOAL: P4.420 -- one click, and others while it runs, ask systemd once to restart plasmashell's unit; the
        //       message goes when the new plasmashell runs, and not before.
        // WHY-THIS-SHAPE: the second click comes when systemd has the restart and has not ended it. Right after the first
        //       is too early: the first's answers are then dropped, and systemd is asked once with or without the guard.
        //       Other jobs end first here, failed, and must not count as this one's end.
        // CONTROL: control_batch.sh 2026-12-14, each alone, reverted (bytes restored, green again), app/kde/plasma_update.cpp:
        //       restart() without its guard -> "two clicks ...; systemd was asked:" the same four calls twice;
        //       onJobRemoved() taking any job of the unit -> "two clicks ... in state 3".
        Scene s;
        restartWorks(s);
        State during = State::Failed;
        s.systemd.onRestart = [&s, &during, works = s.systemd.onRestart] {
            during = s.update.state();
            if (s.systemd.restarts() == 1) s.update.restart();
            works();
        };
        const State before = s.after(QStringLiteral("outdated"));
        const bool ended = s.restarted();
        expect(ended && before == State::OutOfDate && during == State::Restarting && s.update.state() == State::UpToDate && s.systemd.calls == expected,
               QStringLiteral("P4.420: two clicks (state %1, then %2) ended %3 in %4; systemd was asked: %5")
                   .arg(int(before)).arg(int(during)).arg(ended).arg(s.said(), s.systemd.calls.join(u"; ")));
    }
    {
        // GOAL: P4.420 -- a job that ends before systemd has named it is this restart's all the same.
        // CONTROL: control_batch.sh 2026-12-14, reverted: m_endedJobs not looked up (app/kde/plasma_update.cpp) -> "a job ended
        //       before its name came: ended 1 in state 3".
        Scene s(2000);
        restartWorks(s);
        s.systemd.signalBeforeReply = true;
        static_cast<void>(s.after(QStringLiteral("outdated")));
        const bool ended = s.restarted();
        expect(ended && s.update.state() == State::UpToDate, QStringLiteral("P4.420: a job ended before its name came: ended %1 in %2").arg(ended).arg(s.said()));
    }
    {
        // GOAL: P4.420, P4.421 -- a restart that failed can be tried again on the same connection, which systemd has
        //       subscribed already.
        // CONTROL: control_batch.sh 2026-12-14, reverted: isSubscribed() without AlreadySubscribed (app/kde/dbus_reply.h) -> ""Try
        //       again", refused a second subscription 1 times, ended in state 3".
        // COVERAGE-ASSERT: the stand-in must have refused the second Subscribe.
        Scene s;
        s.systemd.jobResult = QStringLiteral("failed");
        static_cast<void>(s.after(QStringLiteral("outdated")));
        const bool first = s.restarted() && s.update.state() == State::Failed;
        s.systemd.jobResult = QStringLiteral("done");
        restartWorks(s);
        const bool second = s.restarted();
        expect(first && second && s.update.state() == State::UpToDate && s.systemd.subscribedAgain == 1,
               QStringLiteral("P4.420: after a failed restart (%1) \"Try again\", refused a second subscription %2 times, ended in %3")
                   .arg(first).arg(s.systemd.subscribedAgain).arg(s.said()));
    }
}

void failures() {
    // GOAL: P4.420 -- a restart that cannot work is not asked for, and one that fails says why; each gives the command
    //       to run by hand.
    // WHY-THIS-SHAPE: one row for each way to fail, graded on the sentence, the command and the number of
    //       restarts asked for together: a right sentence after a restart that should not have been sent is wrong.
    // CONTROL: control_batch.sh 2026-12-14, each alone, reverted (bytes restored, green again), app/kde/plasma_update.cpp: each
    //       refusal of requestRestart() and restart() ignored in turn -> its row's line, with the next step's sentence or with
    //       1 restart asked for (NoUnitForPID, another unit, another error, Subscribe), or "ended 0" (RestartUnit); a job
    //       that ended otherwise taken for done -> "a failed job: ended 1 in state 1"; the deadline not started -> "a job
    //       that does not end: ended 0".
    // COVERAGE-ASSERT: the number of rows run is asserted.
    struct Row {
        const char* what;
        const char* says;
        QString command;
        int restarts;
        std::function<void(StandInSystemd&)> arrange;
        int restartMs = 10000;
    };
    const Error denied{QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"), QStringLiteral("stand-in refuses")};
    const Row rows[] = {
        {"plasmashell in no unit", "Plasma was not started by systemd in this session", kByHand, 0,
         [](StandInSystemd& d) { d.unitError = {QStringLiteral("org.freedesktop.systemd1.NoUnitForPID"), QStringLiteral("no unit")}; }},
        {"plasmashell in another unit", "Plasma was not started by systemd in this session", kByHand, 0,
         [](StandInSystemd& d) { d.unitPath = QStringLiteral("/org/freedesktop/systemd1/unit/app_2dplasmashell_2escope"); }},
        {"another error to whose unit it is", "systemd did not say which service runs Plasma", kSystemctl, 0,
         [&](StandInSystemd& d) { d.unitError = denied; }},
        {"no report on jobs", "systemd would not report on its jobs", kSystemctl, 0, [&](StandInSystemd& d) { d.subscribeError = denied; }},
        {"a refused restart", "systemd could not restart Plasma: stand-in refuses", kSystemctl, 1, [&](StandInSystemd& d) { d.restartError = denied; }},
        {"a failed job", "systemd could not restart Plasma (failed).", kSystemctl, 1,
         [](StandInSystemd& d) { d.jobResult = QStringLiteral("failed"); }},
        {"a job that does not end", "Plasma did not restart within 1 seconds.", kSystemctl, 1, [](StandInSystemd& d) { d.jobResult.clear(); }, 1000},
    };
    int run = 0;
    for (const Row& row : rows) {
        Scene s(row.restartMs);
        row.arrange(s.systemd);
        static_cast<void>(s.after(QStringLiteral("outdated")));
        const bool ended = s.restarted();
        expect(ended && s.update.state() == State::Failed && s.update.message().startsWith(QLatin1String(row.says)) &&
                   s.update.command() == row.command && s.systemd.restarts() == row.restarts,
               QStringLiteral("P4.420: %1: ended %2 in %3, with %4 restarts asked for")
                   .arg(QLatin1String(row.what)).arg(ended).arg(s.said()).arg(s.systemd.restarts()));
        ++run;
    }
    expect(run == 7, QStringLiteral("P4.420: %1 of 7 ways to fail were run").arg(run));
    expect(PlasmaUpdate::kRestartMs == 90000, QStringLiteral("P4.420: a restart has %1 ms, not 90 s").arg(PlasmaUpdate::kRestartMs));

    {
        // GOAL: P4.420 -- an error of the bus other than "nobody has that name" is not taken for "no plasmashell runs".
        // WHY-THIS-SHAPE: the private bus cannot be made to give this error, so the app talks to a bus of this test's
        //       own, on which systemd would carry the restart out.
        // CONTROL: control_batch.sh 2026-12-14, reverted: any error taken for "no plasmashell" (app/kde/plasma_update.cpp) ->
        //       "the bus gave an error: ... systemd was asked: ResetFailedUnit ...".
        StandInSystemd systemd;
        FailingBus bus(systemd);
        const QDBusConnection connection = bus.open();
        if (!waitFor([&] { return bus.served; }, kWaitMs)) {
            notVerified("P4.420 (an error of the bus)", "the test's own bus could not be opened");
            return;
        }
        Scene s(10000, connection);
        const bool ended = s.restarted();
        expect(ended && s.update.state() == State::Failed && s.update.message().startsWith(u"The session bus did not say which process runs Plasma") &&
                   s.update.command() == kSystemctl && bus.asked == 1 && systemd.calls.isEmpty(),
               QStringLiteral("P4.420: the bus gave an error: ended %1 in %2; systemd was asked: %3").arg(ended).arg(s.said(), systemd.calls.join(u"; ")));
        QDBusConnection::disconnectFromPeer(QStringLiteral("failing-bus"));
    }
    {
        // GOAL: P4.420 -- the failure stays while the old plugin is loaded, and goes when another plasmashell starts.
        // CONTROL: control_batch.sh 2026-12-14, each alone, reverted: check()'s Failed branch dropped (app/kde/plasma_update.cpp) -> "the failure
        //       asked about again is state 1"; onShellStarted() not resetting the state -> "... with a new plasmashell state 3".
        Scene s;
        s.systemd.jobResult = QStringLiteral("failed");
        static_cast<void>(s.after(QStringLiteral("outdated")));
        const bool ended = s.restarted();
        const State still = s.after(QStringLiteral("outdated"));
        s.daemonFake.plasmaPlugin = QStringLiteral("unknown");
        s.shell.stop();
        s.shell.start();
        const bool gone = waitFor([&] { return s.update.state() == State::UpToDate; }, kWaitMs);
        expect(ended && still == State::Failed && gone,
               QStringLiteral("P4.420: the failure asked about again is state %1; with a new plasmashell %2").arg(int(still)).arg(s.said()));
    }
}

} // namespace

int main(int argc, char* argv[]) {
    wallpaperx::testing::g_testName = "plasma_update";
    if (const auto refused = refuseUnlessUnderDbusRunSession()) return *refused;
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        notVerified("P4.419, P4.420", "no temporary folder could be made");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    isolateXdg(scratch.path());
    QCoreApplication app(argc, argv);
    if (const auto refused = refuseUnlessPrivateBus()) return *refused;
    runPhase("follows", follows);
    runPhase("message_goes", messageGoes);
    runPhase("asks_again", asksAgain);
    runPhase("restarts", restarts);
    runPhase("failures", failures);
    const bool failed = wallpaperx::testing::reportCheckFailures();
    const bool faulted = wallpaperx::testing::reportHarnessFaults("in this test file or its stand-ins, not in the app");
    if (failed || faulted) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}

#include "plasma_update_test.moc"
