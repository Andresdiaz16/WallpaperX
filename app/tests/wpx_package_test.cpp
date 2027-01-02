// SPDX-License-Identifier: GPL-3.0-or-later

// app/library/wpx_package.cpp and app/library/preview_image_provider.cpp, with no bus and no
// event loop: one wallpaper.json, one .wpx archive, one wallpaper folder, one library folder, one
// preview address at a time. Goals S15.31-S15.35, S15.45, S15.47, S15.48, S15.50, S15.51, S15.53,
// S15.55, S15.67, S15.68, S15.221-S15.225 in GOALS.md; the last graded against the daemon's own
// property rules (daemon_rules.cpp).

#include "audio_probe.h"
#include "daemon_rules.h"
#include "openat2_shim.h"
#include "preview_image_provider.h"
#include "wpx_fixtures.h"
#include "wpx_package.h"

#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QImageReader>
#include <QQuickTextureFactory>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QUrl>

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <thread>

#include <csignal>

#include <fcntl.h>
#include <linux/openat2.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::check;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::notVerified;

namespace {

constexpr int kFifoTimeoutMs = 3000;

QString keysOf(const QList<WallpaperProperty>& properties) {
    QStringList keys;
    for (const WallpaperProperty& p : properties) {
        keys.append(p.key);
    }
    return keys.join(u',');
}

QByteArray edited(const std::function<void(OrderedJson&)>& change) {
    OrderedJson json = planManifest();
    change(json);
    return jsonBytes(json);
}

// What the provider answers QML with for `id`; null is how QML learns that there is no picture.
std::unique_ptr<QQuickTextureFactory> provided(const QString& id, QSize* size, QSize box = {}) {
    return std::unique_ptr<QQuickTextureFactory>(PreviewImageProvider().requestTexture(id, size, box));
}

// runBounded (wpx_fixtures.h) catches this file's throws too.
// CONTROL: shared/wallpaper_manifest.cpp, parse()'s `Json::parse_error` and `Json::exception` catch clauses deleted
//       (control_batch 2026-11-10, each alone, reverted) -> red, "FAIL: S15.34: scanning a library holding a FIFO
//       threw ..."; graded Failed, not aborted.

bool isBrokenOnly(const Wallpaper& w) {
    return !w.usable() && !w.problem.isEmpty() && w.type.isEmpty() && w.title.isEmpty() && w.author.isEmpty() &&
           w.tags.isEmpty() && w.assetName.isEmpty() && w.previewName.isEmpty() && w.properties.isEmpty() &&
           w.previewSource().isEmpty() && w.assetPath.isEmpty();
}

// readWallpaper on the archive at `path`, opened as the importer opens one. A fixture that cannot
// be opened is a harness fault, and reads as no wallpaper.
Wallpaper readArchive(const QString& path) {
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        harnessFailure("S15.33: " + path.toStdString() + " could not be opened: " + std::strerror(errno));
        return {};
    }
    Wallpaper read = readWallpaper(fd, path);
    ::close(fd);
    return read;
}

bool makeSymlink(const QString& target, const QString& link) {
    return ::symlink(QFile::encodeName(target).constData(), QFile::encodeName(link).constData()) == 0;
}

// Rewrites `path` in place with the same bytes and sets its modification time `plusNs` later
// before closing it. Whether the inode and size stayed and the time moved.
bool rewriteLater(const QString& path, qint64 plusNs) {
    const auto bytes = readBytes(path);
    struct stat before {};
    if (!bytes || ::stat(QFile::encodeName(path).constData(), &before) != 0) {
        return false;
    }
    const int fd = ::open(QFile::encodeName(path).constData(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const qint64 when = qint64(before.st_mtim.tv_sec) * 1'000'000'000 + before.st_mtim.tv_nsec + plusNs;
    const timespec times[2] = {{0, UTIME_OMIT}, {when / 1'000'000'000, when % 1'000'000'000}};
    struct stat after {};
    const bool done = ::write(fd, bytes->constData(), size_t(bytes->size())) == bytes->size() && ::futimens(fd, times) == 0 &&
                      ::fstat(fd, &after) == 0;
    return ::close(fd) == 0 && done && after.st_ino == before.st_ino && after.st_size == before.st_size &&
           (after.st_mtim.tv_sec != before.st_mtim.tv_sec || after.st_mtim.tv_nsec != before.st_mtim.tv_nsec);
}

// S15.31
void manifestOrderAndFields() {
    const auto plan = parseManifest(QByteArray(kPlanManifest));
    if (!plan) {
        expect(false, QStringLiteral("S15.31: PLAN.md's example manifest was refused: %1").arg(plan.error()));
        return;
    }
    // GOAL: S15.31 -- properties come out in the order wallpaper.json lists them, never sorted.
    // WHY-THIS-SHAPE: PLAN's keys are speed, mute, tint (alphabetical would be mute, speed, tint) and
    //       the second manifest's are zoom, glow, alpha, so a sort in either direction goes red;
    //       a manifest already in alphabetical order would pass a sorting implementation.
    // CONTROL: shared/wallpaper_manifest.cpp, `using Json = nlohmann::ordered_json;` made `nlohmann::json`
    //       (control_batch 2026-11-10, each alone, reverted) -> red, "S15.31: properties came out as mute,speed,tint".
    expect(keysOf(plan->properties) == QStringLiteral("speed,mute,tint"),
           QStringLiteral("S15.31: properties came out as %1, not speed,mute,tint").arg(keysOf(plan->properties)));
    const auto reversed = parseManifest(edited([](OrderedJson& j) {
        j["properties"] = OrderedJson::parse(R"({"zoom": {"type": "float", "default": 1, "min": 0, "max": 2},
                                                "glow": {"type": "bool", "default": false},
                                                "alpha": {"type": "color", "default": "#000000"}})");
    }));
    expect(reversed && keysOf(reversed->properties) == QStringLiteral("zoom,glow,alpha"),
           QStringLiteral("S15.31: properties came out as %1, not zoom,glow,alpha")
               .arg(reversed ? keysOf(reversed->properties) : reversed.error()));

    expect(plan->type == u"video" && plan->title == u"Ocean Waves" && plan->author == u"someone" &&
               plan->tags == QStringList{QStringLiteral("nature"), QStringLiteral("relaxing")} &&
               plan->assetName == u"assets/video.mp4" && plan->previewName == u"preview.png",
           QStringLiteral("S15.31: PLAN's manifest read as type %1, title %2, author %3, tags %4, file %5, preview %6")
               .arg(plan->type, plan->title, plan->author, plan->tags.join(u','), plan->assetName, plan->previewName));
    if (plan->properties.size() == 3) {
        const WallpaperProperty& speed = plan->properties[0];
        const WallpaperProperty& mute = plan->properties[1];
        const WallpaperProperty& tint = plan->properties[2];
        expect(speed.type == WallpaperProperty::Type::Float && speed.minimum == 0.1 && speed.maximum == 2.0 &&
                   speed.defaultValue == QVariant(1.0) && speed.label == u"Speed",
               QStringLiteral("S15.31: speed read as %1 [%2, %3] default %4 label %5")
                   .arg(speed.typeName())
                   .arg(speed.minimum)
                   .arg(speed.maximum)
                   .arg(speed.defaultValue.toString(), speed.label));
        expect(mute.type == WallpaperProperty::Type::Bool && mute.defaultValue == QVariant(true),
               QStringLiteral("S15.31: mute read as %1 default %2").arg(mute.typeName(), mute.defaultValue.toString()));
        // GOAL: S15.31 -- a colour default is stored lower-case, so "#FFFFFF" and "#ffffff" are one value.
        // CONTROL: shared/property_rules.h toString(Colour)'s `"#%02x%02x%02x"` made `"#%02X%02X%02X"` (control_batch
        //       2026-11-10, reverted) -> red, "S15.31: tint read as color default #FFFFFF".
        expect(tint.type == WallpaperProperty::Type::Color && tint.defaultValue == QVariant(QStringLiteral("#ffffff")),
               QStringLiteral("S15.31: tint read as %1 default %2").arg(tint.typeName(), tint.defaultValue.toString()));
    }

    // GOAL: S15.31 -- schema_version 1 written as a JSON integer is read like "1".
    // CONTROL: shared/wallpaper_manifest.cpp, parse()'s `|| (version->is_number_integer() && ...)` term deleted
    //       (control_batch 2026-11-10, each alone, reverted) -> red, "S15.31: schema_version 1 as an integer was
    //       refused".
    const auto integer = parseManifest(edited([](OrderedJson& j) { j["schema_version"] = 1; }));
    expect(integer.has_value(), QStringLiteral("S15.31: schema_version 1 as an integer was refused: %1")
                                    .arg(integer ? QString() : integer.error()));
}

// S15.32, S15.48
void malformedManifests() {
    struct Case {
        const char* what;
        QByteArray json;
        const char* reason;
    };
    QByteArray badUtf8(kPlanManifest);
    badUtf8.replace("Ocean Waves", "Ocean \xff Waves");
    QByteArray overflow(kPlanManifest);
    overflow.replace("\"default\": 1.0", "\"default\": 1e999");
    const auto property = [](const char* key, const char* spec) {
        return edited([key, spec](OrderedJson& j) { j["properties"][key] = OrderedJson::parse(spec); });
    };
    const Case cases[] = {
        {"a JSON array", "[1, 2]", "is not a JSON object"},
        {"invalid JSON", "{ nope", "is not valid JSON"},
        {"invalid UTF-8 in a string", badUtf8, "is not valid JSON"},
        {"a number too large for a double", overflow, "wallpaper.json holds a number too large to read."},
        {"no schema_version", edited([](OrderedJson& j) { j.erase("schema_version"); }), "has no schema_version"},
        {"schema_version \"2\"", edited([](OrderedJson& j) { j["schema_version"] = "2"; }), "schema version \"2\""},
        {"schema_version 2.0", edited([](OrderedJson& j) { j["schema_version"] = 2.0; }), "schema version 2.0"},
        {"type gif", edited([](OrderedJson& j) { j["type"] = "gif"; }), "needs a type of static, video or shader"},
        {"type Video", edited([](OrderedJson& j) { j["type"] = "Video"; }), "needs a type of static, video or shader"},
        {"no type", edited([](OrderedJson& j) { j.erase("type"); }), "needs a type of static, video or shader"},
        {"empty title", edited([](OrderedJson& j) { j["title"] = ""; }), "has no title"},
        {"no title", edited([](OrderedJson& j) { j.erase("title"); }), "has no title"},
        {"numeric title", edited([](OrderedJson& j) { j["title"] = 5; }), "has no title"},
        {"numeric author", edited([](OrderedJson& j) { j["author"] = 5; }), "author that is not text"},
        {"no preview", edited([](OrderedJson& j) { j.erase("preview"); }), "has no \"preview\""},
        {"no file", edited([](OrderedJson& j) { j.erase("file"); }), "has no \"file\""},
        {"absolute file", edited([](OrderedJson& j) { j["file"] = "/etc/passwd"; }), "\"file\" is not a plain path"},
        {"file with ..", edited([](OrderedJson& j) { j["file"] = "assets/../../evil"; }), "\"file\" is not a plain path"},
        {"file with .", edited([](OrderedJson& j) { j["file"] = "./assets/video.mp4"; }), "\"file\" is not a plain path"},
        {"file with an empty part", edited([](OrderedJson& j) { j["file"] = "assets//video.mp4"; }), "\"file\" is not a plain path"},
        {"file with a backslash", edited([](OrderedJson& j) { j["file"] = "assets\\video.mp4"; }), "\"file\" is not a plain path"},
        {"absolute preview", edited([](OrderedJson& j) { j["preview"] = "/preview.png"; }), "\"preview\" is not a plain path"},
        {"a tag that is a number", edited([](OrderedJson& j) { j["tags"] = OrderedJson::parse(R"(["a", 1])"); }), "tags are not a list of text"},
        {"tags as one string", edited([](OrderedJson& j) { j["tags"] = "nature"; }), "tags are not a list of text"},
        {"properties as a list", edited([](OrderedJson& j) { j["properties"] = OrderedJson::array(); }), "properties are not an object"},
        {"a property that is a number", property("speed", "1"), "Property \"speed\" in wallpaper.json is not an object"},
        {"a property with an empty name", property("", R"({"type": "bool", "default": true})"),
         "a property whose name is not 1 to 64 letters, digits, \"_\", \"-\" or \".\"."},
        {"a numeric label", property("speed", R"({"type": "float", "default": 1, "min": 0, "max": 2, "label": 5})"), "label that is not text"},
        {"an unknown property type", property("speed", R"({"type": "int", "default": 1})"), "has type \"int\""},
        {"a property with no type", property("speed", R"({"default": 1})"), "Property \"speed\" in wallpaper.json has no type"},
        {"a property with no default", property("speed", R"({"type": "float", "min": 0, "max": 2})"), "has no default"},
        {"a float with no max", property("speed", R"({"type": "float", "default": 1, "min": 0})"), "needs a numeric min and max"},
        {"a float with min == max", property("speed", R"({"type": "float", "default": 1, "min": 1, "max": 1})"), "min that is not below its max"},
        {"a float with min > max", property("speed", R"({"type": "float", "default": 1, "min": 3, "max": 1})"), "min that is not below its max"},
        {"a float default above max", property("speed", R"({"type": "float", "default": 9, "min": 0, "max": 2})"), "default outside its min and max"},
        {"a bool default that is a number", property("mute", R"({"type": "bool", "default": 1})"), "default that is not a bool"},
        {"a colour default #abc", property("tint", R"({"type": "color", "default": "#abc"})"), "default that is not a color"},
        {"a colour default #aarrggbb", property("tint", R"({"type": "color", "default": "#ffffffff"})"), "default that is not a color"},
        {"a colour default red", property("tint", R"({"type": "color", "default": "red"})"), "default that is not a color"},
    };
    if (!overflow.contains("1e999")) {
        harnessFailure("S15.48: the 1e999 manifest could not be made from PLAN's example");
        return;
    }
    // GOAL: S15.32, S15.48 -- every malformed manifest is refused, and the sentence names what is
    //       wrong with it, not some other field; a number too large for a double is one of them.
    // WHY-THIS-SHAPE: each case asserts its own reason substring, so a validator that refuses for
    //       the wrong reason (the file check firing on a missing title, say) goes red; asserting only
    //       "was refused" would pass a parser that rejects everything.
    // CONTROL: shared/wallpaper_manifest.cpp, control_batch 2026-11-10, each alone, reverted: parse()'s
    //       `!doc.is_object()` made `false` -> red, "a JSON array was refused with ...has no schema_version"; the
    //       text() lambda's `.empty()` test dropped -> red, "empty title was accepted"; shared/property_rules.h
    //       isPropertyKey's `!key.empty() &&` dropped -> red, "a property with an empty name was accepted"; parseColour
    //       taking any 4-character "#..." -> red, "a colour default #abc was accepted" (its size test cannot simply be
    //       dropped: the reads past a short string would be undefined); the `Json::out_of_range` catch deleted -> red, "a number too
    //       large for a double was refused with "wallpaper.json cannot be read: ..."". The other rows' branches (type
    //       list, isPlainRelativePath's terms, tags, properties, parseProperty's tests) were not re-run since the
    //       rules moved to shared/wallpaper_manifest.cpp. Rows with no break of their own (invalid JSON or UTF-8, no
    //       schema_version, no type, numeric author, no preview/file, numeric label, a property with no type or max):
    //       removing those tests makes nlohmann throw or read past a missing key rather than accept.
    // COVERAGE-ASSERT: the case count is checked, so dropping rows fails.
    int checked = 0;
    for (const Case& c : cases) {
        const auto parsed = parseManifest(c.json);
        ++checked;
        if (parsed) {
            expect(false, QStringLiteral("S15.32: %1 was accepted").arg(QLatin1String(c.what)));
        } else {
            expect(parsed.error().contains(QLatin1String(c.reason)),
                   QStringLiteral("S15.32: %1 was refused with \"%2\", which does not say \"%3\"")
                       .arg(QLatin1String(c.what), parsed.error(), QLatin1String(c.reason)));
        }
    }
    expect(checked == 39, QStringLiteral("S15.32: %1 malformed manifests were checked, not 39").arg(checked));
}

// What parseManifest made of `json`, run in a forked child so a stack overflow is this case's verdict
// rather than the end of the binary.
struct ForkedParse {
    bool ran = false;
    int signal = 0;
    bool accepted = false;
    QString sentence;
};

ForkedParse parseForked(const QByteArray& json) {
    ForkedParse out;
    int pipeFds[2];
    if (::pipe(pipeFds) != 0) {
        return out;
    }
    const pid_t child = ::fork();
    if (child < 0) {
        ::close(pipeFds[0]);
        ::close(pipeFds[1]);
        return out;
    }
    if (child == 0) {
        ::close(pipeFds[0]);
        const auto parsed = parseManifest(json);
        const QByteArray said = parsed ? QByteArray("\x01") : parsed.error().toUtf8();
        qsizetype at = 0;
        while (at < said.size()) {
            const ssize_t n = ::write(pipeFds[1], said.constData() + at, size_t(said.size() - at));
            if (n <= 0) {
                break;
            }
            at += n;
        }
        ::_exit(0);
    }
    ::close(pipeFds[1]);
    QByteArray said;
    char buffer[65536];
    for (;;) {
        const ssize_t n = ::read(pipeFds[0], buffer, sizeof buffer);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        said.append(buffer, n);
    }
    ::close(pipeFds[0]);
    int status = 0;
    while (::waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            return out;
        }
    }
    out.ran = true;
    out.signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    out.accepted = said == "\x01";
    out.sentence = QString::fromUtf8(said);
    return out;
}

struct UnquotableCase {
    const char* what;
    QByteArray json;
};

// Each case refused with a short sentence that does not carry the value. Returns how many were graded.
int gradeUnquotable(const char* goal, const UnquotableCase* cases, std::size_t count) {
    constexpr qsizetype kMaxSentence = 200;
    int graded = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const UnquotableCase& c = cases[i];
        const QString what = QLatin1String(c.what);
        if (c.json == kPlanManifest) {
            harnessFailure(std::string(goal) + ": the manifest for " + c.what + " could not be made");
            continue;
        }
        const ForkedParse r = parseForked(c.json);
        if (!r.ran) {
            harnessFailure(std::string(goal) + ": the parse of " + c.what + " could not be forked");
            continue;
        }
        ++graded;
        if (r.signal != 0) {
            expect(false, QStringLiteral("%1: %2 crashed (signal %3)").arg(QLatin1String(goal), what).arg(r.signal));
            continue;
        }
        expect(!r.accepted, QStringLiteral("%1: %2 was accepted").arg(QLatin1String(goal), what));
        expect(r.sentence.size() <= kMaxSentence,
               QStringLiteral("%1: %2 was refused with a %3-character sentence").arg(QLatin1String(goal), what).arg(r.sentence.size()));
        expect(!r.sentence.contains(QChar(0x202e)) && !r.sentence.contains(u"xxxxxxxx"),
               QStringLiteral("%1: %2 was refused with a sentence that quotes it: \"%3\"")
                   .arg(QLatin1String(goal), what, r.sentence.left(kMaxSentence)));
    }
    return graded;
}

QByteArray deepValue() {
    return QByteArray(100000, '[') + QByteArray(100000, ']');
}

QByteArray longValue() {
    return '"' + QByteArray(1000000, 'x') + '"';
}

// S15.645
void unquotableValues() {
    // The value sits on the last key at every level: schema_version moved to the end of the
    // document, and type to the end of tint, the last property.
    const auto lastVersion = [](const QByteArray& value) {
        QByteArray json(kPlanManifest);
        json.replace("\"schema_version\": \"1\",", "");
        json.replace("\n  }\n}", "\n  },\n  \"schema_version\": " + value + "\n}");
        return json;
    };
    const auto lastType = [](const QByteArray& value) {
        QByteArray json(kPlanManifest);
        json.replace(R"("tint":  { "type": "color", "default": "#FFFFFF",         "label": "Tint"  })",
                     R"("tint": { "default": "#FFFFFF", "label": "Tint", "type": )" + value + " }");
        return json;
    };
    const UnquotableCase cases[] = {
        {"a schema_version nested 100000 deep", lastVersion(deepValue())},
        {"a 1,000,000-character schema_version", lastVersion(longValue())},
        {"a property type nested 100000 deep", lastType(deepValue())},
        {"a 1,000,000-character property type", lastType(longValue())},
        {"a property type holding U+202E", lastType("\"in\xe2\x80\xaet\"")},
        {"a schema_version holding 100000 numbers", lastVersion('[' + QByteArray(100000, '7').replace("7", "7,").chopped(1) + ']')},
    };
    // GOAL: S15.645 -- a schema_version or property type of any shape is refused with a short sentence:
    //       never a crash, and never a sentence carrying the value when it is deep, long or not plain ASCII.
    // WHY-THIS-SHAPE: parsed in a forked child, so a stack overflow is this case's FAIL, not a binary
    //       killed with no line. The deep cases are now refused by the depth limit before quotable() runs;
    //       the shallow 100000-number array is what still reaches quotable()'s refusal of a non-number.
    // CONTROL: shared/wallpaper_manifest.cpp quotable(), `else if (!value.is_number())` refusal deleted (control_batch
    //       2026-11-10, each alone, reverted) -> red, "S15.645: a schema_version holding 100000 numbers was refused
    //       with a 200076-character sentence". Its length and printable-ASCII terms were not re-run at the new site.
    // COVERAGE-ASSERT: every case must be graded, so a manifest that failed to build cannot thin this.
    const int graded = gradeUnquotable("S15.645", cases, std::size(cases));
    expect(graded == int(std::size(cases)), QStringLiteral("S15.645: %1 manifests were graded, not %2").arg(graded).arg(std::size(cases)));
}

// S15.659
void deepBeforeSiblings() {
    const auto firstVersion = [](const QByteArray& value) {
        QByteArray json(kPlanManifest);
        json.replace("\"schema_version\": \"1\"", "\"schema_version\": " + value);
        return json;
    };
    const auto firstType = [](const QByteArray& value) {
        QByteArray json(kPlanManifest);
        json.replace("\"type\": \"bool\"", "\"type\": " + value);
        return json;
    };
    const UnquotableCase cases[] = {
        {"a schema_version nested 100000 deep, with keys after it", firstVersion(deepValue())},
        {"a property type nested 100000 deep, with keys after it", firstType(deepValue())},
    };
    // GOAL: S15.659 -- a deeply nested value anywhere in wallpaper.json is refused without a crash,
    //       wherever it sits among its siblings.
    // WHY-THIS-SHAPE: the deep value is followed by more keys at each level, so growing the
    //       ordered_json object (a vector of pairs with a const key, copied rather than moved when it
    //       reallocates) copies the deep value recursively inside Json::parse.
    // CONTROL: shared/json_document.cpp, re-run 2026-11-12 (T28b) on the comment-aware count, control_batch,
    //       reverted: parseJsonDocument()'s `if (!nestsWithin(json, kMaxJsonDepth, comments))` made `if (false)` -> red,
    //       "S15.659: a schema_version nested 100000 deep, with keys after it crashed (signal 11)".
    const int graded = gradeUnquotable("S15.659", cases, std::size(cases));
    expect(graded == int(std::size(cases)), QStringLiteral("S15.659: %1 manifests were graded, not %2").arg(graded).arg(std::size(cases)));
}

// `levels` arrays and objects inside one another, alternating, around a 0.
QByteArray nested(int levels) {
    QByteArray open, close;
    for (int i = 0; i < levels; ++i) {
        open += (i % 2 == 0) ? "[" : "{\"k\":";
        close.prepend((i % 2 == 0) ? "]" : "}");
    }
    return open + '0' + close;
}

// PLAN's manifest with `before` as a key's value ahead of an "extra" key holding `value`; the document
// itself is one level, so `value` nested n deep makes n + 1.
QByteArray withExtra(const QByteArray& before, const QByteArray& value) {
    QByteArray json(kPlanManifest);
    json.replace("\n}", ",\n  \"note\": " + before + ",\n  \"extra\": " + value + "\n}");
    return json;
}

// S15.675
void manifestDepthLimit() {
    const QString kRefusal = QStringLiteral("wallpaper.json is nested more than 64 levels deep.");
    const QByteArray brackets(100, '[');
    struct Case {
        const char* what;
        QByteArray json;
        bool accepted;
    };
    const Case cases[] = {
        {"a document nested 64 deep", withExtra("\"\"", nested(63)), true},
        {"a document nested 65 deep", withExtra("\"\"", nested(64)), false},
        {"100 brackets inside a string", withExtra('"' + brackets + '"', "0"), true},
        {"100 brackets after an escaped quote inside a string", withExtra("\"\\\"" + brackets + '"', "0"), true},
        {"a string ending in an escaped backslash, then 65 deep", withExtra(R"("a\\")", nested(64)), false},
    };
    // GOAL: S15.675 -- wallpaper.json is accepted up to 64 levels of arrays and objects and refused at 65
    //       with exactly "wallpaper.json is nested more than 64 levels deep."; brackets inside strings,
    //       after an escaped quote too, are not levels, and an escaped backslash does not leave a string open.
    // WHY-THIS-SHAPE: the levels alternate arrays and objects, so a scan counting only one kind passes 65 as
    //       ~33; the escaped-backslash case is refused only if the string is seen to close before the deep value.
    // CONTROL: 2026-11-11, control_batch, reverted: shared/json_document.h kMaxJsonDepth 65 -> red, "S15.675: a
    //       document nested 65 deep was accepted". Re-run 2026-11-12 (T28b) on the comment-aware count, control_batch,
    //       --phase '^manifestDepthLimit$', each alone, reverted: shared/json_document.cpp nestsWithin()'s
    //       `escaped = true` made `false` -> red, "100 brackets after an escaped quote inside a string was
    //       refused"; `++depth > limit` made `>=` -> red, "a document nested 64 deep ..."; `'{'` no longer a
    //       level -> red, "a document nested 65 deep was accepted"; the `escaped = false` reset deleted -> red,
    //       "a string ending in an escaped backslash, then 65 deep ...".
    for (const Case& c : cases) {
        if (!c.json.contains("\"extra\"")) {
            harnessFailure(std::string("S15.675: the manifest for ") + c.what + " could not be made");
            continue;
        }
        const auto parsed = parseManifest(c.json);
        if (c.accepted) {
            expect(parsed.has_value(), QStringLiteral("S15.675: %1 was refused: %2")
                                           .arg(QLatin1String(c.what), parsed ? QString() : parsed.error()));
        } else {
            expect(!parsed && parsed.error() == kRefusal,
                   QStringLiteral("S15.675: %1 was %2").arg(QLatin1String(c.what), parsed ? QStringLiteral("accepted") : QStringLiteral("refused with: ") + parsed.error()));
        }
    }
}

// The keys the app sends beside every wallpaper's own properties (the four position keys and a video's
// "paused"), written out rather than read from the app.
void addAppSentDefaults(std::vector<std::pair<std::string, DaemonValue>>& set) {
    set.emplace_back("position", std::string("cover"));
    set.emplace_back("position.zoom", 1.0);
    set.emplace_back("position.x", 0.0);
    set.emplace_back("position.y", 0.0);
    set.emplace_back("paused", true);
}

// What the daemon makes of a wallpaper.json's properties as declared, sent with the app-sent defaults:
// its own propertiesError() on every default, and on a "volume"'s min and max, the two ends its
// slider can reach. Empty: accepted.
std::string daemonVerdict(const OrderedJson& properties) {
    std::vector<std::pair<std::string, DaemonValue>> defaults;
    std::string extremes;
    for (const auto& [key, spec] : properties.items()) {
        const std::string type = spec.value("type", "");
        if (type == "float") {
            defaults.emplace_back(key, spec.at("default").get<double>());
            if (key == "volume") {
                for (const char* end : {"min", "max"}) {
                    if (const std::string why = daemonPropertiesError({{key, spec.at(end).get<double>()}}); !why.empty()) {
                        extremes = why;
                    }
                }
            }
        } else if (type == "bool") {
            defaults.emplace_back(key, spec.at("default").get<bool>());
        } else {
            defaults.emplace_back(key, spec.at("default").get<std::string>());
        }
    }
    addAppSentDefaults(defaults);
    const std::string why = daemonPropertiesError(defaults);
    return why.empty() ? extremes : why;
}

DaemonValue toDaemon(const QVariant& value) {
    if (value.typeId() == QMetaType::Bool) {
        return value.toBool();
    }
    if (value.typeId() == QMetaType::Double) {
        return value.toDouble();
    }
    return value.toString().toStdString();
}

// What the daemon makes of everything the app can send for a usable wallpaper: the whole set of
// defaults as the app stored them with the app-sent defaults, then that set with each offered choice in
// its property's place, so rules on the whole set (the property count) apply to every probe. Empty:
// all accepted.
std::string daemonVerdictOnOffered(const QList<WallpaperProperty>& properties) {
    std::vector<std::pair<std::string, DaemonValue>> set;
    for (const WallpaperProperty& property : properties) {
        set.emplace_back(property.key.toStdString(), toDaemon(property.defaultValue));
    }
    addAppSentDefaults(set);
    if (std::string why = daemonPropertiesError(set); !why.empty()) {
        return why;
    }
    for (std::size_t i = 0; i < std::size_t(properties.size()); ++i) {
        const DaemonValue stored = set[i].second;
        for (const double choice : properties[static_cast<qsizetype>(i)].choices()) {
            set[i].second = choice;
            if (std::string why = daemonPropertiesError(set); !why.empty()) {
                return why + " (the choice " + std::to_string(choice) + ")";
            }
        }
        set[i].second = stored;
    }
    return {};
}

// S15.221-S15.225
void daemonPropertyRules() {
    const auto spec = [](const char* text) { return OrderedJson::parse(text); };
    const OrderedJson flag = spec(R"({"type": "bool", "default": true})");
    const auto one = [&](const std::string& key, const OrderedJson& s) {
        OrderedJson p = OrderedJson::object();
        p[key] = s;
        return p;
    };
    const auto many = [&](int n) {
        OrderedJson p = OrderedJson::object();
        for (int i = 0; i < n; ++i) {
            p["k" + std::to_string(i)] = flag;
        }
        return p;
    };
    const char* badKey = "a property whose name is not 1 to 64 letters, digits, \"_\", \"-\" or \".\".";
    struct Row {
        const char* goal;
        std::string what;
        OrderedJson properties;
        const char* reason; // nullptr: usable
    };
    // GOAL: S15.221 -- a property key outside [A-Za-z0-9_.-]{1,64} lists the wallpaper broken with
    //       that reason; a key of 64 allowed characters, and keys using every allowed character, are
    //       usable.
    // GOAL: S15.720 -- at most 251 properties of a wallpaper's own: 251 are usable, 252 list it broken
    //       saying so, so the four position keys and "paused" sent beside them stay within the daemon's 256.
    // GOAL: S15.223 -- "speed" is refused, naming its declared range, exactly when no playback speed
    //       (0.5, 1 or 2) lies inside that range; a range holding at least one is usable, however far
    //       it reaches past them; "Speed" is another key and is not restricted.
    // GOAL: S15.224 -- a "speed" that is not a float lists broken. ("mute" and "volume" are judged where
    //       the folder is read, knowing whether they are kept: soundPropertyRules.)
    // WHY-THIS-SHAPE: each refusal is paired with the usable case on the other side of its boundary
    //       (64/65 characters, 251/252 properties; a range ending at 0.5 or starting at 2, inclusive, beside
    //       ones just short of them, 0.4999 and 2.0001), so neither a
    //       validator that refuses too much nor one that refuses too little passes; each refusal's
    //       sentence is matched, so a refusal for some other reason is red.
    // CONTROL: control_batch 2026-11-10, each alone, reverted: shared/property_rules.h isPropertyKey's
    //       `key.size() <= kMaxPropertyKeyBytes` made `+ 1` -> red, "S15.221: a 65-character key was accepted"; `' '`
    //       added to its characters -> red, "S15.221: the key "my key" was accepted"; shared/wallpaper_manifest.cpp
    //       parseProperty's not-a-float test
    //       made `if (false)` -> red, "S15.224: a bool speed was refused with ..." (the empty choices catch it, with
    //       the wrong sentence); Property::choices()'s `>=`/`<=` made `>`/`<` -> red, "S15.223: speed from 0.1 to 0.5
    //       was refused". The `offered.empty()` refusal and playbackSpeedsText's separator (shared/playback_speed.h,
    //       unchanged) were not re-run.
    // GOAL: S15.255 -- a key with a trailing newline, also after 64 allowed characters, and a colour
    //       default with one, are refused, as the daemon refuses them.
    // WHY-THIS-SHAPE: a pattern anchored with `^...$` matches before a final "\n"; graded against
    //       the daemon (S15.225 below) as well as by sentence.
    // CONTROL: shared/property_rules.h, control_batch 2026-11-10, each alone, reverted: isPropertyKey taking
    //       `'\n'` -> red, "S15.255: a key ending in a newline was accepted"; parseColour taking `#rrggbb` followed by
    //       `'\n'` -> red, "S15.255: a colour default ending in a newline was accepted". The rules are character loops
    //       now, so a missing regex anchor cannot recur; a newline let through is the same failure.
    std::vector<Row> rows{
        {"S15.221", "a 64-character key", one(std::string(64, 'k'), flag), nullptr},
        {"S15.221", "a 65-character key", one(std::string(65, 'k'), flag), badKey},
        {"S15.221", "the key \"my key\"", one("my key", flag), badKey},
        {"S15.221", "the key \"a/b\"", one("a/b", flag), badKey},
        {"S15.221", "a non-ASCII key", one("\xc3\xa9", flag), badKey},
        {"S15.221", "letters as a key", one("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz", flag), nullptr},
        {"S15.221", "digits and _.- as a key", one("0123456789_.-", flag), nullptr},
        {"S15.720", "251 properties", many(251), nullptr},
        {"S15.720", "252 properties", many(252), "wallpaper.json has 252 properties; WallpaperX takes at most 251."},
        {"S15.223", "speed from 0.1 to 2", one("speed", spec(R"({"type": "float", "default": 1, "min": 0.1, "max": 2})")), nullptr},
        {"S15.223", "speed from -1 to 3", one("speed", spec(R"({"type": "float", "default": 1, "min": -1, "max": 3})")), nullptr},
        {"S15.223", "speed from 0.1 to 0.5", one("speed", spec(R"({"type": "float", "default": 0.5, "min": 0.1, "max": 0.5})")), nullptr},
        {"S15.223", "speed from 0.1 to 0.4999", one("speed", spec(R"({"type": "float", "default": 0.2, "min": 0.1, "max": 0.4999})")),
         "Property \"speed\" in wallpaper.json allows 0.1 to 0.4999, and WallpaperX plays video at 0.5, 1 or 2 times its speed."},
        {"S15.223", "speed from 0.6 to 0.9", one("speed", spec(R"({"type": "float", "default": 0.75, "min": 0.6, "max": 0.9})")),
         "Property \"speed\" in wallpaper.json allows 0.6 to 0.9, and WallpaperX plays video at 0.5, 1 or 2 times its speed."},
        {"S15.223", "speed from 2 to 5", one("speed", spec(R"({"type": "float", "default": 2, "min": 2, "max": 5})")), nullptr},
        {"S15.223", "speed from 2.0001 to 5", one("speed", spec(R"({"type": "float", "default": 3, "min": 2.0001, "max": 5})")),
         "Property \"speed\" in wallpaper.json allows 2.0001 to 5, and WallpaperX plays video at 0.5, 1 or 2 times its speed."},
        {"S15.223", "\"Speed\" from 0 to 5 at 0.3", one("Speed", spec(R"({"type": "float", "default": 0.3, "min": 0, "max": 5})")), nullptr},
        {"S15.224", "a bool speed", one("speed", flag), "Property \"speed\" in wallpaper.json is not a float, and WallpaperX reads a video's speed as one."},
        {"S15.224", "a colour speed", one("speed", spec(R"({"type": "color", "default": "#ffffff"})")),
         "Property \"speed\" in wallpaper.json is not a float, and WallpaperX reads a video's speed as one."},
        {"S15.255", "a key ending in a newline", one("glow\n", flag), badKey},
        {"S15.255", "a 64-character key and a newline", one(std::string(64, 'k') + "\n", flag), badKey},
        {"S15.255", "a colour default ending in a newline", one("tint", OrderedJson{{"type", "color"}, {"default", "#aabbcc\n"}}),
         "Property \"tint\" in wallpaper.json has a default that is not a color."},
    };
    // Every printable ASCII character the rule leaves out, as a one-character key.
    int outside = 0;
    for (char c = 0x20; c < 0x7f; ++c) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '.' && c != '-') {
            rows.push_back({"S15.221", std::string("the key \"") + c + "\"", one(std::string(1, c), flag), badKey});
            ++outside;
        }
    }
    // GOAL: S15.225 -- everything the app can send for a usable wallpaper passes the daemon's own
    //       propertiesError() (backend/daemon/wallpaper_properties.cpp, compiled in): every default as
    //       the app stored it with the four position keys and "paused" (S15.997), and every choice it offers; and a wallpaper
    //       the app lists broken is one whose declared defaults, so sent, the daemon refuses too.
    // WHY-THIS-SHAPE: graded against the daemon's code rather than this table, so a rule changed on
    //       either side alone is red here even where the table above was changed to match. The usable
    //       side is judged on the parsed values, not the declared ones: a declared speed default
    //       between the choices is one the app moves, so the daemon refusing the declared 0.75 is right.
    // CONTROL: control_batch 2026-11-10, each alone, reverted. shared/property_rules.h isPropertyKey's `+ 1` no longer
    //       turns S15.225 red (only S15.221's row above): since S17-D the daemon judges keys by the same function, so a
    //       key rule changed there changes both sides at once and only the literal rows above can catch it.
    //       At the 256 limit, re-run 2026-11-12 (T28b), control_batch, --phase '^daemonPropertyRules$', each alone,
    //       reverted: shared/property_rules.h kMaxProperties made 255 -> red, "S15.720: 251 properties was refused";
    //       shared/wallpaper_manifest.h's kMaxWallpaperProperties without its `- 1` for "paused" -> red, "S15.720: 252
    //       properties was accepted" and "S15.225: 252 properties: the app lists it usable, the daemon would refuse
    //       it"; shared/wallpaper_manifest.cpp's `properties->size() > kMaxWallpaperProperties` made `>=` -> red,
    //       "S15.720: 251 properties was refused" and "S15.225: 251 properties: the app lists it broken, the daemon
    //       would accept it". Property::choices()'s `push_back(speed)` made
    //       `push_back(speed == 2.0 ? 1.5 : speed)` -> red, "S15.225: speed from 0.1 to 2: the app lists it usable, the
    //       daemon would refuse it" (not re-run since S17-D).
    //       Both sides read kPlaybackSpeeds from shared/playback_speed.h.
    // COVERAGE-ASSERT: the row count, the 30 printable ASCII characters outside the rule among them.
    int checked = 0;
    for (const Row& row : rows) {
        const auto parsed = parseManifest(edited([&](OrderedJson& j) { j["properties"] = row.properties; }));
        const QString what = QString::fromStdString(row.what);
        ++checked;
        if (row.reason == nullptr) {
            expect(parsed.has_value(), QStringLiteral("%1: %2 was refused: %3").arg(QLatin1StringView(row.goal), what, parsed ? QString() : parsed.error()));
        } else if (parsed) {
            expect(false, QStringLiteral("%1: %2 was accepted").arg(QLatin1StringView(row.goal), what));
        } else {
            expect(parsed.error().endsWith(QString::fromUtf8(row.reason)),
                   QStringLiteral("%1: %2 was refused with \"%3\", not \"%4\"").arg(QLatin1StringView(row.goal), what, parsed.error(), QString::fromUtf8(row.reason)));
        }
        const std::string daemon = parsed ? daemonVerdictOnOffered(parsed->properties) : daemonVerdict(row.properties);
        expect(parsed.has_value() == daemon.empty(),
               QStringLiteral("S15.225: %1: the app lists it %2, the daemon would %3")
                   .arg(what, parsed ? QStringLiteral("usable") : QStringLiteral("broken"),
                        daemon.empty() ? QStringLiteral("accept it") : QStringLiteral("refuse it (%1)").arg(QString::fromStdString(daemon))));
    }
    expect(outside == 30 && checked == 22 + outside,
           QStringLiteral("S15.221-S15.225: %1 rows were checked, %2 of them characters outside the rule; expected 52 and 30").arg(checked).arg(outside));
}

// S15.223, S15.225
void speedChoices() {
    struct Row {
        const char* what;
        const char* key;
        const char* spec;
        QList<double> choices;
        double stored; // the default the app keeps; NaN: the wallpaper is refused
    };
    const double refused = std::numeric_limits<double>::quiet_NaN();
    // GOAL: S15.223 -- a "speed" offers exactly the playback speeds inside its declared range, ends
    //       included; a declared default inside the range is stored as the nearest offered speed by
    //       ratio (0.74 -> 1, 1.45 -> 2, 0.8 -> 0.5 when 1 is not offered); a default outside the range
    //       is refused even when it is a playback speed; any other key offers no choices.
    // WHY-THIS-SHAPE: 0.74 and 1.45 are where nearest-by-difference and nearest-by-ratio disagree, so
    //       a snap by difference is red; 0.8 in a range offering only 0.5 is red for a snap to the
    //       nearest of all three rather than of those offered.
    // CONTROL: shared/wallpaper_manifest.cpp parseProperty, control_batch 2026-11-10, each alone, reverted:
    //       `nearestPlaybackSpeed(*given, offered)` made `nearestPlaybackSpeed(*given)` (every speed) -> red,
    //       "S15.223: speed default 0.8 in 0.1 to 0.9 offers [] and stores ..."; the snap's range test deleted -> red,
    //       "S15.223: speed default 2 in 0.5 to 1 offers [0.5, 1] and stores 1, not refused for its default". In
    //       nearestPlaybackSpeed (shared/playback_speed.h, unchanged) `std::fabs(std::log(from / to))` made
    //       `std::fabs(from - to)` (control_batch 2026-10-15) -> red, "S15.223: speed default 0.74 in 0.1 to 2 offers
    //       [0.5, 1, 2] and stores 0.5".
    // COVERAGE-ASSERT: the row count.
    const Row rows[] = {
        {"speed default 1 in 0.1 to 2", "speed", R"({"type": "float", "default": 1, "min": 0.1, "max": 2})", {0.5, 1.0, 2.0}, 1.0},
        {"speed default 0.75 in 0.1 to 2", "speed", R"({"type": "float", "default": 0.75, "min": 0.1, "max": 2})", {0.5, 1.0, 2.0}, 1.0},
        {"speed default 0.74 in 0.1 to 2", "speed", R"({"type": "float", "default": 0.74, "min": 0.1, "max": 2})", {0.5, 1.0, 2.0}, 1.0},
        {"speed default 1.45 in 0.1 to 2", "speed", R"({"type": "float", "default": 1.45, "min": 0.1, "max": 2})", {0.5, 1.0, 2.0}, 2.0},
        {"speed default 0.5 in 0.5 to 1", "speed", R"({"type": "float", "default": 0.5, "min": 0.5, "max": 1})", {0.5, 1.0}, 0.5},
        {"speed default 0.8 in 0.1 to 0.9", "speed", R"({"type": "float", "default": 0.8, "min": 0.1, "max": 0.9})", {0.5}, 0.5},
        {"speed default 1.6 in 1.5 to 3", "speed", R"({"type": "float", "default": 1.6, "min": 1.5, "max": 3})", {2.0}, 2.0},
        {"speed default 2 in 0.5 to 1", "speed", R"({"type": "float", "default": 2, "min": 0.5, "max": 1})", {0.5, 1.0}, refused},
        {"zoom default 0.75 in 0.1 to 2", "zoom", R"({"type": "float", "default": 0.75, "min": 0.1, "max": 2})", {}, 0.75},
    };
    const auto list = [](const QList<double>& values) {
        QStringList out;
        for (const double v : values) {
            out.append(QString::number(v));
        }
        return u'[' + out.join(QStringLiteral(", ")) + u']';
    };
    int checked = 0;
    for (const Row& row : rows) {
        ++checked;
        const auto parsed = parseManifest(edited([&](OrderedJson& j) {
            j["properties"] = OrderedJson::object();
            j["properties"][row.key] = OrderedJson::parse(row.spec);
        }));
        const WallpaperProperty* property = parsed && parsed->properties.size() == 1 ? &parsed->properties[0] : nullptr;
        if (std::isnan(row.stored)) {
            expect(!parsed && parsed.error().endsWith(u"has a default outside its min and max."),
                   QStringLiteral("S15.223: %1 offers %2 and stores %3, not refused for its default")
                       .arg(QLatin1String(row.what), property ? list(property->choices()) : QStringLiteral("[]"),
                            property ? property->defaultValue.toString() : (parsed ? QString() : parsed.error())));
            continue;
        }
        expect(property && property->choices() == row.choices && property->defaultValue == QVariant(row.stored),
               QStringLiteral("S15.223: %1 offers %2 and stores %3")
                   .arg(QLatin1String(row.what), property ? list(property->choices()) : QStringLiteral("[]"),
                        property ? property->defaultValue.toString() : (parsed ? QString() : parsed.error())));
        if (parsed) {
            const std::string daemon = daemonVerdictOnOffered(parsed->properties);
            expect(daemon.empty(), QStringLiteral("S15.225: %1: the app offers what the daemon would refuse (%2)")
                                       .arg(QLatin1String(row.what), QString::fromStdString(daemon)));
        }
    }
    expect(checked == 9, QStringLiteral("S15.223: %1 rows were checked, not 9").arg(checked));

    // GOAL: S15.640 -- a declared speed default of 0 or below, inside its range, is stored as 1 when 1 is
    //       offered: what the daemon plays for a speed that is not positive (config_store's "0 snaps to 1").
    //       Where 1 is not offered it is still snapped among those offered: 0.5 for a range up to 0.6.
    // WHY-THIS-SHAPE: a nearest-by-ratio search over a non-positive default takes the log of a negative
    //       ratio, every comparison is false and the first offered speed, 0.5, wins; so 1 is asserted
    //       literally, not as "some offered speed", which 0.5 also is.
    // CONTROL: shared/wallpaper_manifest.cpp parseProperty's snap made `min_element(offered, ..., fabs(log(*given /
    //       s)))` (control_batch 2026-11-10, each alone, reverted) -> red, "S15.640: speed default 0 in -1 to 3 offers
    //       [0.5, 1, 2] and stores 0.5, not 1". In nearestPlaybackSpeed (shared/playback_speed.h, unchanged,
    //       control_batch 2026-10-15) the non-positive guard made `from = speed` -> the same; a `return 1.0` for a
    //       non-positive speed -> red, "S15.640: speed default -1 in -2 to 0.6 offers [] ...".
    // COVERAGE-ASSERT: the row count.
    const Row nonPositive[] = {
        {"speed default 0 in -1 to 3", "speed", R"({"type": "float", "default": 0, "min": -1, "max": 3})", {0.5, 1.0, 2.0}, 1.0},
        {"speed default -2 in -5 to 2", "speed", R"({"type": "float", "default": -2, "min": -5, "max": 2})", {0.5, 1.0, 2.0}, 1.0},
        {"speed default -0.5 in -1 to 1", "speed", R"({"type": "float", "default": -0.5, "min": -1, "max": 1})", {0.5, 1.0}, 1.0},
        {"speed default -1 in -2 to 0.6", "speed", R"({"type": "float", "default": -1, "min": -2, "max": 0.6})", {0.5}, 0.5},
    };
    int nonPositiveChecked = 0;
    for (const Row& row : nonPositive) {
        ++nonPositiveChecked;
        const auto parsed = parseManifest(edited([&](OrderedJson& j) {
            j["properties"] = OrderedJson::object();
            j["properties"][row.key] = OrderedJson::parse(row.spec);
        }));
        const WallpaperProperty* property = parsed && parsed->properties.size() == 1 ? &parsed->properties[0] : nullptr;
        expect(property && property->choices() == row.choices && property->defaultValue == QVariant(row.stored),
               QStringLiteral("S15.640: %1 offers %2 and stores %3, not %4")
                   .arg(QLatin1String(row.what), property ? list(property->choices()) : QStringLiteral("[]"),
                        property ? property->defaultValue.toString() : (parsed ? QString() : parsed.error()))
                   .arg(row.stored));
    }
    expect(nonPositiveChecked == 4, QStringLiteral("S15.640: %1 rows were checked, not 4").arg(nonPositiveChecked));
}

// S15.35, S15.53
void acceptValues() {
    WallpaperProperty zoom;
    zoom.key = QStringLiteral("zoom");
    zoom.type = WallpaperProperty::Type::Float;
    zoom.minimum = 0.1;
    zoom.maximum = 3.0;
    WallpaperProperty speed = zoom;
    speed.key = QStringLiteral("speed");
    WallpaperProperty mute;
    mute.type = WallpaperProperty::Type::Bool;
    WallpaperProperty tint;
    tint.type = WallpaperProperty::Type::Color;

    struct Case {
        const char* what;
        const WallpaperProperty& property;
        QVariant value;
        std::optional<QVariant> want;
    };
    const Case cases[] = {
        {"a float at exactly min", zoom, 0.1, QVariant(0.1)},
        {"a float at exactly max", zoom, 3.0, QVariant(3.0)},
        {"a float between min and max", zoom, 0.75, QVariant(0.75)},
        {"an int", zoom, 2, QVariant(2.0)},
        {"a float just below min", zoom, std::nextafter(0.1, 0.0), std::nullopt},
        {"a float just above max", zoom, std::nextafter(3.0, 4.0), std::nullopt},
        {"NaN", zoom, std::numeric_limits<double>::quiet_NaN(), std::nullopt},
        {"infinity", zoom, std::numeric_limits<double>::infinity(), std::nullopt},
        {"the string \"1\" for a float", zoom, QStringLiteral("1"), std::nullopt},
        {"a bool for a float", zoom, true, std::nullopt},
        {"speed 0.5", speed, 0.5, QVariant(0.5)},
        {"speed 1", speed, 1.0, QVariant(1.0)},
        {"speed as the int 2", speed, 2, QVariant(2.0)},
        {"speed 0.75", speed, 0.75, std::nullopt},
        {"speed one ulp above 1", speed, std::nextafter(1.0, 2.0), std::nullopt},
        {"speed at its min 0.1", speed, 0.1, std::nullopt},
        {"speed at its max 3", speed, 3.0, std::nullopt},
        {"true for speed", speed, true, std::nullopt},
        {"false for a bool", mute, false, QVariant(false)},
        {"the int 1 for a bool", mute, 1, std::nullopt},
        {"the string \"true\" for a bool", mute, QStringLiteral("true"), std::nullopt},
        {"#AbCdEf for a colour", tint, QStringLiteral("#AbCdEf"), QVariant(QStringLiteral("#abcdef"))},
        {"a QColor", tint, QColor(255, 0, 16), QVariant(QStringLiteral("#ff0010"))},
        {"a QColor with alpha 128", tint, QColor(255, 0, 0, 128), QVariant(QStringLiteral("#ff0000"))},
        {"an invalid QColor", tint, QColor(), std::nullopt},
        {"#abc for a colour", tint, QStringLiteral("#abc"), std::nullopt},
        {"#aarrggbb for a colour", tint, QStringLiteral("#80ff0000"), std::nullopt},
        {"red for a colour", tint, QStringLiteral("red"), std::nullopt},
        {"a number for a colour", tint, 16777215, std::nullopt},
    };
    // GOAL: S15.35, S15.53 -- accept() takes exactly what a property can hold: a float in
    //       [min, max] inclusive (an int widened to double), a real bool, a "#rrggbb" or a valid
    //       QColor stored as lower-case "#rrggbb", a QColor's alpha dropped; nothing else, and the
    //       text "#aarrggbb" still refused. A float with choices (speed) takes only one of them,
    //       even in range: not 0.75, not its own min or max, not one ulp off 1.
    // WHY-THIS-SHAPE: the boundaries are probed with nextafter, one ulp outside, so a check using
    //       a tolerance or `<=` on the wrong side goes red; the stored value is compared including its
    //       type, so returning the int unconverted also goes red.
    // CONTROL: control_batch 2026-11-10, each alone, reverted. In shared/wallpaper_manifest.cpp Property::accept():
    //       `*number < minimum` made `<=` -> red, "a float at exactly min"; `!std::isfinite(*number) ||` deleted ->
    //       red, "NaN was accepted as nan"; the choices test made `false` -> red, "S15.35: speed 0.75 was accepted as
    //       0.75". In app/library/wpx_package.cpp's converters: numberOf() taking a QString -> red, "the string "1"
    //       for a float"; WallpaperProperty::accept() returning the given QVariant -> red, "an int gave 2 (int)";
    //       sharedValue()'s QColor branch made `false &&` -> red, "a QColor gave a refusal"; its `color.isValid()`
    //       made `&& color.alpha() == 255` -> red, "a QColor with alpha 128 gave a refusal".
    for (const Case& c : cases) {
        const auto got = c.property.accept(c.value);
        if (!c.want) {
            expect(!got, QStringLiteral("S15.35: %1 was accepted as %2").arg(QLatin1String(c.what), got ? got->toString() : QString()));
        } else {
            expect(got && *got == *c.want && got->typeId() == c.want->typeId(),
                   QStringLiteral("S15.35: %1 gave %2 (%3), not %4")
                       .arg(QLatin1String(c.what), got ? got->toString() : QStringLiteral("a refusal"),
                            got ? QString::fromLatin1(got->typeName()) : QString(), c.want->toString()));
        }
    }

    // GOAL: S15.255 -- an edited colour with a trailing newline is refused, and the daemon refuses
    //       it too, so the app never sends what the daemon would turn down at Apply.
    // CONTROL: shared/property_rules.h, parseColour taking `#rrggbb` followed by `'\n'` (control_batch 2026-11-10,
    //       reverted) -> red, "S15.255: an edited colour "#aabbcc\n" was taken as "#aabbcc"; the daemon says """ --
    //       the daemon shares parseColour, so both sides accepted it.
    const QString newline = QStringLiteral("#aabbcc\n");
    const auto edited = tint.accept(newline);
    const std::string daemon = daemonPropertiesError({{"tint", newline.toStdString()}});
    expect(!edited && !daemon.empty(),
           QStringLiteral("S15.255: an edited colour \"#aabbcc\\n\" was taken as \"%1\"; the daemon says \"%2\"")
               .arg(edited ? edited->toString() : QStringLiteral("(refused)"), QString::fromStdString(daemon)));
}

struct ArchiveCase {
    QString file;
    const char* reason;
};

// S15.33, S15.55
void badArchives(const QString& root) {
    const QString dir = root + QStringLiteral("/archives");
    if (!QDir().mkpath(dir)) {
        harnessFailure("S15.33: could not make " + dir.toStdString());
        return;
    }
    const auto at = [&dir](const char* name) { return dir + QLatin1Char('/') + QLatin1String(name); };
    const QByteArray plan(kPlanManifest);
    Entries noManifest = planEntries(plan);
    noManifest.removeFirst();
    Entries noAsset = planEntries(plan);
    noAsset.removeLast();
    Entries noPreview = planEntries(plan);
    noPreview.removeAt(1);
    QByteArray huge = plan;
    huge.append(QByteArray(kMaxManifestBytes + 1 - plan.size(), ' '));
    QByteArray atCap = plan;
    atCap.append(QByteArray(kMaxManifestBytes - plan.size(), ' '));
    Entries bigPreview = planEntries(plan);
    bigPreview[1].second = QByteArray(kMaxPreviewBytes + 1, '\0');

    // Every fixture is built before the one check of the faults, so none is graded unbuilt.
    QString setupFault;
    const auto make = [&](const char* name, const Entries& entries) {
        if (const QString why = writeZip(at(name), entries); !why.isEmpty()) {
            setupFault = why;
        }
    };
    make("good.wpx", planEntries(plan));
    make("nomanifest.wpx", noManifest);
    make("noasset.wpx", noAsset);
    make("nopreview.wpx", noPreview);
    make("huge.wpx", planEntries(huge));
    make("atcap.wpx", planEntries(atCap));
    make("future.wpx", planEntries(edited([](OrderedJson& j) { j["schema_version"] = "2"; })));
    if (!writeBytes(at("notzip.wpx"), "hello")) {
        setupFault = QStringLiteral("notzip.wpx could not be written");
    }
    if (const QString why = writeFolder(at("bigpreview"), bigPreview); !why.isEmpty()) {
        setupFault = why;
    }
    if (const QString why = writeFolder(at("percent"), {{QStringLiteral("shot%1.png"), QByteArray((1 << 20) + 1, '\0')}}); !why.isEmpty()) {
        setupFault = why;
    }
    const QString fifo = at("fifo.wpx");
    if (::mkfifo(QFile::encodeName(fifo).constData(), 0644) != 0) {
        setupFault = QStringLiteral("mkfifo failed: ") + QString::fromLocal8Bit(std::strerror(errno));
    }
    if (!setupFault.isEmpty()) {
        harnessFailure("S15.33: a fixture could not be built: " + setupFault.toStdString());
        return;
    }

    const Wallpaper good = readArchive(at("good.wpx"));
    expect(good.usable() && good.filePath == at("good.wpx") && good.fileName == u"good.wpx" && good.title == u"Ocean Waves" &&
               !good.previewSource().isEmpty(),
           QStringLiteral("S15.33: a good archive read as usable=%1 title \"%2\" problem \"%3\"").arg(good.usable()).arg(good.title, good.problem));
    // GOAL: S15.33 -- a wallpaper.json of exactly 1 MiB is read; one byte more is refused before it is parsed.
    // WHY-THIS-SHAPE: both manifests are PLAN's example padded with trailing spaces, so they are
    //       valid JSON: without the cap the over-size one would be read as usable, which is what goes red.
    // CONTROL: app/library/wpx_package.cpp, readEntry's `st.size > static_cast<zip_uint64_t>(maxBytes)` made `false`
    //       (control_batch 2026-11-10, each alone, reverted) -> red, "S15.33: huge.wpx read as usable=1 title "Ocean
    //       Waves"".
    const Wallpaper atCapRead = readArchive(at("atcap.wpx"));
    expect(atCapRead.usable(), QStringLiteral("S15.33: a wallpaper.json of exactly 1 MiB was refused: %1").arg(atCapRead.problem));

    const ArchiveCase cases[] = {
        {at("notzip.wpx"), "It is not a ZIP archive, so not a WallpaperX package."},
        {at("nomanifest.wpx"), "The archive has no wallpaper.json."},
        {at("huge.wpx"), "wallpaper.json is larger than 1 MiB."},
        {at("noasset.wpx"), "The archive has no assets/video.mp4, which wallpaper.json names."},
        {at("nopreview.wpx"), "The archive has no preview.png, which wallpaper.json names."},
        {at("future.wpx"), "wallpaper.json is for schema version \"2\""},
    };
    // GOAL: S15.33 -- each archive that cannot be used comes back broken with its own reason, its
    //       filePath and fileName set, and every manifest field empty, so nothing half-read can be
    //       shown or applied.
    // WHY-THIS-SHAPE: the manifest-field emptiness is checked on every broken result because the
    //       asset check runs after parsing, when those fields are already filled.
    // CONTROL: app/library/wpx_package.cpp, ArchiveContents::find's `if (!locate(m_zip, name)) {` made `if (false) {`
    //       (control_batch 2026-11-10, each alone, reverted) -> red, "noasset.wpx read as usable=1"; shared/
    //       wallpaper_manifest.cpp readFrom()'s asset looked up by `previewName` -> red, the same line.
    //       openArchive's ZIP_ER_NOZIP branch was not re-run at the new site.
    for (const ArchiveCase& c : cases) {
        const Wallpaper w = readArchive(c.file);
        expect(isBrokenOnly(w) && w.problem.contains(QLatin1String(c.reason)) && w.filePath == c.file &&
                   w.fileName == QFileInfo(c.file).fileName(),
               QStringLiteral("S15.33: %1 read as usable=%2 title \"%3\" problem \"%4\"; wanted broken, \"%5\", nothing else set")
                   .arg(QFileInfo(c.file).fileName())
                   .arg(w.usable())
                   .arg(w.title, w.problem, QLatin1String(c.reason)));
    }

    // GOAL: S15.33 -- a preview file over 32 MiB in a wallpaper folder is refused by its size, before
    //       it is read.
    // CONTROL: shared/wallpaper_manifest.cpp, readToEnd's `if (size > maxBytes)` line deleted (control_batch
    //       2026-11-10, after S17-D's limit clamp, reverted) -> red, "S15.33: a 32 MiB + 1 preview was read: 33554433
    //       bytes" (and the two checks below that rely on the same cap).
    const auto preview = readWallpaperEntry(at("bigpreview"), QStringLiteral("preview.png"), kMaxPreviewBytes);
    expect(!preview && preview.error() == u"preview.png is larger than 32 MiB.",
           QStringLiteral("S15.33: a 32 MiB + 1 preview was read: %1").arg(preview ? QStringLiteral("%1 bytes").arg(preview->size()) : preview.error()));

    // GOAL: S15.55 -- a file name holding "%1" is quoted as it is in a refusal, not taken as a
    //       place for the size to go.
    // CONTROL: shared/wallpaper_manifest.cpp, FolderContents::read's sentence `"{} is larger than {} MiB."` made `"{}
    //       is larger than %2 MiB."` (control_batch 2026-11-10, each alone, reverted) -> red, "S15.55: a file named
    //       shot%1.png over the cap was refused with "shot%1.png is larger than %2 MiB."" (and the S15.33/S15.67 lines
    //       quoting the same sentence).
    const auto percent = readWallpaperEntry(at("percent"), QStringLiteral("shot%1.png"), 1 << 20);
    expect(!percent && percent.error() == u"shot%1.png is larger than 1 MiB.",
           QStringLiteral("S15.55: a file named %1 over the cap was refused with \"%2\"")
               .arg(QStringLiteral("shot%1.png"), percent ? QStringLiteral("nothing") : percent.error()));

    // GOAL: S15.33 -- a descriptor that is not a regular file (a FIFO put in a .wpx's place) is
    //       refused as "not a regular file", not handed to the ZIP reader.
    // WHY-THIS-SHAPE: opened here with O_NONBLOCK, so the open cannot hang; whether the importer's
    //       own open of such a path blocks is S15.76's (importer_test.cpp).
    // CONTROL: app/library/wpx_package.cpp, openArchive's `|| !S_ISREG(st.st_mode)` deleted (control_batch 2026-11-10,
    //       each alone, reverted) -> red, "S15.33: a FIFO read as usable=0 problem "It cannot be read as a ZIP
    //       archive: ..."".
    const Wallpaper fifoRead = readArchive(fifo);
    expect(isBrokenOnly(fifoRead) && fifoRead.problem == u"It is not a regular file.",
           QStringLiteral("S15.33: a FIFO read as usable=%1 problem \"%2\"").arg(fifoRead.usable()).arg(fifoRead.problem));
}

// S15.34
void scanFolder(const QString& root) {
    const QString lib = root + QStringLiteral("/library");
    const QString elsewhere = root + QStringLiteral("/elsewhere");
    const auto at = [&lib](const QString& name) { return lib + QLatin1Char('/') + name; };
    const QByteArray plan(kPlanManifest);
    Entries noManifest = planEntries(plan);
    noManifest.removeFirst();
    Entries noAsset = planEntries(plan);
    noAsset.removeLast();

    QString fault;
    const auto make = [&fault](const QString& dir, const Entries& entries) {
        if (const QString why = writeFolder(dir, entries); !why.isEmpty()) {
            fault = why;
        }
    };
    make(at(QStringLiteral("ocean")), planEntries(plan));
    // Lower case, so by title alone it would sort after every broken folder's name in any locale;
    // only the usable-first rule puts it ahead of them.
    make(at(QStringLiteral("still")), planEntries(edited([](OrderedJson& j) { j["title"] = "zebra still"; })));
    make(elsewhere + QStringLiteral("/linked"), planEntries(edited([](OrderedJson& j) { j["title"] = "Linked"; })));
    make(at(QStringLiteral(".hidden")), planEntries(plan));
    make(at(QStringLiteral(".import-abc123")), planEntries(plan));
    make(at(QStringLiteral("nomanifest")), noManifest);
    make(at(QStringLiteral("badjson")), planEntries("{ nope"));
    make(at(QStringLiteral("escape")), planEntries(edited([](OrderedJson& j) { j["file"] = "../../evil"; })));
    make(at(QStringLiteral("future")), planEntries(edited([](OrderedJson& j) { j["schema_version"] = "2"; })));
    make(at(QStringLiteral("outofrange")), planEntries(edited([](OrderedJson& j) { j["properties"]["speed"]["default"] = 9; })));
    make(at(QStringLiteral("missingasset")), noAsset);
    make(at(QStringLiteral("assetdir")), noAsset);
    make(at(QStringLiteral("fifojson")), noManifest);
    if (!QDir().mkpath(at(QStringLiteral("assetdir/assets/video.mp4"))) ||
        ::mkfifo(QFile::encodeName(at(QStringLiteral("fifojson/wallpaper.json"))).constData(), 0644) != 0 ||
        !writeBytes(at(QStringLiteral("readme.txt")), "hello") || !writeZip(at(QStringLiteral("package.wpx")), planEntries(plan)).isEmpty() ||
        ::mkfifo(QFile::encodeName(at(QStringLiteral("fifo"))).constData(), 0644) != 0 ||
        !makeSymlink(QStringLiteral("../elsewhere/linked"), at(QStringLiteral("linked"))) ||
        !makeSymlink(QStringLiteral("readme.txt"), at(QStringLiteral("filelink"))) ||
        !makeSymlink(QStringLiteral("nothing-here"), at(QStringLiteral("dangling")))) {
        fault = QStringLiteral("a plain file, archive, FIFO, symlink or folder could not be made");
    }
    const bool asRoot = ::geteuid() == 0;
    if (!asRoot) {
        make(at(QStringLiteral("locked")), planEntries(plan));
        if (!setMode(at(QStringLiteral("locked")), 0)) {
            fault = QStringLiteral("locked could not be made mode 000");
        }
    }
    if (!fault.isEmpty()) {
        harnessFailure("S15.34: the library folder could not be built: " + fault.toStdString());
        static_cast<void>(setMode(at(QStringLiteral("locked")), 0755));
        return;
    }

    using Scan = std::expected<QList<Wallpaper>, QString>;
    // GOAL: S15.34 -- a wallpaper folder whose wallpaper.json is a FIFO never blocks a scan; it
    //       is listed broken, "wallpaper.json is not a regular file.".
    // WHY-THIS-SHAPE: bounded as in S15.33. A FIFO directly in the library is not a folder, so a
    //       scan never opens it; one named by wallpaper.json inside a folder is opened, and only
    //       the non-blocking open stands in front of the hang.
    // CONTROL: shared/wallpaper_manifest.cpp, FolderContents::open's `O_RDONLY | O_NONBLOCK | O_NOCTTY` made `O_RDONLY
    //       | O_NOCTTY` (control_batch 2026-11-10, each alone, reverted) -> red, "S15.34: scanning a library holding a
    //       FIFO blocked for 3000 ms".
    const QString fifo = at(QStringLiteral("fifojson/wallpaper.json"));
    const auto scanned = runBounded<Scan>([&lib] { return scanLibrary(lib); }, fifo, QStringLiteral("S15.34: scanning a library holding a FIFO"), kFifoTimeoutMs);
    const Wallpaper linkRead = readWallpaperFolder(at(QStringLiteral("linked")));
    if (!asRoot && !setMode(at(QStringLiteral("locked")), 0755)) {
        harnessFailure("S15.34: locked could not be made readable again");
    }
    if (!scanned) {
        return;
    }
    if (!*scanned) {
        expect(false, QStringLiteral("S15.34: the library folder could not be scanned: %1").arg(scanned->error()));
        return;
    }
    const QList<Wallpaper>& list = **scanned;

    // GOAL: S15.34 -- every wallpaper folder in the library is listed, usable ones first by title
    //       and broken ones after by folder name, each broken one with its own reason; a link to a
    //       folder is listed broken; hidden folders (the importer's unfinished ones among them),
    //       plain files, .wpx archives, FIFOs and links to anything but a folder are not listed.
    // WHY-THIS-SHAPE: the whole listing is compared in order, so a missing, extra or reordered
    //       entry is named. One usable title is lower case: with capitalised titles only, the C
    //       locale sorts them all before the broken names anyway and the usable-first rule goes
    //       untested.
    // CONTROL: app/library/wpx_package.cpp, listedBefore()'s `if (a.usable() != b.usable())` block
    //       deleted -> red, "listed [Ocean Waves, assetdir(broken), ... zebra still]"; scanLibrary's
    //       `if (name.startsWith('.')) {` made `if (false) {` -> red, "listed [Ocean Waves, Ocean
    //       Waves, Ocean Waves, zebra still, .(broken), ..(broken), ...]" (.hidden and
    //       .import-abc123 by their titles); `if (S_ISDIR(st.st_mode)) {` made `if (true) {` -> red,
    //       "fifo is broken with "It is not a folder."" and the same for package.wpx and readme.txt;
    //       the link branch's `wallpapers.append(broken(...))` deleted -> red, "linked" missing; restored.
    QStringList want{QStringLiteral("Ocean Waves"), QStringLiteral("zebra still"), QStringLiteral("assetdir(broken)"),
                     QStringLiteral("badjson(broken)"), QStringLiteral("escape(broken)"), QStringLiteral("fifojson(broken)"),
                     QStringLiteral("future(broken)"), QStringLiteral("linked(broken)")};
    if (!asRoot) {
        want.append(QStringLiteral("locked(broken)"));
    }
    want += QStringList{QStringLiteral("missingasset(broken)"), QStringLiteral("nomanifest(broken)"), QStringLiteral("outofrange(broken)")};
    QStringList got;
    for (const Wallpaper& w : list) {
        got.append(w.usable() ? w.title : w.fileName + QStringLiteral("(broken)"));
    }
    expect(got == want, QStringLiteral("S15.34: the library listed [%1], not [%2]").arg(got.join(u", "), want.join(u", ")));

    // GOAL: S15.34 -- each broken folder is broken for its own reason, with nothing read from its
    //       manifest kept.
    // CONTROL: shared/wallpaper_manifest.cpp, FolderContents::open's `|| !S_ISREG(st.st_mode)` deleted (control_batch
    //       2026-11-10, each alone, reverted) -> red, "assetdir is usable".
    // COVERAGE-ASSERT: the number of broken rows whose reason was compared.
    const QMap<QString, QString> reasons{
        {QStringLiteral("assetdir"), QStringLiteral("assets/video.mp4 is not a regular file.")},
        {QStringLiteral("badjson"), QStringLiteral("wallpaper.json is not valid JSON")},
        {QStringLiteral("escape"), QStringLiteral("wallpaper.json's \"file\" is not a plain path inside the wallpaper.")},
        {QStringLiteral("fifojson"), QStringLiteral("wallpaper.json is not a regular file.")},
        {QStringLiteral("future"), QStringLiteral("schema version \"2\"")},
        {QStringLiteral("linked"), QStringLiteral("It is a link to a folder. A wallpaper has to be a folder inside the library itself.")},
        {QStringLiteral("locked"), QStringLiteral("It cannot be opened: Permission denied.")},
        {QStringLiteral("missingasset"), QStringLiteral("The folder has no assets/video.mp4, which wallpaper.json names.")},
        {QStringLiteral("nomanifest"), QStringLiteral("The folder has no wallpaper.json.")},
        {QStringLiteral("outofrange"), QStringLiteral("default outside its min and max")},
    };
    int reasonsChecked = 0;
    for (const Wallpaper& w : list) {
        if (!w.usable()) {
            ++reasonsChecked;
            expect(isBrokenOnly(w) && w.problem.contains(reasons.value(w.fileName, QStringLiteral("\x01"))),
                   QStringLiteral("S15.34: %1 is broken with \"%2\", not \"%3\"").arg(w.fileName, w.problem, reasons.value(w.fileName)));
        } else if (w.fileName == u"assetdir" || w.fileName == u"fifojson") {
            expect(false, QStringLiteral("S15.34: %1 is usable").arg(w.fileName));
        }
    }
    expect(reasonsChecked >= 9, QStringLiteral("S15.34: %1 broken folder(s) had their reason checked, not 9 or more").arg(reasonsChecked));

    // GOAL: S15.34 -- a usable folder's row names the folder, and its assetPath is the folder, a
    //       slash and the manifest's file: the path the daemon is to open.
    // CONTROL: app/library/wpx_package.cpp, readFolderAt's `wallpaper.assetPath = wallpaper.filePath + u'/' +
    //       wallpaper.assetName;` deleted (control_batch 2026-11-10, each alone, reverted) -> red, "S15.34: ocean read
    //       as path ... asset path """.
    const auto ocean = std::ranges::find(list, QStringLiteral("ocean"), &Wallpaper::fileName);
    expect(ocean != list.end() && ocean->filePath == at(QStringLiteral("ocean")) && ocean->title == u"Ocean Waves" &&
               ocean->assetPath == at(QStringLiteral("ocean/assets/video.mp4")),
           QStringLiteral("S15.34: ocean read as path %1 name %2 asset path \"%3\"")
               .arg(ocean != list.end() ? ocean->filePath : QString(), ocean != list.end() ? ocean->fileName : QString(),
                    ocean != list.end() ? ocean->assetPath : QString()));

    // GOAL: S15.34 -- a wallpaper folder that is a link is refused by the folder reader itself,
    //       not only by the scan, so nothing reads through it into another folder.
    // CONTROL: shared/wallpaper_manifest.cpp, readFolder's `O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC` made
    //       `O_RDONLY | O_DIRECTORY | O_CLOEXEC` (control_batch 2026-11-10, each alone, reverted) -> red, "S15.34: the
    //       linked folder read directly as usable=1 "Linked"".
    expect(isBrokenOnly(linkRead) && linkRead.problem == u"It is a link, not a folder.",
           QStringLiteral("S15.34: the linked folder read directly as usable=%1 \"%2\" problem \"%3\"")
               .arg(linkRead.usable()).arg(linkRead.title, linkRead.problem));

    // GOAL: S15.34 -- a folder that does not exist is an empty library, not an error; a path that
    //       is a file, or a folder that cannot be listed, is an error that says which.
    // CONTROL: app/library/wpx_package.cpp, scanLibrary's `if (error == ENOENT) {` made `if (false) {`
    //       -> red, "a missing folder gave an error"; `if (error == ENOTDIR) {` made `if (false) {` ->
    //       red, "a path that is a file gave ... cannot be read: Not a directory"; the opendir failure
    //       made to return an empty list -> red, "a folder that cannot be listed gave a listing"; restored.
    const auto missing = scanLibrary(root + QStringLiteral("/no/such/folder"));
    expect(missing && missing->isEmpty(), QStringLiteral("S15.34: a missing folder gave %1")
                                              .arg(missing ? QStringLiteral("%1 entries").arg(missing->size()) : QStringLiteral("an error: ") + missing.error()));
    const auto file = scanLibrary(at(QStringLiteral("readme.txt")));
    expect(!file && file.error() == at(QStringLiteral("readme.txt")) + QStringLiteral(" is not a folder."),
           QStringLiteral("S15.34: a path that is a file gave %1").arg(file ? QStringLiteral("a listing") : file.error()));
    if (asRoot) {
        notVerified("S15.34 (a folder that cannot be listed)", "running as root, which can list a mode-000 folder");
    } else {
        const QString closed = root + QStringLiteral("/closed");
        if (!QDir().mkpath(closed) || !setMode(closed, 0)) {
            harnessFailure("S15.34: the mode-000 folder could not be made");
            return;
        }
        const auto denied = scanLibrary(closed);
        if (!setMode(closed, 0755)) {
            harnessFailure("S15.34: the mode-000 folder could not be made readable again");
        }
        expect(!denied && denied.error() == closed + QStringLiteral(" cannot be read: Permission denied."),
               QStringLiteral("S15.34: a folder that cannot be listed gave %1").arg(denied ? QStringLiteral("a listing") : denied.error()));

        // GOAL: S15.34 -- an entry that is listed but cannot be looked at (a library readable but
        //       not searchable) is a broken row giving the kernel's own reason, not one some later
        //       call left behind in errno.
        // CONTROL: app/library/wpx_package.cpp, scanLibrary's per-entry `const int error = errno;`
        //       given `::close(-1);` just before it -> red, "S15.34: an entry that cannot be looked
        //       at read as [a: It cannot be read: Bad file descriptor.]"; restored.
        const QString unsearchable = root + QStringLiteral("/unsearchable");
        if (!writeFolder(unsearchable + QStringLiteral("/a"), planEntries(plan)).isEmpty() || !setMode(unsearchable, 0444)) {
            harnessFailure("S15.34: the library that cannot be searched could not be made");
            static_cast<void>(setMode(unsearchable, 0755));
            return;
        }
        const auto rows = scanLibrary(unsearchable);
        if (!setMode(unsearchable, 0755)) {
            harnessFailure("S15.34: the library that cannot be searched could not be made searchable again");
        }
        QStringList read;
        for (const Wallpaper& w : rows.value_or(QList<Wallpaper>())) {
            read.append(w.fileName + QStringLiteral(": ") + w.problem);
        }
        expect(rows && read == QStringList{QStringLiteral("a: It cannot be read: Permission denied.")},
               QStringLiteral("S15.34: an entry that cannot be looked at read as [%1]%2").arg(read.join(u" | "), rows ? QString() : QStringLiteral(", ") + rows.error()));
    }
}

// S15.50
void folderNamesThatAreNotUtf8(const QString& root) {
    const QString dir = root + QStringLiteral("/names");
    const QString staging = root + QStringLiteral("/names-staging");
    const QByteArray dirBytes = QFile::encodeName(dir);
    const RawNamesRemover removeRawNames(dir, {"caf\xe8", "caf\xe9"});
    bool built = QDir().mkpath(dir);
    for (const QByteArray& name : {QByteArray("caf\xe8"), QByteArray("caf\xe9"), QByteArray("caf\xc3\xa9")}) {
        const QString staged = staging + QStringLiteral("/w");
        built = built && writeFolder(staged, planEntries(QByteArray(kPlanManifest))).isEmpty() &&
                ::rename(QFile::encodeName(staged).constData(), (dirBytes + '/' + name).constData()) == 0;
    }
    if (!built) {
        harnessFailure("S15.50: the folders with odd names could not be built");
        return;
    }
    const auto scan = scanLibrary(dir);
    if (!scan) {
        expect(false, QStringLiteral("S15.50: the folder of odd names could not be scanned: %1").arg(scan.error()));
        return;
    }
    const auto rowFor = [&](const QByteArray& name) -> const Wallpaper* {
        const auto it = std::ranges::find_if(*scan, [&](const Wallpaper& w) { return encodeFileName(w.filePath) == dirBytes + '/' + name; });
        return it == scan->end() ? nullptr : &*it;
    };
    const QString notUtf8 = QStringLiteral("Its path is not valid UTF-8, so it cannot be set as a wallpaper. Rename the folder.");
    const Wallpaper* e8 = rowFor("caf\xe8");
    const Wallpaper* e9 = rowFor("caf\xe9");
    const Wallpaper* valid = rowFor("caf\xc3\xa9");
    QStringList listed;
    for (const Wallpaper& w : *scan) {
        listed.append(QString::fromLatin1(encodeFileName(w.fileName).toPercentEncoding()) + (w.usable() ? QString() : QStringLiteral("(broken: ") + w.problem + u')'));
    }
    // GOAL: S15.50 -- a wallpaper folder whose name is not UTF-8 is listed, broken, with the reason;
    //       two such names differing in one byte are two rows with distinct paths, each converting
    //       back to its own folder's bytes; a valid UTF-8 name is read normally.
    // WHY-THIS-SHAPE: each row is looked up by converting its path back to bytes, so a row whose
    //       text no longer names its folder is not found; comparing texts would pass two names both
    //       decoded to U+FFFD.
    // CONTROL: shared/wallpaper_manifest.cpp, readFolder's `if (!isValidUtf8(path))` made `if (false)` (control_batch
    //       2026-11-10, each alone, reverted) -> red, "S15.50: the folder of odd names listed [...]", all usable;
    //       app/library/wpx_package.cpp, decodeFileName's `QChar(char16_t(0xDC00 + value))` made
    //       `QChar(char16_t(0xFFFD))` (unchanged code, earlier run) -> red, both rows named "caf%EF%BF%BD".
    expect(scan->size() == 3 && e8 && e9 && valid && e8 != e9 && e8->filePath != e9->filePath && e8->problem == notUtf8 &&
               e9->problem == notUtf8 && !QStringView(e8->filePath).isValidUtf16() && valid->usable() &&
               valid->fileName == QStringLiteral("café"),
           QStringLiteral("S15.50: the folder of odd names listed [%1]").arg(listed.join(u", ")));

    // GOAL: S15.50 -- a path's text converts back to exactly the bytes it came from, for any
    //       bytes: valid UTF-8 as the same text QString::fromUtf8 gives, anything else as text that
    //       is not valid UTF-16, so no other name can be taken for it.
    // WHY-THIS-SHAPE: fixed edge cases (a leading byte-order mark, which a UTF-8 decoder drops by
    //       default; overlong and surrogate encodings; a lone continuation byte) plus random bytes.
    // CONTROL: app/library/wpx_package.cpp, decodeFileName's `| QStringDecoder::Flag::ConvertInitialBom`
    //       deleted -> red, "S15.50: ef bb bf 62 6f 6d 2e 77 70 78 came back as 62 6f 6d 2e 77 70 78";
    //       encodeFileName's `bytes.append(static_cast<char>(unit & 0xFF));` made `bytes.append('?');`
    //       -> red, "S15.50: 63 61 66 e9 2e 77 70 78 came back as 3f 3f 3f 3f 3f 3f 3f 3f"; restored.
    // COVERAGE-ASSERT: the number of byte strings compared, 11 fixed and 300 random. It guards this
    //       check against an edit that narrows its samples; no production change can move it.
    //       Controlled test-side: the random loop's bound made 0 -> red, "S15.50: 11 byte strings
    //       were compared, not 311"; restored.
    QList<QByteArray> samples{"plain.wpx", "caf\xc3\xa9.wpx", "caf\xe9.wpx", "\xef\xbb\xbf" "bom.wpx", "\xff\xfe", "a\x80z",
                              "\xc0\xaf", "\xed\xa0\x80", "\xf0\x9f\x98\x80.wpx", "\xc3", "\xe2\x82"};
    QRandomGenerator random(15050);
    for (int i = 0; i < 300; ++i) {
        QByteArray bytes(1 + int(random.bounded(24)), Qt::Uninitialized);
        for (char& b : bytes) {
            b = char(1 + random.bounded(255));
        }
        samples.append(bytes);
    }
    int compared = 0;
    for (const QByteArray& bytes : samples) {
        ++compared;
        const QString text = decodeFileName(bytes);
        const QByteArray back = encodeFileName(text);
        const bool utf8 = QString::fromUtf8(bytes).toUtf8() == bytes && !bytes.startsWith("\xef\xbb\xbf");
        const bool ok = back == bytes && (utf8 ? text == QString::fromUtf8(bytes) && text.isValidUtf16() : true) &&
                        (!utf8 && !bytes.startsWith("\xef\xbb\xbf") ? !text.isValidUtf16() : true);
        expect(ok, QStringLiteral("S15.50: %1 came back as %2 (valid UTF-16: %3)")
                       .arg(QString::fromLatin1(bytes.toHex(' ')), QString::fromLatin1(back.toHex(' '))).arg(text.isValidUtf16()));
    }
    expect(compared == 311, QStringLiteral("S15.50: %1 byte strings were compared, not 311").arg(compared));
}

// S15.67
void sharedValidator(const QString& root) {
    const QString dir = root + QStringLiteral("/shared");
    const QByteArray plan(kPlanManifest);
    // The whole pair carries no sound property: a folder's video is given or stripped of them by what
    // the probe hears (S15.473), which an archive is not, so only a manifest without them reads the same.
    OrderedJson soundlessJson = planManifest();
    soundlessJson["properties"].erase("mute");
    const QByteArray soundless = jsonBytes(soundlessJson);
    Entries noPreview = planEntries(plan);
    noPreview.removeAt(1);
    QByteArray huge = plan;
    huge.append(QByteArray(kMaxManifestBytes + 1 - plan.size(), ' '));
    QByteArray atCap = plan;
    atCap.append(QByteArray(kMaxManifestBytes - plan.size(), ' '));
    if (!writeFolder(dir + QStringLiteral("/nopreview"), noPreview).isEmpty() ||
        !writeZip(dir + QStringLiteral("/nopreview.wpx"), noPreview).isEmpty() ||
        !writeFolder(dir + QStringLiteral("/whole"), planEntries(soundless)).isEmpty() ||
        !writeZip(dir + QStringLiteral("/whole.wpx"), planEntries(soundless)).isEmpty() ||
        !writeFolder(dir + QStringLiteral("/huge"), planEntries(huge)).isEmpty() ||
        !writeFolder(dir + QStringLiteral("/atcap"), planEntries(atCap)).isEmpty()) {
        harnessFailure("S15.67: the folders and archives could not be built");
        return;
    }
    // GOAL: S15.67 -- one validator serves a folder and an archive: the same contents missing the
    //       preview wallpaper.json names are refused in both, each saying so, while the same
    //       contents whole are usable in both.
    // WHY-THIS-SHAPE: the control is made in the one place both readers share (readFrom), so both
    //       rows going red together is what shows the rule is shared rather than written twice;
    //       the whole pair proves the refusal is about the preview and nothing else.
    // CONTROL: shared/wallpaper_manifest.cpp, readFrom's `contents.find(manifest->manifest.previewName)` made
    //       `...assetName` (control_batch 2026-11-10, reverted) -> red, "S15.67: the folder missing its preview read
    //       as usable=1 ...". The whole-pair line has no control of its own.
    const Wallpaper folder = readWallpaperFolder(dir + QStringLiteral("/nopreview"));
    const Wallpaper archive = readArchive(dir + QStringLiteral("/nopreview.wpx"));
    const Wallpaper wholeFolder = readWallpaperFolder(dir + QStringLiteral("/whole"));
    const Wallpaper wholeArchive = readArchive(dir + QStringLiteral("/whole.wpx"));
    expect(isBrokenOnly(folder) && folder.problem == u"The folder has no preview.png, which wallpaper.json names.",
           QStringLiteral("S15.67: the folder missing its preview read as usable=%1 problem \"%2\"").arg(folder.usable()).arg(folder.problem));
    expect(isBrokenOnly(archive) && archive.problem == u"The archive has no preview.png, which wallpaper.json names.",
           QStringLiteral("S15.67: the archive missing its preview read as usable=%1 problem \"%2\"").arg(archive.usable()).arg(archive.problem));
    expect(wholeFolder.usable() && wholeArchive.usable() && wholeFolder.properties == wholeArchive.properties &&
               wholeFolder.properties.size() == 2 && wholeFolder.title == wholeArchive.title,
           QStringLiteral("S15.67: the same contents whole read as folder usable=%1 (%2), archive usable=%3 (%4)")
               .arg(wholeFolder.usable()).arg(wholeFolder.problem).arg(wholeArchive.usable()).arg(wholeArchive.problem));

    // GOAL: S15.67 -- a folder's wallpaper.json is held to the archive's 1 MiB cap: exactly 1 MiB is
    //       read, one byte more is refused before it is parsed.
    // WHY-THIS-SHAPE: both manifests are PLAN's example padded with spaces, so without the cap the
    //       larger one would read as usable.
    // CONTROL: shared/wallpaper_manifest.cpp, each through control_batch 2026-11-10, reverted: readToEnd's `if (size
    //       > maxBytes)` line deleted -> red, "S15.67: a folder's 1 MiB + 1 wallpaper.json read as usable=1 ..." (its
    //       read loop alone refuses only a file that grows past the cap while read); readManifest()'s limit made
    //       `kMaxManifestBytes + 1` -> red, the same line.
    const Wallpaper hugeRead = readWallpaperFolder(dir + QStringLiteral("/huge"));
    const Wallpaper atCapRead = readWallpaperFolder(dir + QStringLiteral("/atcap"));
    expect(isBrokenOnly(hugeRead) && hugeRead.problem == u"wallpaper.json is larger than 1 MiB." && atCapRead.usable(),
           QStringLiteral("S15.67: a folder's 1 MiB + 1 wallpaper.json read as usable=%1 problem \"%2\"; exactly 1 MiB read as usable=%3 \"%4\"")
               .arg(hugeRead.usable()).arg(hugeRead.problem).arg(atCapRead.usable()).arg(atCapRead.problem));
}

// S15.68
void containment(const QString& root) {
    const QString dir = root + QStringLiteral("/contain");
    const QString outsideRoot = root + QStringLiteral("/outside.png");
    const QString outsideFifo = root + QStringLiteral("/outside.fifo");
    const QByteArray plan(kPlanManifest);
    Entries noAsset = planEntries(plan);
    noAsset.removeLast();
    Entries noPreview = planEntries(plan);
    noPreview.removeAt(1);
    const auto at = [&dir](const char* name) { return dir + QLatin1Char('/') + QLatin1String(name); };
    // rel's link climbs to contain/outside.mp4: out of the wallpaper, still inside the library.
    const bool built =
        writeBytes(outsideRoot, pngBytes(32, 18)) &&
        writeFolder(dir, {{QStringLiteral("outside.mp4"), "outside the wallpaper"},
                          {QStringLiteral("outside-assets/video.mp4"), "outside the wallpaper"}}).isEmpty() &&
        writeFolder(at("abs"), noAsset).isEmpty() && QDir().mkpath(at("abs/assets")) &&
        makeSymlink(outsideRoot, at("abs/assets/video.mp4")) && writeFolder(at("rel"), noAsset).isEmpty() &&
        QDir().mkpath(at("rel/assets")) && makeSymlink(QStringLiteral("../../outside.mp4"), at("rel/assets/video.mp4")) &&
        writeFolder(at("dirlink"), noAsset).isEmpty() && makeSymlink(QStringLiteral("../outside-assets"), at("dirlink/assets")) &&
        writeFolder(at("inside"), noAsset).isEmpty() && writeBytes(at("inside/real.mp4"), "inside the wallpaper") &&
        QDir().mkpath(at("inside/assets")) && makeSymlink(QStringLiteral("../real.mp4"), at("inside/assets/video.mp4")) &&
        writeFolder(at("abspreview"), noPreview).isEmpty() && makeSymlink(outsideRoot, at("abspreview/preview.png")) &&
        writeFolder(at("absinside"), noAsset).isEmpty() && writeBytes(at("absinside/real.mp4"), "inside the wallpaper") &&
        QDir().mkpath(at("absinside/assets")) && makeSymlink(at("absinside/real.mp4"), at("absinside/assets/video.mp4")) &&
        writeFolder(at("outin"), noAsset).isEmpty() && writeBytes(at("outin/real.mp4"), "inside the wallpaper") &&
        QDir().mkpath(at("outin/assets")) && makeSymlink(QStringLiteral("../../outin/real.mp4"), at("outin/assets/video.mp4")) &&
        ::mkfifo(QFile::encodeName(outsideFifo).constData(), 0644) == 0 &&
        writeFolder(at("fifolink"), noAsset).isEmpty() && QDir().mkpath(at("fifolink/assets")) &&
        makeSymlink(outsideFifo, at("fifolink/assets/video.mp4"));
    if (!built) {
        harnessFailure("S15.68: the folders with links could not be built");
        return;
    }
    // Opening the FIFO for reading raises IN_OPEN on it; finding it with O_PATH does not.
    const int fifoOpens = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fifoOpens < 0 || ::inotify_add_watch(fifoOpens, QFile::encodeName(outsideFifo).constData(), IN_OPEN) < 0) {
        harnessFailure("S15.68: the outside FIFO could not be watched for opens");
        if (fifoOpens >= 0) {
            ::close(fifoOpens);
        }
        return;
    }
    const auto takeFifoOpens = [fifoOpens] {
        int opens = 0;
        alignas(inotify_event) char buffer[4096];
        for (ssize_t got; (got = ::read(fifoOpens, buffer, sizeof buffer)) > 0;) {
            for (const char* p = buffer; p < buffer + got; p += sizeof(inotify_event) + reinterpret_cast<const inotify_event*>(p)->len) {
                opens += (reinterpret_cast<const inotify_event*>(p)->mask & IN_OPEN) != 0 ? 1 : 0;
            }
        }
        return opens;
    };
    // Whether this kernel has openat2 at all, asked directly; without it the first pass below is
    // the fallback too, and only the second pass means anything.
    open_how asked{};
    asked.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    const long probe = ::syscall(SYS_openat2, AT_FDCWD, QFile::encodeName(dir).constData(), &asked, sizeof asked);
    const bool kernelHasOpenat2 = probe >= 0 || errno != ENOSYS;
    if (probe >= 0) {
        ::close(int(probe));
    }
    if (!kernelHasOpenat2) {
        notVerified("S15.68 (with openat2)", "this kernel has no openat2, so only the fallbacks can be exercised");
    }
    static_cast<void>(takeOpenat2Calls());
    static_cast<void>(takeFifoOpens());

    const QString leads = QStringLiteral("assets/video.mp4 leads outside the wallpaper's folder.");
    for (const int refused : {0, ENOSYS, EPERM}) {
        if (refused == 0 && !kernelHasOpenat2) {
            continue;
        }
        const QString how = refused == 0 ? QStringLiteral("with openat2")
                                         : QStringLiteral("openat2 refused with %1").arg(QLatin1String(refused == ENOSYS ? "ENOSYS" : "EPERM"));
        // Off again at the end of each pass and when one throws, so no later phase runs refused.
        setOpenat2Refused(refused);
        const auto unrefuse = qScopeGuard([] { setOpenat2Refused(0); });
        // GOAL: S15.68 -- a file wallpaper.json names is usable exactly when, its links followed, it
        //       lies inside the wallpaper's own folder: an asset linked to an absolute path outside,
        //       by a relative path that climbs out, through a linked folder, or to a FIFO outside is
        //       refused, "leads outside the wallpaper's folder", and that FIFO is never opened; one
        //       linked inside -- relatively, absolutely, or by a ".." out and back in -- is usable,
        //       its assetPath the name wallpaper.json gives. The same with openat2, and when it is
        //       refused with ENOSYS (an old kernel) or EPERM (a sandbox).
        // WHY-THIS-SHAPE: the relative link climbs out of the wallpaper but not the library, so a
        //       check bounded by the library would pass it. openat2_shim.cpp refuses openat2 in this
        //       process, which drives the fallback that finds the file with O_PATH and asks /proc
        //       where it is; openat2's own RESOLVE_BENEATH refuses the absolute and out-and-in links
        //       that land inside, so those go to the fallback in every pass. Whether the FIFO was
        //       opened is read from inotify's IN_OPEN on it, which a blocked writer would only show
        //       by timing.
        // CONTROL: shared/wallpaper_manifest.cpp openBeneath, control_batch 2026-11-10, each alone, reverted:
        //       `RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS` made `RESOLVE_NO_MAGICLINKS` -> red, "S15.68 (with openat2):
        //       abs read as usable=1"; the fallback's `if (folder.empty() || !file.starts_with(...))` made `if
        //       (folder.empty())` -> red, the same rows in the refused passes; `errno != EPERM` dropped -> red, the
        //       EPERM pass's "inside read as usable=0 ..."; the fallback's `O_PATH | O_CLOEXEC` made `O_RDONLY |
        //       O_NONBLOCK | O_CLOEXEC` -> red, "the FIFO outside was opened 1 time(s)". The `errno != EXDEV` and `if
        //       (true)` breaks were not re-run at the new site.
        // COVERAGE-ASSERT: openat2 was asked for every read of each pass, so the refused passes
        //       went the other way; and an open of the FIFO by this test is seen, so the IN_OPEN
        //       watch is live (test-side control: the watch made on IN_ACCESS -> red, "this test's own
        //       open of the FIFO was seen 0 time(s)", every "opened" line still green).
        const auto expectRefused = [&](const char* name, const QString& reason) {
            const Wallpaper w = readWallpaperFolder(at(name));
            expect(isBrokenOnly(w) && w.problem == reason,
                   QStringLiteral("S15.68 (%1): %2 read as usable=%3 problem \"%4\", not \"%5\"")
                       .arg(how, QLatin1String(name)).arg(w.usable()).arg(w.problem, reason));
        };
        expectRefused("abs", leads);
        expectRefused("rel", leads);
        expectRefused("dirlink", leads);
        expectRefused("abspreview", QStringLiteral("preview.png leads outside the wallpaper's folder."));
        expectRefused("fifolink", leads);
        const int opened = takeFifoOpens();
        expect(opened == 0, QStringLiteral("S15.68 (%1): the FIFO outside was opened %2 time(s)").arg(how).arg(opened));
        for (const char* name : {"inside", "absinside", "outin"}) {
            const Wallpaper w = readWallpaperFolder(at(name));
            expect(w.usable() && w.assetPath == at(name) + QStringLiteral("/assets/video.mp4"),
                   QStringLiteral("S15.68 (%1): %2 read as usable=%3 problem \"%4\" asset path \"%5\"")
                       .arg(how, QLatin1String(name)).arg(w.usable()).arg(w.problem, w.assetPath));
        }

        // GOAL: S15.68 -- the preview provider reads a folder's preview through the same check: a
        //       preview linked outside the folder is not read, and gives no image: null, not an empty one,
        //       which a tile would show as a loaded picture (P4.760).
        // CONTROL: the RESOLVE_BENEATH and startsWith mutations above -> red, "S15.68 (with
        //       openat2): reading abspreview's preview.png gave 111 byte(s), and the provider an
        //       image", and for the startsWith one the same in the refused passes; restored. app/library/preview_image_provider.cpp
        //       requestTexture() without `still.isNull() ? nullptr :` -> red, "... and the provider an
        //       image" in every pass (control_batch.sh 2027-01-01, T90a), restored.
        const auto entry = readWallpaperEntry(at("abspreview"), QStringLiteral("preview.png"), kMaxPreviewBytes);
        QSize size;
        const auto served = provided(previewImageId(at("abspreview"), QStringLiteral("preview.png"), FileStamp{1, 2, 3, 4}), &size);
        expect(!entry && entry.error() == u"preview.png leads outside the wallpaper's folder." && served == nullptr,
               QStringLiteral("S15.68 (%1): reading abspreview's preview.png gave %2, and the provider %3")
                   .arg(how, entry ? QStringLiteral("%1 byte(s)").arg(entry->size()) : entry.error(),
                        served == nullptr ? QStringLiteral("no image") : QStringLiteral("an image")));
        const int asked = takeOpenat2Calls();
        expect(asked >= 10, QStringLiteral("S15.68 (%1): openat2 was asked %2 time(s) for ten reads").arg(how).arg(asked));
    }
    const int own = ::open(QFile::encodeName(outsideFifo).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (own >= 0) {
        ::close(own);
    }
    const int seen = takeFifoOpens();
    ::close(fifoOpens);
    expect(own >= 0 && seen == 1, QStringLiteral("S15.68: this test's own open of the FIFO was seen %1 time(s); the watch for opens is not live").arg(seen));
}

// S15.51
void turnedPreview(const QString& root) {
    // A 400x300 JPEG whose EXIF orientation (6) says to show it turned 90 degrees clockwise.
    QImage image(400, 300, QImage::Format_RGB32);
    image.fill(qRgb(200, 40, 40));
    QByteArray jpeg;
    {
        QBuffer buffer(&jpeg);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "JPEG");
    }
    const QByteArray tiff = QByteArray::fromHex("49492a0008000000" "0100" "120103000100000006000000" "00000000");
    const QByteArray payload = QByteArray("Exif\0\0", 6) + tiff;
    QByteArray app1 = QByteArray::fromHex("ffe1");
    app1.append(char((payload.size() + 2) >> 8)).append(char((payload.size() + 2) & 0xff)).append(payload);
    if (jpeg.startsWith("\xff\xd8")) {
        jpeg.insert(2, app1);
    }
    QBuffer probe(&jpeg);
    probe.open(QIODevice::ReadOnly);
    QImageReader stored(&probe);
    const QString folder = root + QStringLiteral("/turned");
    if (!jpeg.startsWith("\xff\xd8") || stored.size() != QSize(400, 300) || (stored.transformation() & QImageIOHandler::TransformationRotate90) == 0 ||
        !writeFolder(folder, {{QStringLiteral("turned.jpg"), jpeg}}).isEmpty()) {
        harnessFailure("S15.51: a JPEG turned by its EXIF orientation could not be built");
        return;
    }
    const QString id = previewImageId(folder, QStringLiteral("turned.jpg"), FileStamp{1, 2, 3, 4});
    // GOAL: S15.51 -- a preview turned 90 degrees by its EXIF orientation is reported at its shown
    //       size (300x400, not the stored 400x300) and decoded covering the requested box in that
    //       orientation, never enlarged.
    // WHY-THIS-SHAPE: a 160x90 box: covering the shown 300x400 gives 160x213; working in the stored
    //       orientation instead gives 160x120, which leaves the tile short, and a box larger than
    //       the image must give the whole image as shown, 300x400. The preview is in a wallpaper
    //       folder, as every preview the app shows is.
    // CONTROL: app/library/preview_image_provider.cpp, `turned ? stored.transposed() : stored`
    //       made `stored` -> red, "S15.51: a 160x90 request gave 160x120, reported 400x300";
    //       `reader.setScaledSize(turned ? target.transposed() : target);` made
    //       `reader.setScaledSize(target);` -> red, "... gave 213x160"; restored.
    QSize reported;
    const QImage cover = previewStill(id, QSize(160, 90), &reported);
    QSize bigReported;
    const QImage big = previewStill(id, QSize(4000, 4000), &bigReported);
    expect(cover.size() == QSize(160, 213) && reported == QSize(300, 400) && big.size() == QSize(300, 400),
           QStringLiteral("S15.51: a 160x90 request gave %1x%2, reported %3x%4; a 4000x4000 request gave %5x%6")
               .arg(cover.width()).arg(cover.height()).arg(reported.width()).arg(reported.height()).arg(big.width()).arg(big.height()));
}

// S15.45
void previewAddresses(const QString& root) {
    const QString odd = root + QStringLiteral("/odd dir %41 ?q #frag ü/wall paper%2F?#");
    FileStamp stamp{1, 2, 3, 4};
    // GOAL: S15.45 -- a preview address carries the wallpaper folder's path and the preview's name
    //       through a URL and back unchanged, as QML's image loader splits it, for paths holding
    //       '/', '%', '?', '#', spaces and non-ASCII characters.
    // WHY-THIS-SHAPE: the id is taken from the URL the way QQuickPixmapCache does,
    //       `toString(RemoveScheme | RemoveAuthority).mid(1)`, not from previewImageId() directly:
    //       the URL is where percent-decoding and '?'/'#' splitting would damage a raw path.
    // CONTROL: app/library/wpx_package.cpp, previewImageId's `QString::fromLatin1(folderPath.toUtf8().toBase64(kIdEncoding))`
    //       made the raw `folderPath` -> red, "S15.45: ... came back as nothing"; restored.
    for (const auto& [path, entry] : {std::pair{odd, QStringLiteral("previews/p ü#?%.png")},
                                      std::pair{QStringLiteral("/tmp/plain"), QStringLiteral("preview.png")}}) {
        Wallpaper w;
        w.filePath = path;
        w.fileName = QFileInfo(path).fileName();
        w.previewName = entry;
        w.previewStamp = stamp;
        const QUrl url = w.previewSource();
        const auto back = parsePreviewImageId(url.toString(QUrl::RemoveScheme | QUrl::RemoveAuthority).mid(1));
        expect(url.scheme() == u"image" && url.host() == QLatin1String(kPreviewProviderId) && back && back->folderPath == path &&
                   back->entryName == entry,
               QStringLiteral("S15.45: %1 in %2 came back as %3").arg(entry, path, back ? back->entryName + QStringLiteral(" in ") + back->folderPath : QStringLiteral("nothing")));
    }
    // GOAL: S15.45 -- an id that was not made by previewImageId gives nothing, never a path.
    // CONTROL: app/library/wpx_package.cpp, parsePreviewImageId's `if (parts.size() != 3)` made
    //       `if (parts.size() < 3)` -> red, "the id "1-2-3-4/Zm9v/Zm9v/Zm9v" gave foo in foo"; restored.
    for (const QString& garbage : {QString(), QStringLiteral("a/b"), QStringLiteral("1-2-3-4/!!!/Zm9v"), QStringLiteral("1-2-3-4//Zm9v"),
                                   QStringLiteral("1-2-3-4/Zm9v/Zm9v/Zm9v"), QStringLiteral("1-2-3-4/Zm9v")}) {
        const auto got = parsePreviewImageId(garbage);
        expect(!got, QStringLiteral("S15.45: the id \"%1\" gave %2 in %3").arg(garbage, got ? got->entryName : QString(), got ? got->folderPath : QString()));
    }

    // GOAL: S15.45 -- a wallpaper whose preview is rewritten gets a different preview address, so
    //       QML does not show a cached image of the old one; an unchanged one keeps its address; a
    //       broken one has none.
    // WHY-THIS-SHAPE: only preview.png is rewritten, in place with the same bytes, its time set two
    //       seconds on before the close and checked to have moved, so the address can change only
    //       through the preview's own stamp (not wallpaper.json's, which is untouched), and not by
    //       the clock's resolution.
    // CONTROL: app/library/wpx_package.cpp, previewImageId's `QString::number(stamp.size),
    //       QString::number(stamp.modifiedNs)` made `QStringLiteral("0"), QStringLiteral("0")` -> red,
    //       "the rewritten preview kept its address"; its `QString::number(stamp.device)` made a
    //       per-call counter -> red, "an unchanged wallpaper's address changed between reads";
    //       previewSource()'s `previewImageId(filePath, previewName, previewStamp)` made `..., stamp)`
    //       -> red, "the rewritten preview kept its address"; restored, green each time.
    const QString path = root + QStringLiteral("/changing");
    if (!writeFolder(path, planEntries(QByteArray(kPlanManifest))).isEmpty()) {
        harnessFailure("S15.45: the folder changing could not be written");
        return;
    }
    const QUrl first = readWallpaperFolder(path).previewSource();
    const QUrl again = readWallpaperFolder(path).previewSource();
    expect(!first.isEmpty() && first == again, QStringLiteral("S15.45: an unchanged wallpaper's address changed between reads"));
    if (!rewriteLater(path + QStringLiteral("/preview.png"), 2'000'000'000)) {
        harnessFailure("S15.45: preview.png could not be rewritten in place with the same size and a later time");
        return;
    }
    const QUrl rewritten = readWallpaperFolder(path).previewSource();
    expect(!rewritten.isEmpty() && rewritten != first,
           QStringLiteral("S15.45: the rewritten preview kept its address %1 (now \"%2\")").arg(first.toString(), rewritten.toString()));
    // GOAL: S15.45 (restated 2026-11-11) -- an address exists whenever there is a preview name, usable or
    //       not (an unsupported Wallpaper Engine item keeps its picture); a broken folder has none, because
    //       reading it as broken drops the name even when its preview file is there.
    // CONTROL: 2026-11-11, control_batch, each alone, reverted: app/library/wpx_package.cpp previewSource()
    //       given `if (!usable()) { return {}; }` first -> red, "S15.45: an unusable wallpaper with a preview
    //       name has no address"; broken()'s result given `previewName = QStringLiteral("preview.png")` ->
    //       red, "S15.45: a broken wallpaper has a preview address".
    Wallpaper unsupported;
    unsupported.filePath = path;
    unsupported.previewName = QStringLiteral("preview.png");
    unsupported.problem = QStringLiteral("x");
    expect(!unsupported.previewSource().isEmpty(), QStringLiteral("S15.45: an unusable wallpaper with a preview name has no address"));
    Entries noAsset = planEntries(QByteArray(kPlanManifest));
    noAsset.removeLast();
    const QString brokenPath = root + QStringLiteral("/no-asset");
    if (!writeFolder(brokenPath, noAsset).isEmpty() || !QFile::exists(brokenPath + QStringLiteral("/preview.png"))) {
        harnessFailure("S15.45: the folder missing its asset could not be written with its preview");
        return;
    }
    const Wallpaper broken = readWallpaperFolder(brokenPath);
    expect(!broken.usable() && broken.previewSource().isEmpty(),
           QStringLiteral("S15.45: a broken wallpaper has a preview address (usable %1, \"%2\")").arg(broken.usable()).arg(broken.previewSource().toString()));

    // GOAL: S15.45 -- the provider decodes a folder's preview scaled down to cover the requested box
    //       and never enlarges it; it reports the full size, and an address it cannot serve gives no
    //       image: null, not an empty one, which a tile would show as a loaded picture (P4.760).
    // WHY-THIS-SHAPE: a square 100x100 box against a 16:9 image separates "cover" (178x100) from
    //       "fit" (100x56); a 4000x4000 request checks the no-enlarge rule.
    // CONTROL: app/library/preview_image_provider.cpp, `Qt::KeepAspectRatioByExpanding` made
    //       `Qt::KeepAspectRatio` -> red, "a 100x100 request gave 100x56"; `if (target.width() <
    //       full.width())` made `if (true)` -> red, "a 4000x4000 request gave 7111x4000"; the
    //       width-only box's height made `box.width()` -> red, "a width-only 320 request gave 568x320";
    //       a failed read made to return a 1x1 image -> red, "an address the provider cannot serve
    //       gave an image", and so with requestTexture()'s `still.isNull() ? nullptr :` removed
    //       (control_batch.sh 2027-01-01, T90a); restored, green each time.
    const QString id = readWallpaperFolder(path).previewSource().toString(QUrl::RemoveScheme | QUrl::RemoveAuthority).mid(1);
    const auto request = [&](QSize box) {
        QSize size;
        const auto served = provided(id, &size, box);
        return std::pair{served ? served->textureSize() : QSize(), size};
    };
    const auto [cover, fullSize] = request(QSize(100, 100));
    // QSize::scaled truncates, so the covering width is 177 or 178 depending on Qt's rounding.
    expect(cover.height() == 100 && cover.width() >= 177 && cover.width() <= 178 && fullSize == QSize(1280, 720),
           QStringLiteral("S15.45: a 100x100 request gave %1x%2 (full size reported %3x%4), not about 178x100 of 1280x720")
               .arg(cover.width()).arg(cover.height()).arg(fullSize.width()).arg(fullSize.height()));
    const auto [big, bigFull] = request(QSize(4000, 4000));
    expect(big == QSize(1280, 720), QStringLiteral("S15.45: a 4000x4000 request gave %1x%2, not the full 1280x720").arg(big.width()).arg(big.height()));
    const auto [width, widthFull] = request(QSize(320, 0));
    expect(width == QSize(320, 180), QStringLiteral("S15.45: a width-only 320 request gave %1x%2").arg(width.width()).arg(width.height()));
    QSize none;
    expect(provided(QStringLiteral("garbage"), &none) == nullptr &&
               provided(previewImageId(root + QStringLiteral("/absent"), QStringLiteral("preview.png"), stamp), &none) == nullptr,
           QStringLiteral("S15.45: an address the provider cannot serve gave an image"));
}

// S15.47
void defaultDirectory(const QString& root) {
    // GOAL: S15.47 -- the library folder is $XDG_DATA_HOME/wallpaperx, and the wallpaper folders
    //       live in its wallpapers/, so a test or a user with a moved data folder never reads
    //       ~/.local/share.
    // CONTROL: app/library/wpx_package.cpp, `GenericDataLocation` made `HomeLocation` -> red,
    //       "defaultLibraryDirectory() is /home/.../wallpaperx"; wallpapersDirectory's
    //       `QStringLiteral("/wallpapers")` made `QStringLiteral("/library")` -> red,
    //       "wallpapersDirectory() of it is …/library"; restored, green.
    const QString want = root + QStringLiteral("/XDG_DATA_HOME/wallpaperx");
    expect(defaultLibraryDirectory() == want && wallpapersDirectory(defaultLibraryDirectory()) == want + QStringLiteral("/wallpapers"),
           QStringLiteral("S15.47: defaultLibraryDirectory() is %1 and wallpapersDirectory() of it is %2, not %3 and its wallpapers/")
               .arg(defaultLibraryDirectory(), wallpapersDirectory(defaultLibraryDirectory()), want));
}

// S15.354
void leaseDoesNotBlock(const QString& root) {
    // GOAL: S15.354 -- opening a file that another process holds a write lease on returns at once
    //       (refused, EWOULDBLOCK) rather than waiting for the lease to be broken: these opens run on the
    //       app's GUI thread, and a lease holder may keep it for up to the kernel's 45 s.
    // WHY-THIS-SHAPE: a child process takes the lease and holds it until told to let go or 8 s pass,
    //       ignoring the break signal; an open that waits for the lease therefore returns only when the
    //       child ends it, far past the 2 s bound, and one that does not returns at once. A host that
    //       will not give the child a lease is reported not verified.
    // CONTROL: `| O_NONBLOCK` deleted from the reopen in openRegularFile (app/library/wpx_package.cpp)
    //       -> "FAIL: S15.354: opening a file under another process's write lease returned after 8000 ms,
    //       opened". Via control_batch.sh, --phase '^leaseDoesNotBlock$', 2026-10-06. Reverted.
    const QString path = root + QStringLiteral("/leased.wpx");
    int ready[2] = {-1, -1};
    int release[2] = {-1, -1};
    if (!writeBytes(path, "x") || ::pipe2(ready, O_CLOEXEC) != 0 || ::pipe2(release, O_CLOEXEC) != 0) {
        expect(false, QStringLiteral("S15.354: the leased file or the pipes could not be made"));
        return;
    }
    const QByteArray encoded = QFile::encodeName(path);
    const pid_t holder = ::fork();
    if (holder == 0) {
        ::signal(SIGIO, SIG_IGN);
        const int fd = ::open(encoded.constData(), O_RDWR);
        const char leased = fd >= 0 && ::fcntl(fd, F_SETLEASE, F_WRLCK) == 0 ? '1' : '0';
        static_cast<void>(::write(ready[1], &leased, 1));
        pollfd until{release[0], POLLIN, 0};
        static_cast<void>(::poll(&until, 1, 8000));
        ::_exit(0);
    }
    ::close(ready[1]);
    ::close(release[0]);
    // The holder may have given up already (an open that waited for it), so its end of the pipe can be
    // gone: EPIPE, not SIGPIPE, or the run would die before saying what it saw.
    const auto reap = [&] {
        const auto previous = ::signal(SIGPIPE, SIG_IGN);
        static_cast<void>(::write(release[1], "x", 1));
        ::signal(SIGPIPE, previous);
        ::close(release[1]);
        ::close(ready[0]);
        int status = 0;
        if (holder > 0) ::waitpid(holder, &status, 0);
    };
    char leased = '0';
    pollfd answer{ready[0], POLLIN, 0};
    if (holder < 0 || ::poll(&answer, 1, 5000) != 1 || ::read(ready[0], &leased, 1) != 1 || leased != '1') {
        reap();
        notVerified("S15.354", "this host would not give a child process a write lease on a scratch file");
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    const auto opened = openRegularFile(AT_FDCWD, encoded.constData(), O_RDONLY);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    const int error = opened ? 0 : opened.error();
    reap();
    expect(ms < 2000 && !opened && error == EWOULDBLOCK,
           QStringLiteral("S15.354: opening a file under another process's write lease returned after %1 ms, %2")
               .arg(ms)
               .arg(opened ? QStringLiteral("opened") : QString::fromLocal8Bit(std::strerror(error))));
}

QString nameOf(AudioStreams audio) {
    switch (audio) {
    case AudioStreams::Unknown:
        return QStringLiteral("Unknown");
    case AudioStreams::Absent:
        return QStringLiteral("Absent");
    case AudioStreams::Present:
        return QStringLiteral("Present");
    }
    return QStringLiteral("(not an AudioStreams)");
}

// S15.472, S15.487
void audioProbe(const QString& root) {
    const QString dir = root + QStringLiteral("/probe");
    struct Case {
        const char* what;
        QString file;
        QByteArray bytes;
        AudioStreams audio;
    };
    const QByteArray listing("ffconcat version 1.0\nfile listed.wav\n");
    const Case cases[] = {
        {"a WAV file (audio declared in its header)", QStringLiteral("wav"), wavAudio(), AudioStreams::Present},
        {"an FLV video whose audio follows its video", QStringLiteral("flv-sound"), flvVideo(true), AudioStreams::Present},
        {"the same FLV video without the audio", QStringLiteral("flv-silent"), flvVideo(false), AudioStreams::Absent},
        {"a Y4M video", QStringLiteral("y4m"), y4mVideo(), AudioStreams::Absent},
        {"a file that is not media", QStringLiteral("junk"), QByteArrayLiteral("not really a video"), AudioStreams::Unknown},
        {"an ffconcat script listing a WAV file beside it", QStringLiteral("listing"), listing, AudioStreams::Unknown},
    };
    const QString cwd = QDir::currentPath();
    if (!QDir().mkpath(dir) || !writeBytes(dir + QStringLiteral("/listed.wav"), wavAudio())) {
        harnessFailure("S15.472: the probe's folder could not be made");
        return;
    }
    // FFmpeg is given no file name, so a name a container lists is looked up in the working directory.
    if (::chdir(QFile::encodeName(dir).constData()) != 0) {
        harnessFailure("S15.487: the working directory could not be moved to the listing's folder");
        return;
    }
    const auto back = qScopeGuard([&cwd] { static_cast<void>(::chdir(QFile::encodeName(cwd).constData())); });
    // GOAL: S15.472 -- the app hears a video's sound by an audio stream it can decode: a WAV file's
    //       header-declared stream and an FLV video's audio found only by reading its packets are Present;
    //       the same FLV without the audio tag and a Y4M video are Absent; a file FFmpeg cannot open as media
    //       is Unknown, not Absent. The probe reads from the file's start wherever the descriptor stands.
    // GOAL: S15.487 -- the probe opens no file a container names: an ffconcat script listing a real WAV
    //       file in the working directory is Unknown, never Present.
    // WHY-THIS-SHAPE: each descriptor is left at the file's end before the probe, so a probe that read
    //       from the offset it was given would see nothing; the FLV pair differs only by the audio tag, and
    //       is large enough for FFmpeg to recognise without it. The listed file is a WAV the working
    //       directory holds, so a probe that followed the listing would find its audio.
    // CONTROL: via control_batch.sh, --phase '^audioProbe$', 2026-10-11, each alone, reverted, in
    //       app/library/audio_probe.cpp: the AVFMTCTX_NOHEADER test made `if (true)` -> "FAIL: S15.472: an FLV
    //       video whose audio follows its video probed as Absent, not Present", alone; the `lseek(fd, 0,
    //       SEEK_SET)` deleted -> the WAV, both FLVs and the Y4M "probed as Unknown"; the audio-type test
    //       dropped from holdsDecodableAudio -> the Y4M and the silent FLV "probed as Present"; the packet
    //       loop's EOF answered Unknown -> the silent FLV "probed as Unknown, not Absent", alone; a refused
    //       open answered Absent -> the non-media file and the listing "probed as Absent, not Unknown";
    //       readOnlyThrough() replaced by bare custom I/O -> "FAIL: S15.487: an ffconcat script listing a WAV
    //       file beside it probed as Present, not Unknown", alone.
    int probed = 0;
    for (const Case& c : cases) {
        const QString path = dir + QLatin1Char('/') + c.file;
        if (!writeBytes(path, c.bytes)) {
            harnessFailure("S15.472: a probe fixture could not be written");
            return;
        }
        const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC);
        if (fd < 0 || ::lseek(fd, 0, SEEK_END) < 0) {
            harnessFailure("S15.472: a probe fixture could not be opened");
            if (fd >= 0) {
                ::close(fd);
            }
            return;
        }
        const AudioStreams heard = probeAudioStreams(fd);
        ::close(fd);
        ++probed;
        expect(heard == c.audio, QStringLiteral("%1: %2 probed as %3, not %4")
                                     .arg(c.file == u"listing" ? QStringLiteral("S15.487") : QStringLiteral("S15.472"),
                                          QLatin1StringView(c.what), nameOf(heard), nameOf(c.audio)));
    }
    expect(probed == 6, QStringLiteral("S15.472: %1 probe cases ran, not 6").arg(probed));
}

// S15.473
void soundProperties(const QString& root) {
    const QString dir = root + QStringLiteral("/sound");
    const auto write = [&](const char* name, const QByteArray& manifest, const QByteArray& asset) {
        return writeFolder(dir + QLatin1Char('/') + QLatin1StringView(name), planEntriesWith(manifest, asset)).isEmpty();
    };
    OrderedJson undeclared = planManifest();
    undeclared["properties"].erase("mute");
    OrderedJson declared = planManifest();
    declared["properties"]["volume"] = OrderedJson::parse(R"({"type": "float", "default": 0.25, "min": 0, "max": 0.5, "label": "Loudness"})");
    OrderedJson still = declared;
    still["type"] = "static";
    still["file"] = "assets/video.mp4";
    OrderedJson full = planManifest();
    full["properties"] = OrderedJson::object();
    for (int i = 0; i < 251; ++i) {
        full["properties"]["k" + std::to_string(i)] = OrderedJson::parse(R"({"type": "bool", "default": true})");
    }
    if (!write("added", jsonBytes(undeclared), soundVideo()) || !write("declared", jsonBytes(declared), soundVideo()) ||
        !write("silent", jsonBytes(declared), silentVideo()) || !write("still", jsonBytes(still), soundVideo()) ||
        !write("full", jsonBytes(full), soundVideo())) {
        harnessFailure("S15.473: the wallpaper folders could not be written");
        return;
    }
    const auto at = [&](const char* name) { return readWallpaperFolder(dir + QLatin1Char('/') + QLatin1StringView(name)); };
    const auto find = [](const Wallpaper& w, const char* key) -> const WallpaperProperty* {
        const auto it = std::ranges::find(w.properties, QLatin1StringView(key), &WallpaperProperty::key);
        return it == w.properties.end() ? nullptr : &*it;
    };

    // GOAL: S15.473 -- a video folder whose video has sound offers `mute` (bool, default false) and
    //       `volume` (float 0 to 1, default 1) after its declared properties when wallpaper.json declares
    //       neither; declared ones keep their own default, range and label, and nothing is added twice.
    //       A silent video, and a still, list neither, a declared one included, and keep every other
    //       property. With wallpaper.json at the 251-property cap (S15.720) nothing is added.
    // WHY-THIS-SHAPE: the same declared manifest read over a video with sound, a silent video and as a
    //       still, so only the probe and the type decide; the cap case has no sound key of its own.
    // CONTROL: control_batch 2026-11-10, each alone, reverted:app/library/wpx_package.cpp readFolderAt's audioOf
    //       answering Absent -> "FAIL: S15.473: a video with sound declaring neither reads speed,tint"; in
    //       shared/wallpaper_manifest.cpp: settleSound's `audio == AudioStreams::Absent` strip made `false` -> "... a
    //       silent video reads speed,mute,tint,volume ..."; settleSoundFor()'s `type == "video"` test made `true`, so
    //       a still is probed (re-run there 2026-11-10) -> "FAIL: S15.473: declaring both, a silent video reads
    //       speed,tint and a still speed,mute,tint,volume". At the 251 cap, re-run 2026-11-12 (T28b), control_batch,
    //       --phase '^soundProperties$', reverted: the cap term dropped from settleSound's `declared` -> "... at the
    //       property cap reads 253 properties". "mute added whether declared or not" was not re-run at the new site.
    const Wallpaper added = at("added");
    const WallpaperProperty* mute = find(added, "mute");
    const WallpaperProperty* volume = find(added, "volume");
    expect(added.usable() && keysOf(added.properties) == u"speed,tint,mute,volume" && mute != nullptr &&
               mute->type == WallpaperProperty::Type::Bool && mute->defaultValue == QVariant(false) && volume != nullptr &&
               volume->type == WallpaperProperty::Type::Float && volume->defaultValue == QVariant(1.0) && volume->minimum == 0.0 &&
               volume->maximum == 1.0,
           QStringLiteral("S15.473: a video with sound declaring neither reads %1 (usable %2)").arg(keysOf(added.properties)).arg(added.usable()));
    const Wallpaper kept = at("declared");
    const WallpaperProperty* keptMute = find(kept, "mute");
    const WallpaperProperty* keptVolume = find(kept, "volume");
    expect(kept.usable() && keysOf(kept.properties) == u"speed,mute,tint,volume" && keptMute != nullptr &&
               keptMute->defaultValue == QVariant(true) && keptVolume != nullptr && keptVolume->maximum == 0.5 &&
               keptVolume->defaultValue == QVariant(0.25) && keptVolume->label == u"Loudness",
           QStringLiteral("S15.473: a video with sound declaring both reads %1 (usable %2)").arg(keysOf(kept.properties)).arg(kept.usable()));
    const Wallpaper silent = at("silent");
    const Wallpaper stillRead = at("still");
    expect(silent.usable() && keysOf(silent.properties) == u"speed,tint" && stillRead.usable() &&
               keysOf(stillRead.properties) == u"speed,tint",
           QStringLiteral("S15.473: declaring both, a silent video reads %1 and a still %2").arg(keysOf(silent.properties), keysOf(stillRead.properties)));
    const Wallpaper fullRead = at("full");
    expect(fullRead.usable() && fullRead.properties.size() == 251 && find(fullRead, "mute") == nullptr,
           QStringLiteral("S15.473: a video with sound at the property cap reads %1 properties (usable %2)")
               .arg(fullRead.properties.size()).arg(fullRead.usable()));
}

// S15.224, S15.225, S15.474, S15.488, S15.489
void soundPropertyRules(const QString& root) {
    const QString dir = root + QStringLiteral("/soundrules");
    const auto spec = [](const char* text) { return OrderedJson::parse(text); };
    const OrderedJson loudVolume = spec(R"({"type": "float", "default": 50, "min": 0, "max": 100})");
    const OrderedJson floatMute = spec(R"({"type": "float", "default": 0.5, "min": 0.1, "max": 1})");
    const auto manifest = [](const char* type, const OrderedJson& properties) {
        OrderedJson json = planManifest();
        json["type"] = type;
        json["properties"] = properties;
        return jsonBytes(json);
    };
    const auto at = [&](const QString& name) { return readWallpaperFolder(dir + QLatin1Char('/') + name); };
    const auto write = [&](const QString& name, const QByteArray& json, const QByteArray& asset) {
        return writeFolder(dir + QLatin1Char('/') + name, planEntriesWith(json, asset)).isEmpty();
    };
    struct Row {
        const char* goal;
        const char* what;
        OrderedJson properties;
        const char* reason; // nullptr: usable
    };
    const char* notBool = "Property \"mute\" in wallpaper.json is not a bool, and WallpaperX reads \"mute\" as one.";
    const Row rows[] = {
        {"S15.224", "a float mute", OrderedJson{{"mute", floatMute}}, notBool},
        {"S15.224", "a colour mute", OrderedJson{{"mute", spec(R"({"type": "color", "default": "#000000"})")}}, notBool},
        {"S15.224", "a bool mute", OrderedJson{{"mute", spec(R"({"type": "bool", "default": true})")}}, nullptr},
        {"S15.474", "volume from 0 to 0.5", OrderedJson{{"volume", spec(R"({"type": "float", "default": 0.25, "min": 0, "max": 0.5})")}}, nullptr},
        {"S15.474", "volume from 0 to 1", OrderedJson{{"volume", spec(R"({"type": "float", "default": 1, "min": 0, "max": 1})")}}, nullptr},
        {"S15.474", "volume to 1.5", OrderedJson{{"volume", spec(R"({"type": "float", "default": 1, "min": 0, "max": 1.5})")}},
         "Property \"volume\" in wallpaper.json allows 0 to 1.5, and WallpaperX plays a video's volume from 0 to 1."},
        {"S15.474", "volume from -0.1", OrderedJson{{"volume", spec(R"({"type": "float", "default": 0.5, "min": -0.1, "max": 1})")}},
         "Property \"volume\" in wallpaper.json allows -0.1 to 1, and WallpaperX plays a video's volume from 0 to 1."},
        {"S15.474", "a bool volume", OrderedJson{{"volume", spec(R"({"type": "bool", "default": true})")}},
         "Property \"volume\" in wallpaper.json is not a float, and WallpaperX reads a video's volume as one."},
        {"S15.474", "volume from 0 to 100", OrderedJson{{"volume", loudVolume}},
         "Property \"volume\" in wallpaper.json allows 0 to 100, and WallpaperX plays a video's volume from 0 to 1."},
    };
    // The same broken pair declared by a still, a shader, a video with sound and a video the probe cannot read.
    OrderedJson broken = planManifest()["properties"];
    broken["mute"] = floatMute;
    broken["volume"] = loudVolume;
    OrderedJson loudOnly = planManifest()["properties"];
    loudOnly["volume"] = loudVolume;
    int index = 0;
    bool written = true;
    for (const Row& row : rows) {
        written = write(QStringLiteral("row%1").arg(index++), manifest("video", row.properties), soundVideo()) && written;
    }
    written = write(QStringLiteral("still"), manifest("static", broken), soundVideo()) &&
              write(QStringLiteral("shader"), manifest("shader", broken), soundVideo()) &&
              write(QStringLiteral("unknown"), QByteArray(kPlanManifest), QByteArrayLiteral("not really a video")) &&
              write(QStringLiteral("unknownloud"), manifest("video", loudOnly), QByteArrayLiteral("not really a video")) && written;
    if (!written) {
        harnessFailure("S15.474: the wallpaper folders could not be written");
        return;
    }

    // GOAL: S15.224 and S15.474 at the folder read -- a video with sound declaring a "mute" that is not a
    //       bool, or a "volume" that is not a float or whose range leaves 0 to 1 (0 to 100 included), lists
    //       broken with that property's sentence; a bool mute and volumes within 0 to 1 are usable.
    // GOAL: S15.225 for these -- the app lists each usable exactly when the daemon would take its properties.
    // WHY-THIS-SHAPE: each row is a whole folder over a video with sound, read as the library reads it,
    //       since the manifest check no longer judges these keys (S15.488's parseManifest line below).
    // CONTROL: shared/wallpaper_manifest.cpp, settleSound's `return problem;` made `(void)problem;` (control_batch
    //       2026-11-10, each alone, reverted) -> every refusal row "was listed usable", e.g. "FAIL: S15.474: a video
    //       with sound declaring volume from 0 to 100 was listed usable".
    // COVERAGE-ASSERT: the row count.
    int checked = 0;
    index = 0;
    for (const Row& row : rows) {
        const Wallpaper read = at(QStringLiteral("row%1").arg(index++));
        const QString what = QString::fromLatin1(row.what);
        ++checked;
        if (row.reason == nullptr) {
            expect(read.usable(), QStringLiteral("%1: a video with sound declaring %2 was listed broken: %3").arg(QLatin1StringView(row.goal), what, read.problem));
        } else {
            expect(!read.usable() && read.problem.endsWith(QString::fromUtf8(row.reason)),
                   QStringLiteral("%1: a video with sound declaring %2 was listed %3 \"%4\", not broken \"%5\"")
                       .arg(QLatin1StringView(row.goal), what, read.usable() ? QStringLiteral("usable") : QStringLiteral("broken"), read.problem,
                            QString::fromUtf8(row.reason)));
        }
        const std::string daemon = daemonVerdict(row.properties);
        expect(read.usable() == daemon.empty(),
               QStringLiteral("S15.225: a video with sound declaring %1: the app lists it %2, the daemon would %3")
                   .arg(what, read.usable() ? QStringLiteral("usable") : QStringLiteral("broken"),
                        daemon.empty() ? QStringLiteral("accept it") : QStringLiteral("refuse it (%1)").arg(QString::fromStdString(daemon))));
    }
    expect(checked == 9, QStringLiteral("S15.474: %1 sound rows were checked, not 9").arg(checked));

    // GOAL: S15.488 -- a still or a shader declaring a float "mute" and a "volume" of 0 to 100 is usable
    //       and keeps neither, its other properties kept in order; parseManifest accepts that manifest.
    // WHY-THIS-SHAPE: both keys broken at once, so a rule applied before the keys are taken away shows on
    //       either; the asset is the video with sound, so only the type decides.
    // CONTROL: shared/wallpaper_manifest.cpp, settleSound's rule loop copied above the Absent strip (control_batch
    //       2026-11-10, each alone, reverted) -> "FAIL: S15.488: declaring a float mute and a volume of 0 to 100, a
    //       still reads ...".
    const Wallpaper still = at(QStringLiteral("still"));
    const Wallpaper shader = at(QStringLiteral("shader"));
    const auto parsed = parseManifest(manifest("video", broken));
    expect(still.usable() && keysOf(still.properties) == u"speed,tint" && shader.usable() && keysOf(shader.properties) == u"speed,tint" &&
               parsed.has_value(),
           QStringLiteral("S15.488: declaring a float mute and a volume of 0 to 100, a still reads %1 (%2) and a shader %3 (%4); "
                          "the manifest alone was %5")
               .arg(keysOf(still.properties), still.problem, keysOf(shader.properties), shader.problem,
                    parsed ? QStringLiteral("accepted") : QStringLiteral("refused: ") + parsed.error()));

    // GOAL: S15.489 -- a video whose asset FFmpeg cannot open keeps a declared `mute` as declared and is
    //       given no `volume` of its own; a declared volume of 0 to 100 there is still refused.
    // WHY-THIS-SHAPE: the asset is the same non-media file in both, so the probe answers Unknown for both
    //       (S15.472's non-media case); `audio` is read as well, so a pass for some other reason shows.
    // CONTROL: shared/wallpaper_manifest.cpp settleSound, control_batch 2026-11-10, each alone, reverted: the strip
    //       taken for any answer but Present -> "FAIL: S15.489: a video the probe cannot read, declaring mute, reads
    //       speed,tint ..."; the `== AudioStreams::Unknown` return deleted -> "... declaring mute, reads
    //       speed,mute,tint,volume ...".
    const Wallpaper unknown = at(QStringLiteral("unknown"));
    const Wallpaper unknownLoud = at(QStringLiteral("unknownloud"));
    const auto keptMute = std::ranges::find(unknown.properties, QStringLiteral("mute"), &WallpaperProperty::key);
    expect(unknown.usable() && unknown.audio == AudioStreams::Unknown && keysOf(unknown.properties) == u"speed,mute,tint" &&
               keptMute != unknown.properties.end() && keptMute->defaultValue == QVariant(true),
           QStringLiteral("S15.489: a video the probe cannot read, declaring mute, reads %1 (usable %2, audio %3)")
               .arg(keysOf(unknown.properties)).arg(unknown.usable()).arg(nameOf(unknown.audio)));
    expect(!unknownLoud.usable() &&
               unknownLoud.problem.endsWith(u"Property \"volume\" in wallpaper.json allows 0 to 100, and WallpaperX plays a video's volume from 0 to 1."),
           QStringLiteral("S15.489: a video the probe cannot read, declaring a volume of 0 to 100, was listed %1 \"%2\"")
               .arg(unknownLoud.usable() ? QStringLiteral("usable") : QStringLiteral("broken"), unknownLoud.problem));
}

// S15.490
void probeReuse(const QString& root) {
    const QString dir = root + QStringLiteral("/reuse");
    const QString assets = dir + QStringLiteral("/ocean/assets");
    const QString asset = assets + QStringLiteral("/video.mp4");
    if (!writeFolder(dir + QStringLiteral("/ocean"), planEntriesWith(QByteArray(kPlanManifest), soundVideo())).isEmpty()) {
        harnessFailure("S15.490: the library could not be written");
        return;
    }
    const QByteArray assetPath = QFile::encodeName(asset);
    struct stat original {};
    if (::stat(assetPath.constData(), &original) != 0) {
        harnessFailure("S15.490: the asset could not be read");
        return;
    }
    const auto audioIn = [](const std::expected<QList<Wallpaper>, QString>& scan) {
        return scan && scan->size() == 1 && scan->front().usable() ? nameOf(scan->front().audio) : QStringLiteral("(no usable row)");
    };

    // GOAL: S15.490 -- a scan opens a video folder's asset once, the probe reading the descriptor the
    //       folder read opened.
    // WHY-THIS-SHAPE: counted by the binary's own open/openat/openat2 replacements (FileOpens), on the
    //       assets folder alone, so the manifest and preview reads are not in the count.
    // CONTROL: app/library/wpx_package.cpp, readFolderAt's audioOf probing a second descriptor it opens by path
    //       (control_batch 2026-11-10, each alone, reverted) -> "FAIL: S15.490: the first scan read audio Present and
    //       opened the asset 2 time(s), not Present and once".
    std::expected<QList<Wallpaper>, QString> first;
    int opened = -1;
    {
        FileOpens opens(assets);
        if (!opens.ok()) {
            harnessFailure("S15.490: the open counter was already counting another folder");
            return;
        }
        static_cast<void>(opens.take());
        first = scanLibrary(dir);
        opened = opens.take();
    }
    expect(audioIn(first) == u"Present" && opened == 1,
           QStringLiteral("S15.490: the first scan read audio %1 and opened the asset %2 time(s), not Present and once").arg(audioIn(first)).arg(opened));
    if (audioIn(first) != u"Present") {
        return;
    }

    // Non-media bytes of the same size written in place, and the modification time put back: the asset's
    // stamp (device, inode, size, time) is as the first scan read it.
    const int fd = ::open(assetPath.constData(), O_WRONLY | O_CLOEXEC);
    const QByteArray junk(qsizetype(original.st_size), 'x');
    const timespec times[2] = {{0, UTIME_OMIT}, original.st_mtim};
    struct stat after {};
    const bool rewritten = fd >= 0 && ::write(fd, junk.constData(), size_t(junk.size())) == junk.size() && ::futimens(fd, times) == 0 &&
                           ::fstat(fd, &after) == 0;
    if (fd >= 0) {
        ::close(fd);
    }
    if (!rewritten || after.st_ino != original.st_ino || after.st_size != original.st_size || after.st_mtim.tv_sec != original.st_mtim.tv_sec ||
        after.st_mtim.tv_nsec != original.st_mtim.tv_nsec) {
        harnessFailure("S15.490: the asset could not be rewritten with its stamp kept");
        return;
    }

    // GOAL: S15.490 -- a rescan given an earlier scan reuses its probe answer for an asset whose stamp is
    //       unchanged, and probes again once the modification time moves.
    // WHY-THIS-SHAPE: the asset is no longer media, so a scan with no earlier one answers Unknown; Present
    //       can then only come from the earlier answer. The touched case is read against the same earlier
    //       scan, so only the stamp differs.
    // CONTROL: app/library/wpx_package.cpp readFolderAt's audioOf, control_batch 2026-11-10, each alone, reverted: the
    //       stamp comparison made `false` -> "FAIL: S15.490: with its stamp unchanged, a rescan given the first scan
    //       read Unknown ..."; made `true` -> "FAIL: S15.490: with the modification time moved, a rescan given the
    //       first scan read Present, not Unknown".
    const auto reused = scanLibrary(dir, *first);
    const auto fresh = scanLibrary(dir);
    expect(audioIn(reused) == u"Present" && audioIn(fresh) == u"Unknown",
           QStringLiteral("S15.490: with its stamp unchanged, a rescan given the first scan read %1 and one without it %2, not Present and Unknown")
               .arg(audioIn(reused), audioIn(fresh)));
    const timespec later[2] = {{0, UTIME_OMIT}, {original.st_mtim.tv_sec + 1, original.st_mtim.tv_nsec}};
    if (::utimensat(AT_FDCWD, assetPath.constData(), later, 0) != 0) {
        harnessFailure("S15.490: the asset's modification time could not be moved");
        return;
    }
    const auto touched = scanLibrary(dir, *first);
    expect(audioIn(touched) == u"Unknown",
           QStringLiteral("S15.490: with the modification time moved, a rescan given the first scan read %1, not Unknown").arg(audioIn(touched)));
}

QString typedMap(const QVariantMap& map) {
    QStringList parts;
    for (auto it = map.cbegin(); it != map.cend(); ++it) {
        parts.append(QStringLiteral("%1=%2(%3)").arg(it.key(), it.value().toString(), QLatin1StringView(it.value().typeName())));
    }
    return u'{' + parts.join(u", ") + u'}';
}

// S15.721-S15.724
void positionValues(const QString& root) {
    const auto wallpaperOf = [](const char* type, bool ownProperties) -> std::optional<Wallpaper> {
        auto parsed = parseManifest(edited([&](OrderedJson& j) {
            j["type"] = type;
            if (!ownProperties) {
                j.erase("properties");
            }
        }));
        if (!parsed) {
            return std::nullopt;
        }
        parsed->filePath = QStringLiteral("/nowhere/wallpaper");
        return *parsed;
    };
    const auto still = wallpaperOf("static", false);
    const auto video = wallpaperOf("video", true);
    const auto shader = wallpaperOf("shader", true);
    if (!still || !video || !shader || !still->usable() || !video->usable() || !shader->usable()) {
        harnessFailure("S15.721-S15.723: the still, video or shader manifest could not be read");
        return;
    }
    const auto daemonShows = [](const QString& mode, const char* type) {
        return daemonShowError({{"position", mode.toStdString()}}, type).empty();
    };

    // GOAL: S15.721 -- positionModes() lists all six modes for a still, in the daemon's order, and every
    //       mode but tile for a video or a shader: each listed exactly when the daemon's own positionError()
    //       (backend/daemon/wallpaper_properties.cpp, compiled in) would show that type in it.
    // WHY-THIS-SHAPE: the literal lists catch a mode left out on both sides; the daemon cross-check catches
    //       the app's type rule drifting from the daemon's, which a check against positionModeShowsVideo()
    //       alone could not, since the app calls that very function.
    // CONTROL: app/library/wpx_package.cpp positionModes() asking positionModeAllowed about a shader as a still
    //       (control_batch 2026-11-10, each alone, reverted) -> red, "S15.721: a shader offers tile, the daemon would
    //       refuse it".
    // COVERAGE-ASSERT: 18 mode-and-type comparisons with the daemon.
    const QStringList all{QStringLiteral("cover"), QStringLiteral("fit"), QStringLiteral("center"), QStringLiteral("tile"), QStringLiteral("stretch"),
                          QStringLiteral("free")};
    QStringList moving = all;
    moving.removeAll(QStringLiteral("tile"));
    expect(still->positionModes() == all && video->positionModes() == moving && shader->positionModes() == moving,
           QStringLiteral("S15.721: a still offers [%1], a video [%2], a shader [%3]")
               .arg(still->positionModes().join(u','), video->positionModes().join(u','), shader->positionModes().join(u',')));
    int compared = 0;
    for (const auto& [wallpaper, type] : {std::pair{&*still, "static"}, std::pair{&*video, "video"}, std::pair{&*shader, "shader"}}) {
        for (const QString& mode : all) {
            ++compared;
            expect(wallpaper->positionModes().contains(mode) == daemonShows(mode, type),
                   QStringLiteral("S15.721: a %1 %2 %3, the daemon would %4 it")
                       .arg(QLatin1StringView(type), wallpaper->positionModes().contains(mode) ? QStringLiteral("offers") : QStringLiteral("does not offer"), mode,
                            daemonShows(mode, type) ? QStringLiteral("show") : QStringLiteral("refuse")));
        }
    }
    expect(compared == 18, QStringLiteral("S15.721: %1 mode comparisons, not 18").arg(compared));

    // GOAL: S15.722 -- defaultValues() holds every declared property at its default, then position "cover"
    //       as a string and position.zoom 1, position.x 0 and position.y 0 as doubles, also for a wallpaper
    //       declaring nothing; a broken wallpaper has none.
    // WHY-THIS-SHAPE: compared as text naming each value's type, since QVariant's == takes the int 1 for
    //       the double 1.0, and an int would reach D-Bus as a type the daemon refuses.
    // CONTROL: app/library/wpx_package.cpp, control_batch 2026-11-10, each alone, reverted: defaultValues()'s zoom
    //       inserted as `int(standard.zoom)` -> red, "S15.722: a still's defaults read {..., position.zoom=1(int)}";
    //       its `if (!usable())` made `if (false)` -> red, "... a broken one's {mute=true(bool), ...".
    const QString positionDefaults = QStringLiteral("position=cover(QString), position.x=0(double), position.y=0(double), position.zoom=1(double)");
    Wallpaper broken = *video;
    broken.problem = QStringLiteral("broken");
    expect(typedMap(still->defaultValues()) == u'{' + positionDefaults + u'}' &&
               typedMap(video->defaultValues()) == QStringLiteral("{mute=true(bool), ") + positionDefaults + QStringLiteral(", speed=1(double), tint=#ffffff(QString)}") &&
               broken.defaultValues().isEmpty(),
           QStringLiteral("S15.722: a still's defaults read %1, a video's %2, a broken one's %3")
               .arg(typedMap(still->defaultValues()), typedMap(video->defaultValues()), typedMap(broken.defaultValues())));

    // GOAL: S15.723 -- accept() keeps a position mode only as a string positionModes() lists, and a zoom or
    //       offset only as a finite number within the shared bounds (zoom 0.1 to 10, offsets -10 to 10),
    //       ends included, stored as a double even when handed an integer; it refuses NaN, infinity, text
    //       or a bool for a number, any other "position.*" key, and every key on a broken wallpaper.
    //       Every value it keeps is one the daemon would show that wallpaper with.
    // WHY-THIS-SHAPE: each bound is probed on both sides; the integer rows are the case QML produces, and
    //       their stored type is asserted, not only their value. The daemon cross-check runs on what was
    //       kept; the refused rows are judged against the literal answer, since an int or a bool is not a
    //       value the daemon could be sent and position.foo is refused by the app alone, by decision.
    // CONTROL: control_batch 2026-11-10, each alone, reverted: app/library/wpx_package.cpp Wallpaper::accept()
    //       returning the given QVariant -> red, "a video given position.zoom = 2(int) kept 2(int), not 2(double)";
    //       its `!usable()` refusal made `false` -> red, "position.zoom = 1(double) kept 1(double), not refused";
    //       shared/wallpaper_manifest.cpp acceptValue's positionModeAllowed test dropped -> red, "position =
    //       tile(QString) kept tile(QString), not refused"; an unknown mode name taken as cover -> red, "S15.723: a
    //       video given position = centre(QString) kept centre(QString), not refused"; its isPositionKey made a `starts_with("position")` test ->
    //       red, "position.foo = 1(double) kept 1(double)". positionOffsetAllowed (unchanged) made `!(fabs > max)` ->
    //       red, "position.y = nan(double) kept nan(double)" (control_batch 2026-10-18).
    // COVERAGE-ASSERT: the row count, and the kept rows cross-checked with the daemon.
    struct Row {
        const Wallpaper* wallpaper;
        const char* type;
        const char* key;
        QVariant value;
        QVariant kept; // invalid: refused
    };
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const Row rows[] = {
        {&*still, "static", "position", QStringLiteral("tile"), QStringLiteral("tile")},
        {&*video, "video", "position", QStringLiteral("tile"), {}},
        {&*shader, "shader", "position", QStringLiteral("tile"), {}},
        {&*video, "video", "position", QStringLiteral("center"), QStringLiteral("center")},
        {&*video, "video", "position", QStringLiteral("free"), QStringLiteral("free")},
        {&*video, "video", "position", QStringLiteral("centre"), {}},
        {&*video, "video", "position", QStringLiteral("Cover"), {}},
        {&*video, "video", "position", 1, {}},
        {&*video, "video", "position.zoom", 2, 2.0},
        {&*video, "video", "position.zoom", qlonglong(3), 3.0},
        {&*video, "video", "position.zoom", 0.1, 0.1},
        {&*video, "video", "position.zoom", 10.0, 10.0},
        {&*video, "video", "position.zoom", 0.0999, {}},
        {&*video, "video", "position.zoom", 10.0001, {}},
        {&*video, "video", "position.zoom", nan, {}},
        {&*video, "video", "position.zoom", QStringLiteral("2"), {}},
        {&*video, "video", "position.x", -3, -3.0},
        {&*video, "video", "position.x", 10.0, 10.0},
        {&*video, "video", "position.x", -10.0, -10.0},
        {&*video, "video", "position.x", 10.5, {}},
        {&*video, "video", "position.x", true, {}},
        {&*video, "video", "position.y", nan, {}},
        {&*video, "video", "position.y", inf, {}},
        {&*video, "video", "position.y", -inf, {}},
        {&*video, "video", "position.y", 0.25, 0.25},
        {&*video, "video", "position.foo", 1.0, {}},
        {&*video, "video", "position.", 1.0, {}},
        {&broken, "video", "position", QStringLiteral("cover"), {}},
        {&broken, "video", "position.zoom", 1.0, {}},
    };
    int checked = 0;
    int crossChecked = 0;
    for (const Row& row : rows) {
        ++checked;
        const auto got = row.wallpaper->accept(QString::fromLatin1(row.key), row.value);
        const QString gotText = got ? QStringLiteral("%1(%2)").arg(got->toString(), QLatin1StringView(got->typeName())) : QStringLiteral("refused");
        const QString wantText = row.kept.isValid() ? QStringLiteral("%1(%2)").arg(row.kept.toString(), QLatin1StringView(row.kept.typeName())) : QStringLiteral("refused");
        expect(gotText == wantText, QStringLiteral("S15.723: a %1 given %2 = %3(%4) kept %5, not %6")
                                        .arg(QLatin1StringView(row.type), QLatin1StringView(row.key), row.value.toString(), QLatin1StringView(row.value.typeName()),
                                             gotText, wantText));
        if (got) {
            ++crossChecked;
            const DaemonValue sent = got->typeId() == QMetaType::Double ? DaemonValue(got->toDouble()) : DaemonValue(got->toString().toStdString());
            const std::string daemon = daemonShowError({{row.key, sent}}, row.type);
            expect(daemon.empty(), QStringLiteral("S15.723: a %1 keeps %2 = %3, which the daemon refuses: %4")
                                       .arg(QLatin1StringView(row.type), QLatin1StringView(row.key), gotText, QString::fromStdString(daemon)));
        }
    }
    expect(checked == 29 && crossChecked == 11, QStringLiteral("S15.723: %1 rows checked, %2 kept and cross-checked; expected 29 and 11").arg(checked).arg(crossChecked));

    // GOAL: S15.724 -- a wallpaper.json declaring "position" or any "position.<name>" is refused with the
    //       reserved-key sentence, also when read from a folder; keys that only start alike ("positions",
    //       "Position", "my.position") are usable.
    // WHY-THIS-SHAPE: the near-miss keys are what a prefix test without the dot, or a case-blind one,
    //       would refuse; "position.foo" is a key the daemon itself would take, so only this rule refuses it.
    // CONTROL: shared/wallpaper_manifest.cpp parseProperty's reserved test, control_batch 2026-11-10, each alone,
    //       reverted: made `key.starts_with(kPositionKey)` -> red, "S15.724: declaring "positions" was refused: ...";
    //       made `key == kPositionKey` -> red, "declaring "position.zoom" was accepted".
    // COVERAGE-ASSERT: the row count.
    const OrderedJson aFloat = OrderedJson::parse(R"({"type": "float", "default": 1, "min": 0.1, "max": 2})");
    const char* reservedKeys[] = {"position", "position.zoom", "position.x", "position.y", "position.foo", "position."};
    const char* freeKeys[] = {"positions", "Position", "my.position", "positionx", "Paused", "pausedx"};
    int keysChecked = 0;
    for (const char* key : reservedKeys) {
        ++keysChecked;
        const auto parsed = parseManifest(edited([&](OrderedJson& j) { j["properties"][key] = aFloat; }));
        const QString want = QStringLiteral("Property \"%1\" in wallpaper.json is reserved: WallpaperX sets a wallpaper's position itself.").arg(QLatin1StringView(key));
        expect(!parsed && parsed.error() == want,
               QStringLiteral("S15.724: declaring \"%1\" was %2").arg(QLatin1StringView(key), parsed ? QStringLiteral("accepted") : QStringLiteral("refused with: ") + parsed.error()));
    }
    for (const char* key : freeKeys) {
        ++keysChecked;
        const auto parsed = parseManifest(edited([&](OrderedJson& j) { j["properties"][key] = aFloat; }));
        expect(parsed.has_value(), QStringLiteral("S15.724: declaring \"%1\" was refused: %2").arg(QLatin1StringView(key), parsed ? QString() : parsed.error()));
    }
    // GOAL: S15.998 -- a wallpaper.json declaring "paused" is refused with the paused reserved-key sentence;
    //       "Paused" and "pausedx" (above) are usable. False if a package could declare the key the app sets itself.
    // CONTROL: shared/wallpaper_manifest.cpp, parseProperty's kPausedKey refusal made `if (false)` (control_batch
    //       2026-11-10, each alone, reverted) -> red, "S15.998: declaring "paused" was accepted".
    {
        const auto parsed = parseManifest(edited([&](OrderedJson& j) {
            j["properties"]["paused"] = OrderedJson::parse(R"({"type": "bool", "default": false})");
        }));
        const QString want = QStringLiteral("Property \"paused\" in wallpaper.json is reserved: WallpaperX pauses a wallpaper itself.");
        expect(!parsed && parsed.error() == want,
               QStringLiteral("S15.998: declaring \"paused\" was %1").arg(parsed ? QStringLiteral("accepted") : QStringLiteral("refused with: ") + parsed.error()));
    }
    expect(keysChecked == 12, QStringLiteral("S15.724: %1 keys checked, not 12").arg(keysChecked));
    OrderedJson reservedJson = planManifest();
    reservedJson["properties"]["position.zoom"] = aFloat;
    const QString folder = root + QStringLiteral("/reserved");
    if (!writeFolder(folder, planEntries(jsonBytes(reservedJson))).isEmpty()) {
        harnessFailure("S15.724: the reserved-key folder could not be written");
        return;
    }
    const Wallpaper read = readWallpaperFolder(folder);
    expect(!read.usable() && read.problem.endsWith(QStringLiteral("Property \"position.zoom\" in wallpaper.json is reserved: WallpaperX sets a wallpaper's position itself.")),
           QStringLiteral("S15.724: a folder declaring position.zoom is listed %1: \"%2\"").arg(read.usable() ? QStringLiteral("usable") : QStringLiteral("broken"), read.problem));
}

} // namespace

// S17.19
void readToEndUnbounded(const QString& root) {
    // GOAL: S17.19 -- readToEnd with no limit (SIZE_MAX) reads the whole of a small file, and the whole
    //       of a pipe, whose size fstat reports as 0.
    // WHY-THIS-SHAPE: the pipe is the case that reaches the buffer's growth step, where "limit + 1"
    //       would wrap to 0; a regular file of known size is read without ever growing the buffer.
    // CONTROL: shared/wallpaper_manifest.cpp readToEnd(), the `maxBytes = std::min(...)` clamp deleted
    //       (control_batch 2026-11-10, reverted) -> red, "S17.19: readToEnd(pipe, SIZE_MAX) gave error 14"
    //       (EFAULT: the wrapped limit shrank the buffer to nothing and read() was handed a huge count).
    const QByteArray text("eleven char");
    const QString path = root + QStringLiteral("/small.txt");
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(text) != text.size()) {
        harnessFailure("S17.19: the small file could not be written");
        return;
    }
    file.close();
    const wallpaperx::UniqueFd fd(::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC));
    int pipeFds[2];
    if (!fd || ::pipe2(pipeFds, O_CLOEXEC) != 0) {
        harnessFailure("S17.19: the small file or the pipe could not be opened");
        return;
    }
    const wallpaperx::UniqueFd readEnd(pipeFds[0]);
    const bool written = ::write(pipeFds[1], text.constData(), text.size()) == text.size();
    ::close(pipeFds[1]);
    if (!written) {
        harnessFailure("S17.19: the pipe could not be filled");
        return;
    }
    const auto quoted = [](const std::expected<std::string, int>& got) {
        return got ? QStringLiteral("\"%1\"").arg(QString::fromStdString(*got))
                   : QStringLiteral("error %1").arg(got.error());
    };
    const auto fromFile = wallpaperx::manifest::readToEnd(fd.get(), SIZE_MAX);
    expect(fromFile && *fromFile == text.toStdString(),
           QStringLiteral("S17.19: readToEnd(small file, SIZE_MAX) gave %1").arg(quoted(fromFile)));
    const auto fromPipe = wallpaperx::manifest::readToEnd(readEnd.get(), SIZE_MAX);
    expect(fromPipe && *fromPipe == text.toStdString(),
           QStringLiteral("S17.19: readToEnd(pipe, SIZE_MAX) gave %1").arg(quoted(fromPipe)));
}

int main(int argc, char* argv[]) {
    wallpaperx::testing::g_testName = "wpx_package";
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        notVerified("S15.31-S15.35, S15.45, S15.47, S15.48, S15.50, S15.51, S15.53, S15.55, S15.67, S15.68", "no temporary folder could be made");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    isolateXdg(scratch.path());
    QCoreApplication app(argc, argv);

    const QString root = scratch.path();
    runPhase("manifestOrderAndFields", manifestOrderAndFields);
    runPhase("malformedManifests", malformedManifests);
    runPhase("unquotableValues", unquotableValues);
    runPhase("deepBeforeSiblings", deepBeforeSiblings);
    runPhase("manifestDepthLimit", manifestDepthLimit);
    runPhase("daemonPropertyRules", daemonPropertyRules);
    runPhase("speedChoices", speedChoices);
    runPhase("acceptValues", acceptValues);
    runPhase("badArchives", [&] { badArchives(root); });
    runPhase("scanFolder", [&] { scanFolder(root); });
    runPhase("folderNamesThatAreNotUtf8", [&] { folderNamesThatAreNotUtf8(root); });
    runPhase("sharedValidator", [&] { sharedValidator(root); });
    runPhase("containment", [&] { containment(root); });
    runPhase("turnedPreview", [&] { turnedPreview(root); });
    runPhase("previewAddresses", [&] { previewAddresses(root); });
    runPhase("defaultDirectory", [&] { defaultDirectory(root); });
    runPhase("leaseDoesNotBlock", [&] { leaseDoesNotBlock(root); });
    runPhase("audioProbe", [&] { audioProbe(root); });
    runPhase("soundProperties", [&] { soundProperties(root); });
    runPhase("soundPropertyRules", [&] { soundPropertyRules(root); });
    runPhase("probeReuse", [&] { probeReuse(root); });
    runPhase("positionValues", [&] { positionValues(root); });
    runPhase("readToEndUnbounded", [&] { readToEndUnbounded(root); });
    return verdict();
}
