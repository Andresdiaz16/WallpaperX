// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QObject>
#include <QString>

#include <utility>

namespace wallpaperx {

// A message from off-process lands in a label; this keeps one from filling the window.
constexpr qsizetype kMaxMessageLength = 300;
// More than every part of a scene's "partly supported" sentence at once, three fonts named.
constexpr qsizetype kMaxSceneSentenceLength = 1200;

inline QString clamped(QString message, qsizetype most = kMaxMessageLength)
{
    message = message.trimmed();
    return message.size() > most ? message.left(most) + QStringLiteral("…") : message;
}

// Nobody owns the service's name. NameHasNoOwner has no QDBusError enumerator.
inline bool isUnreachable(const QDBusError& error)
{
    return error.type() == QDBusError::ServiceUnknown || error.name() == u"org.freedesktop.DBus.Error.NameHasNoOwner";
}

inline bool isNoAnswer(const QDBusError& error)
{
    return error.type() == QDBusError::NoReply || error.type() == QDBusError::Timeout
           || error.type() == QDBusError::TimedOut;
}

// Whether systemd sends this connection its job signals, by its reply to Subscribe. It counts one
// subscription per connection, which every part of the app shares, and refuses a second.
inline bool isSubscribed(const QDBusMessage& reply)
{
    return reply.type() == QDBusMessage::ReplyMessage || reply.errorName() == u"org.freedesktop.systemd1.AlreadySubscribed";
}

// Calls `onReply(const QDBusMessage&)` with the reply or error to `pending`, only while `context`
// lives. The watcher is the context's child, so a context destroyed first takes the call's
// tracking with it and nothing is left to answer it. `context` must not be null.
template <typename OnReply>
void whenAnswered(QObject* context, QDBusPendingCall pending, OnReply onReply)
{
    Q_ASSERT(context != nullptr);
    auto* watcher = new QDBusPendingCallWatcher(std::move(pending), context);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, context,
                     [onReply = std::move(onReply)](QDBusPendingCallWatcher* done) {
                         done->deleteLater();
                         onReply(done->reply());
                     });
}

} // namespace wallpaperx
