// SPDX-License-Identifier: GPL-3.0-or-later

#include "apply_controller.h"

#include "daemon_client.h"
#include "dbus_reply.h"
#include "kscreen_client.h"
#include "library_manager.h"
#include "plasma_controller.h"
#include "we_unmet.h"

#include <QFileInfo>
#include <QLocale>
#include <QScopeGuard>

#include <algorithm>
#include <memory>
#include <utility>

namespace wallpaperx {

namespace {

// Why the daemon would refuse `connector` as a screen's name, or empty. QtDBus sends it as UTF-8.
QString outputRefusal(const QString& connector)
{
    if (connector.toUtf8().size() > kMaxOutputNameBytes) {
        return ApplyController::tr("WallpaperX cannot use this monitor: its connector name is longer than the %1 bytes "
                                   "the WallpaperX service accepts.")
            .arg(kMaxOutputNameBytes);
    }
    return {};
}

// `sentence`, which stays up after the daemon is back, and `why`, unless that is only true until then.
QString withReason(const QString& sentence, const QString& why)
{
    return why == DaemonClient::notRunning() ? sentence : sentence + u' ' + why;
}

bool shows(const DaemonStatus::Shown& shown, const QString& type, const QString& path)
{
    return shown.path == path && shown.type == type;
}

// The monitor `status` says `connector` answers to, while it shows the file `path` of `type` there.
std::optional<int> showing(const DaemonStatus& status, const QString& connector, const QString& type,
                          const QString& path)
{
    const auto id = status.outputs.constFind(connector);
    if (id == status.outputs.cend()) {
        return std::nullopt;
    }
    const auto shown = status.wallpapers.constFind(*id);
    if (shown == status.wallpapers.cend() || !shows(*shown, type, path)) {
        return std::nullopt;
    }
    return *id;
}

// Every value `wallpaper` shows with once given `values`: what they leave out, or it refuses, at its default.
QVariantMap wholeValues(const Wallpaper& wallpaper, const QVariantMap& values)
{
    QVariantMap whole = wallpaper.defaultValues();
    // Pause has no default in defaultValues(), which the daemon is sent; unpaused is its default here.
    if (const QString paused = QString::fromLatin1(kPausedKey); wallpaper.accept(paused, false)) {
        whole.insert(paused, false);
    }
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        if (const auto value = wallpaper.accept(it.key(), it.value())) {
            whole.insert(it.key(), *value);
        }
    }
    return whole;
}

// Of its settings that take a picture or video of the user's own.
QStringList pictureKeysOf(const Wallpaper& wallpaper)
{
    QStringList keys;
    for (const WallpaperProperty& property : wallpaper.properties) {
        if (property.type == WallpaperProperty::Type::Picture) {
            keys.append(property.key);
        }
    }
    return keys;
}

// `values` as a daemon can be sent them: one that takes no pictures, without those.
QVariantMap sendable(bool takesPictures, const QStringList& pictureKeys, QVariantMap values)
{
    if (!takesPictures) {
        for (const QString& key : pictureKeys) {
            values.remove(key);
        }
    }
    return values;
}

// Empty for none, given or not.
QString pictureIn(const QVariantMap& values, const QString& key)
{
    return values.value(key).toString();
}

// The monitors a wallpaper can be set on, by connector.
QStringList settableOutputs(const KScreenClient& kscreen)
{
    QStringList outputs;
    for (const Monitor& monitor : kscreen.monitors()) {
        if (monitor.selectable()) {
            outputs.append(monitor.outputName);
        }
    }
    return outputs;
}

// The wallpaper open in the library, if it is a scene and the daemon can be asked of it.
std::optional<Wallpaper> openScene(const LibraryManager& library, const DaemonClient& daemon)
{
    Wallpaper open = library.selectedWallpaper();
    if (daemon.state() != DaemonClient::State::Ready || !open.usable() || open.type != u"scene") {
        return std::nullopt;
    }
    return open;
}

using SceneNote = QString DaemonStatus::Shown::*;

// What the daemon says in `note` of the selected screen, while it shows the scene open in the library; else empty.
QString selectedSceneNote(const LibraryManager& library, const DaemonClient& daemon, const KScreenClient& kscreen, SceneNote note)
{
    const auto open = openScene(library, daemon);
    if (!open) {
        return {};
    }
    const DaemonStatus& status = daemon.status();
    const auto id = showing(status, kscreen.selectedOutput(), open->type, open->assetPath);
    return id ? clamped(status.wallpapers.value(*id).*note) : QString();
}

// What it says there of the scene open in the library: of the selected screen where it has built the scene for that, or else of
// the first that has something to say. Each note on its own, as screens differ in each.
QString openSceneNote(const LibraryManager& library, const DaemonClient& daemon, const KScreenClient& kscreen, SceneNote note)
{
    const auto open = openScene(library, daemon);
    if (!open) {
        return {};
    }
    const DaemonStatus& status = daemon.status();
    if (const auto id = showing(status, kscreen.selectedOutput(), open->type, open->assetPath)) {
        if (const DaemonStatus::Shown shown = status.wallpapers.value(*id); shown.sceneBuilt) {
            return shown.*note;
        }
    }
    std::optional<int> first;
    for (auto it = status.wallpapers.cbegin(); it != status.wallpapers.cend(); ++it) {
        const bool says = shows(*it, open->type, open->assetPath) && !((*it).*note).isEmpty();
        if (says && (!first || it.key() < *first)) {
            first = it.key();
        }
    }
    return first ? status.wallpapers.value(*first).*note : QString();
}

} // namespace

ApplyController::ApplyController(KScreenClient& kscreen, LibraryManager& library, DaemonClient& daemon,
                                 PlasmaController& plasma, QString rememberedFile, QObject* parent)
    : QObject(parent)
    , m_kscreen(kscreen)
    , m_library(library)
    , m_daemon(daemon)
    , m_plasma(plasma)
    , m_remembered(rememberedFile)
    , m_heldBack(QFileInfo(rememberedFile).path() + QStringLiteral("/held-back-pictures.json"))
{
    connect(&m_library, &LibraryManager::selectionChanged, this, [this] {
        linkSelected();
        emit blockedReasonChanged();
        emit applyChanged();
        emit processorNoticeChanged();
        emit shownNoticeChanged();
    });
    connect(&m_library, &LibraryManager::propertyValuesChanged, this, [this] {
        // Before it is sent, which may not come to pass. A draft for a screen the service shows something else on is owed to nobody.
        std::optional<Pair> pair = m_live ? m_live->pair() : selectedPair();
        if (!m_live && pair && m_daemon.state() == DaemonClient::State::Ready && !applying(pair->connector, pair->wallpaperPath)) {
            pair.reset();
        }
        if (pair) {
            const QVariantMap before = m_remembered.values(pair->connector, pair->wallpaperPath);
            const QVariantMap may = mayHold(*pair);
            remember();
            m_choseUnread = !m_live && (m_choseUnread || before != m_remembered.values(pair->connector, pair->wallpaperPath));
            noteMayHold(*pair, may);
        } else {
            remember();
        }
        sendLive();
    });
    // Whatever canApplyToEveryScreen() is read from. A new selection in the library comes through applyChanged.
    connect(&m_library, &LibraryManager::propertyValuesChanged, this, &ApplyController::everyScreenChanged);
    connect(&m_kscreen, &KScreenClient::monitorsChanged, this, &ApplyController::everyScreenChanged);
    connect(&m_daemon, &DaemonClient::statusChanged, this, &ApplyController::everyScreenChanged);
    connect(this, &ApplyController::applyChanged, this, &ApplyController::everyScreenChanged);
    connect(&m_library, &LibraryManager::propertyValuesReset, this, [this] {
        remember(Refused::Forget);
        const Wallpaper open = m_library.selectedWallpaper();
        if (open.type != u"scene" || !selectedPair()) {
            return;
        }
        // As Wallpaper Engine's Reset does. Not told where it fails: the settings, which the button names, are reset all the same.
        m_daemon.forgetSceneData(this, open.assetPath, m_kscreen.selectedOutput(), [](std::expected<void, QString>) {});
    });
    connect(&m_daemon, &DaemonClient::serviceStarted, this, [this] {
        if (m_live) {
            // A new id, so a reply from the daemon that went away records nothing. What it holds is known once its
            // status is read (followStatus()): a wallpaper sent again would be an apply, which starts a scene over.
            m_live->id = ++m_lastLiveId;
            m_live->sent.reset();
            if (!m_liveError.isEmpty()) {
                m_liveError.clear();
                emit liveChanged();
            }
        }
    });
    connect(&m_kscreen, &KScreenClient::selectionChanged, this, [this] {
        linkSelected();
        emit blockedReasonChanged();
        emit applyChanged();
        emit pauseChanged();
        emit screenSoundChanged();
        emit screenFrameRateChanged();
        emit processorNoticeChanged();
        emit shownNoticeChanged();
    });
    connect(&m_daemon, &DaemonClient::statusChanged, this, &ApplyController::blockedReasonChanged);
    connect(&m_daemon, &DaemonClient::statusChanged, this, &ApplyController::processorNoticeChanged);
    connect(&m_daemon, &DaemonClient::statusChanged, this, &ApplyController::shownNoticeChanged);
    connect(&m_daemon, &DaemonClient::statusRead, this, &ApplyController::followStatus);
    m_texturesLate.setSingleShot(true);
    m_texturesLate.setInterval(m_daemon.texturesMs());
    connect(&m_texturesLate, &QTimer::timeout, this, [this] {
        // Another can be asked for from here on. The answer to this one, if it comes, replaces the sentence.
        if (m_textureResolution.state == Progress::Working) {
            settle(m_textureResolution, &ApplyController::textureResolutionChanged, Progress::Failed,
                   tr("The WallpaperX service has not finished changing the texture resolution: it is still at it, or it "
                      "does not answer."));
        }
    });
}

QString ApplyController::applyMessage() const
{
    const bool here = m_applyOutputs.size() > 1 || m_applyOutputs.contains(m_kscreen.selectedOutput());
    const bool selected = m_library.selectedPath() == m_applyWallpaper && here;
    return m_apply == Progress::Working || selected ? m_applyMessage : QString();
}

bool ApplyController::forSelected(const Change& change) const
{
    return change.everyScreen || m_kscreen.selectedOutput() == change.output;
}

QString ApplyController::wallpaperBlock() const
{
    const Wallpaper wallpaper = m_library.selectedWallpaper();
    if (!wallpaper.usable()) {
        return tr("Open a wallpaper to apply it.");
    }
    if (wallpaper.type == u"shader") {
        return tr("WallpaperX cannot draw shader wallpapers yet, so this one cannot be applied.");
    }
    // A usable folder's path is valid UTF-8 (readFolderAt), as the bus requires.
    if (wallpaper.assetPath.isEmpty()) {
        return tr("This wallpaper has no file on disk to show.");
    }
    return m_daemon.isAway() ? m_daemon.unavailableReason() : QString();
}

QString ApplyController::blockedReason() const
{
    if (const QString block = wallpaperBlock(); !block.isEmpty()) {
        return block;
    }
    if (m_kscreen.selectedOutput().isEmpty()) {
        return tr("Choose a screen at the top to set it on.");
    }
    return outputRefusal(m_kscreen.selectedOutput());
}

bool ApplyController::holdsOpen(const QString& connector, const Wallpaper& open, const QVariantMap& values) const
{
    const DaemonStatus& status = m_daemon.status();
    const auto id = showing(status, connector, open.type, open.assetPath);
    if (!id) {
        return false;
    }
    const DaemonStatus::Shown shown = status.wallpapers.value(*id);
    return shown.lastError.isEmpty()
           && sendable(m_daemon.takesPictures().value_or(true), pictureKeysOf(open), wholeValues(open, shown.properties)) == values;
}

bool ApplyController::canApplyToEveryScreen() const
{
    if (m_apply == Progress::Working || !wallpaperBlock().isEmpty()) {
        return false;
    }
    const Wallpaper open = m_library.selectedWallpaper();
    const QVariantMap values = sendable(m_daemon.takesPictures().value_or(true), pictureKeysOf(open),
                                        wholeValues(open, m_library.propertyValues()));
    return std::ranges::any_of(settableOutputs(m_kscreen), [&](const QString& connector) {
        return outputRefusal(connector).isEmpty()
               && (m_notSwitched.contains(connector) || !holdsOpen(connector, open, values));
    });
}

void ApplyController::apply()
{
    if (m_apply != Progress::Working && blockedReason().isEmpty()) {
        applyTo({m_kscreen.selectedOutput()});
    }
}

void ApplyController::applyToEveryScreen()
{
    if (canApplyToEveryScreen()) {
        applyTo(settableOutputs(m_kscreen));
    }
}

void ApplyController::applyTo(const QStringList& connectors)
{
    const Wallpaper wallpaper = m_library.selectedWallpaper();
    const QVariantMap whole = m_library.sentValues();
    const QString title = wallpaper.displayTitle();

    // Values queued on a link that has ended there would land after this Apply, on what it puts there.
    for (InFlight& inFlight : m_sending) {
        if (inFlight.next && connectors.contains(inFlight.next->live.connector) &&
            !(m_live && inFlight.next->live.id == m_live->id)) {
            inFlight.next.reset();
        }
    }
    // What is live stays live until this Apply takes effect (startLive): until then the daemon still
    // shows it there.
    m_applyWallpaper = wallpaper.filePath;
    m_applyOutputs = connectors;
    m_applying = connectors;
    m_applyFailures.clear();
    settleApply(Progress::Working, connectors.size() > 1
                                       ? tr("Applying %1 to every screen…").arg(title)
                                       : tr("Applying %1 to %2…").arg(title, m_kscreen.screenName(connectors.first())));
    for (const QString& connector : connectors) {
        const QString where = m_kscreen.screenName(connector);
        const auto refused = [this, title, connector, where](ApplyFailure::At at, const QString& why) {
            endApplyOn(connector, title, where, ApplyFailure{at, why, {where}});
        };
        if (const QString refusal = outputRefusal(connector); !refusal.isEmpty()) {
            refused(ApplyFailure::At::Daemon, refusal);
            continue;
        }
        // Its own from here, as the selected screen's are already: chosen before the daemon answers, it shows these.
        const QVariantMap before = m_remembered.values(connector, wallpaper.filePath);
        rememberOn(connector, wallpaper, Refused::Keep);
        const QVariantMap given = m_remembered.values(connector, wallpaper.filePath);
        // Refused, it has back what it had, unless they were edited there meanwhile.
        const auto refusedByDaemon = [=, this](const QString& why) {
            if (before != given && m_remembered.values(connector, wallpaper.filePath) == given) {
                m_remembered.remember(connector, wallpaper.filePath, before);
                if (m_draftFor == DraftFor{connector, wallpaper.filePath}) {
                    // The controls hold what it was given: endApplyOn() starts them afresh.
                    m_draftFor.reset();
                }
            }
            refused(ApplyFailure::At::Daemon, why);
        };
        m_daemon.bindMonitor(this, connector, [=, this](std::expected<int, QString> monitorId) {
            if (!monitorId) {
                refusedByDaemon(monitorId.error());
                return;
            }
            // Known by now, from the read bindMonitor() makes, unless the daemon was started again since: then its wallpaper
            // is sent whole, as this app was made for, and refused in words by an older one.
            const Live there{0, wallpaper.filePath, wallpaper.type, wallpaper.assetPath, connector, *monitorId, pictureKeysOf(wallpaper), {}};
            const QVariantMap values = sendable(m_daemon.takesPictures().value_or(true), there.pictureKeys, whole);
            // What it shows there until it takes these, as far as is known.
            const auto shows = showing(m_daemon.status(), connector, wallpaper.type, wallpaper.assetPath);
            const QVariantMap heldBack = m_heldBack.values(connector, wallpaper.filePath);
            noteSending(there.pair(), shows ? std::optional(m_daemon.status().wallpapers.value(*shows).properties) : std::nullopt, values);
            m_daemon.setWallpaper(this, wallpaper.type, wallpaper.assetPath, *monitorId, values,
                                  [=, this, id = *monitorId](std::expected<void, QString> set) {
                if (!set) {
                    // Older than the choice this Apply gave, so back with it, or neither where it was edited meanwhile.
                    if (m_remembered.values(connector, wallpaper.filePath) == given) {
                        m_heldBack.remember(connector, wallpaper.filePath, heldBack);
                    }
                    refusedByDaemon(set.error());
                    return;
                }
                // The daemon holds this Apply's values there now, so nothing queued for that screen before it may
                // land after it, the current link's included: startLive() queues the controls' values afresh.
                for (auto inFlight = m_sending.begin(); inFlight != m_sending.end(); ++inFlight) {
                    if (inFlight->next && (inFlight.key() == id || inFlight->next->live.connector == connector)) {
                        inFlight->next.reset();
                    }
                }
                // Live from here: the daemon holds the wallpaper whatever Plasma answers.
                noteHolds(there.pair(), values);
                Live live = there;
                live.sent = values;
                startLive(std::move(live));
                emit wallpaperSet(wallpaper.filePath, connector);
                m_plasma.activate(this, connector, [=, this](std::expected<int, QString> switched) {
                    if (!switched) {
                        m_notSwitched.insert(connector);
                        refused(ApplyFailure::At::Plasma, switched.error());
                        return;
                    }
                    m_notSwitched.remove(connector);
                    endApplyOn(connector, title, where, std::nullopt);
                });
            });
        });
    }
}

void ApplyController::endApplyOn(const QString& connector, const QString& title, const QString& where,
                                 std::optional<ApplyFailure> failure)
{
    if (failure) {
        // Screens that failed alike are named together.
        const auto alike = std::ranges::find_if(m_applyFailures, [&](const ApplyFailure& other) {
            return other.at == failure->at && other.why == failure->why;
        });
        if (alike != m_applyFailures.end()) {
            alike->screens += failure->screens;
        } else {
            m_applyFailures.append(*std::move(failure));
        }
    }
    m_applying.removeOne(connector);
    if (!m_applying.isEmpty()) {
        // Chosen meanwhile, it was not linked while this could make GetStatus stale.
        linkSelected();
        return;
    }
    if (m_applyFailures.isEmpty()) {
        settleApply(Progress::Done, m_applyOutputs.size() > 1 ? tr("%1 is on every screen.").arg(title)
                                                              : tr("%1 is on %2.").arg(title, where));
        return;
    }
    QStringList sentences;
    for (const ApplyFailure& failed : std::as_const(m_applyFailures)) {
        const QString sentence = failed.at == ApplyFailure::At::Daemon
            ? tr("%1 was not applied to %2.")
            : tr("WallpaperX has %1 ready for %2, but the desktop there was not switched to WallpaperX.");
        sentences.append(withReason(sentence.arg(title, QLocale().createSeparatedList(failed.screens)), failed.why));
    }
    settleApply(Progress::Failed, sentences.join(u'\n'));
}

void ApplyController::setPauseMode(const QString& mode)
{
    if (!isPauseMode(mode)) {
        return;
    }
    changeScreenSetting(m_pause, &ApplyController::pauseChanged, mode, tr("The pause setting"),
                        [this, mode](int monitorId, DaemonClient::Done done) {
                            m_daemon.setPause(this, monitorId, mode, std::move(done));
                        });
}

void ApplyController::setScreenSound(bool on)
{
    changeScreenSetting(m_screenSound, &ApplyController::screenSoundChanged, on, tr("The sound setting"),
                        [this, on](int monitorId, DaemonClient::Done done) {
                            m_daemon.setScreenSound(this, monitorId, on, std::move(done));
                        });
}

void ApplyController::setSound(bool on)
{
    changeGlobalSetting(m_sound, &ApplyController::soundChanged, on, tr("Sound was not changed for every screen."),
                        [this, on](DaemonClient::Done done) { m_daemon.setSound(this, on, std::move(done)); });
}

void ApplyController::setFrameRate(int rate)
{
    if (!isFrameRate(rate)) {
        return;
    }
    changeGlobalSetting(m_frameRate, &ApplyController::frameRateChanged, rate,
                        tr("The frame rate was not changed for every screen."),
                        [this, rate](DaemonClient::Done done) { m_daemon.setFrameRate(this, rate, std::move(done)); });
}

template <class Action>
void ApplyController::changeChoice(Change& change, ChangeSignal changed, const QString& action, const QString& what,
                                   void (DaemonClient::*set)(QObject*, const QString&, DaemonClient::Done))
{
    if (!actionFrom<Action>(action.toStdString())) {
        return;
    }
    changeGlobalSetting(change, changed, action, what,
                        [this, action, set](DaemonClient::Done done) { (m_daemon.*set)(this, action, std::move(done)); });
}

void ApplyController::setOtherAppFullscreen(const QString& action)
{
    changeChoice<OtherAppAction>(m_otherAppFullscreen, &ApplyController::otherAppFullscreenChanged, action,
                                 tr("What a fullscreen application does was not changed."),
                                 &DaemonClient::setOtherAppFullscreen);
}

void ApplyController::setOtherAppAudio(const QString& action)
{
    changeChoice<OtherAudioAction>(m_otherAppAudio, &ApplyController::otherAppAudioChanged, action,
                                   tr("What another application's audio does was not changed."),
                                   &DaemonClient::setOtherAppAudio);
}

void ApplyController::setDisplayAsleep(const QString& action)
{
    changeChoice<DisplayAsleepAction>(m_displayAsleep, &ApplyController::displayAsleepChanged, action,
                                      tr("What the wallpapers do while a display is asleep was not changed."),
                                      &DaemonClient::setDisplayAsleep);
}

void ApplyController::setOnBattery(const QString& action)
{
    changeChoice<BatteryAction>(m_onBattery, &ApplyController::onBatteryChanged, action,
                                tr("What the wallpapers do on battery was not changed."), &DaemonClient::setOnBattery);
}

void ApplyController::setPostProcessing(const QString& action)
{
    changeChoice<PostProcessing>(m_postProcessing, &ApplyController::postProcessingChanged, action,
                                 tr("Post-processing was not changed."), &DaemonClient::setPostProcessing);
}

void ApplyController::setTextureResolution(const QString& action)
{
    if (m_textureResolution.state == Progress::Working) {
        return;
    }
    changeChoice<TextureResolution>(m_textureResolution, &ApplyController::textureResolutionChanged, action,
                                    tr("The texture resolution was not changed."), &DaemonClient::setTextureResolution);
    if (m_textureResolution.state == Progress::Working) {
        m_texturesLate.start();
    }
}

void ApplyController::setPictureCompression(const QString& action)
{
    changeChoice<PictureCompression>(m_pictureCompression, &ApplyController::pictureCompressionChanged, action,
                                     tr("Picture compression was not changed."), &DaemonClient::setPictureCompression);
}

void ApplyController::setMediaIntegration(const QString& action)
{
    changeChoice<MediaIntegration>(m_mediaIntegration, &ApplyController::mediaIntegrationChanged, action,
                                   tr("Whether scenes show the music playing was not changed."), &DaemonClient::setMediaIntegration);
}

void ApplyController::setPreset(const QString& name)
{
    const Preset* preset = presetNamed(name.toStdString());
    if (!preset) {
        return;
    }
    changeGlobalSetting(m_preset, &ApplyController::presetChanged, name, tr("The preset was not set."),
                        [this, preset](DaemonClient::Done done) { m_daemon.setPreset(this, *preset, std::move(done)); });
}

void ApplyController::forgetEveryScreenFailures()
{
    const std::pair<Change*, ChangeSignal> settings[] = {
        {&m_sound, &ApplyController::soundChanged},
        {&m_frameRate, &ApplyController::frameRateChanged},
        {&m_otherAppFullscreen, &ApplyController::otherAppFullscreenChanged},
        {&m_otherAppAudio, &ApplyController::otherAppAudioChanged},
        {&m_displayAsleep, &ApplyController::displayAsleepChanged},
        {&m_onBattery, &ApplyController::onBatteryChanged},
        {&m_preset, &ApplyController::presetChanged},
        {&m_postProcessing, &ApplyController::postProcessingChanged},
        {&m_textureResolution, &ApplyController::textureResolutionChanged},
        {&m_pictureCompression, &ApplyController::pictureCompressionChanged},
        {&m_mediaIntegration, &ApplyController::mediaIntegrationChanged},
    };
    for (const auto& [change, changed] : settings) {
        if (change->state == Progress::Failed) {
            settle(*change, changed, Progress::Idle, {});
        }
    }
}

void ApplyController::setScreenFrameRate(int rate)
{
    if (rate != 0 && !isFrameRate(rate)) {
        return;
    }
    changeScreenSetting(m_screenFrameRate, &ApplyController::screenFrameRateChanged, rate, tr("The frame rate"),
                        [this, rate](int monitorId, DaemonClient::Done done) {
                            m_daemon.setScreenFrameRate(this, monitorId, rate, std::move(done));
                        });
}

QString ApplyController::processorNotice() const
{
    const DaemonStatus& status = m_daemon.status();
    const auto monitorId = status.outputs.constFind(m_kscreen.selectedOutput());
    const QString assetPath = m_library.selectedWallpaper().assetPath;
    if (m_daemon.state() != DaemonClient::State::Ready || monitorId == status.outputs.cend() || assetPath.isEmpty()) {
        return {};
    }
    const auto use = status.onProcessor.constFind(*monitorId);
    if (use == status.onProcessor.cend() || use->path != assetPath) {
        return {};
    }
    if (use->share == DaemonStatus::OnProcessor::Share::All) {
        return tr("Your graphics card can't decode this video, so WallpaperX will use the processor for all of it, "
                  "which costs more power.");
    }
    return tr("Parts of this video can't be played by your graphics card, so WallpaperX will use the processor for "
              "them, which costs more power. Re-saving the video with a video editor usually fixes this.");
}

QString ApplyController::partlySupportedNotice() const
{
    QString sentence = clamped(openSceneNote(m_library, m_daemon, m_kscreen, &DaemonStatus::Shown::partlySupported), kMaxSceneSentenceLength);
    if (sentence.isEmpty()) {
        return {};
    }
    // The daemon's sentence starts in lower case ("partly supported, not drawn yet: effects, particles").
    sentence[0] = sentence[0].toUpper();
    return sentence.endsWith(u'.') ? sentence : sentence + u'.';
}

QString ApplyController::choicesForgottenNotice() const
{
    return clamped(openSceneNote(m_library, m_daemon, m_kscreen, &DaemonStatus::Shown::choicesForgotten));
}

QString ApplyController::settingsLeftOutNotice() const
{
    const Wallpaper open = m_library.selectedWallpaper();
    if (open.usable() && open.settingsLeftOut()) {
        return QString::fromUtf8(we::kSettingsLeftOut);
    }
    return clamped(openSceneNote(m_library, m_daemon, m_kscreen, &DaemonStatus::Shown::settingsLeftOut));
}

QString ApplyController::settingsNotAppliedNotice() const
{
    const QString note = selectedSceneNote(m_library, m_daemon, m_kscreen, &DaemonStatus::Shown::settingsNotApplied);
    if (note.isEmpty()) {
        return {};
    }
    return tr("This screen shows the scene as the other screens showing it do. The WallpaperX service says: %1")
        .arg(note);
}

QString ApplyController::picturesNotShownNotice() const
{
    return selectedSceneNote(m_library, m_daemon, m_kscreen, &DaemonStatus::Shown::picturesNotShown);
}

QString ApplyController::picturesNotCompressedNotice() const
{
    const QString note = selectedSceneNote(m_library, m_daemon, m_kscreen, &DaemonStatus::Shown::picturesNotCompressed);
    if (note.isEmpty()) {
        return {};
    }
    return tr("This screen shows the scene's pictures uncompressed, because their compressed copies could not be "
              "used. The scene takes more graphics memory meanwhile. The WallpaperX service says: %1")
        .arg(note);
}

QString ApplyController::failedNotice() const
{
    const Wallpaper open = m_library.selectedWallpaper();
    const DaemonStatus& status = m_daemon.status();
    if (m_daemon.state() != DaemonClient::State::Ready || !open.usable()) {
        return {};
    }
    const auto id = showing(status, m_kscreen.selectedOutput(), open.type, open.assetPath);
    const QString error = id ? clamped(status.wallpapers.value(*id).lastError) : QString();
    if (error.isEmpty()) {
        return {};
    }
    return tr("WallpaperX could not show %1 on this screen. The WallpaperX service says: %2").arg(open.displayTitle(), error);
}

void ApplyController::changeGlobalSetting(Change& change, ChangeSignal changed, const QVariant& value,
                                          const QString& what,
                                          std::function<void(DaemonClient::Done)> send)
{
    if (change.state == Progress::Working) {
        return;
    }
    change.value = value;
    const quint64 attempt = ++change.attempt;
    settle(change, changed, Progress::Working, {});
    // `change` is a member, as in changeScreenSetting.
    send([this, &change, changed, what, attempt](std::expected<void, QString> set) {
        if (attempt != change.attempt) {
            return;
        }
        if (!set) {
            settle(change, changed, Progress::Failed, withReason(what, set.error()));
            return;
        }
        settle(change, changed, Progress::Done, {});
    });
}

void ApplyController::changeScreenSetting(
    Change& change, ChangeSignal changed, const QVariant& value, const QString& what,
    std::function<void(int monitorId, DaemonClient::Done)> send)
{
    const QString connector = m_kscreen.selectedOutput();
    if (change.state == Progress::Working || connector.isEmpty()) {
        return;
    }
    const QString where = m_kscreen.screenName(connector);
    change.output = connector;
    change.value = value;
    if (const QString refusal = outputRefusal(connector); !refusal.isEmpty()) {
        settle(change, changed, Progress::Failed, refusal);
        return;
    }
    settle(change, changed, Progress::Working, {});
    // `change` is a member, so it lives as long as the replies, which run only while this does.
    const auto fail = [this, &change, changed, what, where](const QString& why) {
        settle(change, changed, Progress::Failed, withReason(tr("%1 for %2 was not changed.").arg(what, where), why));
    };
    m_daemon.bindMonitor(this, connector,
                         [this, &change, changed, fail, send = std::move(send)](std::expected<int, QString> monitorId) {
        if (!monitorId) {
            fail(monitorId.error());
            return;
        }
        send(*monitorId, [this, &change, changed, fail](std::expected<void, QString> set) {
            if (!set) {
                fail(set.error());
                return;
            }
            settle(change, changed, Progress::Done, {});
        });
    });
}

void ApplyController::settleApply(Progress state, QString message)
{
    if (m_apply == state && m_applyMessage == message) {
        return;
    }
    const bool ended = m_apply == Progress::Working && state != Progress::Working;
    m_apply = state;
    m_applyMessage = std::move(message);
    emit applyChanged();
    if (ended) {
        linkSelected();
    }
}

void ApplyController::settle(Change& change, ChangeSignal changed, Progress state, QString message)
{
    change.state = state;
    change.message = std::move(message);
    emit (this->*changed)();
}

void ApplyController::startLive(Live live)
{
    live.id = ++m_lastLiveId;
    // Closed, or another screen selected, while the daemon was answering: the controls are that one's now.
    if (m_library.selectedPath() != live.wallpaperPath || m_kscreen.selectedOutput() != live.connector) {
        return;
    }
    m_live = std::move(live);
    m_liveError.clear();
    emit liveChanged();
    // Edited meanwhile.
    sendLive();
}

bool ApplyController::contradicted(const Live& link) const
{
    const DaemonStatus& status = m_daemon.status();
    if (showing(status, link.connector, link.type, link.assetPath) == link.monitorId) {
        return false;
    }
    // While the daemon may not hold the wallpaper there, an empty screen is what the next send fills;
    // only another wallpaper, or the connector naming another monitor, says otherwise.
    const auto id = status.outputs.constFind(link.connector);
    const bool replaced =
        id != status.outputs.cend() && (*id != link.monitorId || status.wallpapers.contains(*id));
    return link.sent || replaced;
}

void ApplyController::followStatus()
{
    // Values queued on a link would land on whatever its screen shows now, the link ended or not.
    const bool linkEnds = m_live && contradicted(*m_live);

    for (InFlight& inFlight : m_sending) {
        if (inFlight.next && (m_live && inFlight.next->live.id == m_live->id ? linkEnds
                                                                              : contradicted(inFlight.next->live))) {
            inFlight.next.reset();
        }
    }
    if (linkEnds) {
        unlink();
    } else if (m_live && !m_live->sent && !m_sending.contains(m_live->monitorId)) {
        // A daemon that started again, or a link whose wallpaper was being set again and failed. Where the screen
        // shows it, what it holds stands for what was sent, and the controls' difference goes by monitor. Where it
        // shows nothing, the wallpaper is set again, unless that is what failed: then the next edit tries it.
        const DaemonStatus& status = m_daemon.status();
        if (showing(status, m_live->connector, m_live->type, m_live->assetPath) == m_live->monitorId) {
            m_live->sent = status.wallpapers.value(m_live->monitorId).properties;
            sendLive();
        } else if (m_liveError.isEmpty()) {
            sendLive();
        }
    }
    linkSelected();
}

void ApplyController::unlink()
{
    if (m_live) {
        m_live.reset();
        m_liveError.clear();
        emit liveChanged();
    }
}

void ApplyController::linkSelected()
{
    const Wallpaper open = m_library.selectedWallpaper();
    const QString connector = m_kscreen.selectedOutput();
    if (m_live && open.usable() && m_live->wallpaperPath == open.filePath && m_live->connector == connector) {
        return;
    }

    unlink();
    // Whatever the controls end up holding is the pair's from here.
    const auto recorded = qScopeGuard([this] { remember(); });
    // Unlinked, the controls hold a draft for the selected screen and wallpaper: kept while both stay
    // selected, else started from what the pair last had. Nothing set on another screen carries over.
    const DraftFor selected{connector, open.filePath};
    const bool fresh = std::exchange(m_draftFor, selected) != selected;
    m_choseUnread = m_choseUnread && !fresh;
    const auto draft = [this, fresh, &selected] {
        if (fresh) {
            m_library.adoptPropertyValues(m_remembered.values(selected.connector, selected.wallpaperPath));
        }
    };
    if (!open.usable() || open.assetPath.isEmpty() || m_daemon.state() != DaemonClient::State::Ready) {
        draft();
        return;
    }
    // An Apply there links as it lands; the pair's values are what it sent and any edit made since.
    if (applying(connector, open.filePath)) {
        draft();
        return;
    }
    const DaemonStatus& status = m_daemon.status();
    if (const auto monitor = status.outputs.constFind(connector); monitor != status.outputs.cend()) {
        if (const auto inFlight = m_sending.constFind(*monitor); inFlight != m_sending.cend()) {
            // GetStatus may predate what lands there. A send for this wallpaper is the link going on, and the
            // controls show what it sets; for another, the read after it links.
            const Queued& latest = inFlight->next ? *inFlight->next : inFlight->now;
            const Live& link = latest.live;
            if (link.wallpaperPath == open.filePath && link.type == open.type && link.assetPath == open.assetPath &&
                link.connector == connector && !contradicted(link)) {
                m_library.adoptPropertyValues(latest.values);
                m_live = link;
                emit liveChanged();
            } else {
                draft();
            }
            return;
        }
    }
    const auto id = showing(status, connector, open.type, open.assetPath);
    if (!id) {
        m_heldBack.remember(connector, open.filePath, {});
        draft();
        return;
    }
    // Adopted while nothing is live, so the change sends nothing back.
    const QVariantMap owed = adopt(connector, open, status.wallpapers.value(*id).properties);
    const QStringList keys = pictureKeysOf(open);
    QVariantMap holds = sendable(m_daemon.takesPictures().value_or(true), keys, m_library.sentValues());
    holds.insert(owed);
    m_live = Live{++m_lastLiveId, open.filePath, open.type, open.assetPath, connector, *id, keys, std::move(holds)};
    emit liveChanged();
    // sendLive() goes by it.
    remember();
    sendLive();
}

QVariantMap ApplyController::adopt(const QString& connector, const Wallpaper& open, QVariantMap values)
{
    const bool takes = m_daemon.takesPictures().value_or(true);
    const QVariantMap heldBack = m_heldBack.values(connector, open.filePath);
    const QVariantMap remembered = m_remembered.values(connector, open.filePath);
    QVariantMap owed;
    for (const QString& key : pictureKeysOf(open)) {
        const QString holds = pictureIn(values, key);
        const QString chosen = pictureIn(remembered, key);
        const bool stands = !takes || (heldBack.contains(key) && (m_choseUnread || heldBack.value(key).toStringList().contains(holds)));
        if (!stands || chosen == holds) {
            continue;
        }
        values.insert(key, chosen);
        if (takes) {
            owed.insert(key, holds);
        }
    }
    m_choseUnread = false;
    m_library.adoptPropertyValues(values);
    return owed;
}

bool ApplyController::applying(const QString& connector, const QString& wallpaperPath) const
{
    return m_apply == Progress::Working && m_applying.contains(connector) && m_applyWallpaper == wallpaperPath;
}

std::optional<ApplyController::Pair> ApplyController::selectedPair() const
{
    const Wallpaper open = m_library.selectedWallpaper();
    const DraftFor selected{m_kscreen.selectedOutput(), open.filePath};
    if (m_draftFor != selected || selected.connector.isEmpty() || !open.usable()) {
        return std::nullopt;
    }
    return Pair{selected.connector, selected.wallpaperPath, pictureKeysOf(open)};
}

QVariantMap ApplyController::mayHold(const Pair& of) const
{
    const QVariantMap known = m_heldBack.values(of.connector, of.wallpaperPath);
    const QVariantMap remembered = m_remembered.values(of.connector, of.wallpaperPath);
    QVariantMap may;
    for (const QString& key : of.pictureKeys) {
        may.insert(key, known.contains(key) ? known.value(key).toStringList() : QStringList(pictureIn(remembered, key)));
    }
    return may;
}

void ApplyController::noteMayHold(const Pair& of, QVariantMap may)
{
    const QVariantMap remembered = m_remembered.values(of.connector, of.wallpaperPath);
    may.removeIf([&](const QVariantMap::iterator& it) { return it.value().toStringList() == QStringList(pictureIn(remembered, it.key())); });
    m_heldBack.remember(of.connector, of.wallpaperPath, may);
}

void ApplyController::noteSending(const Pair& to, const std::optional<QVariantMap>& holds, const QVariantMap& values)
{
    QVariantMap may = mayHold(to);
    for (auto it = may.begin(); it != may.end(); ++it) {
        QStringList list = it.value().toStringList();
        if (holds) {
            list.append(pictureIn(*holds, it.key()));
        }
        list.append(pictureIn(values, it.key()));
        list.removeDuplicates();
        it.value() = list;
    }
    noteMayHold(to, std::move(may));
}

void ApplyController::noteHolds(const Pair& on, const QVariantMap& holds)
{
    QVariantMap may;
    for (const QString& key : on.pictureKeys) {
        may.insert(key, QStringList(pictureIn(holds, key)));
    }
    noteMayHold(on, std::move(may));
}

void ApplyController::remember(Refused refused)
{
    if (const std::optional<Pair> pair = selectedPair()) {
        rememberOn(pair->connector, m_library.selectedWallpaper(), refused);
    }
}

void ApplyController::rememberOn(const QString& connector, const Wallpaper& open, Refused refused)
{
    QVariantMap changed = m_library.propertyValues();
    const QVariantMap defaults = wholeValues(open, {});
    changed.removeIf([&defaults](const QVariantMap::iterator& it) { return defaults.value(it.key()) == it.value(); });
    if (refused == Refused::Keep) {
        // Never in the controls, so they cannot say what it should be now.
        const QVariantMap held = m_remembered.values(connector, open.filePath);
        for (auto it = held.cbegin(); it != held.cend(); ++it) {
            if (!changed.contains(it.key()) && !open.accept(it.key(), it.value())) {
                changed.insert(it.key(), it.value());
            }
        }
    }
    m_remembered.remember(connector, open.filePath, changed);
}

void ApplyController::sendLive()
{
    if (!m_live) {
        return;
    }
    // One at a time to a screen, the latest values next: a slider moves faster than the daemon answers.
    if (const auto inFlight = m_sending.find(m_live->monitorId); inFlight != m_sending.end()) {
        inFlight->next = Queued{*m_live, m_library.sentValues(), inFlight->next && inFlight->next->again};
        return;
    }
    // Whether a daemon not read yet holds the wallpaper is for followStatus() to find, once it is.
    if (!m_live->sent && m_daemon.state() != DaemonClient::State::Ready) {
        return;
    }
    const QVariantMap whole = m_library.sentValues();
    if (const auto takes = m_daemon.takesPictures(); takes && sendable(*takes, m_live->pictureKeys, whole) == m_live->sent) {
        noteHolds(m_live->pair(), *m_live->sent);
        return;
    }
    sendTo(*m_live, whole);
}

void ApplyController::sendAgain()
{
    if (!m_live) {
        return;
    }
    if (const auto inFlight = m_sending.find(m_live->monitorId); inFlight != m_sending.end()) {
        inFlight->next = Queued{*m_live, m_library.sentValues(), true};
    } else if (m_live->sent) {
        const Live to = *m_live;
        const QVariantMap whole = m_library.sentValues();
        const bool differs = sendable(m_daemon.takesPictures().value_or(true), to.pictureKeys, whole) != to.sent;
        sendTo(to, whole);
        // The daemon takes only what it holds already for the same file chosen again.
        if (const auto sending = m_sending.find(to.monitorId); differs && sending != m_sending.end()) {
            sending->next = Queued{to, whole, true};
        }
    } else {
        sendLive();
    }
}

void ApplyController::sendTo(const Live& to, const QVariantMap& whole)
{
    m_sending.insert(to.monitorId, InFlight{Queued{to, whole}, std::nullopt});
    const quint64 id = to.id;
    const int monitorId = to.monitorId;
    // An accepted SetWallpaperWithProperties is read back on the daemon's ConfigChanged; SetWallpaperProperties
    // and a refused call are not.
    const bool announced = !to.sent;
    const auto done = [this, to, id, monitorId, announced](const QVariantMap& values, std::expected<void, QString> set) {
        if (set) {
            noteHolds(to.pair(), values);
        }
        if (m_live && m_live->id == id) {
            const QString error =
                set ? QString() : withReason(tr("A change was not applied to %1.").arg(m_live->connector), set.error());
            if (set) {
                m_live->sent = values;
            }
            if (m_liveError != error) {
                m_liveError = error;
                emit liveChanged();
            }
        }
        std::optional<Queued> next = m_sending.take(monitorId).next;
        if (next && set && next->live.id == id) {
            next->live.sent = values;
        } else if (next && !set) {
            next->again = false;
        }
        if (next && m_live && next->live.id == m_live->id) {
            next->again ? sendAgain() : sendLive();
        } else if (next && (next->again || sendable(m_daemon.takesPictures().value_or(true), next->live.pictureKeys, next->values) !=
                                               next->live.sent)) {
            // The link it was asked on has ended: its screen still gets the last values the user set there.
            sendTo(next->live, next->values);
        } else if (!announced || !set) {
            // A save the daemon could not queue is in its persistence health now; one it queued is
            // announced by PersistenceChanged once written.
            m_daemon.refresh();
        }
    };
    m_daemon.withTakesPictures(this, [this, to, whole, done](std::expected<bool, QString> takes) {
        if (!takes) {
            done({}, std::unexpected(takes.error()));
            return;
        }
        const QVariantMap values = sendable(*takes, to.pictureKeys, whole);
        noteSending(to.pair(), to.sent, values);
        const auto answered = [done, values](std::expected<void, QString> set) { done(values, std::move(set)); };
        if (to.sent) {
            m_daemon.setProperties(this, to.monitorId, values, answered);
        } else {
            // Addressed by wallpaper: a monitor addressed alone may hold another one now.
            m_daemon.setWallpaper(this, to.type, to.assetPath, to.monitorId, values, answered);
        }
    });
}

} // namespace wallpaperx
