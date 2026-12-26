// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remembered_settings.h"

#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariant>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <expected>
#include <functional>
#include <optional>

namespace wallpaperx {

class DaemonClient;
class KScreenClient;
class LibraryManager;
class PlasmaController;
struct Wallpaper;

// Puts the wallpaper open in the library on the monitor selected in the picker, or on every monitor, keeps the selected
// monitor's copy of its settings in step while that monitor shows it, and sets the selected monitor's
// pause mode, sound and frame rate, and for every screen sound, frame rate and what another application
// being fullscreen or playing audio, a display's sleep or the battery does, and how Wallpaper Engine
// scenes are drawn.
//
// Apply asks the daemon first, which is what decides the picture, then Plasma, which only switches
// the desktop to the plugin that draws it. Every failure ends in a state with a sentence saying
// which half failed and why; but where the daemon was not running, only what was not done, which stays true once it is
// back: DaemonClient::unavailableReason() says the rest while it lasts. All four objects given must outlive this one.
//
// What each wallpaper last had on each screen is kept in `rememberedFile`, so a screen not showing the
// open wallpaper starts from what it last had there, or from its defaults.
class ApplyController : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Created by the application with the clients it should use.")
    Q_PROPERTY(Progress applyState READ applyState NOTIFY applyChanged)
    // What the running Apply is doing; once it ends, how it went, but only while the wallpaper and
    // screen it was for are the ones selected, any screen for one to every screen. Else empty.
    Q_PROPERTY(QString applyMessage READ applyMessage NOTIFY applyChanged)
    // Why Apply cannot run for what is selected now, or empty when it can.
    Q_PROPERTY(QString blockedReason READ blockedReason NOTIFY blockedReasonChanged)
    // Whether applyToEveryScreen() can run and would change what some screen shows: by what the daemon says, or as
    // Plasma last failed to switch the desktop there.
    Q_PROPERTY(bool canApplyToEveryScreen READ canApplyToEveryScreen NOTIFY everyScreenChanged)
    // The selected screen, while the open wallpaper's settings are kept in step on it; else empty.
    Q_PROPERTY(QString liveOutput READ liveOutput NOTIFY liveChanged)
    // Why the last change sent there was refused, or empty.
    Q_PROPERTY(QString liveError READ liveError NOTIFY liveChanged)
    // The last pause change, on whichever screen: one runs at a time.
    Q_PROPERTY(Progress pauseState READ pauseState NOTIFY pauseChanged)
    // Why the last pause change failed, while the screen it was for is selected; else empty.
    Q_PROPERTY(QString pauseMessage READ pauseMessage NOTIFY pauseChanged)
    // The mode being set while pauseState is Working and its screen is selected, else empty.
    Q_PROPERTY(QString pendingPauseMode READ pendingPauseMode NOTIFY pauseChanged)
    // The same three for the selected monitor's sound; the pending value is undefined while none is.
    Q_PROPERTY(Progress screenSoundState READ screenSoundState NOTIFY screenSoundChanged)
    Q_PROPERTY(QString screenSoundMessage READ screenSoundMessage NOTIFY screenSoundChanged)
    Q_PROPERTY(QVariant pendingScreenSound READ pendingScreenSound NOTIFY screenSoundChanged)
    // And for sound on every screen, whichever is selected.
    Q_PROPERTY(Progress soundState READ soundState NOTIFY soundChanged)
    Q_PROPERTY(QString soundMessage READ soundMessage NOTIFY soundChanged)
    Q_PROPERTY(QVariant pendingSound READ pendingSound NOTIFY soundChanged)
    // And for the frame rate on every screen, and the selected monitor's own (0 for following it).
    Q_PROPERTY(Progress frameRateState READ frameRateState NOTIFY frameRateChanged)
    Q_PROPERTY(QString frameRateMessage READ frameRateMessage NOTIFY frameRateChanged)
    Q_PROPERTY(QVariant pendingFrameRate READ pendingFrameRate NOTIFY frameRateChanged)
    Q_PROPERTY(Progress screenFrameRateState READ screenFrameRateState NOTIFY screenFrameRateChanged)
    Q_PROPERTY(QString screenFrameRateMessage READ screenFrameRateMessage NOTIFY screenFrameRateChanged)
    Q_PROPERTY(QVariant pendingScreenFrameRate READ pendingScreenFrameRate NOTIFY screenFrameRateChanged)
    // And for what every screen does while another application is fullscreen.
    Q_PROPERTY(Progress otherAppFullscreenState READ otherAppFullscreenState NOTIFY otherAppFullscreenChanged)
    Q_PROPERTY(QString otherAppFullscreenMessage READ otherAppFullscreenMessage NOTIFY otherAppFullscreenChanged)
    Q_PROPERTY(QVariant pendingOtherAppFullscreen READ pendingOtherAppFullscreen NOTIFY otherAppFullscreenChanged)
    // And while another application plays audio.
    Q_PROPERTY(Progress otherAppAudioState READ otherAppAudioState NOTIFY otherAppAudioChanged)
    Q_PROPERTY(QString otherAppAudioMessage READ otherAppAudioMessage NOTIFY otherAppAudioChanged)
    Q_PROPERTY(QVariant pendingOtherAppAudio READ pendingOtherAppAudio NOTIFY otherAppAudioChanged)
    // And while its display is asleep.
    Q_PROPERTY(Progress displayAsleepState READ displayAsleepState NOTIFY displayAsleepChanged)
    Q_PROPERTY(QString displayAsleepMessage READ displayAsleepMessage NOTIFY displayAsleepChanged)
    Q_PROPERTY(QVariant pendingDisplayAsleep READ pendingDisplayAsleep NOTIFY displayAsleepChanged)
    // And while the computer runs on battery.
    Q_PROPERTY(Progress onBatteryState READ onBatteryState NOTIFY onBatteryChanged)
    Q_PROPERTY(QString onBatteryMessage READ onBatteryMessage NOTIFY onBatteryChanged)
    Q_PROPERTY(QVariant pendingOnBattery READ pendingOnBattery NOTIFY onBatteryChanged)
    // And for how Wallpaper Engine scenes are drawn, and a preset of that and the frame rate.
    Q_PROPERTY(Progress postProcessingState READ postProcessingState NOTIFY postProcessingChanged)
    Q_PROPERTY(QString postProcessingMessage READ postProcessingMessage NOTIFY postProcessingChanged)
    Q_PROPERTY(QVariant pendingPostProcessing READ pendingPostProcessing NOTIFY postProcessingChanged)
    Q_PROPERTY(Progress textureResolutionState READ textureResolutionState NOTIFY textureResolutionChanged)
    Q_PROPERTY(QString textureResolutionMessage READ textureResolutionMessage NOTIFY textureResolutionChanged)
    Q_PROPERTY(QVariant pendingTextureResolution READ pendingTextureResolution NOTIFY textureResolutionChanged)
    Q_PROPERTY(Progress pictureCompressionState READ pictureCompressionState NOTIFY pictureCompressionChanged)
    Q_PROPERTY(QString pictureCompressionMessage READ pictureCompressionMessage NOTIFY pictureCompressionChanged)
    Q_PROPERTY(QVariant pendingPictureCompression READ pendingPictureCompression NOTIFY pictureCompressionChanged)
    Q_PROPERTY(Progress mediaIntegrationState READ mediaIntegrationState NOTIFY mediaIntegrationChanged)
    Q_PROPERTY(QString mediaIntegrationMessage READ mediaIntegrationMessage NOTIFY mediaIntegrationChanged)
    Q_PROPERTY(QVariant pendingMediaIntegration READ pendingMediaIntegration NOTIFY mediaIntegrationChanged)
    Q_PROPERTY(Progress presetState READ presetState NOTIFY presetChanged)
    Q_PROPERTY(QString presetMessage READ presetMessage NOTIFY presetChanged)
    Q_PROPERTY(QVariant pendingPreset READ pendingPreset NOTIFY presetChanged)
    // While the selected screen shows the wallpaper open in the library and the daemon decodes parts or all of it on
    // the processor, a sentence saying so; else empty.
    Q_PROPERTY(QString processorNotice READ processorNotice NOTIFY processorNoticeChanged)
    // While the wallpaper open in the library is a scene the daemon has built on some screen and does not
    // draw all of, a sentence saying what it leaves out; else empty. The selected screen's answer where that shows it.
    Q_PROPERTY(QString partlySupportedNotice READ partlySupportedNotice NOTIFY shownNoticeChanged)
    // Found the same way: a sentence once the open scene has asked to keep what is chosen inside it, which nothing does.
    Q_PROPERTY(QString choicesForgottenNotice READ choicesForgottenNotice NOTIFY shownNoticeChanged)
    // And one while some settings of the open scene are not offered or change nothing, known of some before any screen shows it.
    Q_PROPERTY(QString settingsLeftOutNotice READ settingsLeftOutNotice NOTIFY shownNoticeChanged)
    // While the selected screen shows the open scene drawn with other screens' settings than its own, a
    // sentence saying so and why; else empty.
    Q_PROPERTY(QString settingsNotAppliedNotice READ settingsNotAppliedNotice NOTIFY shownNoticeChanged)
    // While the selected screen shows the open scene from its own pictures though compressed copies are wanted, a
    // sentence saying so and why; else empty.
    Q_PROPERTY(QString picturesNotCompressedNotice READ picturesNotCompressedNotice NOTIFY shownNoticeChanged)
    // While the selected screen shows the open scene without a picture or video chosen for it, or with one that stands still though it
    // would move, a sentence saying so and why; else empty.
    Q_PROPERTY(QString picturesNotShownNotice READ picturesNotShownNotice NOTIFY shownNoticeChanged)
    // While the selected screen holds the open wallpaper and the daemon could not draw it there, a sentence
    // saying so with the daemon's reason; else empty.
    Q_PROPERTY(QString failedNotice READ failedNotice NOTIFY shownNoticeChanged)

public:
    // Idle: nothing asked yet. Working: a request is running; another is not accepted. Done and
    // Failed: the last one finished, the message says how.
    enum class Progress { Idle, Working, Done, Failed };
    Q_ENUM(Progress)

    ApplyController(KScreenClient& kscreen, LibraryManager& library, DaemonClient& daemon, PlasmaController& plasma,
                    QString rememberedFile, QObject* parent = nullptr);

    Progress applyState() const { return m_apply; }
    QString applyMessage() const;
    QString blockedReason() const;
    bool canApplyToEveryScreen() const;
    QString liveOutput() const { return m_live ? m_live->connector : QString(); }
    QString liveError() const { return m_liveError; }
    Progress pauseState() const { return m_pause.state; }
    QString pauseMessage() const { return messageOf(m_pause); }
    QString pendingPauseMode() const { return pendingOf(m_pause).toString(); }
    Progress screenSoundState() const { return m_screenSound.state; }
    QString screenSoundMessage() const { return messageOf(m_screenSound); }
    QVariant pendingScreenSound() const { return pendingOf(m_screenSound); }
    Progress soundState() const { return m_sound.state; }
    QString soundMessage() const { return messageOf(m_sound); }
    QVariant pendingSound() const { return pendingOf(m_sound); }
    Progress frameRateState() const { return m_frameRate.state; }
    QString frameRateMessage() const { return messageOf(m_frameRate); }
    QVariant pendingFrameRate() const { return pendingOf(m_frameRate); }
    Progress screenFrameRateState() const { return m_screenFrameRate.state; }
    QString screenFrameRateMessage() const { return messageOf(m_screenFrameRate); }
    QVariant pendingScreenFrameRate() const { return pendingOf(m_screenFrameRate); }
    Progress otherAppFullscreenState() const { return m_otherAppFullscreen.state; }
    QString otherAppFullscreenMessage() const { return messageOf(m_otherAppFullscreen); }
    QVariant pendingOtherAppFullscreen() const { return pendingOf(m_otherAppFullscreen); }
    Progress otherAppAudioState() const { return m_otherAppAudio.state; }
    QString otherAppAudioMessage() const { return messageOf(m_otherAppAudio); }
    QVariant pendingOtherAppAudio() const { return pendingOf(m_otherAppAudio); }
    Progress displayAsleepState() const { return m_displayAsleep.state; }
    QString displayAsleepMessage() const { return messageOf(m_displayAsleep); }
    QVariant pendingDisplayAsleep() const { return pendingOf(m_displayAsleep); }
    Progress onBatteryState() const { return m_onBattery.state; }
    QString onBatteryMessage() const { return messageOf(m_onBattery); }
    QVariant pendingOnBattery() const { return pendingOf(m_onBattery); }
    Progress postProcessingState() const { return m_postProcessing.state; }
    QString postProcessingMessage() const { return messageOf(m_postProcessing); }
    QVariant pendingPostProcessing() const { return pendingOf(m_postProcessing); }
    Progress textureResolutionState() const { return m_textureResolution.state; }
    QString textureResolutionMessage() const { return messageOf(m_textureResolution); }
    QVariant pendingTextureResolution() const { return pendingOf(m_textureResolution); }
    Progress pictureCompressionState() const { return m_pictureCompression.state; }
    QString pictureCompressionMessage() const { return messageOf(m_pictureCompression); }
    QVariant pendingPictureCompression() const { return pendingOf(m_pictureCompression); }
    Progress mediaIntegrationState() const { return m_mediaIntegration.state; }
    QString mediaIntegrationMessage() const { return messageOf(m_mediaIntegration); }
    QVariant pendingMediaIntegration() const { return pendingOf(m_mediaIntegration); }
    Progress presetState() const { return m_preset.state; }
    QString presetMessage() const { return messageOf(m_preset); }
    QVariant pendingPreset() const { return pendingOf(m_preset); }
    QString processorNotice() const;
    QString partlySupportedNotice() const;
    QString choicesForgottenNotice() const;
    QString settingsLeftOutNotice() const;
    QString settingsNotAppliedNotice() const;
    QString picturesNotCompressedNotice() const;
    QString picturesNotShownNotice() const;
    QString failedNotice() const;

    // Does nothing while blockedReason() is not empty or an Apply is running.
    Q_INVOKABLE void apply();
    // Apply on every selectable monitor, with the values the controls hold now. One that refuses keeps none of the
    // others from it. Does nothing unless canApplyToEveryScreen().
    Q_INVOKABLE void applyToEveryScreen();
    // Sets the selected monitor's pause mode, one of the daemon's four names. Does nothing while a
    // change is running, with no monitor selected, or for any other name. Fails at once for a
    // monitor the daemon cannot be given.
    Q_INVOKABLE void setPauseMode(const QString& mode);
    // Switches sound on or off on the selected monitor, under the same rules.
    Q_INVOKABLE void setScreenSound(bool on);
    // Switches sound on or off for every screen. Does nothing while a change is running.
    Q_INVOKABLE void setSound(bool on);
    // Sets the frame rate on every screen, a setting isFrameRate() takes. Does nothing while a change
    // is running, or for any other.
    Q_INVOKABLE void setFrameRate(int rate);
    // Sets the selected monitor's frame rate, as setFrameRate() takes it or 0 to follow the one on every
    // screen, under setPauseMode's rules.
    Q_INVOKABLE void setScreenFrameRate(int rate);
    // Sets what every screen does while another application is fullscreen, an OtherAppAction name. Does
    // nothing while a change is running, or for any other name.
    Q_INVOKABLE void setOtherAppFullscreen(const QString& action);
    // The same while another application plays audio, an OtherAudioAction name.
    Q_INVOKABLE void setOtherAppAudio(const QString& action);
    // The same while its display is asleep, a DisplayAsleepAction name.
    Q_INVOKABLE void setDisplayAsleep(const QString& action);
    // The same while the computer runs on battery, a BatteryAction name.
    Q_INVOKABLE void setOnBattery(const QString& action);
    // The same for how Wallpaper Engine scenes are drawn, a PostProcessing name and a TextureResolution one.
    Q_INVOKABLE void setPostProcessing(const QString& action);
    Q_INVOKABLE void setTextureResolution(const QString& action);
    // And whether their pictures are drawn compressed, a PictureCompression name.
    Q_INVOKABLE void setPictureCompression(const QString& action);
    // And whether they show the music playing, a MediaIntegration name.
    Q_INVOKABLE void setMediaIntegration(const QString& action);
    // Sets the frame rate on every screen and the post-processing, as the Preset of this name has them.
    Q_INVOKABLE void setPreset(const QString& name);
    // Has the daemon look again at the files chosen for the open wallpaper on the selected screen, though no value differs: one chosen
    // again may be another by now, or there again.
    Q_INVOKABLE void sendAgain();
    // Forgets why the last change of each setting for every screen failed, as read. One still running keeps its own.
    Q_INVOKABLE void forgetEveryScreenFailures();

signals:
    void applyChanged();
    // The daemon took the wallpaper `filePath` for the screen `connector`, whatever Plasma answers next.
    void wallpaperSet(const QString& filePath, const QString& connector);
    void blockedReasonChanged();
    void everyScreenChanged();
    void liveChanged();
    void pauseChanged();
    void screenSoundChanged();
    void soundChanged();
    void frameRateChanged();
    void screenFrameRateChanged();
    void otherAppFullscreenChanged();
    void otherAppAudioChanged();
    void displayAsleepChanged();
    void onBatteryChanged();
    void postProcessingChanged();
    void textureResolutionChanged();
    void pictureCompressionChanged();
    void mediaIntegrationChanged();
    void presetChanged();
    void processorNoticeChanged();
    void shownNoticeChanged();

private:
    // A setting change, one at a time per setting: how the last one went, the connector it was for
    // unless the setting is every screen's, and the value it sets.
    struct Change {
        bool everyScreen = false;
        Progress state = Progress::Idle;
        QString message;
        QString output;
        QVariant value;
        // Counts a global setting's changes: only the answer to the latest settles it.
        quint64 attempt = 0;
    };
    // An Apply that failed on `screens`, by the names the user knows: at the daemon, or, once that held the wallpaper,
    // at Plasma.
    struct ApplyFailure {
        enum class At { Daemon, Plasma };
        At at;
        QString why;
        QStringList screens;
    };
    using ChangeSignal = void (ApplyController::*)();

    // What a change shows applies only while its screen is selected.
    bool forSelected(const Change& change) const;
    QString messageOf(const Change& change) const { return forSelected(change) ? change.message : QString(); }
    QVariant pendingOf(const Change& change) const
    {
        return change.state == Progress::Working && forSelected(change) ? change.value : QVariant();
    }
    void settle(Change& change, ChangeSignal changed, Progress state, QString message);
    // Sends a setting for every screen; `what` is the sentence saying it was not changed.
    void changeGlobalSetting(Change& change, ChangeSignal changed, const QVariant& value, const QString& what,
                             std::function<void(std::function<void(std::expected<void, QString>)>)> send);
    // The same for one that is an action's name, which does nothing for any other name; `set` is its setter.
    template <class Action>
    void changeChoice(Change& change, ChangeSignal changed, const QString& action, const QString& what,
                      void (DaemonClient::*set)(QObject*, const QString&, std::function<void(std::expected<void, QString>)>));
    // Binds the selected monitor and hands its id to `send`; `what` names the setting in a failure.
    void changeScreenSetting(Change& change, ChangeSignal changed, const QVariant& value, const QString& what,
                             std::function<void(int monitorId, std::function<void(std::expected<void, QString>)>)> send);

    // A wallpaper on a screen, and the keys of its settings that take a picture or video of the user's own (sendable()).
    struct Pair {
        QString connector;
        QString wallpaperPath;
        QStringList pictureKeys;
    };
    // The selected screen showing the open wallpaper, as an Apply put it there or GetStatus says it is:
    // the wallpaper's values follow there while both stay selected and each status read still shows it there.
    struct Live {
        quint64 id = 0;
        // The library's path for it, and the type and file the daemon is given.
        QString wallpaperPath;
        QString type;
        QString assetPath;
        QString connector;
        int monitorId = -1;
        // As Pair's.
        QStringList pictureKeys;
        // What the daemon last accepted for it, as the controls hold it. Nothing once a restarted daemon
        // may hold another wallpaper there, and the next send then sets the wallpaper itself with the values;
        // until a status read shows it there again, which then stands for it.
        std::optional<QVariantMap> sent;

        Pair pair() const { return {connector, wallpaperPath, pictureKeys}; }
    };
    // Values for a screen, every one the controls held, with the link they were asked on.
    struct Queued {
        Live live;
        QVariantMap values;
        // Though the daemon has them (sendAgain()).
        bool again = false;
    };
    // A property send in flight to one screen, and the latest values asked for there meanwhile, which a
    // link ended since does not lose unless its screen is shown to hold something else, or an Apply there
    // is about to put something else or has put its values there.
    struct InFlight {
        Queued now;
        std::optional<Queued> next;
    };

    // Why the open wallpaper can be applied nowhere now, or empty.
    QString wallpaperBlock() const;
    // Whether the daemon says `connector` shows `open` with `values`, every one it has, and drew it.
    bool holdsOpen(const QString& connector, const Wallpaper& open, const QVariantMap& values) const;
    void applyTo(const QStringList& connectors);
    // The Apply on `connector`, named `where` when it was asked for, has ended, `failure` the refusal, if any; the last
    // one settles the whole.
    void endApplyOn(const QString& connector, const QString& title, const QString& where,
                    std::optional<ApplyFailure> failure);
    // Leaving Working follows the selection again, which an Apply to it held back.
    void settleApply(Progress state, QString message);
    // Gives `live` a new id and links it, unless another wallpaper or screen is selected by now.
    void startLive(Live live);
    // Ends the link when the status read shows its screen holding another wallpaper, or, while the daemon is
    // known to hold the link's values, not showing its wallpaper there; then linkSelected().
    void followStatus();
    // Ends the link, if any. The controls keep their values until linkSelected() starts a draft.
    void unlink();
    // Whether the status read says `link`'s screen no longer holds what the link stands for: another
    // wallpaper there, or its connector naming another monitor; or, while the daemon is known to hold the
    // link's values, its wallpaper not there.
    bool contradicted(const Live& link) const;
    // Ends the link unless it is the selected screen's and the open wallpaper's; links a selected screen
    // GetStatus says shows the open wallpaper, and shows that screen's values in the controls. Not while
    // this app's own Apply there may make GetStatus stale. A send of ours to that screen for the open
    // wallpaper links it at once, with the values it sets; one for another link waits for the read after
    // it. Otherwise the controls start a draft for the next Apply there from what the pair last had,
    // unless they already hold one for that screen and wallpaper.
    void linkSelected();
    // Keep: a remembered value the open wallpaper refuses stays, unless the controls hold another for its
    // key. Forget: dropped too, for a Reset to defaults.
    enum class Refused { Keep, Forget };
    // Records the controls' values as the selected pair's, once linkSelected() has made them its.
    void remember(Refused refused = Refused::Keep);
    // Records them as `connector`'s for `open`, the open wallpaper.
    void rememberOn(const QString& connector, const Wallpaper& open, Refused refused);
    // Shows what the daemon holds for the open wallpaper on `connector`, `values`, in the controls, but the remembered pictures where it
    // was not given them. Returns those it can be given now, by key, as it holds them.
    QVariantMap adopt(const QString& connector, const Wallpaper& open, QVariantMap values);
    // An Apply of that wallpaper there is running.
    bool applying(const QString& connector, const QString& wallpaperPath) const;
    // The selected screen and the open wallpaper, once the controls hold their values.
    std::optional<Pair> selectedPair() const;
    // By key, every picture the daemon may hold there: m_heldBack's, else the one remembered.
    QVariantMap mayHold(const Pair& of) const;
    // Has m_heldBack hold those, but where the only one is the user's choice.
    void noteMayHold(const Pair& of, QVariantMap may);
    // Before `values` are sent, which the daemon may take without this app hearing of it; `holds`: what it is known to hold now.
    void noteSending(const Pair& to, const std::optional<QVariantMap>& holds, const QVariantMap& values);
    // The daemon has said that it holds these.
    void noteHolds(const Pair& on, const QVariantMap& holds);
    void sendLive();
    // Sends `whole`, as far as the daemon can be sent it, to `to`'s screen: by monitor once that is known to hold the wallpaper, else by
    // wallpaper.
    void sendTo(const Live& to, const QVariantMap& whole);

    KScreenClient& m_kscreen;
    LibraryManager& m_library;
    DaemonClient& m_daemon;
    PlasmaController& m_plasma;

    Progress m_apply = Progress::Idle;
    QString m_applyMessage;
    // What the last Apply was for: the wallpaper's path and the connectors, those of them it has not ended on, and how
    // it failed on others.
    QString m_applyWallpaper;
    QStringList m_applyOutputs;
    QStringList m_applying;
    QList<ApplyFailure> m_applyFailures;
    // The connectors whose desktop Plasma did not switch when last asked to, until it does.
    QSet<QString> m_notSwitched;
    std::optional<Live> m_live;
    // The screen and wallpaper the controls hold values for, linked or not.
    struct DraftFor {
        QString connector;
        QString wallpaperPath;
        bool operator==(const DraftFor&) const = default;
    };
    std::optional<DraftFor> m_draftFor;
    RememberedSettings m_remembered;
    // By key, for each picture of a wallpaper on a screen that the daemon is not known to have as the user chose it (m_remembered has
    // that), every one it may hold by this app's doing: the one it held as the user chose, and those sent to it since without an
    // answer. On disk, as either program may be stopped meanwhile. One of them held when next seen, the choice goes to it; any other
    // was chosen elsewhere since, and stands.
    RememberedSettings m_heldBack;
    // The user chose for the selected pair before the daemon was read, or while an Apply there ran: whatever it is found to hold is older.
    bool m_choseUnread = false;
    quint64 m_lastLiveId = 0;
    // By monitor id: one send at a time to each screen.
    QHash<int, InFlight> m_sending;
    QString m_liveError;
    Change m_pause;
    Change m_screenSound;
    Change m_sound{true};
    Change m_frameRate{true};
    Change m_screenFrameRate;
    Change m_otherAppFullscreen{true};
    Change m_otherAppAudio{true};
    Change m_displayAsleep{true};
    Change m_onBattery{true};
    Change m_postProcessing{true};
    Change m_textureResolution{true};
    Change m_pictureCompression{true};
    Change m_mediaIntegration{true};
    // Runs out when the daemon has not answered a texture change in time.
    QTimer m_texturesLate;
    Change m_preset{true};
};

} // namespace wallpaperx
