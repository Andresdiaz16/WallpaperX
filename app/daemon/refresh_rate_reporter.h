// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QHash>
#include <QObject>
#include <QString>

#include <optional>

namespace wallpaperx {

class DaemonClient;
class KScreenClient;

// Gives the daemon the refresh rate KScreen reports for each screen it has a name for, so it can play no
// faster than a screen shows. The daemon does not save them. Where KScreen gives none, nothing is sent and
// the daemon keeps the rate it holds, which the Plasma plugin may have given it.
//
// What is sent is derived each time from the two answers, compared screen by screen, whenever either
// changes; that covers the app's start, a daemon that starts again knowing none, and a mode or
// screen KScreen reports changed, with no list of reports owed to go stale. While KScreen is not
// Ready nothing is sent, so the daemon keeps what it was told, and outside KDE nothing is ever sent.
// A rate that failed is not sent again until KScreen reports another, the screen has been off or mirrored
// and is back, or another daemon starts; any of these while its call was still out counts too.
// Both clients must outlive this.
class RefreshRateReporter : public QObject {
    Q_OBJECT

public:
    RefreshRateReporter(KScreenClient& kscreen, DaemonClient& daemon, QObject* parent = nullptr);

private:
    // The last call for a connector: on its way, or failed. One at a time per connector.
    struct Report {
        enum class Outcome { Sending, Failed };
        Outcome outcome;
        // The rate sent; nothing once the screen was seen without it, as a failure then does not hold.
        std::optional<double> rate;
        // The daemon it went to, counted by m_daemonStarts.
        quint64 daemon;
    };

    void sync();
    // What KScreen says `connector` refreshes at; nothing when it does not list it showing anything.
    std::optional<double> known(const QString& connector) const;

    KScreenClient& m_kscreen;
    DaemonClient& m_daemon;
    QHash<QString, Report> m_reports;
    quint64 m_daemonStarts = 0;
};

} // namespace wallpaperx
