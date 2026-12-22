// SPDX-License-Identifier: GPL-3.0-or-later

// app/state_file.cpp: the files the app keeps what the user left in. No bus. Goal S15.1346 in GOALS.md; what the settings
// remembered for each screen do with one is apply_test.cpp's S15.1199.

#include "state_file.h"
#include "wpx_fixtures.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QTemporaryDir>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::notVerified;

namespace {

void setAside(const QString& root) {
    const QString file = root + QStringLiteral("/state/library.json");
    const QString aside = file + QStringLiteral(".unreadable");
    const auto names = [&] { return QDir(root + QStringLiteral("/state")).entryList(QDir::Files | QDir::Hidden, QDir::Name).join(u", "); };
    const QJsonObject kept{{QStringLiteral("favourites"), QJsonArray{QStringLiteral("a"), QStringLiteral("b")}}};

    QStringList warned;
    QJsonObject none;
    {
        const WarningLog log;
        none = readStateFile(file);
        warned = log.lines();
    }
    writeStateFile(file, kept);
    // GOAL: S15.1346 -- what is written is read back; no file yet is nothing kept, said without a warning.
    // CONTROL: test6c-kit, control_batch.sh 2026-12-22, reverted: app/state_file.cpp's `if (in.exists())` made `if (true)` -> red here.
    expect(none.isEmpty() && warned.isEmpty() && readStateFile(file) == kept && names() == u"library.json",
           QStringLiteral("S15.1346: with no file it warned [%1]; written and read again the folder holds [%2]").arg(warned.join(u" | "), names()));

    const std::pair<QByteArray, QString> damaged[] = {{"{\"favourites\": [\"a\"", aside}, {"[1, 2]", aside + QStringLiteral("-2")},
                                                      {QByteArray("\0\0\0\0", 4), aside + QStringLiteral("-3")}};
    for (const auto& [bytes, place] : damaged) {
        if (!writeBytes(file, bytes)) {
            fault("S15.1346", QStringLiteral("the damaged file could not be written"));
            return;
        }
        QJsonObject read;
        {
            const WarningLog log;
            read = readStateFile(file);
            warned = log.lines();
        }
        writeStateFile(file, kept);
        // GOAL: S15.1346 -- a file that is damaged is not lost: it is moved aside byte for byte, under a name nothing had, one
        //       warning names both, and the app starts without it and can keep new things.
        // WHY-THIS-SHAPE: the new file is written before the one set aside is read, since writing over it is how it was lost.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, app/state_file.cpp, each reverted: setAside()'s rename deleted -> red,
        //       "S15.1346: a damaged file"; its loop over taken names deleted -> red on the second; `!doc.isObject()` made
        //       `doc.isNull()` -> red on the array.
        expect(read.isEmpty() && readBytes(place) == bytes && warned.size() == 1 && warned[0].contains(file + u' ') && warned[0].contains(place)
                   && readStateFile(file) == kept,
               QStringLiteral("S15.1346: a damaged file (%1) gave %2 keys, the folder holds [%3], and it warned [%4]")
                   .arg(QString::fromLatin1(bytes.toHex())).arg(read.size()).arg(names(), warned.join(u" | ")));
    }
}

} // namespace

int main(int argc, char* argv[]) {
    wallpaperx::testing::g_testName = "state_file";
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        notVerified("S15.1346", "no temporary folder could be made");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    isolateXdg(scratch.path());
    QCoreApplication app(argc, argv);
    runPhase("setAside", [&] { setAside(scratch.path()); });
    return verdict();
}
