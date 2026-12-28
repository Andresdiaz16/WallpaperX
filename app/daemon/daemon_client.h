// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "frame_rate_setting.h"
#include "other_app_setting.h"
#include "scene_quality_setting.h"

#include <QDBusConnection>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <deque>
#include <expected>
#include <functional>
#include <optional>

class QDBusMessage;

namespace wallpaperx {

// The daemon's monitor ids are 0 to kMonitorIds - 1 (requireValidMonitorId).
inline constexpr int kMonitorIds = 32;

// Copies of two of the daemon's own constants, under its names, so not `inline`: an inline variable of
// the daemon's with the same name would merge with it silently in a program linking both (a
// variable's linker name has no type), where internal linkage keeps each to its own file.

// The pause modes SetMonitorPause takes, by the daemon's names.
constexpr const char* kPauseModes[] = {"play", "always_paused", "paused_while_focused", "paused_while_maximized"};
// The daemon refuses a longer connector name (config_store.h); the user cannot rename one.
constexpr qsizetype kMaxOutputNameBytes = 256;
bool isPauseMode(const QString& mode);

// What the frame-rate properties below hold for a setting isFrameRate() does not take.
inline constexpr int kUnknownFrameRate = -2;

// GetStatus's `frame_rate`.
struct FrameRates {
    // A setting isFrameRate() takes; nullopt for a value a newer daemon wrote.
    std::optional<int> rate = kDefaultFrameRate;
    // A monitor's own rate; nullopt for a newer daemon's value, under which the daemon applies `rate`.
    // A monitor with no entry follows `rate`.
    QHash<int, std::optional<int>> screenRates;
    // The refresh rate the daemon was told for the screen each monitor answers to; no entry for none.
    QHash<int, double> refreshRates;

    friend bool operator==(const FrameRates&, const FrameRates&) = default;
};

// What GetStatus reports that the app acts on.
struct DaemonStatus {
    // Connector name to monitor id, from `outputs_literal`.
    QHash<QString, int> outputs;
    // Ids holding a wallpaper, a pause setting or a sound setting, named or not.
    QSet<int> occupied;
    // Ids holding a wallpaper, with what GetStatus says it is: its type, the file it opens (empty when
    // that is not valid UTF-8), and the properties it was last given. Why its last render failed. For a
    // scene the daemon has built: its sentence saying what of it is not drawn yet, why this screen's
    // own settings are not the ones drawn, why its pictures are not compressed, which picture or video chosen
    // for it is not shown, and its notes that some of its settings cannot be changed and that it forgets what
    // is chosen inside it. Each text in the daemon's words, as readableFromDaemon() gives them; empty when
    // there is nothing to say.
    struct Shown {
        QString type;
        QString path;
        QVariantMap properties;
        QString lastError;
        QString partlySupported;
        QString settingsNotApplied;
        QString picturesNotCompressed;
        QString picturesNotShown;
        QString settingsLeftOut;
        QString choicesForgotten;
        // It is a scene the daemon has built, so that an empty note says there is nothing to say.
        bool sceneBuilt = false;
        bool operator==(const Shown&) const = default;
    };
    QHash<int, Shown> wallpapers;
    // How much of a video the daemon decodes on the processor, and the file it holds; for the ids whose video it
    // decodes some of on the processor, by a state this app knows.
    struct OnProcessor {
        enum class Share { Parts, All };
        QString path;
        Share share = Share::Parts;
        bool operator==(const OnProcessor&) const = default;
    };
    QHash<int, OnProcessor> onProcessor;
    // A monitor's pause mode; nullopt for one a newer daemon wrote that this one does not apply.
    // A monitor with no entry plays.
    QHash<int, std::optional<QString>> pauseModes;
    // Sound as the daemon applies it, globally and per monitor; a monitor with no entry is on.
    bool sound = true;
    QHash<int, bool> screenSound;
    // nullopt from a daemon older than frame-rate settings, which knows no refresh rates either.
    std::optional<FrameRates> frameRates;
    // What every screen does while another application is fullscreen, by OtherAppAction name; empty for one
    // a newer daemon wrote, and nullopt from a daemon older than the setting, which cannot be given one.
    std::optional<QString> otherAppFullscreen;
    // The same while another application plays audio, by OtherAudioAction name.
    std::optional<QString> otherAppAudio;
    // The same of a screen while its display is asleep, by DisplayAsleepAction name.
    std::optional<QString> displayAsleep;
    // The same while the computer runs on battery, by BatteryAction name.
    std::optional<QString> onBattery;
    // How Wallpaper Engine scenes are drawn on every screen, by PostProcessing and by TextureResolution name.
    std::optional<QString> postProcessing;
    std::optional<QString> textureResolution;
    // Whether scenes' pictures are drawn from compressed copies, by PictureCompression name.
    std::optional<QString> pictureCompression;
    // Whether scenes show the music playing, by MediaIntegration name.
    std::optional<QString> mediaIntegration;
    // A scene's settings that take a picture or video of the user's own can be sent; an older daemon refuses every value sent with one.
    bool pictureSettings = false;
    QString persistenceStatus;
    // readableFromDaemon().
    QString persistenceDetail;

    friend bool operator==(const DaemonStatus&, const DaemonStatus&) = default;
};

// Text the daemon escaped for its logs (last_error, an error reply's message) as a person reads it:
// \\ and \" undone, \n, \r and \t made a space. A \xNN stays as written: each stands for a byte or a
// control or direction-changing character, never to be drawn.
QString readableFromDaemon(const QString& escaped);

// The error is a sentence for the user.
std::expected<DaemonStatus, QString> parseDaemonStatus(const QByteArray& json);
// The lowest id no screen is named on and that holds nothing, so binding it takes nothing from
// anyone. Nothing when all are in use.
std::optional<int> freeMonitorId(const DaemonStatus& status);

struct DaemonTimeouts {
    // Every call, GetStatus included. SetMonitorOutput, SetWallpaper*, SetMonitorPause and the sound
    // settings wait for the config file to be written, and a GetStatus can queue behind one of them:
    // given less, a healthy daemon mid-write would be shown as unavailable.
    int callMs = 25000;
    // How long SetTextureResolution, answered once every scene on screen has been loaded again, may take before
    // the user is told it has not been. The call itself has no limit: the answer still says how it went.
    int texturesMs = 120000;
};

// The WallpaperX daemon (io.wallpaperx.Daemon) as the app uses it, and its last GetStatus.
//
// Every call answers through a callback that runs only while its `context` is alive, so a caller
// destroyed with a reply pending is never called back. Failures are sentences for the user.
//
// The bus, service name and timeouts are injected so a test can stand up its own daemon on a
// private bus; the application passes the session bus and the defaults.
class DaemonClient : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Created by the application with the bus it should use.")
    Q_PROPERTY(State state READ state NOTIFY statusChanged)
    Q_PROPERTY(QString unavailableReason READ unavailableReason NOTIFY statusChanged)
    Q_PROPERTY(bool away READ isAway NOTIFY statusChanged)
    // Connector name to pause mode, for every named screen; "" for a mode this app does not know.
    // A screen with no entry plays.
    Q_PROPERTY(QVariantMap pauseModes READ pauseModes NOTIFY statusChanged)
    // Connector name to what that screen shows, {type, path} as Shown has them, for every named screen
    // holding a wallpaper.
    Q_PROPERTY(QVariantMap screenWallpapers READ screenWallpapers NOTIFY statusChanged)
    // Whether sound is on for every screen.
    Q_PROPERTY(bool sound READ sound NOTIFY statusChanged)
    // Connector name to whether sound is on there, for every named screen.
    Q_PROPERTY(QVariantMap screenSound READ screenSound NOTIFY statusChanged)
    // The frame rate on every screen: kScreenFrameRate for as fast as each refreshes, kUnknownFrameRate
    // for a value this app does not know.
    Q_PROPERTY(int frameRate READ frameRate NOTIFY statusChanged)
    // Connector name to that screen's own frame rate, for every named screen: 0 when it follows
    // frameRate, else as frameRate.
    Q_PROPERTY(QVariantMap screenFrameRates READ screenFrameRates NOTIFY statusChanged)
    // Every setting isFrameRate() takes, each {rate, heavier}, lightest first; kScreenFrameRate, the
    // only one below 0, is last.
    Q_PROPERTY(QVariantList frameRateChoices READ frameRateChoices CONSTANT)
    // What every screen does while another application is fullscreen, by OtherAppAction name; "" for a choice
    // this app does not know. knowsOtherAppFullscreen is false for a daemon that has no such setting.
    Q_PROPERTY(QString otherAppFullscreen READ otherAppFullscreen NOTIFY statusChanged)
    Q_PROPERTY(bool knowsOtherAppFullscreen READ knowsOtherAppFullscreen NOTIFY statusChanged)
    // Every OtherAppAction name, weakest first.
    Q_PROPERTY(QStringList otherAppActions READ otherAppActions CONSTANT)
    // The same three while another application plays audio, of OtherAudioAction.
    Q_PROPERTY(QString otherAppAudio READ otherAppAudio NOTIFY statusChanged)
    Q_PROPERTY(bool knowsOtherAppAudio READ knowsOtherAppAudio NOTIFY statusChanged)
    Q_PROPERTY(QStringList otherAudioActions READ otherAudioActions CONSTANT)
    // And while its display is asleep, of DisplayAsleepAction.
    Q_PROPERTY(QString displayAsleep READ displayAsleep NOTIFY statusChanged)
    Q_PROPERTY(bool knowsDisplayAsleep READ knowsDisplayAsleep NOTIFY statusChanged)
    Q_PROPERTY(QStringList displayAsleepActions READ displayAsleepActions CONSTANT)
    // And while the computer runs on battery, of BatteryAction.
    Q_PROPERTY(QString onBattery READ onBattery NOTIFY statusChanged)
    Q_PROPERTY(bool knowsOnBattery READ knowsOnBattery NOTIFY statusChanged)
    Q_PROPERTY(QStringList batteryActions READ batteryActions CONSTANT)
    // And for how Wallpaper Engine scenes are drawn, of PostProcessing and of TextureResolution.
    Q_PROPERTY(QString postProcessing READ postProcessing NOTIFY statusChanged)
    Q_PROPERTY(bool knowsPostProcessing READ knowsPostProcessing NOTIFY statusChanged)
    Q_PROPERTY(QStringList postProcessingChoices READ postProcessingChoices CONSTANT)
    Q_PROPERTY(QString textureResolution READ textureResolution NOTIFY statusChanged)
    Q_PROPERTY(bool knowsTextureResolution READ knowsTextureResolution NOTIFY statusChanged)
    Q_PROPERTY(QStringList textureResolutionChoices READ textureResolutionChoices CONSTANT)
    // Whether their pictures are drawn compressed, "on" or "off" ("" for a choice this app does not know).
    Q_PROPERTY(QString pictureCompression READ pictureCompression NOTIFY statusChanged)
    Q_PROPERTY(bool knowsPictureCompression READ knowsPictureCompression NOTIFY statusChanged)
    // Whether they show the music playing, likewise.
    Q_PROPERTY(QString mediaIntegration READ mediaIntegration NOTIFY statusChanged)
    Q_PROPERTY(bool knowsMediaIntegration READ knowsMediaIntegration NOTIFY statusChanged)
    // False once it is known that it cannot be sent pictures and videos of the user's own for a scene's settings: it is older than the app.
    Q_PROPERTY(bool knowsPictureSettings READ knowsPictureSettings NOTIFY statusChanged)
    // The name of the Preset that frameRate and postProcessing amount to, or "" for none; and every name,
    // lightest first. A daemon that knows post-processing knows presets.
    Q_PROPERTY(QString preset READ preset NOTIFY statusChanged)
    Q_PROPERTY(QStringList presets READ presets CONSTANT)
    // Why the daemon's settings may not be on disk, or empty.
    Q_PROPERTY(QString persistenceProblem READ persistenceProblem NOTIFY statusChanged)

public:
    // Loading: no GetStatus answer yet. Ready: the status is the latest answer. Unavailable: the
    // last read failed, `unavailableReason` says why, and the next is read when the daemon's name
    // changes owner or something here succeeds.
    enum class State { Loading, Ready, Unavailable };
    Q_ENUM(State)

    static constexpr const char* kDefaultService = "io.wallpaperx.Daemon";

    using Done = std::function<void(std::expected<void, QString>)>;

    explicit DaemonClient(QDBusConnection bus, QString service = QString::fromLatin1(kDefaultService),
                          DaemonTimeouts timeouts = {}, QObject* parent = nullptr);

    State state() const { return m_state; }
    QString unavailableReason() const { return m_unavailableReason; }
    // Why every read and call fails while no daemon runs. Untrue once one does, so a sentence that is still shown then
    // must not hold it.
    static QString notRunning();
    // Whether it is Unavailable because no daemon runs. Any other failure to read it can have passed by now, and the
    // next call finds out.
    bool isAway() const;
    QVariantMap pauseModes() const;
    QVariantMap screenWallpapers() const;
    bool sound() const { return m_status.sound; }
    QVariantMap screenSound() const;
    int frameRate() const;
    QVariantMap screenFrameRates() const;
    QVariantList frameRateChoices() const;
    QString otherAppFullscreen() const { return m_status.otherAppFullscreen.value_or(QString()); }
    bool knowsOtherAppFullscreen() const { return m_status.otherAppFullscreen.has_value(); }
    QStringList otherAppActions() const;
    QString otherAppAudio() const { return m_status.otherAppAudio.value_or(QString()); }
    bool knowsOtherAppAudio() const { return m_status.otherAppAudio.has_value(); }
    QStringList otherAudioActions() const;
    QString displayAsleep() const { return m_status.displayAsleep.value_or(QString()); }
    bool knowsDisplayAsleep() const { return m_status.displayAsleep.has_value(); }
    QStringList displayAsleepActions() const;
    QString onBattery() const { return m_status.onBattery.value_or(QString()); }
    bool knowsOnBattery() const { return m_status.onBattery.has_value(); }
    QStringList batteryActions() const;
    QString postProcessing() const { return m_status.postProcessing.value_or(QString()); }
    bool knowsPostProcessing() const { return m_status.postProcessing.has_value(); }
    QStringList postProcessingChoices() const;
    QString textureResolution() const { return m_status.textureResolution.value_or(QString()); }
    bool knowsTextureResolution() const { return m_status.textureResolution.has_value(); }
    QStringList textureResolutionChoices() const;
    QString pictureCompression() const { return m_status.pictureCompression.value_or(QString()); }
    bool knowsPictureCompression() const { return m_status.pictureCompression.has_value(); }
    QString mediaIntegration() const { return m_status.mediaIntegration.value_or(QString()); }
    bool knowsMediaIntegration() const { return m_status.mediaIntegration.has_value(); }
    bool knowsPictureSettings() const { return m_takesPictures.value_or(true); }
    // The same, whatever became of the last status read; nothing until an answer of the daemon now running has been read.
    std::optional<bool> takesPictures() const { return m_takesPictures; }
    QString preset() const;
    QStringList presets() const;
    QString persistenceProblem() const;
    // The last GetStatus answer as shown, empty while not Ready.
    const DaemonStatus& status() const { return m_status; }
    int texturesMs() const { return m_timeouts.texturesMs; }

public slots:
    // Reads GetStatus again; a reply to an earlier read is then discarded. Also run on the daemon's
    // PersistenceChanged, ProcessorDecodingChanged and ConfigChanged.
    void refresh();

public:
    // The monitor id the daemon knows `connector` by, naming a free one for it first when it has
    // none. One at a time across every caller: two screens bound at once would both be given the
    // same free id, and the second would take it from the first.
    void bindMonitor(QObject* context, const QString& connector, std::function<void(std::expected<int, QString>)> done);
    // takesPictures(), asked of the daemon where it is not known: at once where it is.
    void withTakesPictures(QObject* context, std::function<void(std::expected<bool, QString>)> done);
    // `properties` is the wallpaper's values by key: double, bool, or "#rrggbb" string.
    void setWallpaper(QObject* context, const QString& type, const QString& path, int monitorId,
                      const QVariantMap& properties, Done done);
    void setProperties(QObject* context, int monitorId, const QVariantMap& properties, Done done);
    void setPause(QObject* context, int monitorId, const QString& mode, Done done);
    void setSound(QObject* context, bool on, Done done);
    void setScreenSound(QObject* context, int monitorId, bool on, Done done);
    void setFrameRate(QObject* context, int rate, Done done);
    // `action` is an OtherAppAction name.
    void setOtherAppFullscreen(QObject* context, const QString& action, Done done);
    // `action` is an OtherAudioAction name.
    void setOtherAppAudio(QObject* context, const QString& action, Done done);
    // `action` is a DisplayAsleepAction name.
    void setDisplayAsleep(QObject* context, const QString& action, Done done);
    // `action` is a BatteryAction name.
    void setOnBattery(QObject* context, const QString& action, Done done);
    // `action` is a PostProcessing name, and a TextureResolution one.
    void setPostProcessing(QObject* context, const QString& action, Done done);
    void setTextureResolution(QObject* context, const QString& action, Done done);
    // `action` is a PictureCompression name.
    void setPictureCompression(QObject* context, const QString& action, Done done);
    // `action` is a MediaIntegration name.
    void setMediaIntegration(QObject* context, const QString& action, Done done);
    // The folders of Wallpaper Engine scenes of the library, for the daemon to get ready in the background; `whole`
    // when they are every one, so that it may remove what it kept for others. A daemon too old to take them refuses.
    void prepareScenes(QObject* context, const QStringList& folders, bool whole, Done done);
    // Has the daemon forget what the scripts of the Wallpaper Engine scene in `folder` keep, on that screen and for every
    // screen. A daemon too old to keep anything refuses.
    void forgetSceneData(QObject* context, const QString& folder, const QString& connector, Done done);
    void setPreset(QObject* context, const Preset& preset, Done done);
    // `rate` 0 has the monitor follow the frame rate on every screen.
    void setScreenFrameRate(QObject* context, int monitorId, int rate, Done done);
    // `rate` is above 0. The daemon refuses a connector no monitor answers to.
    void setOutputRefreshRate(QObject* context, const QString& connector, double rate, Done done);
    // The WallpaperX plugin the running plasmashell has loaded: "none", "current", "outdated" (restarting Plasma
    // helps), "mismatched" (it would not) or "unknown" (could not be found out). The error covers a daemon too
    // old to say.
    void readPlasmaPlugin(QObject* context, std::function<void(std::expected<QString, QString>)> done);

signals:
    void statusChanged();
    // A GetStatus read landed, after statusChanged if it changed anything: also when it changed nothing,
    // which is how a caller learns a change it sent was refused or undone.
    void statusRead();
    // The daemon's name has a new owner: a daemon started, holding only what it had saved.
    void serviceStarted();

private:
    struct Bind {
        QPointer<QObject> context;
        QString connector;
        std::function<void(std::expected<int, QString>)> done;
    };

    QDBusMessage method(const char* name) const;
    // A call the daemon answers SavePending is sent again, a second apart, a few times before its
    // refusal is passed on: what it asked for stands, and only its save is late.
    void send(QObject* context, const QDBusMessage& message, int timeoutMs,
              std::function<void(std::expected<QDBusMessage, QString>)> onReply, int attempt = 1);
    // A change is read back on the daemon's ConfigChanged, which it sends after recording any change a
    // call makes, and its save (but for SetTextureResolution, saved after the reply), and before replying; so none
    // of these reads the status again itself.
    // SetWallpaperProperties announces nothing, and its caller reads again when it needs to.
    void sendCall(QObject* context, const QDBusMessage& message, Done done);
    // Sends a setting change; on success `record` writes it into the status shown. `timeoutMs`: callMs unless given.
    void sendSetting(QObject* context, const QDBusMessage& message, std::function<void()> record, Done done,
                     std::optional<int> timeoutMs = {});
    // A setting that is one action, by its setter's name on the bus and where the status holds it.
    void setChoice(QObject* context, const char* setter, std::optional<QString> DaemonStatus::*setting, const QString& action,
                   Done done, std::optional<int> timeoutMs = {});
    // Of any GetStatus answer, shown or not.
    void learn(const DaemonStatus& status);
    void bindNext();
    void finishBind(std::expected<int, QString> result);
    void settle(State state, QString reason, DaemonStatus status);
    // What a GetStatus read shows: Ready with it, or Unavailable with why it failed.
    void settleRead(std::expected<DaemonStatus, QString> status);

    QDBusConnection m_bus;
    QString m_service;
    DaemonTimeouts m_timeouts;
    State m_state = State::Loading;
    QString m_unavailableReason;
    DaemonStatus m_status;
    std::optional<bool> m_takesPictures;
    quint64 m_generation = 0;
    // The bind running is the front; the rest wait their turn.
    std::deque<Bind> m_binds;
};

} // namespace wallpaperx
