// SPDX-License-Identifier: GPL-3.0-or-later

// app/library/importer.cpp's importAny() and app/library/media_file.cpp: videos, pictures and Wallpaper Engine folders
// brought into the library. A .wpx is importer_test.cpp's. No bus. Goals S15.1330-S15.1340 and S15.1375 in GOALS.md.

#include "importer.h"
#include "media_file.h"
#include "media_fixtures.h"
#include "wallpaper_engine.h"
#include "we_fixtures.h"
#include "wpx_package.h"

// The daemon's own reader of pictures, so a stored one is judged as the daemon will show it.
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#include <stb_image.h>

#include <QDirIterator>
#include <QGuiApplication>
#include <QImageReader>
#include <QImageWriter>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <atomic>
#include <cerrno>

#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::notVerified;

namespace {

// Armed by a stop check: where the import's own calls give the stop, so it always lands there.
enum class StopAt { Never, FirstVideoRead, WhileCopying };
std::atomic<StopAt> g_stopAt{StopAt::Never};
std::atomic<bool> g_copying{false};
std::atomic<bool> g_stop{false};
std::atomic<int> g_stopsGiven{0};

void giveStop() {
    if (!g_stop.exchange(true)) {
        ++g_stopsGiven;
    }
}

const std::atomic<bool> kNotCancelled{false};
constexpr int kWaitMs = 10000;

} // namespace

// FFmpeg reads a video through read(); every copy into the library is written from pread()s, into a folder mkdtemp() made.
extern "C" ssize_t read(int fd, void* buffer, size_t size) {
    static const auto real = reinterpret_cast<ssize_t (*)(int, void*, size_t)>(::dlsym(RTLD_NEXT, "read"));
    if (g_stopAt.load() == StopAt::FirstVideoRead) giveStop();
    return real(fd, buffer, size);
}
extern "C" ssize_t pread(int fd, void* buffer, size_t size, off_t at) {
    static const auto real = reinterpret_cast<ssize_t (*)(int, void*, size_t, off_t)>(::dlsym(RTLD_NEXT, "pread"));
    if (g_stopAt.load() == StopAt::WhileCopying && g_copying.load()) giveStop();
    return real(fd, buffer, size, at);
}
extern "C" char* mkdtemp(char* pattern) noexcept {
    static const auto real = reinterpret_cast<char* (*)(char*)>(::dlsym(RTLD_NEXT, "mkdtemp"));
    g_copying = true;
    return real(pattern);
}

namespace {

QString describe(const ImportResult& r) {
    static constexpr const char* names[] = {"Imported", "AlreadyPresent", "Refused", "Failed"};
    return QStringLiteral("%1 \"%2\" %3").arg(QLatin1StringView(names[int(r.outcome)]), r.problem, QFileInfo(r.folderPath).fileName());
}

QStringList entriesOf(const QString& dir) {
    return QDir(dir).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name);
}

// Every file below `top`: its bytes, and with `stamps` its time and mode.
QMap<QString, QByteArray> contentsOf(const QString& top, bool stamps = false) {
    QMap<QString, QByteArray> all;
    QDirIterator it(top, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        QByteArray held = readBytes(path).value_or(QByteArray());
        struct stat st {};
        if (stamps && ::stat(QFile::encodeName(path).constData(), &st) == 0) {
            held += '|' + QByteArray::number(qint64(st.st_mtim.tv_sec)) + '.' + QByteArray::number(qint64(st.st_mtim.tv_nsec)) + '|'
                    + QByteArray::number(st.st_mode);
        }
        all.insert(path.mid(top.size() + 1), held);
    }
    return all;
}

QImage previewOf(const Wallpaper& w) {
    const auto bytes = readWallpaperEntry(w.filePath, w.previewName, kMaxPreviewBytes);
    return bytes ? QImage::fromData(*bytes) : QImage();
}

// The picture `file` as the daemon's reader has it, drawn opaque as the daemon draws it.
QImage asDaemonReads(const QString& file) {
    const QByteArray bytes = readBytes(file).value_or(QByteArray());
    int width = 0, height = 0, channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.constData()), int(bytes.size()), &width, &height, &channels, 4);
    if (pixels == nullptr) {
        return {};
    }
    const QImage image = QImage(pixels, width, height, width * 4, QImage::Format_RGBX8888).convertToFormat(QImage::Format_RGB32);
    stbi_image_free(pixels);
    return image;
}

// A folder for one check, holding `wallpapers` once something is imported.
struct Place {
    QString dir;
    QString library;
    explicit Place(const QString& path) : dir(path), library(path + QStringLiteral("/wallpapers")) { QDir().mkpath(dir); }
    QString at(const QString& name) const { return dir + u'/' + name; }
    ImportResult import(const QString& path, const QList<Wallpaper>& listed = {}) const {
        return importAny(path, library, listed, kNotCancelled);
    }
};

const QColor kSea(30, 140, 190);

// S15.1330, S15.1334
void kinds(const QString& root) {
    const Place place(root + QStringLiteral("/kinds"));
    struct Kind {
        const char* ending;
        const char* muxer;  // null for a picture
        const char* format;
        const char* asset;
    };
    const Kind kinds[] = {{"mp4", "mp4", nullptr, "video.mp4"},     {"mov", "mov", nullptr, "video.mov"},
                          {"mkv", "matroska", nullptr, "video.mkv"}, {"webm", "matroska", nullptr, "video.webm"},
                          {"png", nullptr, "PNG", "picture.png"},    {"jpg", nullptr, "JPEG", "picture.jpg"},
                          {"jpeg", nullptr, "JPEG", "picture.jpeg"}, {"webp", nullptr, "WEBP", "picture.png"}};
    int graded = 0;
    int hue = 0;
    for (const Kind& kind : kinds) {
        const QString title = QStringLiteral("My %1 one").arg(QLatin1StringView(kind.ending));
        const QString file = place.at(title + u'.' + QLatin1StringView(kind.ending));
        // A colour of its own each, so no two hold the same bytes and none can show another's preview.
        const QImage scene = scenePicture(QColor::fromHsv(hue += 40, 200, 220));
        const QString why = kind.muxer != nullptr
                                ? writeVideo(file, {.muxer = kind.muxer, .frames = 20, .picture = [&scene](int) { return scene; }})
                                : (writeBytes(file, imageBytes(scene, kind.format, 95)) ? QString() : QStringLiteral("it could not be written"));
        if (!why.isEmpty()) {
            fault("S15.1330", QStringLiteral("%1: %2").arg(file, why));
            continue;
        }
        const auto before = contentsOf(place.dir, true).value(QFileInfo(file).fileName());
        const QByteArray bytes = readBytes(file).value_or(QByteArray());

        // GOAL: S15.1330 -- each kind of file WallpaperX takes becomes a wallpaper titled by the file's name, with a
        //       preview that shows it, holding the file's own bytes (a WebP: the same picture as PNG), and the file
        //       named is as it was, time included.
        // WHY-THIS-SHAPE: read back by readWallpaperFolder(), as the library lists it, and the preview compared with the
        //       picture that went in: "there is a preview" would pass with a black one.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, each reverted: app/library/importer.cpp titleOf()'s
        //       completeBaseName() made fileName() -> red, "S15.1330: My mp4 one.mp4 ... titled "My mp4 one.mp4"";
        //       app/library/media_file.cpp smallPictureOf()'s scaler given AV_PIX_FMT_RGB0 -> red, "its preview is N away";
        //       its test for a WebP in `asItStands` deleted -> red on webp; importMedia()'s second hashOf() writing
        //       nothing -> red, "the file's own 0".
        const ImportResult r = place.import(file);
        const Wallpaper w = readWallpaperFolder(r.folderPath);
        const double away = pictureDistance(previewOf(w), scene);
        const QString asset = r.folderPath + u'/' + QLatin1StringView(kind.asset);
        const bool webp = std::strcmp(kind.ending, "webp") == 0;
        const bool held = webp ? pictureDistance(asDaemonReads(asset), scene) < 6 : readBytes(asset) == bytes;
        expect(r.outcome == ImportResult::Outcome::Imported && w.usable() && w.title == title && r.title == title
                   && w.type == (kind.muxer != nullptr ? u"video" : u"static") && w.assetPath == asset && away < 8 && held
                   && contentsOf(place.dir, true).value(QFileInfo(file).fileName()) == before,
               QStringLiteral("S15.1330: %1 gave %2: titled \"%3\", type %4, asset %5 (the file's own %6), its preview is %7 away, "
                              "the file unchanged %8")
                   .arg(QFileInfo(file).fileName(), describe(r), w.title, w.type, QFileInfo(w.assetPath).fileName())
                   .arg(held).arg(away).arg(contentsOf(place.dir, true).value(QFileInfo(file).fileName()) == before));

        // GOAL: S15.1334 -- the same bytes imported again, under another name too, give the wallpaper there is.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, reverted: importer.cpp occupantOf()'s `*kept == record` made
        //       `*kept != record` -> red, "S15.1334: My mp4 one.mp4 again, under another name, gave Imported".
        const int had = int(entriesOf(place.library).size());
        const QString copy = place.at(QStringLiteral("another name.") + QLatin1StringView(kind.ending));
        const bool copied = QFile::copy(file, copy);
        const ImportResult again = place.import(copy);
        expect(copied && again.outcome == ImportResult::Outcome::AlreadyPresent && again.folderPath == r.folderPath
                   && entriesOf(place.library).size() == had,
               QStringLiteral("S15.1334: %1 again, under another name, gave %2; the library went from %3 folders to %4")
                   .arg(QFileInfo(file).fileName(), describe(again)).arg(had).arg(entriesOf(place.library).size()));
        QFile::remove(copy);
        ++graded;
    }
    expect(graded == 8, QStringLiteral("S15.1330: %1 of 8 kinds were graded").arg(graded));
}

// S15.1333
void names(const QString& root) {
    const Place place(root + QStringLiteral("/names"));
    auto png = [n = 0]() mutable { return imageBytes(scenePicture(QColor::fromHsv(20 * ++n, 180, 200), {64, 36}), "PNG"); };
    struct Name {
        QByteArray file;
        QString title;
    };
    const Name names[] = {
        {"a \"quoted\" \\ 100% #1? \xE2\x9C\x93 \xF0\x9F\x8C\x8A.PNG", QStringLiteral("a \"quoted\" \\ 100% #1? \u2713 \U0001F30A")},
        {"two\nlines\x07" "and  spaces.png", QStringLiteral("two lines and spaces")},
        // Not UTF-8, as an old disk may hold.
        {"Caf\xE9.png", QStringLiteral("Caf\uFFFD")},
        {".png", QStringLiteral(".png")},
        {"wallpaper.json.png", QStringLiteral("wallpaper.json")},
        // 200 letters and an emoji across the cut would end in half of it.
        {QByteArray(199, 'x') + "\xF0\x9F\x8C\x8A" "abc.png", QString(199, u'x')},
    };
    const RawNamesRemover remover(place.dir, {names[2].file});
    int graded = 0;
    for (const Name& name : names) {
        if (!writeRawName(place.dir, name.file, png())) {
            fault("S15.1333", QStringLiteral("a file could not be written under %1").arg(QString::fromUtf8(name.file.toPercentEncoding())));
            continue;
        }
        // GOAL: S15.1333 -- no name is a reason to refuse a file: one with quotes, a line break, emoji, bytes that are not
        //       UTF-8, nothing before its ending, or as long as a disk can hold is imported, with a title on one line.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, each reverted: importer.cpp titleOf() reading QFileInfo(path)
        //       itself -> red on Caf%E9; its isHighSurrogate() cut made always 200 -> red on the emoji; its control
        //       characters kept -> red on the bell; the fallback for an empty title deleted -> red on ".png".
        const ImportResult r = place.import(decodeFileName(QFile::encodeName(place.dir) + '/' + name.file));
        const Wallpaper w = readWallpaperFolder(r.folderPath);
        expect(r.outcome == ImportResult::Outcome::Imported && w.usable() && w.title == name.title,
               QStringLiteral("S15.1333: a file named %1 gave %2, titled \"%3\"")
                   .arg(QString::fromLatin1(name.file.toPercentEncoding()), describe(r), QString::fromLatin1(w.title.toUtf8().toPercentEncoding(" "))));
        ++graded;
    }
    expect(graded == 6, QStringLiteral("S15.1333: %1 of 6 names were graded").arg(graded));
}

// S15.1331
void previews(const QString& root) {
    const Place place(root + QStringLiteral("/previews"));
    const QImage scene = scenePicture(kSea);
    const QImage black = plainPicture(Qt::black);
    const QImage card = plainPicture(Qt::white);
    QImage logo = black;
    QPainter(&logo).fillRect(150, 85, 20, 10, Qt::white);
    const auto from = [&](int first, const QImage& before) {
        return [&scene, before, first](int i) { return i >= first ? scene : before; };
    };
    struct Case {
        const char* what;
        VideoSpec spec;
    };
    const Case cases[] = {
        {"black for its first 2 of 6 seconds", {.frames = 180, .picture = from(60, black)}},
        {"black but for a small logo for its first 2 of 6 seconds", {.frames = 180, .picture = from(60, logo)}},
        {"a white card for its first 2 of 6 seconds", {.frames = 180, .picture = from(60, card)}},
        {"black for 18 seconds, one frame to start at", {.frames = 590, .keyEvery = 600, .picture = from(540, black)}},
        {"29 frames, the picture from the 15th, one frame to start at", {.frames = 29, .keyEvery = 600, .picture = from(15, black)}},
        {"300 frames, the picture on the last alone, one frame to start at", {.frames = 300, .keyEvery = 600, .picture = from(299, black)}},
        {"a single frame", {.frames = 1, .picture = from(0, black)}},
    };
    int graded = 0;
    for (const Case& c : cases) {
        const QString file = place.at(QStringLiteral("case%1.mp4").arg(graded));
        if (const QString why = writeVideo(file, c.spec); !why.isEmpty()) {
            fault("S15.1331", QStringLiteral("%1: %2").arg(QLatin1StringView(c.what), why));
            continue;
        }
        // GOAL: S15.1331 -- a video that starts black, or with a plain card, has its picture as its preview, also where the
        //       only frame decoding can start at is the first, and in a clip shorter than a second.
        // WHY-THIS-SHAPE: compared with the picture itself; the card and the black are each more than 60 away from it.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, app/library/media_file.cpp readVideo(), each reverted:
        //       `!look.blank && !oneColour(picture)` made true -> red on every black one; without its first half -> red on
        //       the logo; without its second -> red on the white card; betweenLooks without `seen > kFramesPassed` -> red on 29 and 300 frames;
        //       kPacketsDecoded made 300 -> red on 18 seconds.
        const ImportResult r = place.import(file);
        const double away = pictureDistance(previewOf(readWallpaperFolder(r.folderPath)), scene);
        expect(r.outcome == ImportResult::Outcome::Imported && away < 8,
               QStringLiteral("S15.1331: a video %1 gave %2, its preview %3 away from its picture").arg(QLatin1StringView(c.what), describe(r)).arg(away));
        ++graded;
    }
    // GOAL: S15.1331 -- a video that is black throughout is imported all the same.
    // CONTROL: test6c-kit, control_batch.sh 2026-12-22, reverted: media_file.cpp's last return made the refusal -> red here.
    const QString dark = place.at(QStringLiteral("dark.mp4"));
    if (const QString why = writeVideo(dark, {.frames = 30, .picture = [&black](int) { return black; }}); !why.isEmpty()) {
        fault("S15.1331", why);
        return;
    }
    const ImportResult r = place.import(dark);
    expect(r.outcome == ImportResult::Outcome::Imported && !previewOf(readWallpaperFolder(r.folderPath)).isNull(),
           QStringLiteral("S15.1331: a video black throughout gave %1").arg(describe(r)));
    expect(graded == 7, QStringLiteral("S15.1331: %1 of 7 videos were graded").arg(graded));
}

// S15.1375
void turned(const QString& root) {
    const Place place(root + QStringLiteral("/turned"));
    QImage stored = scenePicture(kSea);
    QPainter(&stored).fillRect(0, 0, 60, 70, Qt::white);
    struct Turn {
        const char* what;
        const char* ending;
        std::array<int, 4> mark;
        QTransform shown;
    };
    const Turn turns[] = {
        {"a quarter turn clockwise", "mp4", {0, 1, -1, 0}, QTransform().rotate(90)},
        {"a quarter turn clockwise", "mov", {0, 1, -1, 0}, QTransform().rotate(90)},
        {"a half turn", "mp4", {-1, 0, 0, -1}, QTransform().rotate(180)},
        {"a quarter turn anticlockwise", "mp4", {0, -1, 1, 0}, QTransform().rotate(270)},
        {"mirrored left to right", "mp4", {-1, 0, 0, 1}, QTransform().scale(-1, 1)},
    };
    int graded = 0;
    for (const Turn& turn : turns) {
        const QString file = place.at(QStringLiteral("turn%1.%2").arg(graded).arg(QLatin1StringView(turn.ending)));
        if (const QString why = writeVideo(file, {.muxer = turn.ending, .frames = 20, .picture = [&stored](int) { return stored; }, .turn = turn.mark});
            !why.isEmpty()) {
            fault("S15.1375", QStringLiteral("%1: %2").arg(QLatin1StringView(turn.what), why));
            continue;
        }
        // GOAL: S15.1375 -- a video whose file says it is shown turned or mirrored, as a phone's does, has a preview that is upright.
        // WHY-THIS-SHAPE: compared with the picture turned by Qt from the words of the row, and with every other way up, so a
        //       preview turned the wrong way is red and a picture that looks alike two ways up cannot pass.
        // CONTROL: test7b-kit, control_batch.sh 2026-12-22, each reverted: app/library/media_file.cpp smallPictureOf()'s `turned`
        //       made Orientation{} -> red on every one; its transform given turned.c and turned.b in each other's place -> red on
        //       both quarter turns; renderer/video/video_orientation.h orientationFrom()'s `across > 0 ? 1 : -1` made 1 -> red on
        //       the mirrored, the half turn and the clockwise.
        const ImportResult r = place.import(file);
        const QImage preview = previewOf(readWallpaperFolder(r.folderPath));
        const double away = pictureDistance(preview, stored.transformed(turn.shown));
        double nearest = pictureDistance(preview, stored);
        for (const Turn& other : turns) {
            if (other.mark != turn.mark) nearest = std::min(nearest, pictureDistance(preview, stored.transformed(other.shown)));
        }
        expect(r.outcome == ImportResult::Outcome::Imported && away < 8 && nearest > 20,
               QStringLiteral("S15.1375: a %1 marked %2 gave %3, its preview %4x%5, %6 away from its picture upright and %7 from the nearest other way up")
                   .arg(QLatin1StringView(turn.ending), QLatin1StringView(turn.what), describe(r)).arg(preview.width()).arg(preview.height()).arg(away).arg(nearest));
        ++graded;
    }
    expect(graded == 5, QStringLiteral("S15.1375: %1 of 5 videos were graded").arg(graded));
}

// S15.1332
void refusals(const QString& root) {
    const Place place(root + QStringLiteral("/refusals"));
    const QImage scene = scenePicture(kSea, {64, 36});
    const auto still = [&scene](int) { return scene; };
    const QByteArray png = imageBytes(scene, "PNG");
    const QByteArray moving = animatedWebp(scene, scenePicture(Qt::red, {64, 36}));
    const auto put = [&place](const char* name, const QByteArray& bytes) {
        return !bytes.isEmpty() && writeBytes(place.at(QLatin1StringView(name)), bytes) ? QString() : QStringLiteral("%1 was not written").arg(QLatin1StringView(name));
    };
    for (const QString& why :
         {put("text.mp4", "just some words, no video at all\n"), put("text.jpg", "just some words"), put("really a png.jpg", png),
          put("cut.png", png.first(png.size() / 2)), put("huge.png", pngSaying({16000, 16000})), put("moving.webp", moving),
          put("notes.txt", "just some words"), put("empty.png", png.first(4)),
          writeVideo(place.at(QStringLiteral("hdr.mp4")), {.frames = 5, .picture = still, .transfer = AVCOL_TRC_SMPTE2084}),
          writeVideo(place.at(QStringLiteral("vast.mkv")), {.muxer = "matroska", .frames = 5, .picture = still, .said = {12000, 8000}}),
          writeSoundOnly(place.at(QStringLiteral("song.mkv"))),
          writeFolder(place.at(QStringLiteral("plain folder")), {{QStringLiteral("a.txt"), "words"}}),
          writeFolder(place.at(QStringLiteral("page")), webItem(QStringLiteral("Page")))}) {
        if (!why.isEmpty()) {
            fault("S15.1332", why);
            return;
        }
    }
    QImageReader reader(place.at(QStringLiteral("moving.webp")));
    if (reader.imageCount() != 2) {
        fault("S15.1332", QStringLiteral("Qt reads the made animation as %1 pictures (%2)").arg(reader.imageCount()).arg(reader.errorString()));
        return;
    }
    const std::pair<const char*, const char*> cases[] = {
        {"text.mp4", "Its name says it is an MP4 video, but it is not."},
        {"text.jpg", "Its name says it is a JPEG picture, but it is not."},
        {"really a png.jpg", "Its name says it is a JPEG picture, but it is not."},
        {"empty.png", "Its name says it is a PNG picture, but it is not."},
        {"cut.png", "It is damaged, or stored in a way WallpaperX cannot read."},
        {"huge.png", "At 16000 by 16000 pixels it is larger than WallpaperX can show."},
        {"moving.webp", "It is an animated picture, and WallpaperX shows only still ones."},
        {"hdr.mp4", "It is an HDR video, which WallpaperX cannot show."},
        {"vast.mkv", "At 12000 by 8000 pixels it is larger than WallpaperX can show."},
        {"song.mkv", "It holds no video, only sound."},
        {"notes.txt", "WallpaperX takes .wpx files, videos (mp4, webm, mkv, mov), pictures (png, jpg, jpeg, webp), and a Wallpaper Engine "
                      "wallpaper's folder or its project.json."},
        {"plain folder", "The folder holds no project.json, so it is not a Wallpaper Engine wallpaper."},
        {"page", "It is a web wallpaper, which WallpaperX cannot show yet."},
    };
    for (const auto& [name, reason] : cases) {
        // GOAL: S15.1332 -- a file or folder that cannot be shown is refused with the reason that is its own, and leaves
        //       nothing in the library.
        // WHY-THIS-SHAPE: Refused and not Failed: a failure tells the user to try again. The whole sentence is compared,
        //       as a wrong reason sends the user to fix the wrong thing.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, each reverted and red on its own rows: media_file.cpp's startsWith()
        //       for JPEG made always true -> text.jpg, really a png.jpg; its size test for a picture deleted -> huge.png; its
        //       animation test deleted -> moving.webp; refusalOf()'s coloursWithoutConversion() made true -> hdr.mp4;
        //       the kMaxVideoPixels loop deleted -> vast.mkv; its sentence for sound alone changed -> song.mkv, the one for a picture it cannot decode -> cut.png;
        //       importer.cpp's "PK" test made false -> notes.txt; its no-project.json test made false -> plain folder;
        //       wallpaper_engine.cpp's sentence for a web item changed -> page.
        const ImportResult r = place.import(place.at(QLatin1StringView(name)));
        expect(r.outcome == ImportResult::Outcome::Refused && r.problem == QLatin1StringView(reason) && r.folderPath.isEmpty()
                   && entriesOf(place.library).isEmpty(),
               QStringLiteral("S15.1332: %1 gave %2 and left [%3]; wanted Refused \"%4\"")
                   .arg(QLatin1StringView(name), describe(r), entriesOf(place.library).join(u", "), QLatin1StringView(reason)));
        QDir(place.library).removeRecursively();
    }
}

// S15.1335
void damaged(const QString& root) {
    const Place place(root + QStringLiteral("/damaged"));
    const QImage scene = scenePicture(kSea, {400, 224});
    const QByteArray jpeg = imageBytes(scene, "JPEG", 90);
    QByteArray progressive;
    {
        QBuffer buffer(&progressive);
        buffer.open(QIODevice::WriteOnly);
        QImageWriter writer(&buffer, "JPEG");
        writer.setProgressiveScanWrite(true);
        writer.write(scene);
    }
    QImage glass(400, 224, QImage::Format_ARGB32);
    for (int y = 0; y < glass.height(); ++y) {
        for (int x = 0; x < glass.width(); ++x) {
            // Bright red where nothing is to be seen.
            glass.setPixel(x, y, x < 200 ? qRgba(255, 0, 0, 0) : qRgba(30, 140, 190, 255));
        }
    }
    QImage overBlack(400, 224, QImage::Format_RGB32);
    overBlack.fill(Qt::black);
    QPainter(&overBlack).drawImage(0, 0, glass);
    const QImage panorama = scenePicture(kSea, {17000, 400});
    struct Case {
        const char* name;
        QByteArray bytes;
        QImage shows;  // null: whatever its preview does
        const char* asset;
        QSize size;
    };
    const Case cases[] = {
        {"cut short.jpg", jpeg.first(jpeg.size() * 6 / 10), {}, "picture.png", {400, 224}},
        {"cut short, coded in passes.jpg", progressive.first(progressive.size() * 6 / 10), {}, "picture.png", {400, 224}},
        {"without its end, coded in passes.jpg", progressive.chopped(2), scene, "picture.png", {400, 224}},
        {"whole, coded in passes.jpg", progressive, scene, "picture.jpg", {400, 224}},
        {"turned.jpg", turnedJpeg(jpeg), scene.transformed(QTransform().rotate(90)), "picture.png", {224, 400}},
        {"see-through.png", imageBytes(glass, "PNG"), overBlack, "picture.png", {400, 224}},
        {"panorama.png", imageBytes(panorama, "PNG"), panorama, "picture.png", {16384, 385}},
    };
    if (progressive.indexOf(QByteArray::fromHex("ffc2")) < 0) {
        fault("S15.1335", QStringLiteral("Qt wrote no JPEG coded in passes"));
        return;
    }
    for (const Case& c : cases) {
        const QString file = place.at(QLatin1StringView(c.name));
        if (!writeBytes(file, c.bytes)) {
            fault("S15.1335", QStringLiteral("%1 could not be written").arg(file));
            continue;
        }
        // GOAL: S15.1335 -- what the daemon shows of an imported picture is what its preview shows: a JPEG cut short, one
        //       coded in passes and without its end, one marked as turned, a see-through picture, and one longer than
        //       graphics cards hold. No memory that was never written, no picture on its side, no colour from behind glass.
        // WHY-THIS-SHAPE: the stored file is read with stb_image, as the daemon does. Reading it with Qt, as the import
        //       did, would show every one of them right.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, app/library/media_file.cpp, each reverted: jpegReadsAsItStands()
        //       answering true -> red on the three cut ones, "stored as picture.jpg"; `!turned &&` deleted -> red on turned.jpg;
        //       `!*seeThrough &&` deleted -> red on see-through.png; `!tooLong &&` deleted -> red on panorama.png;
        //       flattened()'s conversion made Format_ARGB32 -> red on see-through.png.
        const ImportResult r = place.import(file);
        const Wallpaper w = readWallpaperFolder(r.folderPath);
        const QImage preview = previewOf(w);
        const QImage shown = asDaemonReads(w.assetPath);
        const double apart = pictureDistance(shown, preview);
        const double wrong = c.shows.isNull() ? 0 : pictureDistance(shown, c.shows);
        expect(r.outcome == ImportResult::Outcome::Imported && QFileInfo(w.assetPath).fileName() == QLatin1StringView(c.asset)
                   && shown.size() == c.size && apart < 6 && wrong < 6,
               QStringLiteral("S15.1335: %1 gave %2, stored as %3; the daemon reads it as %4x%5, %6 away from its preview and %7 from the picture")
                   .arg(QLatin1StringView(c.name), describe(r), QFileInfo(w.assetPath).fileName())
                   .arg(shown.width()).arg(shown.height()).arg(apart).arg(wrong));
    }

    // GOAL: S15.1335 -- a video with damaged frames in it is imported, with its picture as its preview.
    // WHY-THIS-SHAPE: every other frame is damaged, the one at each place the preview is looked for among them, so an import that
    //       gives up at a damaged frame finds none.
    // CONTROL: test6c-kit, control_batch.sh 2026-12-22, reverted: media_file.cpp next()'s `continue` for AVERROR_INVALIDDATA
    //       and its avcodec_send_packet(), where that fails, both made `return false` -> red, "S15.1335: a video with damaged
    //       frames gave Refused".
    const QString hurt = place.at(QStringLiteral("hurt.mkv"));
    if (const QString why = writeVideo(hurt, {.muxer = "matroska", .codec = AV_CODEC_ID_MJPEG, .frames = 60, .keyEvery = 1,
                                              .picture = [&scene](int) { return scene; }, .damaged = [](int i) { return i % 2 == 0; }});
        !why.isEmpty()) {
        fault("S15.1335", why);
        return;
    }
    const ImportResult r = place.import(hurt);
    const double away = pictureDistance(previewOf(readWallpaperFolder(r.folderPath)), scene);
    expect(r.outcome == ImportResult::Outcome::Imported && away < 8,
           QStringLiteral("S15.1335: a video with damaged frames gave %1, its preview %2 away from its picture").arg(describe(r)).arg(away));
}

// S15.1336
void anyDamage(const QString& root) {
    const Place place(root + QStringLiteral("/any"));
    const QImage scene = scenePicture(kSea, {96, 54});
    const auto still = [&scene](int) { return scene; };
    const QString video = place.at(QStringLiteral("whole.mp4")), other = place.at(QStringLiteral("whole.mkv"));
    if (!writeVideo(video, {.frames = 12, .picture = still}).isEmpty() || !writeVideo(other, {.muxer = "matroska", .frames = 12, .picture = still}).isEmpty()) {
        fault("S15.1336", QStringLiteral("the videos could not be made"));
        return;
    }
    const std::pair<const char*, QByteArray> wholes[] = {{"mp4", readBytes(video).value_or(QByteArray())},
                                                         {"mkv", readBytes(other).value_or(QByteArray())},
                                                         {"png", imageBytes(scene, "PNG")},
                                                         {"jpg", imageBytes(scene, "JPEG", 90)},
                                                         {"webp", imageBytes(scene, "WEBP", 90)}};
    // Of a fixed seed, so every run damages alike.
    QRandomGenerator random(20261222);
    int imported = 0, refused = 0;
    double worst = 0;
    for (const auto& [ending, whole] : wholes) {
        for (int i = 0; i < 40; ++i) {
            QByteArray bytes = whole;
            if (i % 4 == 0) {
                bytes.truncate(random.bounded(8, int(whole.size())));
            } else {
                for (int n = 0; n < 1 + i / 4; ++n) {
                    bytes[random.bounded(8, int(whole.size()))] = char(random.bounded(256));
                }
            }
            const QString file = place.at(QStringLiteral("d%1.%2").arg(i).arg(QLatin1StringView(ending)));
            if (!writeBytes(file, bytes)) {
                fault("S15.1336", QStringLiteral("%1 could not be written").arg(file));
                return;
            }
            // GOAL: S15.1336 -- whatever is damaged in a file, the import ends: with a wallpaper the library can list and a
            //       preview, or refused with a sentence and nothing left. The app goes on.
            // WHY-THIS-SHAPE: a crash or a hang ends this whole entry, which ctest reports; there is no line of ours for it.
            // CONTROL: test6c-kit, control_batch.sh 2026-12-22, reverted: media_file.cpp's refusal of a null picture given no
            //       sentence -> red, "S15.1336: ... gave Refused """. The crash half has no control: any break that crashes
            //       is red by the exit alone.
            // COVERAGE-ASSERT: both endings are counted.
            const ImportResult r = place.import(file);
            const Wallpaper w = readWallpaperFolder(r.folderPath);
            const bool in = r.outcome == ImportResult::Outcome::Imported || r.outcome == ImportResult::Outcome::AlreadyPresent;
            const bool good = in ? w.usable() && !previewOf(w).isNull() : r.outcome == ImportResult::Outcome::Refused && !r.problem.isEmpty();
            in ? ++imported : ++refused;
            expect(good, QStringLiteral("S15.1336: damage %1 to the %2 gave %3").arg(i).arg(QLatin1StringView(ending), describe(r)));
            if (in && w.type == u"static") {
                worst = std::max(worst, pictureDistance(asDaemonReads(w.assetPath), previewOf(w)));
            }
        }
    }
    std::printf("anyDamage: %d imported, %d refused; a stored picture is at most %.1f away from its preview\n", imported, refused, worst);
    expect(imported >= 20 && refused >= 20, QStringLiteral("S15.1336: %1 damaged files were imported and %2 refused; too few of one to say").arg(imported).arg(refused));
    expect(entriesOf(place.library).filter(QStringLiteral(".import-")).isEmpty(), QStringLiteral("S15.1336: unfinished folders were left"));
}

// A scene with two settings, files in folders, and a wallpaper.json that is not Wallpaper Engine's.
Entries sceneFolder(const QString& title) {
    return sceneItemWith(title, R"({"speed": {"order": 1, "text": "Speed", "type": "slider", "value": 3, "min": 1, "max": 9},
                                    "snow": {"order": 2, "text": "Snow", "type": "bool", "value": true}})")
           + Entries{{QStringLiteral("materials/deep/one.tex"), QByteArray(3000, 'm')},
                     {QStringLiteral("sounds/wind.ogg"), "wind"},
                     {QStringLiteral(".hidden"), "kept too"}};
}

// S15.1338
void projects(const QString& root) {
    const Place place(root + QStringLiteral("/projects"));
    const QString folder = place.at(QStringLiteral("Winter copy"));
    if (const QString why = writeFolder(folder, sceneFolder(QStringLiteral("Winter Night")) + Entries{{QStringLiteral("wallpaper.json"), "{}"}}); !why.isEmpty()) {
        fault("S15.1338", why);
        return;
    }
    const auto before = contentsOf(folder, true);
    // GOAL: S15.1338 -- a Wallpaper Engine wallpaper's folder comes in whole, every file and folder of it, with its title and
    //       its settings, and is itself left as it was; naming its project.json is naming it.
    // WHY-THIS-SHAPE: a wallpaper.json at the top is the one thing left out, or the copy would be read as another kind and
    //       its settings lost; the whole contents are compared, so one file fewer is red.
    // CONTROL: test6c-kit, control_batch.sh 2026-12-22, app/library/importer.cpp, each reverted: planFolder() not going into
    //       folders -> red, "S15.1338: the folder gave ... holding"; its `name == manifest::kManifestName` deleted -> red here;
    //       projectFolderOf() answering nothing for a project.json -> red, "its project.json gave".
    const ImportResult r = place.import(folder);
    const Wallpaper w = readWallpaperFolder(r.folderPath);
    auto want = contentsOf(folder);
    want.remove(QStringLiteral("wallpaper.json"));
    auto got = contentsOf(r.folderPath);
    got.remove(QLatin1StringView(kImportRecordName));
    QStringList settings;
    for (const WallpaperProperty& p : w.properties) settings.append(p.key);
    expect(r.outcome == ImportResult::Outcome::Imported && w.usable() && w.type == u"scene" && w.title == u"Winter Night" && got == want
               && settings == QStringList{QStringLiteral("scene.speed"), QStringLiteral("scene.snow")} && !previewOf(w).isNull(),
           QStringLiteral("S15.1338: the folder gave %1, a %2 titled \"%3\" holding [%4] with the settings [%5]")
               .arg(describe(r), w.type, w.title, got.keys().join(u", "), settings.join(u", ")));
    const ImportResult named = place.import(folder + QStringLiteral("/project.json"));
    expect(named.outcome == ImportResult::Outcome::AlreadyPresent && named.folderPath == r.folderPath && contentsOf(folder, true) == before,
           QStringLiteral("S15.1338: its project.json gave %1; the folder is unchanged %2").arg(describe(named)).arg(contentsOf(folder, true) == before));

    // GOAL: S15.1338 -- or not at all: with one file that cannot be read, or a link in it, nothing of it is left in the library,
    //       and the file is named.
    // CONTROL: test6c-kit, control_batch.sh 2026-12-22, importer.cpp, each reverted: digestOf() passing over a file it cannot
    //       open -> red, "S15.1338: a folder with a file nobody may read gave Imported"; planFolder() passing over
    //       links -> red, "a folder with a link gave Imported".
    if (::geteuid() == 0) {
        notVerified("S15.1338 (a file that cannot be read)", "running as root, which can read it");
        return;
    }
    const QString closed = place.at(QStringLiteral("closed"));
    const QString linked = place.at(QStringLiteral("linked"));
    const QString shut = closed + QStringLiteral("/materials/deep/one.tex");
    if (!writeFolder(closed, sceneFolder(QStringLiteral("Closed"))).isEmpty() || !setMode(shut, 0)
        || !writeFolder(linked, sceneFolder(QStringLiteral("Linked"))).isEmpty() || !QFile::link(QStringLiteral("/etc/hostname"), linked + QStringLiteral("/sounds/away"))) {
        fault("S15.1338", QStringLiteral("the two folders could not be built"));
        return;
    }
    const QStringList had = entriesOf(place.library);
    const ImportResult c = place.import(closed);
    const QStringList afterClosed = entriesOf(place.library);
    const ImportResult l = place.import(linked);
    static_cast<void>(setMode(shut, 0644));
    expect(c.outcome == ImportResult::Outcome::Failed && c.problem == u"materials/deep/one.tex cannot be opened: Permission denied." && afterClosed == had,
           QStringLiteral("S15.1338: a folder with a file nobody may read gave %1 and left [%2]").arg(describe(c), afterClosed.join(u", ")));
    expect(l.outcome == ImportResult::Outcome::Refused && l.problem == u"sounds/away is a link or a special file, which a wallpaper may not hold."
               && entriesOf(place.library) == had,
           QStringLiteral("S15.1338: a folder with a link gave %1").arg(describe(l)));
}

// S15.1339
void steamsOwn(const QString& root) {
    const Place place(root + QStringLiteral("/steamsown"));
    const QString steam = place.at(QStringLiteral("steam"));
    const QString item = steamItemFolder(steam) + QStringLiteral("/1001");
    const QString copy = place.at(QStringLiteral("copy"));
    const QString changed = place.at(QStringLiteral("changed"));
    Entries edited = sceneFolder(QStringLiteral("Harbour"));
    // As long as it was: only its bytes tell.
    edited.last().second = "KEPT TOO";
    if (!writeFolder(item, sceneFolder(QStringLiteral("Harbour"))).isEmpty() || !writeFolder(copy, sceneFolder(QStringLiteral("Harbour"))).isEmpty()
        || !writeFolder(changed, edited).isEmpty()) {
        fault("S15.1339", QStringLiteral("the item and its copies could not be built"));
        return;
    }
    const QList<Wallpaper> listed = scanWorkshop({steamItemFolder(steam)}).items;
    if (listed.size() != 1 || !listed[0].usable()) {
        fault("S15.1339", QStringLiteral("the item is not listed as usable"));
        return;
    }
    // GOAL: S15.1339 -- a wallpaper Steam already has is opened, not copied: named in Steam's folder, by its project.json there,
    //       or as an exact copy elsewhere. A copy that differs in one file is another wallpaper, and is taken.
    // CONTROL: test6c-kit, control_batch.sh 2026-12-22, importer.cpp importProject(), each reverted: the sameFolder() test made
    //       false and steamsOwn() answering nothing -> red, "S15.1339: Steam's own folder gave Imported"; steamsOwn() alone ->
    //       red on the copy; its digestOf() comparison deleted -> red, "a changed copy gave AlreadyPresent".
    for (const auto& [what, path] : {std::pair("Steam's own folder", item), std::pair("its project.json", item + QStringLiteral("/project.json")),
                                     std::pair("a copy of it", copy)}) {
        const ImportResult r = place.import(path, listed);
        expect(r.outcome == ImportResult::Outcome::AlreadyPresent && r.folderPath == item && entriesOf(place.library).isEmpty(),
               QStringLiteral("S15.1339: %1 gave %2 at %3; the library holds %4 folders")
                   .arg(QLatin1StringView(what), describe(r), r.folderPath).arg(entriesOf(place.library).size()));
        QDir(place.library).removeRecursively();
    }
    const ImportResult r = place.import(changed, listed);
    expect(r.outcome == ImportResult::Outcome::Imported, QStringLiteral("S15.1339: a changed copy gave %1").arg(describe(r)));
}

// S15.1340
void beforeListed(const QString& root) {
    const Place place(root + QStringLiteral("/before"));
    const QString steam = place.at(QStringLiteral("steam"));
    const QString item = steamItemFolder(steam) + QStringLiteral("/1001");
    const QString picture = place.at(QStringLiteral("Quay.png"));
    const QString note = place.at(QStringLiteral("note.txt"));
    if (!writeFolder(item, sceneFolder(QStringLiteral("Harbour"))).isEmpty() || !writeBytes(picture, imageBytes(scenePicture(kSea), "PNG"))
        || !writeBytes(note, "just some words")) {
        fault("S15.1340", QStringLiteral("the item and the picture could not be built"));
        return;
    }
    Importer importer(place.at(QStringLiteral("drop")), place.library);
    std::optional<QList<Wallpaper>> known;
    importer.setWallpapers([&known] { return known; });
    QStringList imported;
    QObject::connect(&importer, &Importer::imported, [&imported](const QString& folder) { imported.append(folder); });
    // GOAL: S15.1340 -- one of Steam's named before the library is listed, as on the command line, is opened once it is, and
    //       not copied; a picture and a refusal named after it do not wait for it, and the app says it is busy until then.
    // WHY-THIS-SHAPE: the item is named first, so what comes after it can only have gone past it. The picture's end is waited
    //       for, and the pool is then idle, so an item that did not wait would show as a second folder.
    // CONTROL: test6c-kit, control_batch.sh 2026-12-22, importer.cpp runNext(), each reverted: `!wallpapers &&` made
    //       `false &&` -> red, "S15.1340: before the library was listed 2 came in"; `wallpapers || !job.waitsForLibrary` made
    //       `wallpapers.has_value()` -> red, "the picture never came in".
    importer.importPath(item);
    importer.importPath(picture);
    importer.importFile(QUrl::fromLocalFile(note));
    if (!waitUntil([&] { return !imported.isEmpty() && !importer.problems().isEmpty(); }, kWaitMs)) {
        expect(false, QStringLiteral("S15.1340: the picture never came in, or the text was never refused, while the item waited (busy %1)").arg(importer.busy()));
        return;
    }
    pump(100);
    static_cast<void>(QThreadPool::globalInstance()->waitForDone(kWaitMs));
    pump(50);
    const QStringList early = imported;
    const bool waiting = importer.busy();
    expect(early.size() == 1 && early[0].startsWith(place.library) && entriesOf(place.library).size() == 1 && waiting,
           QStringLiteral("S15.1340: before the library was listed %1 came in, the library holds %2 folders, busy %3")
               .arg(early.size()).arg(entriesOf(place.library).size()).arg(waiting));
    known = scanWorkshop({steamItemFolder(steam)}).items;
    importer.wallpapersListed();
    const bool ended = waitUntil([&] { return !importer.busy(); }, kWaitMs);
    expect(ended && imported.size() == 2 && imported[1] == item && entriesOf(place.library).size() == 1
               && importer.problems() == QStringList{QStringLiteral("note.txt could not be imported. WallpaperX takes .wpx files, videos (mp4, webm, mkv, mov), "
                                                                    "pictures (png, jpg, jpeg, webp), and a Wallpaper Engine wallpaper's folder or its project.json.")},
           QStringLiteral("S15.1340: once it was listed (ended %1) the imports gave [%2], the library holds %3 folders, said [%4]")
               .arg(ended).arg(imported.join(u", ")).arg(entriesOf(place.library).size()).arg(importer.problems().join(u" | ")));
}

// S15.1337
void stopped(const QString& root) {
    const Place place(root + QStringLiteral("/stopped"));
    const QString video = place.at(QStringLiteral("long.mp4"));
    const QString picture = place.at(QStringLiteral("still.webp"));
    const QString folder = place.at(QStringLiteral("folder"));
    const QImage scene = scenePicture(kSea);
    if (!writeVideo(video, {.frames = 60, .picture = [&scene](int) { return scene; }}).isEmpty() || !writeBytes(picture, imageBytes(scene, "WEBP", 90))
        || !writeFolder(folder, sceneFolder(QStringLiteral("Stopped"))).isEmpty()) {
        fault("S15.1337", QStringLiteral("the files could not be made"));
        return;
    }
    struct Case {
        const char* what;
        QString path;
        StopAt at;
    };
    const Case cases[] = {{"a video while its picture is looked for", video, StopAt::FirstVideoRead},
                          {"a video while it is copied", video, StopAt::WhileCopying},
                          {"a picture while it is stored", picture, StopAt::WhileCopying},
                          {"a Wallpaper Engine folder while it is copied", folder, StopAt::WhileCopying}};
    for (const Case& c : cases) {
        const auto before = contentsOf(place.dir, true);
        g_stop = false;
        g_copying = false;
        g_stopsGiven = 0;
        g_stopAt = c.at;
        const auto disarm = qScopeGuard([] { g_stopAt = StopAt::Never; });
        // GOAL: S15.1337 -- an import stopped part-way ends, says it was stopped rather than that the file is bad, leaves nothing in
        //       the library, and the file named is as it was.
        // WHY-THIS-SHAPE: the stop is given from inside the import's own read, so it always lands at the step named; a stop
        //       after some milliseconds would land anywhere, also after the end.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, importer.cpp, each reverted: importMedia()'s
        //       `cancelled ? failed(importStopped()) :` deleted -> red on the first, "gave Refused"; readThrough()'s and
        //       syncTree()'s tests of `cancelled` both deleted -> red on the other three, "gave Imported"; ~TemporaryFolder's removeImport() deleted -> red, "left [.import-".
        // COVERAGE-ASSERT: the stop must have been given.
        const ImportResult r = importAny(c.path, place.library, {}, g_stop);
        g_stopAt = StopAt::Never;
        if (g_stopsGiven != 1) {
            harnessFailure(std::string("S15.1337: the import of ") + c.what + " never came to the read the stop is given at");
            continue;
        }
        const QStringList left = entriesOf(place.library);
        QDir(place.library).removeRecursively();
        expect(r.outcome == ImportResult::Outcome::Failed && r.problem == u"The import was stopped." && left.isEmpty() && contentsOf(place.dir, true) == before,
               QStringLiteral("S15.1337: %1, stopped, gave %2 and left [%3]").arg(QLatin1StringView(c.what), describe(r), left.join(u", ")));
    }
}

} // namespace

int main(int argc, char* argv[]) {
    wallpaperx::testing::g_testName = "import_media";
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        notVerified("S15.1330-S15.1340, S15.1375", "no temporary folder could be made");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    isolateXdg(scratch.path());
    av_log_set_level(AV_LOG_QUIET);
    QGuiApplication app(argc, argv);
    const QString root = scratch.path();
    runPhase("kinds", [&] { kinds(root); });
    runPhase("names", [&] { names(root); });
    runPhase("previews", [&] { previews(root); });
    runPhase("turned", [&] { turned(root); });
    runPhase("refusals", [&] { refusals(root); });
    runPhase("damaged", [&] { damaged(root); });
    runPhase("anyDamage", [&] { anyDamage(root); });
    runPhase("projects", [&] { projects(root); });
    runPhase("steamsOwn", [&] { steamsOwn(root); });
    runPhase("beforeListed", [&] { beforeListed(root); });
    runPhase("stopped", [&] { stopped(root); });
    static_cast<void>(QThreadPool::globalInstance()->waitForDone(30000));
    return verdict();
}
