// SPDX-License-Identifier: GPL-3.0-or-later

#include "file_picker.h"

#include "kde/dbus_reply.h"

#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusServiceWatcher>
#include <QGuiApplication>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTimer>

#ifdef WALLPAPERX_HAVE_KWINDOWSYSTEM
#include <KWaylandExtras>
#include <QFuture>
#endif

#include <utility>

namespace {

constexpr QLatin1StringView kPortal("org.freedesktop.portal.Desktop");
constexpr QLatin1StringView kPortalPath("/org/freedesktop/portal/desktop");
constexpr QLatin1StringView kFileChooser("org.freedesktop.portal.FileChooser");
constexpr QLatin1StringView kRequest("org.freedesktop.portal.Request");
// The portal answers at once with the request's name; the bus may have to start it first.
constexpr int kCallMs = 25000;
// How long a call given up on by then is still listened to: past the 120 s the bus gives a service to start.
constexpr int kLateAnswerMs = 180000;
// Past kCallMs: by then the portal has taken the request, so there is one to close.
constexpr int kNoWindowMs = 30000;
#ifdef WALLPAPERX_HAVE_KWINDOWSYSTEM
// The compositor names a window at once; without a name the portal's only opens unattached to it.
constexpr int kNamingMs = 1000;
#endif

// The portal's a(sa(us)): each filter's name, then its patterns, 0 before each for a glob.
struct Pattern {
    uint kind = 0;
    QString glob;
};
struct Filter {
    QString name;
    QList<Pattern> patterns;
};

QDBusArgument& operator<<(QDBusArgument& argument, const Pattern& pattern)
{
    argument.beginStructure();
    argument << pattern.kind << pattern.glob;
    argument.endStructure();
    return argument;
}
const QDBusArgument& operator>>(const QDBusArgument& argument, Pattern& pattern)
{
    argument.beginStructure();
    argument >> pattern.kind >> pattern.glob;
    argument.endStructure();
    return argument;
}
QDBusArgument& operator<<(QDBusArgument& argument, const Filter& filter)
{
    argument.beginStructure();
    argument << filter.name << filter.patterns;
    argument.endStructure();
    return argument;
}
const QDBusArgument& operator>>(const QDBusArgument& argument, Filter& filter)
{
    argument.beginStructure();
    argument >> filter.name >> filter.patterns;
    argument.endStructure();
    return argument;
}

// "Videos (*.mp4 *.webm)", its patterns in any case, which the portal's are not by themselves.
Filter filterOf(const QString& nameFilter)
{
    const qsizetype open = nameFilter.lastIndexOf(u'(');
    Filter filter{nameFilter.left(open).trimmed(), {}};
    const QString patterns = nameFilter.sliced(open + 1).section(u')', 0, 0);
    for (const QString& pattern : patterns.split(u' ', Qt::SkipEmptyParts)) {
        QString glob;
        for (const QChar c : pattern) {
            glob += c.isLetter() ? QStringLiteral("[%1%2]").arg(c.toLower()).arg(c.toUpper()) : QString(c);
        }
        filter.patterns.append({0, glob});
    }
    return filter;
}

} // namespace

Q_DECLARE_METATYPE(Pattern)
Q_DECLARE_METATYPE(Filter)

namespace wallpaperx {

FilePicker::FilePicker(QDBusConnection bus, QObject* parent) : QObject(parent), m_bus(std::move(bus))
{
    qDBusRegisterMetaType<Pattern>();
    qDBusRegisterMetaType<QList<Pattern>>();
    qDBusRegisterMetaType<Filter>();
    qDBusRegisterMetaType<QList<Filter>>();
    // The answer never comes from a portal that is gone, or was replaced by another; one the call itself starts has no old
    // owner. The window is another program's, so one that is showing may outlive the portal, and gets no second beside it.
    auto* watcher = new QDBusServiceWatcher(kPortal, m_bus, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(watcher, &QDBusServiceWatcher::serviceOwnerChanged, this, [this](const QString&, const QString& oldOwner) {
        if (oldOwner.isEmpty() || !isAsked()) {
            return;
        }
        // With the call unanswered there is no window yet: the focus went elsewhere.
        if (m_step == Step::Showing && !m_unanswered.isActive()) {
            close();
        } else {
            giveUp();
        }
    });
    connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
        if (state != Qt::ApplicationActive && m_step == Step::Asked) {
            m_step = Step::Showing;
        }
    });
    m_unanswered.setSingleShot(true);
    m_unanswered.setInterval(kCallMs);
    connect(&m_unanswered, &QTimer::timeout, this, &FilePicker::abandon);
}

FilePicker::~FilePicker() = default;

void FilePicker::open(QWindow* over, const QString& title, const QStringList& nameFilters)
{
    if (isOpen()) {
        // The portal may have taken the request and the desktop behind it hang, which nothing ever tells.
        if (m_step == Step::Asked && m_asked.hasExpired(kNoWindowMs)) {
            abandon();
        }
        return;
    }
    ++m_turn;
    m_step = Step::NamingWindow;
    m_over = over;
    emit isOpenChanged();
#ifdef WALLPAPERX_HAVE_KWINDOWSYSTEM
    if (over != nullptr && QGuiApplication::platformName().startsWith(u"wayland")) {
        // The first of these to come counts. An empty name where the compositor gives none.
        const auto named = [this, turn = m_turn, title, nameFilters](const QString& handle) {
            if (turn == m_turn && m_step == Step::NamingWindow) {
                ask(handle.isEmpty() ? QString() : QStringLiteral("wayland:") + handle, title, nameFilters);
            }
        };
        KWaylandExtras::exportToplevel(over).then(this, named).onCanceled(this, [named] { named({}); });
        QTimer::singleShot(kNamingMs, this, [named] { named({}); });
        return;
    }
#endif
    ask({}, title, nameFilters);
}

void FilePicker::ask(const QString& parentWindow, const QString& title, const QStringList& nameFilters)
{
    m_step = QGuiApplication::applicationState() == Qt::ApplicationActive ? Step::Asked : Step::Showing;
    m_asked.start();
    // The request's name is made of the caller's and of this, so its answer can be listened for before it is made.
    const QString token = QStringLiteral("wallpaperx%1").arg(QRandomGenerator::system()->generate());
    const QString caller = m_bus.baseService().mid(1).replace(u'.', u'_');
    listen(QStringLiteral("%1/request/%2/%3").arg(kPortalPath, caller, token), true);

    QList<Filter> filters;
    for (const QString& nameFilter : nameFilters) {
        filters.append(filterOf(nameFilter));
    }
    QVariantMap options{{QStringLiteral("handle_token"), token},
                        {QStringLiteral("multiple"), m_multiple},
                        {QStringLiteral("modal"), true}};
    if (!filters.isEmpty()) {
        options.insert(QStringLiteral("filters"), QVariant::fromValue(filters));
        options.insert(QStringLiteral("current_filter"), QVariant::fromValue(filters.constFirst()));
    }
    QDBusMessage call = QDBusMessage::createMethodCall(kPortal, kPortalPath, kFileChooser, QStringLiteral("OpenFile"));
    call.setArguments({parentWindow, title, options});
    m_unanswered.start();
    whenAnswered(this, m_bus.asyncCall(call, kLateAnswerMs), [this, turn = m_turn](const QDBusMessage& reply) {
        const bool refused = reply.type() == QDBusMessage::ErrorMessage;
        // Portals before 0.9 name the request their own way.
        const QString named = refused ? QString() : reply.arguments().value(0).value<QDBusObjectPath>().path();
        if (turn != m_turn || !isAsked()) {
            // Given up before the portal had made the request, so there was none to close then.
            if (!named.isEmpty()) {
                withdraw(named);
            }
            return;
        }
        m_unanswered.stop();
        if (refused) {
            // Refused, or the portal died first: the request is answered before its window opens, so there is none.
            giveUp();
            return;
        }
        if (!named.isEmpty() && named != m_request) {
            listen(m_request, false);
            listen(named, true);
        }
    });
}

void FilePicker::listen(const QString& path, bool on)
{
    // By no service: naming one would have Qt ask the bus who it is, and wait.
    if (on) {
        m_request = path;
        m_bus.connect({}, path, kRequest, QStringLiteral("Response"), this, SLOT(onResponse(uint, QVariantMap)));
    } else {
        m_bus.disconnect({}, path, kRequest, QStringLiteral("Response"), this, SLOT(onResponse(uint, QVariantMap)));
    }
}

void FilePicker::onResponse(uint response, const QVariantMap& results)
{
    if (!isAsked()) {
        return;
    }
    // 1 is closed by the user. Anything else but 0 is a failure, or, from a desktop whose window was closed by its own
    // close button, the user's too: told apart by whether there was a window to close.
    if (response > 1 && m_step == Step::Asked) {
        giveUp();
        return;
    }
    close();
    QList<QUrl> files;
    for (const QString& uri : response == 0 ? results.value(QStringLiteral("uris")).toStringList() : QStringList()) {
        files.append(QUrl::fromEncoded(uri.toUtf8()));
    }
    if (!files.isEmpty()) {
        emit chosen(files);
    }
}

void FilePicker::withdraw(const QString& request)
{
    m_bus.send(QDBusMessage::createMethodCall(kPortal, request, kRequest, QStringLiteral("Close")));
}

void FilePicker::abandon()
{
    // Its window must not open beside the one that opens now.
    withdraw(m_request);
    giveUp();
}

void FilePicker::giveUp()
{
    // Closed first: whoever is told may ask isOpen.
    close();
    emit unavailable();
}

void FilePicker::close()
{
    m_unanswered.stop();
    if (!m_request.isEmpty()) {
        listen(std::exchange(m_request, QString()), false);
    }
#ifdef WALLPAPERX_HAVE_KWINDOWSYSTEM
    if (m_over && QGuiApplication::platformName().startsWith(u"wayland")) {
        KWaylandExtras::unexportToplevel(m_over);
    }
#endif
    m_over = nullptr;
    m_step = Step::Closed;
    emit isOpenChanged();
}

} // namespace wallpaperx
