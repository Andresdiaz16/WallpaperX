// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Test-only stand-ins for the two services Apply talks to, on the private bus: the WallpaperX
// daemon (io.wallpaperx.Daemon) and Plasma's shell (org.kde.PlasmaShell.evaluateScript). Each takes
// a test-owned name, so nothing here can answer for, or reach, the real services.
//
// The shell stand-in runs the script it receives against a model of plasma-workspace 6.7.5's
// scripting API (shell/scripting/scriptengine_v1.cpp, shell/shellcorona.cpp), as read from that
// source, not checked against a running Plasma:
//   - knownWallpaperPlugins() is an object keyed by each plugin's display name (KPlugin.Name);
//   - screenForConnector(name) is ScreenPool::idForName: Plasma's own index, -1 for a name it has
//     no screen for; a Plasma without the function is modelled by leaving it out;
//   - desktops() lists every activity's desktop; one of the current activity has its `screen`,
//     one of another activity has -1 and its saved `lastScreen`, read by readConfig(key, default);
//   - print() appends to the reply; a thrown error becomes a Failed reply reading
//     "Error: <it> at line N\n\nBacktrace:\n...", as ScriptEngine::evaluateScript words it;
//   - locked widgets and a refused policy answer Failed before the script runs, with Plasma's text.

#include "daemon_client.h"
#include "kscreen_config.h"

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusVirtualObject>
#include <QHash>
#include <QJSEngine>
#include <QJSValue>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariant>

#include <algorithm>
#include <memory>
#include <tuple>
#include <utility>

namespace wallpaperx::apptest {

struct FakeCall {
    QString member;
    QString signature;
    QVariantList args;
};

// Every call either stand-in received, in arrival order, as "daemon:Member" or "shell:Member".
using CallLog = QStringList;

class FakeService : public QDBusVirtualObject {
public:
    FakeService(QString service, QString path, QString tag, CallLog* log)
        : m_service(std::move(service))
        , m_path(std::move(path))
        , m_tag(std::move(tag))
        , m_log(log)
        , m_bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("fake-") + m_service)) {}
    ~FakeService() override {
        stop();
        // Off the connection first: the bus thread closes it later, and would reach for this object while it is destroyed.
        m_bus.unregisterObject(m_path);
        QDBusConnection::disconnectFromBus(m_bus.name());
    }
    FakeService(const FakeService&) = delete;
    FakeService& operator=(const FakeService&) = delete;

    // Empty on success, otherwise why the stand-in could not take its name.
    QString start() {
        if (!m_bus.isConnected()) {
            return QStringLiteral("the stand-in's connection failed: ") + m_bus.lastError().message();
        }
        if (!m_registered && !m_bus.registerVirtualObject(m_path, this)) {
            return QStringLiteral("could not register ") + m_path;
        }
        m_registered = true;
        if (!m_bus.registerService(m_service)) {
            return QStringLiteral("could not take the name ") + m_service;
        }
        const QString owner = QDBusConnection::sessionBus().interface()->serviceOwner(m_service);
        if (owner != m_bus.baseService()) {
            return QStringLiteral("%1 is owned by %2, not by the stand-in").arg(m_service, owner);
        }
        return {};
    }
    // Gives the name up; calls to it then fail as the bus answers for a name nobody owns.
    void stop() { m_bus.unregisterService(m_service); }

    QString service() const { return m_service; }

    QList<FakeCall> named(const QString& member) const {
        QList<FakeCall> out;
        for (const FakeCall& c : calls) {
            if (c.member == member) {
                out.append(c);
            }
        }
        return out;
    }

    // Replies held back by `hold`, sent in arrival order.
    void release() {
        const QList<QDBusMessage> pending = std::exchange(held, {});
        const QList<Outcome> outcomes = std::exchange(m_heldOutcomes, {});
        for (qsizetype i = 0; i < pending.size(); ++i) {
            reply(pending.at(i), outcomes.value(i));
        }
    }
    // The held reply at `index` alone, built now; the rest stay held.
    void releaseAt(qsizetype index) {
        if (index >= 0 && index < held.size()) {
            const Outcome outcome = m_heldOutcomes.value(index);
            m_heldOutcomes.removeAt(index);
            reply(held.takeAt(index), outcome);
        }
    }
    // The held call at `index` answered with an error instead; the rest stay held. `refuse` answers
    // at once, so a failure that must arrive after a later call was sent needs this.
    // The call's change was applied when it arrived (accept), so this models a reply lost after the
    // daemon acted, not a refusal that changed nothing: for that, use `refuse`.
    void refuseAt(qsizetype index, const QString& name, const QString& message) {
        if (index >= 0 && index < held.size()) {
            m_heldOutcomes.removeAt(index);
            m_bus.send(held.takeAt(index).createErrorReply(name, message));
        }
    }

    QString introspect(const QString&) const override { return {}; }
    bool handleMessage(const QDBusMessage& m, const QDBusConnection&) override {
        if (m.type() != QDBusMessage::MethodCallMessage) {
            return false;
        }
        FakeCall call{m.member(), m.signature(), {}};
        for (const QVariant& a : m.arguments()) {
            call.args.append(plainVariant(a));
        }
        calls.append(call);
        if (m_log != nullptr) {
            m_log->append(m_tag + u':' + m.member());
        }
        if (const auto r = refuse.constFind(m.member()); r != refuse.cend()) {
            m_bus.send(m.createErrorReply(r->first, r->second));
            return true;
        }
        const Outcome outcome = accept(call);
        if (hold.contains(m.member())) {
            held.append(m);
            m_heldOutcomes.append(outcome);
            return true;
        }
        reply(m, outcome);
        return true;
    }

    QList<FakeCall> calls;
    // Member -> (error name, message): refused at once, before it changes anything.
    QHash<QString, QPair<QString, QString>> refuse;
    // Members whose replies wait for release().
    QSet<QString> hold;
    QList<QDBusMessage> held;

protected:
    // (error name, message), decided when the call arrives as the daemon decides it, even for a held reply.
    using Refusal = std::optional<QPair<QString, QString>>;
    // A call refused, or taken and whether it changed what the stand-in holds.
    struct Outcome {
        Refusal refusal;
        bool changed = false;
    };
    // What a call changes, applied when it arrives; a refusal changes nothing.
    virtual Outcome accept(const FakeCall&) { return {}; }
    // The reply, built when it is sent, so a held GetStatus reports the state at release. `changed` is
    // what accept() said of this call.
    virtual void answer(const QDBusMessage& m, bool changed) = 0;
    void reply(const QDBusMessage& m, const Outcome& outcome) {
        if (outcome.refusal) {
            m_bus.send(m.createErrorReply(outcome.refusal->first, outcome.refusal->second));
        } else {
            answer(m, outcome.changed);
        }
    }

    // Beside `held`, index for index.
    QList<Outcome> m_heldOutcomes;
    QString m_service;
    QString m_path;
    QString m_tag;
    CallLog* m_log;
    QDBusConnection m_bus;
    bool m_registered = false;
};

// io.wallpaperx.Daemon at /io/wallpaperx/Daemon: GetStatus from the fields below, and the setters
// the app calls, each changing them as the daemon would.
class FakeDaemon : public FakeService {
public:
    FakeDaemon(QString service, CallLog* log)
        : FakeService(std::move(service), QStringLiteral("/io/wallpaperx/Daemon"), QStringLiteral("daemon"), log) {}

    QMap<QString, int> outputs;
    QSet<int> wallpapers;
    // A null value is a mode this build does not know (a newer daemon's).
    QMap<int, QJsonValue> pause;
    QString persistence = QStringLiteral("ok");
    QString persistenceDetail = QStringLiteral("the disk is full");
    // Sound on every screen and per monitor as GetStatus's `sound` carries them; null is a value a
    // newer daemon wrote. With reportsSound false, GetStatus has no `sound` key, as a daemon older than
    // sound settings answers.
    bool reportsSound = true;
    QJsonValue sound = true;
    QMap<int, QJsonValue> screenSound;
    // GetStatus's `frame_rate`: "screen" is as fast as the screen refreshes, null a value a newer daemon wrote. A monitor with no entry in
    // screenFrameRate follows frameRate. Refresh rates are keyed by connector, as the daemon keeps them.
    // With reportsFrameRate false there is no `frame_rate` key, as a daemon older than the setting answers.
    bool reportsFrameRate = true;
    QJsonValue frameRate = kDefaultFrameRate;
    QMap<int, QJsonValue> screenFrameRate;
    QMap<QString, double> refreshRates;
    // GetStatus's `other_app_fullscreen`: the choice by name, null for one a newer daemon wrote. With
    // reportsOtherApp false there is no such key, as a daemon older than the setting answers.
    bool reportsOtherApp = true;
    QJsonValue otherApp = QStringLiteral("pause_per_monitor");
    // The same of `other_app_audio`.
    bool reportsOtherAudio = true;
    QJsonValue otherAudio = QStringLiteral("keep_running");
    // The same of `on_battery`.
    bool reportsOnBattery = true;
    QJsonValue onBattery = QStringLiteral("pause");
    // The same of `display_asleep`.
    bool reportsDisplayAsleep = true;
    QJsonValue displayAsleep = QStringLiteral("stop");
    // The same of `post_processing` and `texture_resolution`, which a daemon has both of or neither.
    bool reportsSceneQuality = true;
    QJsonValue postProcessing = QStringLiteral("ultra");
    QJsonValue textureResolution = QStringLiteral("high_quality");
    // The same of `picture_compression`.
    bool reportsPictureCompression = true;
    QJsonValue pictureCompression = QStringLiteral("on");
    // The same of `media_integration`.
    bool reportsMediaIntegration = true;
    QJsonValue mediaIntegration = QStringLiteral("on");
    // GetStatus's `picture_settings`: it takes the user's own pictures for a scene. False as a daemon older than them.
    bool takesPictures = true;
    // What GetPlasmaPlugin answers.
    QString plasmaPlugin = QStringLiteral("none");
    // Monitor id -> the processor_decoding state GetStatus reports for its video ("parts" with a reason, any
    // other state with none). The file it names is the monitor's `screens` entry's.
    QMap<int, QString> processorDecoding;
    // Each monitor's wallpaper as the daemon reports it: the type and file the last
    // SetWallpaperWithProperties gave, and the properties it or a later SetWallpaperProperties set.
    // A monitor in `wallpapers` with no entry here is listed as a video with a null path and no properties; a
    // SetWallpaperProperties to it makes one, with no path.
    struct Shown {
        QString type;
        QString path;
        QVariantMap properties;
    };
    QMap<int, Shown> screens;
    // Keys added to a monitor's `wallpapers` entry as given (`last_error`, the `scene` object), written
    // as the daemon writes them, log escapes included.
    QMap<int, QJsonObject> wallpaperExtras;

    // The daemon's ConfigChanged, sent by a test for a change the stand-in's setters do not make.
    bool announceConfigChanged() {
        return m_bus.send(QDBusMessage::createSignal(m_path, QStringLiteral("io.wallpaperx.Daemon"), QStringLiteral("ConfigChanged")));
    }
    // The daemon's PersistenceChanged, from the connection owning the stand-in's name.
    bool announcePersistenceChanged() {
        return m_bus.send(QDBusMessage::createSignal(m_path, QStringLiteral("io.wallpaperx.Daemon"), QStringLiteral("PersistenceChanged")));
    }
    bool announceProcessorDecodingChanged() {
        return m_bus.send(
            QDBusMessage::createSignal(m_path, QStringLiteral("io.wallpaperx.Daemon"), QStringLiteral("ProcessorDecodingChanged")));
    }

    QString status() const {
        QJsonObject names;
        QJsonObject shown;
        QJsonObject modes;
        for (auto it = outputs.cbegin(); it != outputs.cend(); ++it) {
            names.insert(it.key(), it.value());
        }
        for (const int id : wallpapers) {
            // Every key the daemon always sends; a path it cannot spell is null there, as an unknown one is here.
            const Shown s = screens.value(id, Shown{QStringLiteral("video"), {}, {}});
            QJsonObject wallpaper{{QStringLiteral("type"), s.type},
                                  {QStringLiteral("path_literal"), s.path.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(s.path)},
                                  {QStringLiteral("properties"), QJsonObject::fromVariantMap(s.properties)}};
            const QJsonObject extra = wallpaperExtras.value(id);
            for (auto e = extra.begin(); e != extra.end(); ++e) wallpaper.insert(e.key(), e.value());
            if (processorDecoding.contains(id)) {
                const QString state = processorDecoding.value(id);
                const QJsonArray reasons =
                    state == u"parts" ? QJsonArray{QStringLiteral("missing_reference")} : QJsonArray{};
                wallpaper.insert(QStringLiteral("processor_decoding"),
                                 QJsonObject{{QStringLiteral("state"), state}, {QStringLiteral("reasons"), reasons}});
            }
            shown.insert(QString::number(id), wallpaper);
        }
        for (auto it = pause.cbegin(); it != pause.cend(); ++it) {
            modes.insert(QString::number(it.key()), QJsonObject{{QStringLiteral("mode"), it.value()}, {QStringLiteral("paused"), false}});
        }
        QJsonObject root{{QStringLiteral("outputs"), names},
                         {QStringLiteral("outputs_literal"), names},
                         {QStringLiteral("wallpapers"), shown},
                         {QStringLiteral("pause"), modes},
                         {QStringLiteral("persistence"),
                          QJsonObject{{QStringLiteral("status"), persistence}, {QStringLiteral("detail"), persistenceDetail}}}};
        if (reportsSound) {
            // As the daemon lists them: every monitor holding a wallpaper, and every one with a setting.
            QSet<int> listed = wallpapers;
            for (auto it = screenSound.cbegin(); it != screenSound.cend(); ++it) {
                listed.insert(it.key());
            }
            QJsonObject monitors;
            for (const int id : listed) {
                monitors.insert(QString::number(id), QJsonObject{{QStringLiteral("enabled"), screenSound.value(id, QJsonValue(true))},
                                                                 {QStringLiteral("heard"), false}});
            }
            root.insert(QStringLiteral("sound"), QJsonObject{{QStringLiteral("enabled"), sound}, {QStringLiteral("monitors"), monitors}});
        }
        if (reportsFrameRate) {
            // As the daemon lists them: every monitor holding a wallpaper, with its own rate, or named.
            QSet<int> listed = wallpapers;
            for (auto it = screenFrameRate.cbegin(); it != screenFrameRate.cend(); ++it) {
                listed.insert(it.key());
            }
            for (const int id : outputs) {
                listed.insert(id);
            }
            QJsonObject monitors;
            for (const int id : listed) {
                QJsonValue refresh;
                if (const QString name = outputs.key(id); !name.isEmpty() && refreshRates.contains(name)) {
                    refresh = refreshRates.value(name);
                }
                const bool own = screenFrameRate.contains(id);
                const QJsonValue setting = screenFrameRate.value(id);
                monitors.insert(QString::number(id), QJsonObject{{QStringLiteral("rate"), own ? setting : QJsonValue()},
                                                                 {QStringLiteral("follows_global"), !own},
                                                                 {QStringLiteral("refresh_rate"), refresh}});
            }
            root.insert(QStringLiteral("frame_rate"), QJsonObject{{QStringLiteral("rate"), frameRate},
                                                                  {QStringLiteral("monitors"), monitors}});
        }
        if (reportsOtherApp) {
            root.insert(QStringLiteral("other_app_fullscreen"), QJsonObject{{QStringLiteral("action"), otherApp},
                                                                            {QStringLiteral("reported"), true},
                                                                            {QStringLiteral("stopped"), false}});
        }
        if (reportsOtherAudio) {
            root.insert(QStringLiteral("other_app_audio"), QJsonObject{{QStringLiteral("action"), otherAudio},
                                                                       {QStringLiteral("reported"), false},
                                                                       {QStringLiteral("playing"), false}});
        }
        if (reportsOnBattery) {
            root.insert(QStringLiteral("on_battery"), QJsonObject{{QStringLiteral("action"), onBattery},
                                                                  {QStringLiteral("reported"), false},
                                                                  {QStringLiteral("on_battery"), false}});
        }
        if (reportsDisplayAsleep) {
            root.insert(QStringLiteral("display_asleep"), QJsonObject{{QStringLiteral("action"), displayAsleep},
                                                                      {QStringLiteral("reported"), false},
                                                                      {QStringLiteral("stopped"), false}});
        }
        if (reportsSceneQuality) {
            root.insert(QStringLiteral("post_processing"), QJsonObject{{QStringLiteral("action"), postProcessing}});
            root.insert(QStringLiteral("texture_resolution"), QJsonObject{{QStringLiteral("action"), textureResolution}});
        }
        if (reportsPictureCompression) {
            root.insert(QStringLiteral("picture_compression"), QJsonObject{{QStringLiteral("action"), pictureCompression}});
        }
        if (reportsMediaIntegration) {
            root.insert(QStringLiteral("media_integration"), QJsonObject{{QStringLiteral("action"), mediaIntegration}});
        }
        if (takesPictures) {
            root.insert(QStringLiteral("picture_settings"), true);
        }
        return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
    }

protected:
    Outcome accept(const FakeCall& call) override {
        // The settings whose change the daemon announces with ConfigChanged, and a wallpaper set, which it
        // announces always.
        const auto settings = [this] {
            return std::tuple(pause, sound, screenSound, frameRate, screenFrameRate, otherApp, otherAudio, onBattery, displayAsleep, postProcessing,
                              textureResolution, pictureCompression, mediaIntegration);
        };
        const auto before = settings();
        Refusal refusal = take(call);
        return Outcome{refusal, !refusal && (call.member == u"SetWallpaperWithProperties" || settings() != before)};
    }
    // What GetStatus reports for a rate a setter took. Written out, not the app's constants, so that the app
    // reading another word is seen.
    static QJsonValue reportedRate(int rate) { return rate == -1 ? QJsonValue(QStringLiteral("screen")) : QJsonValue(rate); }
    Refusal take(const FakeCall& call) {
        if (call.member == u"SetMonitorOutput") {
            const int id = call.args.value(0).toInt();
            for (auto it = outputs.begin(); it != outputs.end();) {
                it = it.value() == id ? outputs.erase(it) : std::next(it);
            }
            outputs.insert(call.args.value(1).toString(), id);
        } else if (call.member == u"SetWallpaperWithProperties") {
            wallpapers.insert(call.args.value(2).toInt());
            screens.insert(call.args.value(2).toInt(),
                         Shown{call.args.value(0).toString(), call.args.value(1).toString(), call.args.value(3).toMap()});
        } else if (call.member == u"SetWallpaperProperties") {
            const int id = call.args.value(0).toInt();
            if (!wallpapers.contains(id)) {
                // As the daemon refuses a monitor that shows no wallpaper.
                return std::pair{QStringLiteral("io.wallpaperx.Daemon.Error.InvalidArgs"), QStringLiteral("monitor %1 has no wallpaper").arg(id)};
            }
            if (const auto it = screens.find(id); it != screens.end()) {
                it->properties = call.args.value(1).toMap();
            } else {
                screens.insert(id, Shown{QStringLiteral("video"), {}, call.args.value(1).toMap()});
            }
        } else if (call.member == u"SetMonitorPause") {
            pause.insert(call.args.value(0).toInt(), call.args.value(1).toString());
        } else if (call.member == u"SetSound") {
            sound = call.args.value(0).toBool();
        } else if (call.member == u"SetMonitorSound") {
            // On is no setting; status() still lists the monitor as on while it holds a wallpaper.
            const int id = call.args.value(0).toInt();
            if (call.args.value(1).toBool()) {
                screenSound.remove(id);
            } else {
                screenSound.insert(id, false);
            }
        } else if (call.member == u"SetOtherAppFullscreen") {
            otherApp = call.args.value(0).toString();
        } else if (call.member == u"SetOtherAppAudio") {
            otherAudio = call.args.value(0).toString();
        } else if (call.member == u"SetOnBattery") {
            onBattery = call.args.value(0).toString();
        } else if (call.member == u"SetDisplayAsleep") {
            displayAsleep = call.args.value(0).toString();
        } else if (call.member == u"SetPostProcessing") {
            postProcessing = call.args.value(0).toString();
        } else if (call.member == u"SetTextureResolution") {
            textureResolution = call.args.value(0).toString();
        } else if (call.member == u"SetPictureCompression") {
            pictureCompression = call.args.value(0).toString();
        } else if (call.member == u"SetMediaIntegration") {
            mediaIntegration = call.args.value(0).toString();
        } else if (call.member == u"SetPreset") {
            // Written out, for reportedRate()'s reason.
            const QString name = call.args.value(0).toString();
            frameRate = name == u"high" ? 25 : name == u"ultra" ? 30 : 15;
            postProcessing = name == u"low" ? QStringLiteral("disabled") : name == u"ultra" ? QStringLiteral("ultra") : QStringLiteral("enabled");
        } else if (call.member == u"SetFrameRate") {
            frameRate = reportedRate(call.args.value(0).toInt());
        } else if (call.member == u"SetMonitorFrameRate") {
            const int id = call.args.value(0).toInt();
            if (const int rate = call.args.value(1).toInt(); rate == 0) {
                screenFrameRate.remove(id);
            } else {
                screenFrameRate.insert(id, reportedRate(rate));
            }
        } else if (call.member == u"SetOutputRefreshRate") {
            const QString name = call.args.value(0).toString();
            if (!outputs.contains(name)) {
                return std::nullopt;
            }
            if (const double rate = call.args.value(1).toDouble(); rate == 0) {
                refreshRates.remove(name);
            } else {
                refreshRates.insert(name, rate);
            }
        }
        return std::nullopt;
    }
    void answer(const QDBusMessage& m, bool changed) override {
        // The daemon's ConfigChanged, just before the reply as the daemon sends it: for a wallpaper set, and
        // a pause, sound or frame-rate setting that changed. Not modelled: SetMonitorOutput's.
        if (changed) {
            m_bus.send(QDBusMessage::createSignal(m_path, QStringLiteral("io.wallpaperx.Daemon"), QStringLiteral("ConfigChanged")));
        }
        if (m.member() == u"GetStatus") {
            m_bus.send(m.createReply(status()));
        } else if (m.member() == u"GetPlasmaPlugin") {
            m_bus.send(m.createReply(plasmaPlugin));
        } else if (m.member() == u"SetOutputRefreshRate" && !outputs.contains(m.arguments().value(0).toString())) {
            // As the daemon refuses a name no monitor answers to; checked when the reply is built.
            m_bus.send(m.createErrorReply(QStringLiteral("io.wallpaperx.Daemon.Error.UnknownOutput"),
                                          QStringLiteral("no monitor answers to output ") + m.arguments().value(0).toString()));
        } else if (m.member() == u"SetWallpaperWithProperties") {
            // As the daemon answers: the frame generation the request was accepted at. Nothing is drawn here.
            m_bus.send(m.createReply(QVariant::fromValue(qulonglong(0))));
        } else {
            m_bus.send(m.createReply());
        }
    }
};

// What one run of the Plasma model did.
struct PlasmaRun {
    bool threw = false;
    // Failed's message as Plasma words it, when it threw.
    QString error;
    // print()'s output, the reply when it did not throw.
    QString printed;
    // Every desktop's wallpaperPlugin after the run, in desktops() order.
    QStringList plugins;
    // Every name screenForConnector was asked for.
    QStringList asked;
    // Set by a script that broke out of a string literal (see the injection check).
    bool injected = false;
};

// One desktop of the model: `screen` is -1 for another activity's; `lastScreen` is left out of its
// config when it is a null QJsonValue.
inline QJsonObject plasmaDesktop(int screen, const QJsonValue& lastScreen, const char* activity) {
    QJsonObject config;
    if (!lastScreen.isNull()) {
        config.insert(QStringLiteral("lastScreen"), lastScreen);
    }
    return QJsonObject{{QStringLiteral("screen"), screen},
                       {QStringLiteral("cfg"), config},
                       {QStringLiteral("activity"), QLatin1StringView(activity)},
                       {QStringLiteral("wallpaperPlugin"), QStringLiteral("org.kde.image")}};
}

// The model's state: installed plugins by display name, Plasma's screen order by connector, the
// desktops, and the switches below.
struct PlasmaState {
    QStringList plugins{QStringLiteral("Image"), QStringLiteral("WallpaperX")};
    bool hasScreenForConnector = true;
    QStringList order;
    QJsonArray desktops;
    // print() reaching the reply; false models a shell that runs the script but returns nothing.
    bool printReaches = true;
    bool widgetsLocked = false;
    bool policyRefuses = false;
};

inline PlasmaRun runPlasmaModel(const PlasmaState& state, const QString& script) {
    QJSEngine js;
    const QJsonObject mock{{QStringLiteral("plugins"), QJsonArray::fromStringList(state.plugins)},
                           {QStringLiteral("hasScreenForConnector"), state.hasScreenForConnector},
                           {QStringLiteral("order"), QJsonArray::fromStringList(state.order)},
                           {QStringLiteral("desktops"), state.desktops},
                           {QStringLiteral("printReaches"), state.printReaches}};
    // JSON allows U+2028 and U+2029 raw in a string; this engine's JavaScript does not.
    QString json = QString::fromUtf8(QJsonDocument(mock).toJson(QJsonDocument::Compact));
    const QString backslash(QChar(u'\\'));
    json.replace(QChar(0x2028), backslash + QLatin1String("u2028")).replace(QChar(0x2029), backslash + QLatin1String("u2029"));
    const QJSValue setup = js.evaluate(QStringLiteral("var MOCK = %1;").arg(json) +
                                       QStringLiteral(R"(
var __printed = "";
var __asked = [];
function print(s) { if (MOCK.printReaches) __printed += String(s); }
function knownWallpaperPlugins(formFactor) {
    var o = new Array(MOCK.plugins.length);
    MOCK.plugins.forEach(function (n) { o[n] = []; });
    return o;
}
if (MOCK.hasScreenForConnector)
    this.screenForConnector = function (c) { __asked.push(String(c)); return MOCK.order.indexOf(String(c)); };
function desktops() {
    return MOCK.desktops.map(function (d) {
        d.readConfig = function (k, def) { return (k in d.cfg) ? d.cfg[k] : def; };
        return d;
    });
}
)"));
    PlasmaRun run;
    if (setup.isError()) {
        run.threw = true;
        run.error = QStringLiteral("the Plasma model itself did not load: ") + setup.toString();
        return run;
    }
    const QJSValue result = js.evaluate(script);
    const QJSValue global = js.globalObject();
    const QJSValue desktops = global.property(QStringLiteral("MOCK")).property(QStringLiteral("desktops"));
    for (int i = 0; i < desktops.property(QStringLiteral("length")).toInt(); ++i) {
        run.plugins.append(desktops.property(quint32(i)).property(QStringLiteral("wallpaperPlugin")).toString());
    }
    const QJSValue asked = global.property(QStringLiteral("__asked"));
    for (int i = 0; i < asked.property(QStringLiteral("length")).toInt(); ++i) {
        run.asked.append(asked.property(quint32(i)).toString());
    }
    run.injected = global.hasProperty(QStringLiteral("pwned"));
    if (result.isError()) {
        run.threw = true;
        run.error = QStringLiteral("Error: %1 at line %2\n\nBacktrace:\n%3")
                        .arg(result.toString())
                        .arg(result.property(QStringLiteral("lineNumber")).toInt())
                        .arg(result.property(QStringLiteral("stack")).toString());
        return run;
    }
    run.printed = global.property(QStringLiteral("__printed")).toString();
    return run;
}

// org.kde.PlasmaShell at /PlasmaShell: evaluateScript runs the script against `state`, which keeps
// what the script changed for the next call, as Plasma's containments would.
class FakeShell : public FakeService {
public:
    FakeShell(QString service, CallLog* log)
        : FakeService(std::move(service), QStringLiteral("/PlasmaShell"), QStringLiteral("shell"), log) {}

    PlasmaState state;
    QList<PlasmaRun> runs;

    // Every desktop's plugin now.
    QStringList plugins() const {
        QStringList out;
        for (const QJsonValue& d : state.desktops) {
            out.append(d.toObject().value(QStringLiteral("wallpaperPlugin")).toString());
        }
        return out;
    }

protected:
    void answer(const QDBusMessage& m, bool) override {
        if (m.member() != u"evaluateScript" || m.interface() != u"org.kde.PlasmaShell") {
            m_bus.send(m.createErrorReply(QStringLiteral("org.freedesktop.DBus.Error.UnknownMethod"), QStringLiteral("no such method")));
            return;
        }
        const QString failed = QStringLiteral("org.freedesktop.DBus.Error.Failed");
        if (state.widgetsLocked) {
            m_bus.send(m.createErrorReply(failed, QStringLiteral("Widgets are locked")));
            return;
        }
        if (state.policyRefuses) {
            m_bus.send(m.createErrorReply(failed, QStringLiteral("Administrative policies prevent script execution")));
            return;
        }
        const PlasmaRun run = runPlasmaModel(state, m.arguments().value(0).toString());
        runs.append(run);
        QJsonArray after;
        for (qsizetype i = 0; i < state.desktops.size(); ++i) {
            QJsonObject d = state.desktops.at(i).toObject();
            d.insert(QStringLiteral("wallpaperPlugin"), run.plugins.value(i, d.value(QStringLiteral("wallpaperPlugin")).toString()));
            after.append(d);
        }
        state.desktops = after;
        m_bus.send(run.threw ? m.createErrorReply(failed, run.error) : m.createReply(run.printed));
    }
};

} // namespace wallpaperx::apptest
