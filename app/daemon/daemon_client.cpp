// SPDX-License-Identifier: GPL-3.0-or-later

#include "daemon_client.h"

#include "dbus_reply.h"

#include <QDBusError>
#include <QDBusMessage>
#include <QDBusServiceWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>
#include <utility>

namespace wallpaperx {

namespace {

constexpr const char* kObjectPath = "/io/wallpaperx/Daemon";
constexpr const char* kInterface = "io.wallpaperx.Daemon";
// The daemon's answer to a change whose save has not come back in time: the change stands, and the
// same call again is the retry.
constexpr const char* kErrorSavePending = "io.wallpaperx.Daemon.Error.SavePending";
constexpr int kSaveAttempts = 5;
constexpr int kSaveRetryMs = 1000;

QString describe(const QDBusError& error, const QString& method)
{
    if (isUnreachable(error)) {
        return DaemonClient::notRunning();
    }
    if (isNoAnswer(error)) {
        return QStringLiteral("The WallpaperX service did not answer.");
    }
    switch (error.type()) {
    case QDBusError::Disconnected:
        return QStringLiteral("There is no session bus to reach the WallpaperX service on.");
    case QDBusError::UnknownMethod:
        return QStringLiteral("The WallpaperX service is older than this app: it does not know %1.").arg(method);
    case QDBusError::UnknownObject:
    case QDBusError::UnknownInterface:
        return QStringLiteral("Something other than the WallpaperX service holds its name on the bus.");
    case QDBusError::InvalidArgs:
        return QStringLiteral("The WallpaperX service refused it: %1").arg(clamped(readableFromDaemon(error.message())));
    default:
        return QStringLiteral("The WallpaperX service could not do it: %1").arg(clamped(readableFromDaemon(error.message())));
    }
}

std::optional<int> monitorIdOf(const QJsonValue& value)
{
    const double id = value.toDouble(-1);
    if (!value.isDouble() || id < 0 || id >= kMonitorIds || id != std::trunc(id)) {
        return std::nullopt;
    }
    return int(id);
}

std::optional<int> monitorIdOf(const QString& key)
{
    bool ok = false;
    const int id = key.toInt(&ok);
    return ok && id >= 0 && id < kMonitorIds && key == QString::number(id) ? std::optional<int>(id) : std::nullopt;
}

// A setting the daemon has just accepted proves it reports frame-rate settings.
FrameRates& written(std::optional<FrameRates>& rates)
{
    return rates ? *rates : rates.emplace();
}

// Nothing for a setting this app does not know, as a newer daemon may report.
std::optional<int> frameRateOf(const QJsonValue& value)
{
    if (value == QJsonValue(QLatin1StringView(kScreenFrameRateName))) {
        return kScreenFrameRate;
    }
    const int rate = value.toInt(0);
    return rate > 0 && isFrameRate(rate) ? std::optional<int>(rate) : std::nullopt;
}

// The action `setting` names into `into`: empty for one this app does not know, as a newer daemon may report, and
// nothing where there is no such setting, as from an older one. False for a setting that is no object.
template <NamedChoice Action>
bool readAction(const QJsonValue& setting, std::optional<QString>& into)
{
    if (setting.isUndefined()) {
        return true;
    }
    if (!setting.isObject()) {
        return false;
    }
    const QString action = setting.toObject().value(QStringLiteral("action")).toString();
    into = actionFrom<Action>(action.toStdString()) ? action : QString();
    return true;
}

template <NamedChoice Action>
QStringList actionNames()
{
    QStringList names;
    for (const ChoiceNames<Action>& row : tableOf(Action{})) {
        names.append(QString::fromLatin1(row.name));
    }
    return names;
}

std::expected<DaemonStatus, QString> statusOf(const QDBusMessage& reply)
{
    const QVariantList args = reply.arguments();
    if (args.size() != 1 || args.front().metaType().id() != QMetaType::QString) {
        return std::unexpected(QStringLiteral("The WallpaperX service answered GetStatus with something other than text."));
    }
    return parseDaemonStatus(args.front().toString().toUtf8());
}

} // namespace

QString readableFromDaemon(const QString& escaped)
{
    QString text;
    text.reserve(escaped.size());
    for (qsizetype i = 0; i < escaped.size(); ++i) {
        const QChar next = i + 1 < escaped.size() ? escaped.at(i + 1) : QChar();
        // Each escape read whole, so an escaped backslash before "x41" is not taken for "\x41".
        if (escaped.at(i) == u'\\' && (next == u'\\' || next == u'"')) {
            text.append(next);
            ++i;
        } else if (escaped.at(i) == u'\\' && (next == u'n' || next == u'r' || next == u't')) {
            text.append(u' ');
            ++i;
        } else {
            text.append(escaped.at(i));
        }
    }
    return text;
}

bool isPauseMode(const QString& mode)
{
    return std::ranges::any_of(kPauseModes, [&mode](const char* name) { return mode == QLatin1StringView(name); });
}

std::expected<DaemonStatus, QString> parseDaemonStatus(const QByteArray& json)
{
    const auto refuse = [](const char* what) {
        return std::unexpected(QStringLiteral("The WallpaperX service's status %1.").arg(QLatin1StringView(what)));
    };
    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) {
        return refuse("is not a JSON object");
    }
    const QJsonObject root = doc.object();
    DaemonStatus status;

    // Keyed by the bytes each screen was named with; `outputs` is an escaped display form.
    const QJsonValue outputs = root.value(QStringLiteral("outputs_literal"));
    if (!outputs.isObject()) {
        return refuse("has no screen names; the service is older than this app");
    }
    const QJsonObject names = outputs.toObject();
    for (auto it = names.begin(); it != names.end(); ++it) {
        const auto id = monitorIdOf(it.value());
        if (!id) {
            return refuse("names a screen with a monitor id out of range");
        }
        status.outputs.insert(it.key(), *id);
    }

    for (const char* field : {"wallpapers", "pause"}) {
        const QJsonValue value = root.value(QLatin1StringView(field));
        if (value.isUndefined()) {
            continue;
        }
        if (!value.isObject()) {
            return refuse("has a list of monitors that is not an object");
        }
        const QJsonObject monitors = value.toObject();
        for (auto it = monitors.begin(); it != monitors.end(); ++it) {
            const auto id = monitorIdOf(it.key());
            if (!id) {
                return refuse("lists a monitor id out of range");
            }
            status.occupied.insert(*id);
            if (std::string_view(field) == "wallpapers") {
                const QJsonObject wallpaper = it.value().toObject();
                const QJsonValue path = wallpaper.value(QStringLiteral("path_literal"));
                const QVariantMap properties = wallpaper.value(QStringLiteral("properties")).toObject().toVariantMap();
                const QJsonObject scene = wallpaper.value(QStringLiteral("scene")).toObject();
                const auto text = [](const QJsonObject& in, const char* key) {
                    return readableFromDaemon(in.value(QLatin1StringView(key)).toString());
                };
                status.wallpapers.insert(*id, DaemonStatus::Shown{wallpaper.value(QStringLiteral("type")).toString(),
                                                                  path.toString(), properties, text(wallpaper, "last_error"),
                                                                  text(scene, "partly_supported"),
                                                                  text(scene, "settings_not_applied"),
                                                                  text(scene, "pictures_not_compressed"),
                                                                  text(scene, "pictures_not_shown"),
                                                                  text(scene, "settings_left_out"),
                                                                  text(scene, "choices_forgotten"), !scene.isEmpty()});
                const QString decoding =
                    wallpaper.value(QStringLiteral("processor_decoding")).toObject().value(QStringLiteral("state")).toString();
                // Any other state, a later daemon's included, shows nothing.
                using Share = DaemonStatus::OnProcessor::Share;
                const std::optional<Share> share = decoding == u"parts" ? std::optional(Share::Parts)
                                                   : decoding == u"all" ? std::optional(Share::All)
                                                                        : std::nullopt;
                if (share && path.isString()) {
                    status.onProcessor.insert(*id, DaemonStatus::OnProcessor{path.toString(), *share});
                }
            }
            if (std::string_view(field) == "pause") {
                const QString mode = it.value().toObject().value(QStringLiteral("mode")).toString();
                status.pauseModes.insert(*id, isPauseMode(mode) ? std::optional<QString>(mode) : std::nullopt);
            }
        }
    }

    // A setting a newer daemon wrote is null, and applied as on, as is everything a daemon older than
    // sound settings reports.
    const QJsonValue sound = root.value(QStringLiteral("sound"));
    if (!sound.isUndefined()) {
        if (!sound.isObject()) {
            return refuse("has sound settings that are not an object");
        }
        const QJsonObject settings = sound.toObject();
        status.sound = settings.value(QStringLiteral("enabled")).toBool(true);
        const QJsonValue monitors = settings.value(QStringLiteral("monitors"));
        if (!monitors.isUndefined() && !monitors.isObject()) {
            return refuse("has a list of monitors that is not an object");
        }
        const QJsonObject screens = monitors.toObject();
        for (auto it = screens.begin(); it != screens.end(); ++it) {
            const auto id = monitorIdOf(it.key());
            if (!id) {
                return refuse("lists a monitor id out of range");
            }
            status.occupied.insert(*id);
            status.screenSound.insert(*id, it.value().toObject().value(QStringLiteral("enabled")).toBool(true));
        }
    }

    const QJsonValue frameRate = root.value(QStringLiteral("frame_rate"));
    if (!frameRate.isUndefined()) {
        if (!frameRate.isObject()) {
            return refuse("has frame-rate settings that are not an object");
        }
        const QJsonObject settings = frameRate.toObject();
        FrameRates& rates = status.frameRates.emplace();
        rates.rate = frameRateOf(settings.value(QStringLiteral("rate")));
        const QJsonValue monitors = settings.value(QStringLiteral("monitors"));
        if (!monitors.isUndefined() && !monitors.isObject()) {
            return refuse("has a list of monitors that is not an object");
        }
        const QJsonObject screens = monitors.toObject();
        for (auto it = screens.begin(); it != screens.end(); ++it) {
            const auto id = monitorIdOf(it.key());
            if (!id) {
                return refuse("lists a monitor id out of range");
            }
            status.occupied.insert(*id);
            const QJsonObject screen = it.value().toObject();
            if (!screen.value(QStringLiteral("follows_global")).toBool(true)) {
                rates.screenRates.insert(*id, frameRateOf(screen.value(QStringLiteral("rate"))));
            }
            if (const double refresh = screen.value(QStringLiteral("refresh_rate")).toDouble(0); refresh > 0) {
                rates.refreshRates.insert(*id, refresh);
            }
        }
    }

    if (!readAction<OtherAppAction>(root.value(QStringLiteral("other_app_fullscreen")), status.otherAppFullscreen)) {
        return refuse("has a fullscreen setting that is not an object");
    }
    if (!readAction<OtherAudioAction>(root.value(QStringLiteral("other_app_audio")), status.otherAppAudio)) {
        return refuse("has an other-audio setting that is not an object");
    }
    if (!readAction<DisplayAsleepAction>(root.value(QStringLiteral("display_asleep")), status.displayAsleep)) {
        return refuse("has a display-asleep setting that is not an object");
    }
    if (!readAction<BatteryAction>(root.value(QStringLiteral("on_battery")), status.onBattery)) {
        return refuse("has an on-battery setting that is not an object");
    }
    if (!readAction<PostProcessing>(root.value(QStringLiteral("post_processing")), status.postProcessing)) {
        return refuse("has a post-processing setting that is not an object");
    }
    if (!readAction<TextureResolution>(root.value(QStringLiteral("texture_resolution")), status.textureResolution)) {
        return refuse("has a texture-resolution setting that is not an object");
    }
    if (!readAction<PictureCompression>(root.value(QStringLiteral("picture_compression")), status.pictureCompression)) {
        return refuse("has a picture-compression setting that is not an object");
    }
    if (!readAction<MediaIntegration>(root.value(QStringLiteral("media_integration")), status.mediaIntegration)) {
        return refuse("has a media-integration setting that is not an object");
    }
    status.pictureSettings = root.value(QStringLiteral("picture_settings")).toBool();

    const QJsonObject persistence = root.value(QStringLiteral("persistence")).toObject();
    status.persistenceStatus = persistence.value(QStringLiteral("status")).toString();
    status.persistenceDetail = readableFromDaemon(persistence.value(QStringLiteral("detail")).toString());
    return status;
}

std::optional<int> freeMonitorId(const DaemonStatus& status)
{
    QSet<int> taken = status.occupied;
    for (const int id : status.outputs) {
        taken.insert(id);
    }
    for (int id = 0; id < kMonitorIds; ++id) {
        if (!taken.contains(id)) {
            return id;
        }
    }
    return std::nullopt;
}

DaemonClient::DaemonClient(QDBusConnection bus, QString service, DaemonTimeouts timeouts, QObject* parent)
    : QObject(parent)
    , m_bus(std::move(bus))
    , m_service(std::move(service))
    , m_timeouts(timeouts)
{
    auto* watcher = new QDBusServiceWatcher(m_service, m_bus, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(watcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString&, const QString&, const QString& newOwner) {
                // The next may be of another version.
                m_takesPictures.reset();
                if (newOwner.isEmpty()) {
                    ++m_generation;
                    settle(State::Unavailable, notRunning(), {});
                } else {
                    refresh();
                    emit serviceStarted();
                }
            });
    // How a save the daemon did not wait for is heard of: its reply comes before the write.
    m_bus.connect(m_service, QString::fromLatin1(kObjectPath), QString::fromLatin1(kInterface),
                  QStringLiteral("PersistenceChanged"), this, SLOT(refresh()));
    // How a wallpaper's scan, which ends after its SetWallpaper is answered, is heard of.
    m_bus.connect(m_service, QString::fromLatin1(kObjectPath), QString::fromLatin1(kInterface),
                  QStringLiteral("ProcessorDecodingChanged"), this, SLOT(refresh()));
    // How a change is heard of, this app's own included (sendCall), a scene's status once it is built,
    // and a render that failed after its SetWallpaper was answered.
    m_bus.connect(m_service, QString::fromLatin1(kObjectPath), QString::fromLatin1(kInterface),
                  QStringLiteral("ConfigChanged"), this, SLOT(refresh()));
}

QString DaemonClient::notRunning()
{
    return QStringLiteral("The WallpaperX service (wallpaperx-daemon) is not running.");
}

bool DaemonClient::isAway() const
{
    return m_state == State::Unavailable && m_unavailableReason == notRunning();
}

QVariantMap DaemonClient::pauseModes() const
{
    QVariantMap modes;
    for (auto it = m_status.outputs.cbegin(); it != m_status.outputs.cend(); ++it) {
        const auto mode = m_status.pauseModes.constFind(it.value());
        modes.insert(it.key(), mode == m_status.pauseModes.cend() ? QStringLiteral("play") : mode->value_or(QString()));
    }
    return modes;
}

QVariantMap DaemonClient::screenWallpapers() const
{
    QVariantMap shown;
    for (auto it = m_status.outputs.cbegin(); it != m_status.outputs.cend(); ++it) {
        if (const auto wallpaper = m_status.wallpapers.constFind(it.value()); wallpaper != m_status.wallpapers.cend()) {
            shown.insert(it.key(), QVariantMap{{QStringLiteral("type"), wallpaper->type}, {QStringLiteral("path"), wallpaper->path}});
        }
    }
    return shown;
}

QVariantMap DaemonClient::screenSound() const
{
    QVariantMap sound;
    for (auto it = m_status.outputs.cbegin(); it != m_status.outputs.cend(); ++it) {
        sound.insert(it.key(), m_status.screenSound.value(it.value(), true));
    }
    return sound;
}

int DaemonClient::frameRate() const
{
    return m_status.frameRates ? m_status.frameRates->rate.value_or(kUnknownFrameRate) : kDefaultFrameRate;
}

QVariantMap DaemonClient::screenFrameRates() const
{
    QVariantMap rates;
    for (auto it = m_status.outputs.cbegin(); it != m_status.outputs.cend(); ++it) {
        int rate = 0;
        if (m_status.frameRates) {
            if (const auto own = m_status.frameRates->screenRates.constFind(it.value());
                own != m_status.frameRates->screenRates.cend()) {
                rate = own->value_or(kUnknownFrameRate);
            }
        }
        rates.insert(it.key(), rate);
    }
    return rates;
}

QVariantList DaemonClient::frameRateChoices() const
{
    QVariantList choices;
    const auto add = [&choices](int rate) {
        choices.append(QVariantMap{{QStringLiteral("rate"), rate}, {QStringLiteral("heavier"), isHeavierFrameRate(rate)}});
    };
    for (const int rate : kFrameRates) {
        add(rate);
    }
    add(kScreenFrameRate);
    return choices;
}

QStringList DaemonClient::otherAppActions() const
{
    return actionNames<OtherAppAction>();
}

QStringList DaemonClient::otherAudioActions() const
{
    return actionNames<OtherAudioAction>();
}

QStringList DaemonClient::displayAsleepActions() const
{
    return actionNames<DisplayAsleepAction>();
}

QStringList DaemonClient::batteryActions() const
{
    return actionNames<BatteryAction>();
}

QStringList DaemonClient::postProcessingChoices() const
{
    return actionNames<PostProcessing>();
}

QStringList DaemonClient::textureResolutionChoices() const
{
    return actionNames<TextureResolution>();
}

QString DaemonClient::preset() const
{
    const Preset* preset = presetOf(frameRate(), actionFrom<PostProcessing>(postProcessing().toStdString()));
    return preset ? QString::fromLatin1(preset->name) : QString();
}

QStringList DaemonClient::presets() const
{
    QStringList names;
    for (const Preset& preset : kPresets) {
        names.append(QString::fromLatin1(preset.name));
    }
    return names;
}

QString DaemonClient::persistenceProblem() const
{
    if (m_status.persistenceStatus != u"fail") {
        return {};
    }
    return QStringLiteral("The WallpaperX service could not save its settings, so they may be lost when it restarts: %1")
        .arg(clamped(m_status.persistenceDetail));
}

QDBusMessage DaemonClient::method(const char* name) const
{
    return QDBusMessage::createMethodCall(m_service, QString::fromLatin1(kObjectPath), QString::fromLatin1(kInterface),
                                          QString::fromLatin1(name));
}

void DaemonClient::send(QObject* context, const QDBusMessage& message, int timeoutMs,
                        std::function<void(std::expected<QDBusMessage, QString>)> onReply, int attempt)
{
    whenAnswered(context, m_bus.asyncCall(message, timeoutMs),
                 [this, context, message, timeoutMs, attempt, onReply = std::move(onReply)](const QDBusMessage& reply) {
                     if (reply.type() != QDBusMessage::ErrorMessage) {
                         onReply(reply);
                         return;
                     }
                     const QDBusError error(reply);
                     if (error.name() == QLatin1StringView(kErrorSavePending) && attempt < kSaveAttempts) {
                         QTimer::singleShot(kSaveRetryMs, context, [this, context, message, timeoutMs, attempt, onReply] {
                             send(context, message, timeoutMs, onReply, attempt + 1);
                         });
                         return;
                     }
                     onReply(std::unexpected(describe(error, message.member())));
                 });
}

void DaemonClient::refresh()
{
    const quint64 generation = ++m_generation;
    if (m_state == State::Unavailable) {
        settle(State::Loading, {}, {});
    }
    send(this, method("GetStatus"), m_timeouts.callMs, [this, generation](std::expected<QDBusMessage, QString> reply) {
        if (generation != m_generation) {
            return;
        }
        settleRead(reply ? statusOf(*reply) : std::unexpected(std::move(reply.error())));
    });
}

void DaemonClient::bindMonitor(QObject* context, const QString& connector,
                               std::function<void(std::expected<int, QString>)> done)
{
    m_binds.push_back(Bind{context, connector, std::move(done)});
    if (m_binds.size() == 1) {
        bindNext();
    }
}

void DaemonClient::withTakesPictures(QObject* context, std::function<void(std::expected<bool, QString>)> done)
{
    if (m_takesPictures) {
        done(*m_takesPictures);
        return;
    }
    send(context, method("GetStatus"), m_timeouts.callMs, [this, done = std::move(done)](std::expected<QDBusMessage, QString> reply) {
        const auto status = reply ? statusOf(*reply) : std::unexpected(std::move(reply.error()));
        if (!status) {
            done(std::unexpected(status.error()));
            return;
        }
        learn(*status);
        done(status->pictureSettings);
    });
}

void DaemonClient::learn(const DaemonStatus& status)
{
    if (m_takesPictures != status.pictureSettings) {
        m_takesPictures = status.pictureSettings;
        emit statusChanged();
    }
}

void DaemonClient::bindNext()
{
    while (!m_binds.empty() && m_binds.front().context.isNull()) {
        m_binds.pop_front();
    }
    if (m_binds.empty()) {
        return;
    }
    // Read fresh, never from the last refresh: the id chosen must be free now.
    const QString connector = m_binds.front().connector;
    const quint64 generation = m_generation;
    send(this, method("GetStatus"), m_timeouts.callMs, [this, connector, generation](std::expected<QDBusMessage, QString> reply) {
        auto status = reply ? statusOf(*reply) : std::unexpected(std::move(reply.error()));
        // Shown, failure included, only when no refresh was sent after it; one sent before it
        // reads older state, so its reply is then discarded.
        if (generation == m_generation) {
            ++m_generation;
            settleRead(status);
        } else if (status) {
            learn(*status);
        }
        if (!status) {
            finishBind(std::unexpected(std::move(status.error())));
            return;
        }
        if (const auto known = status->outputs.constFind(connector); known != status->outputs.cend()) {
            finishBind(*known);
            return;
        }
        const auto id = freeMonitorId(*status);
        if (!id) {
            finishBind(std::unexpected(QStringLiteral("The WallpaperX service has no monitor left for %1: all %2 are in use.")
                                           .arg(connector)
                                           .arg(kMonitorIds)));
            return;
        }
        QDBusMessage bind = method("SetMonitorOutput");
        bind.setArguments({*id, connector});
        send(this, bind, m_timeouts.callMs, [this, id = *id, connector](std::expected<QDBusMessage, QString> reply) {
            if (!reply) {
                finishBind(std::unexpected(std::move(reply.error())));
                return;
            }
            if (m_state == State::Ready && !m_status.outputs.contains(connector)) {
                m_status.outputs.insert(connector, id);
                emit statusChanged();
            }
            finishBind(id);
        });
    });
}

void DaemonClient::finishBind(std::expected<int, QString> result)
{
    Bind finished = std::move(m_binds.front());
    m_binds.pop_front();
    // The next starts before this one's caller hears, so a bind that caller asks for joins the queue
    // instead of running beside it.
    if (!m_binds.empty()) {
        bindNext();
    }
    if (finished.context) {
        finished.done(std::move(result));
    }
}

void DaemonClient::setWallpaper(QObject* context, const QString& type, const QString& path, int monitorId,
                                const QVariantMap& properties, Done done)
{
    QDBusMessage message = method("SetWallpaperWithProperties");
    message.setArguments({type, path, monitorId, properties});
    sendCall(context, message, std::move(done));
}

void DaemonClient::setProperties(QObject* context, int monitorId, const QVariantMap& properties, Done done)
{
    QDBusMessage message = method("SetWallpaperProperties");
    message.setArguments({monitorId, properties});
    sendCall(context, message, std::move(done));
}

void DaemonClient::sendCall(QObject* context, const QDBusMessage& message, Done done)
{
    send(context, message, m_timeouts.callMs, [done = std::move(done)](std::expected<QDBusMessage, QString> reply) {
        done(reply ? std::expected<void, QString>() : std::unexpected(std::move(reply.error())));
    });
}

void DaemonClient::setPause(QObject* context, int monitorId, const QString& mode, Done done)
{
    QDBusMessage message = method("SetMonitorPause");
    message.setArguments({monitorId, mode});
    sendSetting(context, message, [this, monitorId, mode] {
        m_status.pauseModes.insert(monitorId, mode);
        m_status.occupied.insert(monitorId);
    }, std::move(done));
}

void DaemonClient::setSound(QObject* context, bool on, Done done)
{
    QDBusMessage message = method("SetSound");
    message.setArguments({on});
    sendSetting(context, message, [this, on] { m_status.sound = on; }, std::move(done));
}

void DaemonClient::setScreenSound(QObject* context, int monitorId, bool on, Done done)
{
    QDBusMessage message = method("SetMonitorSound");
    message.setArguments({monitorId, on});
    sendSetting(context, message, [this, monitorId, on] {
        m_status.screenSound.insert(monitorId, on);
        m_status.occupied.insert(monitorId);
    }, std::move(done));
}

void DaemonClient::setFrameRate(QObject* context, int rate, Done done)
{
    QDBusMessage message = method("SetFrameRate");
    message.setArguments({rate});
    sendSetting(context, message, [this, rate] { written(m_status.frameRates).rate = rate; }, std::move(done));
}

void DaemonClient::setChoice(QObject* context, const char* setter, std::optional<QString> DaemonStatus::*setting,
                             const QString& action, Done done, std::optional<int> timeoutMs)
{
    QDBusMessage message = method(setter);
    message.setArguments({action});
    sendSetting(context, message, [this, setting, action] { m_status.*setting = action; }, std::move(done), timeoutMs);
}

void DaemonClient::setOtherAppFullscreen(QObject* context, const QString& action, Done done)
{
    setChoice(context, "SetOtherAppFullscreen", &DaemonStatus::otherAppFullscreen, action, std::move(done));
}

void DaemonClient::setOtherAppAudio(QObject* context, const QString& action, Done done)
{
    setChoice(context, "SetOtherAppAudio", &DaemonStatus::otherAppAudio, action, std::move(done));
}

void DaemonClient::setDisplayAsleep(QObject* context, const QString& action, Done done)
{
    setChoice(context, "SetDisplayAsleep", &DaemonStatus::displayAsleep, action, std::move(done));
}

void DaemonClient::setOnBattery(QObject* context, const QString& action, Done done)
{
    setChoice(context, "SetOnBattery", &DaemonStatus::onBattery, action, std::move(done));
}

void DaemonClient::setPostProcessing(QObject* context, const QString& action, Done done)
{
    setChoice(context, "SetPostProcessing", &DaemonStatus::postProcessing, action, std::move(done));
}

void DaemonClient::setTextureResolution(QObject* context, const QString& action, Done done)
{
    setChoice(context, "SetTextureResolution", &DaemonStatus::textureResolution, action, std::move(done),
              std::numeric_limits<int>::max());
}

void DaemonClient::setPictureCompression(QObject* context, const QString& action, Done done)
{
    setChoice(context, "SetPictureCompression", &DaemonStatus::pictureCompression, action, std::move(done));
}

void DaemonClient::setMediaIntegration(QObject* context, const QString& action, Done done)
{
    setChoice(context, "SetMediaIntegration", &DaemonStatus::mediaIntegration, action, std::move(done));
}

void DaemonClient::prepareScenes(QObject* context, const QStringList& folders, bool whole, Done done)
{
    QDBusMessage message = method("PrepareScenes");
    message.setArguments({folders, whole});
    sendCall(context, message, std::move(done));
}

void DaemonClient::forgetSceneData(QObject* context, const QString& folder, const QString& connector, Done done)
{
    QDBusMessage message = method("ForgetSceneData");
    message.setArguments({folder, connector});
    sendCall(context, message, std::move(done));
}

void DaemonClient::setPreset(QObject* context, const Preset& preset, Done done)
{
    QDBusMessage message = method("SetPreset");
    message.setArguments({QString::fromLatin1(preset.name)});
    sendSetting(context, message, [this, preset] {
        written(m_status.frameRates).rate = preset.frameRate;
        m_status.postProcessing = QString::fromLatin1(namesOf(preset.postProcessing).name);
    }, std::move(done));
}

void DaemonClient::setScreenFrameRate(QObject* context, int monitorId, int rate, Done done)
{
    QDBusMessage message = method("SetMonitorFrameRate");
    message.setArguments({monitorId, rate});
    sendSetting(context, message, [this, monitorId, rate] {
        FrameRates& rates = written(m_status.frameRates);
        if (rate == 0) {
            rates.screenRates.remove(monitorId);
        } else {
            rates.screenRates.insert(monitorId, rate);
        }
        m_status.occupied.insert(monitorId);
    }, std::move(done));
}

void DaemonClient::setOutputRefreshRate(QObject* context, const QString& connector, double rate, Done done)
{
    QDBusMessage message = method("SetOutputRefreshRate");
    message.setArguments({connector, rate});
    // The one setting the daemon announces no ConfigChanged for.
    Done reread = [this, done = std::move(done)](std::expected<void, QString> set) {
        if (set) {
            refresh();
        }
        done(std::move(set));
    };
    sendSetting(context, message, [this, connector, rate] {
        const auto id = m_status.outputs.constFind(connector);
        if (id != m_status.outputs.cend()) {
            written(m_status.frameRates).refreshRates.insert(*id, rate);
        }
    }, std::move(reread));
}

void DaemonClient::readPlasmaPlugin(QObject* context, std::function<void(std::expected<QString, QString>)> done)
{
    send(context, method("GetPlasmaPlugin"), m_timeouts.callMs,
         [done = std::move(done)](std::expected<QDBusMessage, QString> reply) {
             done(reply ? std::expected<QString, QString>(reply->arguments().value(0).toString())
                        : std::unexpected(std::move(reply.error())));
         });
}

void DaemonClient::sendSetting(QObject* context, const QDBusMessage& message, std::function<void()> record, Done done,
                               std::optional<int> timeoutMs)
{
    send(context, message, timeoutMs.value_or(m_timeouts.callMs),
         [this, record = std::move(record), done = std::move(done)](std::expected<QDBusMessage, QString> reply) {
             if (!reply) {
                 done(std::unexpected(std::move(reply.error())));
                 return;
             }
             // The reply is the daemon saying so, and the screen shows it before the re-read lands. With no
             // status to write it into, read one: the daemon announces only a change, and a status read
             // before the call was answered may not hold it.
             if (m_state == State::Ready) {
                 record();
                 emit statusChanged();
             } else {
                 refresh();
             }
             done({});
         });
}

void DaemonClient::settle(State state, QString reason, DaemonStatus status)
{
    // Only one read says what the service takes.
    const bool learns = state == State::Ready && m_takesPictures != status.pictureSettings;
    const bool changes = learns || m_state != state || m_unavailableReason != reason || m_status != status;
    if (learns) {
        m_takesPictures = status.pictureSettings;
    }
    m_state = state;
    m_unavailableReason = std::move(reason);
    m_status = std::move(status);
    if (changes) {
        emit statusChanged();
    }
}

void DaemonClient::settleRead(std::expected<DaemonStatus, QString> status)
{
    if (status) {
        settle(State::Ready, {}, std::move(*status));
        emit statusRead();
    } else {
        settle(State::Unavailable, std::move(status.error()), {});
    }
}

} // namespace wallpaperx
