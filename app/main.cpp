// SPDX-License-Identifier: GPL-3.0-or-later

#include "daemon/apply_controller.h"
#include "daemon/daemon_client.h"
#include "daemon/refresh_rate_reporter.h"
#include "daemon/remembered_settings.h"
#include "kde/kscreen_client.h"
#include "kde/kscreen_source.h"
#include "kde/plasma_controller.h"
#include "kde/plasma_update.h"
#include "library/importer.h"
#include "library/library_manager.h"
#include "library/preview_image_provider.h"
#include "library_shelf.h"
#include "setup/first_run_setup.h"
#include "single_instance.h"

#include <QDBusConnection>
#include <QDir>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QIcon>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQuickStyle>
#include <QSocketNotifier>
#include <QTimer>
#include <QUrl>
#include <QWindow>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <optional>
#include <utility>
#include <variant>

#include <malloc.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr const char* kUsage = "Usage: wallpaperx [FILE...]\n"
                               "Imports each FILE into the wallpaper library, into the running WallpaperX if there is one: a .wpx,\n"
                               "a video, a picture, or a Wallpaper Engine wallpaper's folder or its project.json. Everything is\n"
                               "copied.\n";

// The connector name of the screen to choose, from Plasma's settings page (backend/kde/kpackage/contents/ui/config.qml).
// The environment, not an option: kstart starts the desktop entry, whose command it cannot add to, and an app that does
// not know the variable still opens.
constexpr const char* kScreenVariable = "WALLPAPERX_SCREEN";

struct Help {};
struct Refused {
    QByteArray argument;
    const char* why = "";
};
// The files named, absolute, as the bytes they were given in: a path need not be UTF-8, and
// QCoreApplication::arguments() would decode it lossily.
using CommandLine = std::variant<QList<QByteArray>, Help, Refused>;

// Nothing when it cannot be found, as when it has been removed.
std::optional<QByteArray> currentDirectory()
{
    QByteArray here(PATH_MAX, Qt::Uninitialized);
    if (::getcwd(here.data(), size_t(here.size())) == nullptr) {
        return std::nullopt;
    }
    here.truncate(qsizetype(std::strlen(here.constData())));
    return here;
}

// `arguments` excludes the program name. --help anywhere before "--" wins over an argument
// refused, so its exit status never depends on what else was given.
CommandLine parseCommandLine(const QList<QByteArray>& arguments)
{
    QList<QByteArray> files;
    std::optional<Refused> refused;
    bool options = true;
    const std::optional<QByteArray> here = currentDirectory();
    for (const QByteArray& argument : arguments) {
        if (options && argument == "--") {
            options = false;
        } else if (options && (argument == "--help" || argument == "-h")) {
            return Help{};
        } else if (options && argument.startsWith('-') && argument.size() > 1) {
            refused = refused.value_or(Refused{argument, "not an option wallpaperx takes"});
        } else if (options && argument.startsWith("file:")) {
            if (auto path = wallpaperx::localPathOfFileUrl(QUrl::fromEncoded(argument))) {
                files.append(std::move(*path));
            } else {
                refused = refused.value_or(Refused{argument, "not a file on this computer"});
            }
        } else if (argument.startsWith('/')) {
            files.append(argument);
        } else if (here) {
            files.append(*here + '/' + argument);
        } else {
            refused = refused.value_or(Refused{argument, "a relative path, and the current folder cannot be found"});
        }
    }
    if (refused) {
        return *refused;
    }
    return files;
}

// Hyprland has no minimised state and ignores the request. xdg-shell's wm_capabilities would say so for any
// compositor, but Qt keeps them to itself.
bool desktopMinimises()
{
    for (const QByteArray& desktop : qgetenv("XDG_CURRENT_DESKTOP").split(':')) {
        if (desktop.compare("Hyprland", Qt::CaseInsensitive) == 0) {
            return false;
        }
    }
    return true;
}

int signalWriteFd = -1;

void reportSignal(int)
{
    const int saved = errno;
    const char byte = 0;
    [[maybe_unused]] const ssize_t written = ::write(signalWriteFd, &byte, 1);
    errno = saved;
}

// SIGTERM (as at logout), SIGINT and SIGHUP end the event loop, so main() unwinds and what is built there
// writes what it holds, settings not yet saved among them. The same signal again ends the process at
// once; a different one does not.
void quitOnSignals(QCoreApplication& app)
{
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, fds) != 0) {
        qWarning("wallpaperx: socketpair failed (%s), so a logout may lose the last second's setting changes",
                 std::strerror(errno));
        return;
    }
    signalWriteFd = fds[1];
    auto* notifier = new QSocketNotifier(fds[0], QSocketNotifier::Read, &app);
    QObject::connect(notifier, &QSocketNotifier::activated, &app, [notifier] {
        // The byte stays unread; disabled, the notifier does not report it again.
        notifier->setEnabled(false);
        QCoreApplication::quit();
    });
    struct sigaction action {};
    action.sa_handler = reportSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART | SA_RESETHAND;
    for (const int quitting : {SIGTERM, SIGINT, SIGHUP}) {
        ::sigaction(quitting, &action, nullptr);
    }
}

} // namespace

int main(int argc, char* argv[])
{
    // A block this large, as a preview's file can be, goes back to the system when it is freed. By itself glibc raises that
    // size to the largest block freed so far, and keeps what is smaller for the thread that had it. The second is twice the
    // first, as glibc sets it.
    ::mallopt(M_MMAP_THRESHOLD, 256 << 10);
    ::mallopt(M_TRIM_THRESHOLD, 512 << 10);

    // Qt takes its own options (-reverse, -platform X, ...) out of argv and knows no "--", so it is
    // shown only what comes before one; it rewrites nothing past the count it is given.
    const int operandsAt = int(std::find_if(argv + 1, argv + argc, [](const char* a) { return std::strcmp(a, "--") == 0; }) - argv);
    // Referenced by QGuiApplication for its whole life.
    int qtArgc = operandsAt;
    QGuiApplication app(qtArgc, argv);
    QGuiApplication::setApplicationName(QStringLiteral("wallpaperx"));
    QGuiApplication::setApplicationDisplayName(QStringLiteral("WallpaperX"));
    QGuiApplication::setDesktopFileName(QStringLiteral("com.wallpaperx.app"));

    QList<QByteArray> arguments;
    for (int i = 1; i < qtArgc; ++i) {
        arguments.append(argv[i]);
    }
    for (int i = operandsAt; i < argc; ++i) {
        arguments.append(argv[i]);
    }
    const CommandLine commandLine = parseCommandLine(arguments);
    if (std::holds_alternative<Help>(commandLine)) {
        std::fputs(kUsage, stdout);
        return 0;
    }
    if (const auto* refused = std::get_if<Refused>(&commandLine)) {
        std::fprintf(stderr, "wallpaperx: %s is %s.\n%s", refused->argument.constData(), refused->why, kUsage);
        return 2;
    }
    const auto* files = std::get_if<QList<QByteArray>>(&commandLine);

    const QString askedScreen = qEnvironmentVariable(kScreenVariable);
    // Not for the programs this one starts.
    qunsetenv(kScreenVariable);

    wallpaperx::ApplicationService service;
    switch (const auto claim = wallpaperx::claimOrHandOver(QDBusConnection::sessionBus(), service, *files, askedScreen);
            claim.result) {
    case wallpaperx::Claim::Result::First:
        break;
    case wallpaperx::Claim::Result::HandedOver:
        return 0;
    case wallpaperx::Claim::Result::HandOverFailed:
        std::fprintf(stderr, "wallpaperx: WallpaperX is already running but did not answer: %s\n",
                     qUtf8Printable(claim.problem));
        return 1;
    case wallpaperx::Claim::Result::Alone:
        qWarning("wallpaperx: running without a single-instance guard: %s", qUtf8Printable(claim.problem));
        break;
    }

    quitOnSignals(app);
    // Declared before the engine so they outlive every binding that reads them.
    wallpaperx::KScreenClient kscreen(wallpaperx::systemKScreenSource(QDBusConnection::sessionBus()));
    const QString libraryDirectory = wallpaperx::defaultLibraryDirectory();
    using wallpaperx::LibraryManager;
    LibraryManager library(wallpaperx::wallpapersDirectory(libraryDirectory), LibraryManager::kSettleMs,
                           LibraryManager::kPollMs, LibraryManager::Watching::Inotify, LibraryManager::kHoldMs,
                           wallpaperx::defaultSteamRoots());
    wallpaperx::Importer importer(libraryDirectory, wallpaperx::wallpapersDirectory(libraryDirectory));
    importer.setWallpapers([&library] {
        return library.state() == LibraryManager::State::Loading ? std::nullopt : std::optional(library.wallpapers());
    });
    QObject::connect(&library, &LibraryManager::stateChanged, &importer, &wallpaperx::Importer::wallpapersListed);
    QObject::connect(&importer, &wallpaperx::Importer::imported, &library, &wallpaperx::LibraryManager::reveal);
    wallpaperx::DaemonClient daemon(QDBusConnection::sessionBus());
    wallpaperx::PlasmaController plasma(QDBusConnection::sessionBus());
    wallpaperx::ApplyController applier(kscreen, library, daemon, plasma, wallpaperx::defaultRememberedSettingsFile());
    wallpaperx::LibraryShelf shelf(library, daemon, wallpaperx::defaultLibraryShelfFile());
    QObject::connect(&applier, &wallpaperx::ApplyController::wallpaperSet, &shelf, &wallpaperx::LibraryShelf::noteSet);
    wallpaperx::RefreshRateReporter refreshRates(kscreen, daemon);
    // The daemon gets the library's scenes ready in the background: told after every scan, and when it starts.
    // Each telling has it go over every scene again, so the signals of one turn of the event loop -- a scan
    // emits two -- are told once, and a change of state alone tells only a list that differs from the last.
    struct ScenesTold {
        QStringList folders;
        bool whole = false;
        bool operator==(const ScenesTold&) const = default;
    };
    std::optional<ScenesTold> scenesTold;
    bool scenesQueued = false;
    const auto tellScenes = [&library, &daemon, &scenesTold, &scenesQueued] {
        scenesQueued = false;
        if (library.state() != LibraryManager::State::Ready) return;
        ScenesTold now{{}, library.problems().isEmpty()};
        for (const wallpaperx::Wallpaper& wallpaper : library.wallpapers()) {
            if (wallpaper.type == u"scene" && wallpaper.usable()) now.folders.append(wallpaper.filePath);
        }
        if (now == scenesTold) return;
        scenesTold = now;
        daemon.prepareScenes(&daemon, now.folders, now.whole, [&scenesTold, sent = now](std::expected<void, QString> done) {
            if (done) return;
            qWarning("wallpaperx: the daemon was not given the library's scenes: %s", qUtf8Printable(done.error()));
            // So the next signal tells it again, unless another list was sent since.
            if (scenesTold == sent) scenesTold.reset();
        });
    };
    // `anew`: told even when the list is the same, as its scenes or the daemon may not be.
    const auto queueScenes = [&daemon, &scenesTold, &scenesQueued, tellScenes](bool anew) {
        if (anew) scenesTold.reset();
        if (std::exchange(scenesQueued, true)) return;
        QTimer::singleShot(0, &daemon, tellScenes);
    };
    QObject::connect(&library, &LibraryManager::wallpapersChanged, &daemon, [queueScenes] { queueScenes(true); });
    QObject::connect(&library, &LibraryManager::stateChanged, &daemon, [queueScenes] { queueScenes(false); });
    QObject::connect(&daemon, &wallpaperx::DaemonClient::serviceStarted, &library, [queueScenes] { queueScenes(true); });
    wallpaperx::PlasmaUpdate plasmaUpdate(QDBusConnection::sessionBus(), daemon);

    const wallpaperx::SetupPaths setupPaths = wallpaperx::SetupPaths::forThisApp();
    constexpr auto buildKind = WALLPAPERX_RELEASE_BUILD ? wallpaperx::BuildKind::Release : wallpaperx::BuildKind::Source;
    wallpaperx::FirstRunSetup setup(QDBusConnection::sessionBus(), setupPaths,
                                    wallpaperx::setupVersion(QStringLiteral(WALLPAPERX_APP_VERSION), buildKind, setupPaths.bundle),
                                    QProcessEnvironment::systemEnvironment());
    QObject::connect(&setup, &wallpaperx::FirstRunSetup::finished, &plasmaUpdate, &wallpaperx::PlasmaUpdate::check);
    // A package manager may have replaced the plugin meanwhile.
    QObject::connect(&app, &QGuiApplication::applicationStateChanged, &plasmaUpdate, [&plasmaUpdate](Qt::ApplicationState state) {
        if (state == Qt::ApplicationActive) plasmaUpdate.check();
    });

    // The app's own look whatever the desktop's: Plasma's platform theme would otherwise give its own style. Its fonts
    // are registered before any window reads the theme, which picks each family once.
    const QDir fonts(QStringLiteral(":/wallpaperx/fonts"));
    const QStringList fontFiles = fonts.entryList(QDir::Files);
    if (fontFiles.isEmpty()) {
        qWarning("wallpaperx: no bundled font was built in; the theme falls back to installed ones");
    }
    for (const QString& font : fontFiles) {
        if (QFontDatabase::addApplicationFont(fonts.filePath(font)) < 0) {
            qWarning("wallpaperx: the bundled font %s could not be loaded; the theme falls back to an installed one",
                     qUtf8Printable(font));
        }
    }
    // For where the desktop does not find it by the desktop file's name, as in a build not installed.
    QIcon icon;
    const QDir icons(QStringLiteral(":/wallpaperx/icon"));
    for (const QString& size : icons.entryList(QDir::Files)) {
        icon.addFile(icons.filePath(size));
    }
    QGuiApplication::setWindowIcon(icon);
    QQuickStyle::setStyle(QStringLiteral("WallpaperXStyle"));
    QQmlApplicationEngine engine;
    engine.addImageProvider(QString::fromLatin1(wallpaperx::kPreviewProviderId), new wallpaperx::PreviewImageProvider);
    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed, &app,
                     [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    // The window this load made; nothing when it made none, which objectCreationFailed then ends the app for.
    const auto load = [&engine](const char* type, const QVariantMap& properties) -> QWindow* {
        const qsizetype before = engine.rootObjects().size();
        engine.setInitialProperties(properties);
        engine.loadFromModule("WallpaperX", type);
        return engine.rootObjects().size() > before ? qobject_cast<QWindow*>(engine.rootObjects().constLast()) : nullptr;
    };
    const QVariantMap mainProperties{{QStringLiteral("kscreen"), QVariant::fromValue(&kscreen)},
                                     {QStringLiteral("library"), QVariant::fromValue(&library)},
                                     {QStringLiteral("shelf"), QVariant::fromValue(&shelf)},
                                     {QStringLiteral("importer"), QVariant::fromValue(&importer)},
                                     {QStringLiteral("daemon"), QVariant::fromValue(&daemon)},
                                     {QStringLiteral("applier"), QVariant::fromValue(&applier)},
                                     {QStringLiteral("plasmaUpdate"), QVariant::fromValue(&plasmaUpdate)},
                                     {QStringLiteral("canMinimise"), desktopMinimises()}};
    const auto setupProperties = [&setup](bool blocking) {
        return QVariantMap{{QStringLiteral("setup"), QVariant::fromValue(&setup)}, {QStringLiteral("blocking"), blocking},
                           {QStringLiteral("canMinimise"), desktopMinimises()}};
    };
    // The window a launch handing its files over raises.
    QPointer<QWindow> front;
    switch (setup.need()) {
    case wallpaperx::FirstRunSetup::Need::UpToDate:
    case wallpaperx::FirstRunSetup::Need::NotBundled:
        front = load("Main", mainProperties);
        break;
    case wallpaperx::FirstRunSetup::Need::FirstRun: {
        QPointer<QWindow> progress = load("Setup", setupProperties(true));
        front = progress;
        QObject::connect(&setup, &wallpaperx::FirstRunSetup::finished, &app, [&, progress] {
            // A progress window closed during the run was the user quitting.
            if (setup.state() != wallpaperx::FirstRunSetup::State::Done || front != progress || !progress || !progress->isVisible()) return;
            QWindow* const main = load("Main", mainProperties);
            if (main == nullptr) return;
            front = main;
            // Hidden, not deleted: the engine owns its root objects.
            if (progress) progress->close();
        });
        setup.start();
        break;
    }
    case wallpaperx::FirstRunSetup::Need::Update: {
        front = load("Main", mainProperties);
        // Silent unless it fails; then shown beside the main window, never in its way.
        QObject::connect(&setup, &wallpaperx::FirstRunSetup::finished, &app, [&, problem = QPointer<QWindow>()]() mutable {
            if (setup.state() == wallpaperx::FirstRunSetup::State::Done) return;
            // Every window closed during the run was the user quitting; the next launch runs setup again.
            if (!(front && front->isVisible()) && !(problem && problem->isVisible())) return;
            if (problem) {
                problem->show();
            } else {
                problem = load("Setup", setupProperties(false));
            }
        });
        setup.start();
        break;
    }
    }

    service.setHandler([&front, &importer, &kscreen](const QStringList& paths, const QByteArray& activationToken,
                                                     const QString& screen) {
        for (const QString& path : paths) {
            importer.importPath(path);
        }
        kscreen.ask(screen);
        QWindow* window = front;
        if (window == nullptr) {
            return;
        }
        // Qt's Wayland plugin raises the window with this token once, then clears it.
        if (!activationToken.isEmpty()) {
            qputenv("XDG_ACTIVATION_TOKEN", activationToken);
        }
        window->show();
        window->raise();
        window->requestActivate();
    });

    for (const QByteArray& file : *files) {
        importer.importPath(wallpaperx::decodeFileName(file));
    }
    kscreen.ask(askedScreen);
    kscreen.refresh();
    daemon.refresh();
    plasmaUpdate.check();
    library.rescan();
    importer.rescan();
    return QGuiApplication::exec();
}
