// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "audio_probe.h"
#include "playback_speed.h"
#include "unique_fd.h"
#include "wallpaper_manifest.h"
#include "wallpaper_position.h"
#include "we_settings_page.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <expected>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

struct stat;

namespace wallpaperx {

// One editable property a wallpaper declares in wallpaper.json.
struct WallpaperProperty {
    Q_GADGET
    QML_VALUE_TYPE(wallpaperProperty)
    Q_PROPERTY(QString key MEMBER key CONSTANT)
    Q_PROPERTY(QString label MEMBER label CONSTANT)
    Q_PROPERTY(QString type READ typeName CONSTANT)
    Q_PROPERTY(QVariant defaultValue MEMBER defaultValue CONSTANT)
    Q_PROPERTY(double minimum MEMBER minimum CONSTANT)
    Q_PROPERTY(double maximum MEMBER maximum CONSTANT)
    Q_PROPERTY(QList<double> choices READ choices CONSTANT)
    Q_PROPERTY(double step MEMBER step CONSTANT)
    // A choice's options, each a map of "label" and "value".
    Q_PROPERTY(QVariantList options READ optionList CONSTANT)

public:
    using Type = manifest::Property::Type;
    using Option = manifest::Property::Option;

    QString key;
    QString label;
    Type type = Type::Float;
    // A double, a bool, a lower-case "#rrggbb" string or text, by `type`; a picture's is empty, for the wallpaper's own.
    QVariant defaultValue;
    // Float only; minimum < maximum.
    double minimum = 0.0;
    double maximum = 0.0;
    // Float only: what a control moves it by, 0 for any value.
    double step = 0.0;
    // Choice only.
    std::vector<Option> options;
    // Text and picture only.
    std::size_t maxBytes = kMaxPropertyTextBytes;

    // The format's own name for `type`: "float", "bool", "color", "choice", "text" or "picture".
    QString typeName() const;
    QVariantList optionList() const;
    // The only values a float may take, when it has a fixed few: for "speed", the playback speeds
    // inside its declared range. Empty for any other property.
    QList<double> choices() const;
    // `value` as this property stores it, or nothing when it cannot hold it: manifest::Property::accept().
    // A valid QColor is taken with its alpha dropped, since the format has none.
    std::optional<QVariant> accept(const QVariant& value) const;
    // For a text: why accept() refuses `text`, in plain words for the user; empty when it takes it.
    Q_INVOKABLE QString textRefusal(const QString& text) const;
    // For a picture, which may be a video too: the value `file` is as one, and why it cannot be, in plain words for the user; one of them is empty.
    Q_INVOKABLE QString pictureValue(const QUrl& file) const;
    Q_INVOKABLE QString pictureRefusal(const QUrl& file) const;

    friend bool operator==(const WallpaperProperty&, const WallpaperProperty&) = default;
};

// One entry of a wallpaper's settings page: a setting's control, an author's label, or the heading of
// a group of the entries after it.
struct SettingsEntry {
    Q_GADGET
    QML_VALUE_TYPE(settingsEntry)
    Q_PROPERTY(QString kind MEMBER kind CONSTANT)
    Q_PROPERTY(wallpaperx::WallpaperProperty setting MEMBER setting CONSTANT)
    Q_PROPERTY(QVariantList lines MEMBER lines CONSTANT)
    Q_PROPERTY(int group MEMBER group CONSTANT)
    Q_PROPERTY(int decimals MEMBER decimals CONSTANT)

public:
    // "setting", "label" or "group".
    QString kind;
    // A setting's property.
    WallpaperProperty setting;
    // A label's lines, or a group's heading as one: each a map of "text", "bold" and "rule" (a line
    // drawn across). Plain text, to be shown as such: never markup.
    QVariantList lines;
    // The group it is in, by index into the page; -1 for none.
    int group = -1;
    // A slider's decimals as its author gives them; -1 to show those of the value held.
    int decimals = -1;

    friend bool operator==(const SettingsEntry&, const SettingsEntry&) = default;
};

// A scene's settings page, built once and shared by every copy of its Wallpaper, which is copied on each
// read of the values being edited; compared by what it holds.
struct SharedSettingsPage {
    std::shared_ptr<const we::SettingsPage> page;

    friend bool operator==(const SharedSettingsPage& a, const SharedSettingsPage& b)
    {
        return a.page == b.page || (a.page && b.page && *a.page == *b.page);
    }
};

// What identifies one version of a file's bytes, so a changed file is noticed without re-reading it.
struct FileStamp {
    quint64 device = 0;
    quint64 inode = 0;
    qint64 size = -1;
    qint64 modifiedNs = 0;

    friend bool operator==(const FileStamp&, const FileStamp&) = default;
};

// One wallpaper: a folder in the library, a Wallpaper Engine item read in place, or a .wpx archive
// being checked before it is unpacked. Either usable, with every manifest field read and checked
// against the files beside it, or not: `problem` says why. A broken one has only the file fields set;
// a Wallpaper Engine item whose project.json was read also has its title, tags and preview.
struct Wallpaper {
    Q_GADGET
    QML_VALUE_TYPE(wallpaper)
    Q_PROPERTY(QString filePath MEMBER filePath CONSTANT)
    Q_PROPERTY(QString fileName MEMBER fileName CONSTANT)
    Q_PROPERTY(QString problem MEMBER problem CONSTANT)
    Q_PROPERTY(bool usable READ usable CONSTANT)
    Q_PROPERTY(bool fromWallpaperEngine READ fromWallpaperEngine CONSTANT)
    Q_PROPERTY(QString displayTitle READ displayTitle CONSTANT)
    Q_PROPERTY(QString type MEMBER type CONSTANT)
    Q_PROPERTY(QString title MEMBER title CONSTANT)
    Q_PROPERTY(QString author MEMBER author CONSTANT)
    Q_PROPERTY(QStringList tags MEMBER tags CONSTANT)
    Q_PROPERTY(QString assetName MEMBER assetName CONSTANT)
    Q_PROPERTY(QString assetPath MEMBER assetPath CONSTANT)
    Q_PROPERTY(QUrl previewSource READ previewSource CONSTANT)
    Q_PROPERTY(QList<wallpaperx::WallpaperProperty> properties MEMBER properties CONSTANT)
    Q_PROPERTY(QStringList positionModes READ positionModes CONSTANT)
    Q_PROPERTY(QList<wallpaperx::SettingsEntry> settingsPage READ settingsPage CONSTANT)
    Q_PROPERTY(bool declaresSettings READ declaresSettings CONSTANT)

public:
    // Library: a WallpaperX wallpaper. WallpaperEngine: a Workshop item, whose folder is Steam's and is only ever
    // read, or a copy of one imported into the library's own folder.
    enum class Source { Library, WallpaperEngine };

    Source source = Source::Library;
    // Absolute path of the wallpaper's folder, or of the archive, as decodeFileName gives it.
    QString filePath;
    QString fileName;
    // wallpaper.json in a folder, the whole file for an archive; not given to QML.
    FileStamp stamp;
    // When the folder was created on this disk, or last modified where the file system does not say, in nanoseconds
    // since the epoch; 0 for an archive. Not given to QML.
    qint64 folderCreatedNs = 0;
    QString problem;

    // "static", "video", "shader", or "scene" for a Wallpaper Engine scene: the values SetWallpaper takes.
    QString type;
    QString title;
    QString author;
    QStringList tags;
    // Plain relative paths inside the folder or archive, checked to name a file there. A Wallpaper
    // Engine item may have no preview.
    QString assetName;
    QString previewName;
    // What the daemon is to open: `assetName` inside a usable folder, checked to resolve inside it;
    // for a scene, the item folder itself, `assetName` being its package. Empty for an archive, which
    // has nothing on disk to open.
    QString assetPath;
    // The files as they were read; for an archive, the archive's own.
    FileStamp previewStamp;
    FileStamp assetStamp;
    // In the order wallpaper.json lists them. In a folder, a video with an audio stream has `mute`
    // and `volume` whether declared or not, a wallpaper known to have none has neither, and a video
    // the probe could not answer for has them as declared.
    QList<WallpaperProperty> properties;
    // What the asset holds for sound, in a folder: Absent for a static or shader wallpaper, the
    // probe's answer for a video. Unknown in an archive, which is not probed; not given to QML.
    AudioStreams audio = AudioStreams::Unknown;
    // A scene's settings page as its author laid it out, each of `properties` on it once; none for any
    // other, whose page is `properties` in order. Not given to QML but through settingsPage().
    SharedSettingsPage layout;

    // False for a default-constructed Wallpaper, which stands for none.
    bool usable() const { return !filePath.isEmpty() && problem.isEmpty(); }
    bool fromWallpaperEngine() const { return source == Source::WallpaperEngine; }
    QString displayTitle() const { return title.isEmpty() ? fileName : title; }
    // An image://wallpaperx-preview URL naming this version of the preview, so a rewritten one
    // gets a new URL instead of a cached image. Empty when it has no preview; a broken one has none.
    QUrl previewSource() const;
    // The names of the position modes the daemon shows it in: every one for a still, all but tile
    // for anything else, as the daemon's positionError() rules.
    QStringList positionModes() const;
    // Every value the user can set on it, at its default: each property in `properties`, then the
    // four position keys, which every wallpaper takes without declaring them.
    QVariantMap defaultValues() const;
    // `value` as `key` keeps it, or nothing when `key` is not in defaultValues() or cannot hold it:
    // WallpaperProperty::accept() for a declared key; for a position key, a name positionModes()
    // lists, or a finite number within the key's bounds, kept as a double. Besides those, a video or a
    // scene takes kPausedKey as a bool.
    std::optional<QVariant> accept(const QString& key, const QVariant& value) const;
    // `values` as the daemon is sent them: for a type that is not sent its fallbacks
    // (manifest::sendsFallbacks()), a property at its default left out, so the daemon draws the item's
    // own value there.
    QVariantMap sentValues(QVariantMap values) const;
    // The settings page: `layout`, or each property in order when it has none.
    QList<SettingsEntry> settingsPage() const;
    // A scene's we::SettingsPage::declaresSettings; false for any other, whose page is all it declares.
    bool declaresSettings() const { return layout.page && layout.page->declaresSettings; }
    // The same of we::SettingsPage::settingsLeftOut.
    bool settingsLeftOut() const { return layout.page && layout.page->settingsLeftOut; }
    // Whether each of settingsPage()'s entries is shown while the values being edited are `values`
    // (we::shownEntries()), unapplied ones included.
    Q_INVOKABLE QList<bool> shownEntries(const QVariantMap& values) const;

    friend bool operator==(const Wallpaper&, const Wallpaper&) = default;
};

// The position keys and bounds from wallpaper_position.h, for QML.
class Positioning : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QString modeKey READ modeKey CONSTANT)
    Q_PROPERTY(QString zoomKey READ zoomKey CONSTANT)
    Q_PROPERTY(QString xKey READ xKey CONSTANT)
    Q_PROPERTY(QString yKey READ yKey CONSTANT)
    Q_PROPERTY(double minimumZoom READ minimumZoom CONSTANT)
    Q_PROPERTY(double maximumZoom READ maximumZoom CONSTANT)
    Q_PROPERTY(double maximumOffset READ maximumOffset CONSTANT)

public:
    using QObject::QObject;

    static QString modeKey() { return QString::fromLatin1(kPositionKey); }
    static QString zoomKey() { return QString::fromLatin1(kPositionZoomKey); }
    static QString xKey() { return QString::fromLatin1(kPositionXKey); }
    static QString yKey() { return QString::fromLatin1(kPositionYKey); }
    static double minimumZoom() { return kMinPositionZoom; }
    static double maximumZoom() { return kMaxPositionZoom; }
    static double maximumOffset() { return kMaxPositionOffset; }
};

inline constexpr const char* kPreviewProviderId = "wallpaperx-preview";
inline constexpr qint64 kMaxManifestBytes = qint64(manifest::kMaxManifestBytes);
inline constexpr qint64 kMaxPreviewBytes = qint64(manifest::kMaxPreviewBytes);
constexpr const char* kPausedKey = manifest::kPausedKey;

// The manifest fields of a wallpaper.json; the file fields are left empty. The error is a
// sentence for the user.
std::expected<Wallpaper, QString> parseManifest(const QByteArray& json);

// Reads the .wpx archive open as `fd`, which stays the caller's, shown as `path`. Never fails: an
// archive that cannot be used comes back broken. The path need not be UTF-8: nothing is ever set
// from it. The sound keys are not judged: that needs the asset probed for sound, which only a
// folder read does.
Wallpaper readWallpaper(int fd, const QString& path);
// Reads one wallpaper folder by the same rules, and judges the sound keys; one with a project.json and no
// wallpaper.json is an imported Wallpaper Engine wallpaper, read by readWorkshopItem(). The folder itself must
// not be a link, and every file wallpaper.json names must, its links followed, be a file inside it.
Wallpaper readWallpaperFolder(const QString& path);

// The bytes of `name` inside a wallpaper folder, refused when larger than `maxBytes`, or when it
// is not inside the folder by readWallpaperFolder's rule.
std::expected<QByteArray, QString> readWallpaperEntry(const QString& folderPath, const QString& name,
                                                      qint64 maxBytes);

// Every wallpaper folder directly in `directory`: each subfolder not hidden, and each link to a
// folder, which is listed broken. Usable ones first, each group by title. A directory that does
// not exist is an empty library; one that cannot be listed is the error. A video whose asset has
// the path and stamp it had in `previous`, an earlier scan, is not probed again.
std::expected<QList<Wallpaper>, QString> scanLibrary(const QString& directory, const QList<Wallpaper>& previous = {});
// The order scanLibrary lists in.
bool listedBefore(const Wallpaper& a, const Wallpaper& b);

// scanLibrary's walk, for any folder format: each subfolder directly in `directory` that is not hidden,
// read by `read` from the open `directory` as its entry `name`, shown as `path`; each link to a folder
// listed broken with `linkProblem`. Every one is given its folderCreatedNs here. A directory that does not exist lists none. Not sorted.
using FolderReader = std::function<Wallpaper(int directoryFd, const QByteArray& name, const QString& path)>;
std::expected<QList<Wallpaper>, QString> readFolders(const QString& directory, const FolderReader& read,
                                                     const QString& linkProblem);

// Probe answers from an earlier scan, by asset path, each with the version of the asset it is for.
using KnownAudio = QHash<QString, std::pair<FileStamp, AudioStreams>>;
KnownAudio knownAudio(const QList<Wallpaper>& previous);
// What the video `read`, its asset open, holds for sound: `known`'s answer for `assetPath` when it is
// for this version of the file, else the probe's.
AudioStreams audioOf(const KnownAudio& known, const QString& assetPath, const manifest::Read& video);
// The usable wallpaper at `path` that `read` describes, the sound found in it already settled.
Wallpaper usableFolder(const QString& path, const manifest::Read& read, AudioStreams audio);
// The wallpaper at `path`, broken for `problem`.
Wallpaper brokenFolder(const QString& path, QString problem, std::optional<FileStamp> stamp = std::nullopt);

// Whether a directory entry named `name` is a package: *.wpx in any case, not hidden.
bool isPackageFileName(QByteArrayView name);
// Refuses what could reach outside a folder: absolute, empty parts, ".", "..", backslashes.
bool isPlainRelativePath(const QString& name);

// A file-system path as text and back, losing nothing: bytes that are not UTF-8 become lone
// surrogates (U+DC80..U+DCFF), so such a path is not valid UTF-16 and cannot be mistaken for one
// that is. QFile::decodeName would turn them into U+FFFD, naming another file or none.
QString decodeFileName(QByteArrayView bytes);
QByteArray encodeFileName(QStringView name);
// The absolute path, as bytes, of a file URL naming this computer (no host, or localhost).
// Nothing for any other URL, for file:name, which has no absolute path, and for a path holding a
// NUL byte, which no file has.
std::optional<QByteArray> localPathOfFileUrl(const QUrl& url);

// $XDG_DATA_HOME/wallpaperx, or ~/.local/share/wallpaperx when that is unset: where a .wpx put
// by hand is imported from, and the parent of wallpapersDirectory.
QString defaultLibraryDirectory();
// Where the wallpaper folders live, inside `libraryDirectory`.
QString wallpapersDirectory(const QString& libraryDirectory);

FileStamp stampFrom(const struct stat& st);
// What `fd` holds from its offset to the end: EFBIG when that is more than `maxBytes`, else the
// errno of a failed read.
std::expected<QByteArray, int> readToEnd(int fd, qint64 maxBytes);

// openRegularFile's error for a name that is there but is not a regular file; never an errno.
inline constexpr int kNotRegularFile = -1;
// `name`, relative to `dirfd` or AT_FDCWD, opened with `flags` only once it is known to be a regular
// file; O_NOFOLLOW in `flags` refuses a link. Found with O_PATH, which opens nothing, checked through
// that descriptor and opened through it, so a device or FIFO put under the name meanwhile is never
// opened. Always non-blocking, so a file under another process's write lease is EWOULDBLOCK rather
// than a wait. The error is an errno or kNotRegularFile.
std::expected<UniqueFd, int> openRegularFile(int dirfd, const char* name, int flags);
// Nothing when `path` cannot be stat'ed.
std::optional<FileStamp> stampOf(const QString& path);

// The id previewSource() puts after "image://wallpaperx-preview/", and its inverse.
QString previewImageId(const QString& folderPath, const QString& entryName, const FileStamp& stamp);
struct PreviewLocation {
    QString folderPath;
    QString entryName;
};
std::optional<PreviewLocation> parsePreviewImageId(const QString& id);

} // namespace wallpaperx
