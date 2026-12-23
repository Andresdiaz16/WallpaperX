// SPDX-License-Identifier: GPL-3.0-or-later

// S11.1, S11.2 and S11.4: the pane Plasma shows under Wallpaper settings for a WallpaperX
// screen. Driven through the real config.qml, loaded headless the same way tst_wallpaper_states
// loads main.qml -- not a copy of its contents, which would drift from the file that ships.
//
// What this file does NOT cover, so nobody reads it as covering more than it does: S11.3 (no
// control writes wallpaper state) and S11.5 (no KConfigXT schema) are claims about the package
// as shipped, not about a loaded instance, and are graded in kpackage_metadata_test.cpp. The desktop's own dialog,
// the picture taken of the desktop, what is drawn and a hostile server are in config_pane_desktop_test.cpp.

import QtQuick
import QtTest
import org.kde.kirigami as Kirigami

TestCase {
    id: suite

    name: "WallpaperXConfigPane"

    // Shown, and only then run: what a case reads of an item's `visible`, clicks and draws is of a real window.
    visible: true
    when: windowShown
    width: 600
    height: 400

    // Through a Loader for the reason the states harness uses one: the pane imports Kirigami and
    // Plasma5Support, and a failed import inside a Component surfaces as a Loader status rather
    // than as a thrown QML error nothing here would catch.
    Component {
        id: pane
        Loader {
            width: 600
            height: 400
            source: "../../kde/kpackage/contents/ui/config.qml"
        }
    }

    function loadPane() {
        const host = createTemporaryObject(pane, suite);
        verify(host !== null, "the pane component was created: " + pane.errorString());
        compare(host.status, Loader.Ready,
                "config.qml loaded (Loader status " + host.status + ")");
        const item = host.item;
        verify(item !== null, "config.qml produced an item");
        return item;
    }

    // At any depth: the page lays its parts out in columns.
    function heading(item) {
        for (let i = 0; i < item.children.length; ++i) {
            const child = item.children[i];
            const found = child.objectName === "wallpaperxConfigHeading" ? child : heading(child);
            if (found !== null) {
                return found;
            }
        }
        return null;
    }

    // GOAL: S11.1 -- the pane says where wallpapers are configured. False if it is empty: a user
    //       who opens Plasma's wallpaper settings and finds a blank pane has been told the
    //       plugin is broken, when the emptiness is deliberate.
    // WHY-THIS-SHAPE: the heading is found by objectName rather than by index into children,
    //       so adding a row above it is not a failure; and the text is asserted to name the app
    //       rather than merely to be non-empty, because a pane that said "..." would pass the
    //       weaker form while telling the user nothing.
    // CONTROL: the heading's text for no one screen made "..." in backend/kde/kpackage/contents/ui/config.qml ->
    //       "the heading names the app" red. control_batch.sh 2026-12-23, reverted.
    function test_the_pane_says_where_wallpapers_are_configured() {
        const item = loadPane();
        const title = heading(item);
        verify(title !== null, "the pane has a heading to read");
        verify(title.text.indexOf("WallpaperX") !== -1,
               "the heading names the app: [" + title.text + "]");
    }

    // GOAL: S11.1's other half -- the heading is in TRANSLATED text, not a hardcoded string.
    //       False if the string is written into the file bare: the pane then renders English on
    //       every desktop, and the check above cannot tell, because it reads identical
    //       characters either way.
    // WHY-THIS-SHAPE: nothing about the rendered text distinguishes the two -- qsTr() with no
    //       translation loaded returns its own source string. The obvious alternative, grepping
    //       config.qml for "qsTr", asserts the spelling of the fix and passes for a qsTr sitting
    //       on some other string entirely. So a translator is installed for the length of three
    //       statements and the binding is asked to re-evaluate: only a qsTr binding moves.
    //       No assertion runs between installing and removing it, deliberately -- a failure
    //       there would leave every later case in this process reading rewritten strings.
    // CONTROL: `qsTr(...)` of the heading in config.qml, of the text for no one screen, replaced by the bare string ->
    //       "the heading is translated text, not a string written into the file: it did not change when a
    //       translation was loaded". Re-observed 2026-12-23, reverted.
    function test_the_heading_is_translated_text() {
        const item = loadPane();
        const title = heading(item);
        verify(title !== null, "the pane has a heading to read");

        const before = title.text;
        verify(translationProbe.translateEverything(),
               "the harness could install a translation at all");
        const translated = title.text;
        translationProbe.stopTranslating();
        const restored = title.text;

        verify(translated !== before,
               "the heading is translated text, not a string written into the file: it did not "
               + "change when a translation was loaded [" + before + "]");
        compare(restored, before,
                "the harness put the untranslated text back for the cases that follow");
    }

    // GOAL: S11.2 -- that text is legible against the settings background, because its colour
    //       comes from the theme rather than being written into the file. False if a colour is
    //       hardcoded: the pane shipped with color: "#ffffff", which is white on the light
    //       Breeze dialog -- a message nobody can read, which is the same defect as no message.
    // WHY-THIS-SHAPE: compared against Kirigami.Theme.textColor rather than asserted to be
    //       "not white". A not-white check passes for any other hardcoded colour, including one
    //       that happens to match this theme and no other; equality with the theme's own value
    //       is the property that actually holds across themes.
    // CONTROL: the heading's colour made "#ffffff" in config.qml whatever is behind it -- the exact defect the pane shipped
    //       with -> "the heading's colour is the theme's text colour, not one written into the file". Re-observed
    //       2026-12-23, reverted. Over a picture it is white: config_pane_desktop_test.cpp, phase preview.
    function test_the_heading_takes_its_colour_from_the_theme() {
        const item = loadPane();
        const title = heading(item);
        verify(title !== null, "the pane has a heading to read");
        compare(title.color.toString(), Kirigami.Theme.textColor.toString(),
                "the heading's colour is the theme's text colour, not one written into the file");
    }

    // GOAL: S11.4 -- a launch that fails says so. False if it is silent: a button that appears
    //       to do nothing leaves the user believing the app is missing, which is the one thing
    //       this pane exists to rule out.
    // WHY-THIS-SHAPE: the mapping is driven as a function rather than by running a process,
    //       because the process is the part this harness cannot stage. The failing codes are
    //       asserted to differ from EACH OTHER, not just to be non-empty: 127 is the shell's
    //       "not found" for kstart itself, so reporting it as "the app is not installed" sends
    //       the user to reinstall the wrong thing.
    // WHY-124-IS-HERE: measured against the real command, not assumed. `kstart --application`
    //       on an id it cannot resolve waits for a window that never appears -- still running
    //       at 60 s -- so the launch is wrapped in timeout(1), and 124 is that wrapper reporting
    //       it ended a command that had not finished. Unbounded, the likeliest failure of all
    //       would produce no exit code at all and the pane would stay silent forever.
    // CONTROL: `if (code === 127)` changed to `if (false)` in config.qml's
    //       launchFailureMessage() -> "a missing launcher and a failed start are told apart" red.
    //       Re-observed 2026-12-22, reverted.
    // CONTROL: `if (code === 124)` changed to `if (false)` -> "FAIL: 'an app that never appeared
    //       and a failed start are told apart: [The WallpaperX app could not be started.] vs
    //       [the same again]' returned FALSE", one red in the run, no skips. Re-observed
    //       2026-12-22, reverted.
    function test_a_failed_launch_is_reported() {
        const item = loadPane();

        const missingLauncher = item.launchFailureMessage(127);
        const neverAppeared = item.launchFailureMessage(124);
        const failedStart = item.launchFailureMessage(1);
        verify(missingLauncher.length > 0, "a missing launcher is reported");
        verify(neverAppeared.length > 0, "a launch that never produced a window is reported");
        verify(failedStart.length > 0, "a failed start is reported");

        // Pairwise, so a build that collapsed any two of them is red rather than only a build
        // that collapsed all three.
        verify(missingLauncher !== neverAppeared,
               "a missing launcher and an app that never appeared are told apart: ["
               + missingLauncher + "] vs [" + neverAppeared + "]");
        verify(missingLauncher !== failedStart,
               "a missing launcher and a failed start are told apart: ["
               + missingLauncher + "] vs [" + failedStart + "]");
        verify(neverAppeared !== failedStart,
               "an app that never appeared and a failed start are told apart: ["
               + neverAppeared + "] vs [" + failedStart + "]");

        // COVERAGE-ASSERT: the timeout the launch is wrapped in is real and non-zero. It says
        // nothing about the command using it -- that is the check below, which reads the command
        // the pane actually composes.
        verify(item.launchTimeoutSeconds > 0,
               "the launch is bounded, so 124 is a code this pane can actually see");
    }

    // The pane's launcher, found by the pair of members only it has. Non-visual, so it lives in
    // data[] rather than children[], and it is found by identity rather than by index because
    // the index depends on declaration order in a production file.
    function launcherOf(item) {
        for (let i = 0; i < item.data.length; ++i) {
            const child = item.data[i];
            if (child.connectedSources !== undefined && typeof child.launch === "function") {
                return child;
            }
        }
        return null;
    }

    // GOAL: S11.4 -- the command the pane runs is actually bounded, so the failure it reports as
    //       124 is one it can reach. False if the bound is dropped from the command: kstart on an
    //       id it cannot resolve waits forever -- measured, still running at 60 s -- so the most
    //       likely failure of all produces no exit code, the pane stays silent, and the button
    //       appears to do nothing. Which is the whole defect S11.4 names.
    // WHY-THIS-SHAPE: the composed command is read, not the property it is built from. The
    //       simpler form next door -- assert launchTimeoutSeconds > 0 -- passes for a build that
    //       keeps the property and stops using it, which is exactly the unbounded launch. The
    //       DataSource is pointed at an engine that does not exist first, so the command is
    //       composed and recorded WITHOUT being run: launching for real would either start the
    //       app on the developer's desktop or block this case for the full timeout.
    // CONTROL: the "timeout N" prefix removed from connectSource() in config.qml -> "the command the
    //       pane runs is bounded by a timeout" red. Re-observed 2026-12-22, reverted.
    // COVERAGE-ASSERT: exactly one command is asserted to have been requested, so a launcher
    //       that was neutered into connecting nothing fails here rather than reading an empty
    //       list and finding nothing wrong with it.
    function test_the_launch_command_is_bounded() {
        const item = loadPane();
        const launcher = launcherOf(item);
        verify(launcher !== null, "the pane has a launcher whose command can be read");

        launcher.engine = "wallpaperx-no-such-engine";
        launcher.launch();

        compare(launcher.connectedSources.length, 1,
                "the pane asked to run exactly one command");
        const command = launcher.connectedSources[0];
        verify(command.indexOf("timeout " + item.launchTimeoutSeconds + " ") === 0,
               "the command the pane runs is bounded by a timeout: [" + command + "]");
        verify(command.indexOf("kstart") !== -1,
               "the command launches through the desktop launcher: [" + command + "]");
    }

    // ---------------------------------------------------------------------------------- //
    // What the page says of its screen. The service is played by standInWatch, which takes the place of the
    // change watch: its module cannot load on this harness. The retry timer is fired by hand once its own
    // interval has been read, so no case waits it out.
    // ---------------------------------------------------------------------------------- //

    // A whole preview of one colour, as the service sends it: 512 x 512 pixels, blue, green, red, in base64.
    readonly property string bluePixels: "/wAA".repeat(512 * 512)
    readonly property string greenPixels: "AP8A".repeat(512 * 512)
    // And the blur of one, 48 x 48.
    readonly property string blurPixels: "/wAA".repeat(48 * 48)

    Component {
        id: namedScreen
        QtObject {
            property string name
        }
    }

    Component {
        id: settingsDialog
        QtObject {
            property bool allScreens: false
            property var screens: [1, 2]
        }
    }

    Component {
        id: standInRead
        QtObject {
            property string output
            property string held
            property string outcome
            property int status
            property string responseText
            property bool cancelled: false
            signal finished()
            function cancel() { cancelled = true; }
        }
    }

    Component {
        id: standInWatch
        Item {
            id: played
            property bool absent: false
            property var reads: []
            signal configChanged()
            function daemonAbsent() { return absent; }
            function fetchPicture(output, held) {
                const read = standInRead.createObject(played, { output: output, held: held });
                reads.push(read);
                return read;
            }
        }
    }

    // The library of a WallpaperX from before the page, still loaded by a Plasma that was not restarted.
    Component {
        id: olderWatch
        Item {
            signal configChanged()
            function daemonAbsent() { return false; }
        }
    }

    // The plugin's own read, against whatever answers on the service's port.
    Component {
        id: realWatch
        Item {
            signal configChanged()
            readonly property QtObject real: readProbe.watchFor(this)
            function daemonAbsent() { return false; }
            function fetchPicture(output, held) { return real.fetchPicture(output, held); }
        }
    }

    function dataWith(item, member) {
        for (let i = 0; i < item.data.length; ++i) {
            if (item.data[i][member] !== undefined)
                return item.data[i];
        }
        return null;
    }

    function screenCalled(name) { return createTemporaryObject(namedScreen, suite, { name: name }); }

    // The page as System Settings opens it on the screen `name`; "" for the lock screen's settings, which give none.
    // `watchComponent` plays the change watch: standInWatch unless given, null to leave the one that cannot load.
    function pageFor(name, watchComponent) {
        const item = loadPane();
        const watch = dataWith(item, "sourceComponent");
        verify(watch !== null, "the page has a change watch");
        compare(watch.status, Loader.Error, "the real change watch cannot load on this harness");
        if (name !== "")
            item.screen = screenCalled(name);
        if (watchComponent !== null)
            watch.sourceComponent = watchComponent === undefined ? standInWatch : watchComponent;
        return item;
    }

    function readsOf(item) { return item.watchItem.reads; }
    function lastRead(item) { return readsOf(item)[readsOf(item).length - 1]; }

    function finish(read, outcome, status, body) {
        read.outcome = outcome;
        read.status = status;
        read.responseText = body;
        read.finished();
    }

    function answer(item, told) { finish(lastRead(item), "answered", 200, JSON.stringify(told)); }

    // `width` by `height` of the square is the preview; all of it unless given.
    function called(title, picture, preview, width, height) {
        const none = typeof picture !== "string" || picture === "";
        return { set: true, title: title, picture: picture, picture_width: none ? 0 : width ?? 512, picture_height: none ? 0 : height ?? 512,
                 backdrop: none ? "" : suite.blurPixels, picture_of: preview === undefined ? "preview 1" : preview,
                 wallpaper: 1, drawn_from: 1, failed: false };
    }

    // What the page says of the screen whose model is not known, as none is on this platform.
    function lineFor(name) { return "WallpaperX's wallpaper for " + name; }

    // The last of the page's timers. passWait() goes red on any other: that one asks for nothing.
    function retryOf(item) { return Array.from(item.data).filter(function (i) { return i.triggeredOnStart !== undefined; }).pop(); }

    // Asks again as the retry timer does once `ms` have passed, which has to be the wait it is on.
    function passWait(item, ms) {
        const timer = retryOf(item);
        verify(timer.running, "the page will ask again");
        compare(timer.interval, ms, "the wait before asking again");
        const before = readsOf(item).length;
        timer.stop();
        timer.triggered();
        compare(readsOf(item).length, before + 1, "the page asked again");
    }

    function everyItemIn(item) {
        let all = [item];
        for (let i = 0; i < item.children.length; ++i)
            all = all.concat(everyItemIn(item.children[i]));
        return all;
    }

    // The page's own lines about the screen: the message, what it shows, and which screen it is.
    function linesOf(item) {
        return ["wallpaperxProblem", "wallpaperxConfigHeading", "wallpaperxOnScreen"].map(function (name) {
            return everyItemIn(item).find(function (i) { return i.objectName === name; });
        });
    }

    // Those a user can see, without the heading that says no more than where wallpapers are chosen.
    function saysOf(item) {
        return linesOf(item).filter(function (i) { return i.visible && i.text !== "" && i.text.indexOf("is chosen in WallpaperX") === -1; })
                            .map(function (i) { return i.text; });
    }

    function partOf(item, name) { return everyItemIn(item).find(function (i) { return i.objectName === name; }); }
    function buttonOf(item) { return partOf(item, "wallpaperxOpenApp"); }

    // What a click on the page's button would run; nothing runs, for the reason the launch command check gives.
    function commandOf(item) {
        const launcher = launcherOf(item);
        launcher.engine = "wallpaperx-no-such-engine";
        mouseClick(buttonOf(item));
        compare(launcher.connectedSources.length, 1, "the button asked to run exactly one command");
        return launcher.connectedSources[0];
    }

    // GOAL: S15.1430 -- in System Settings the page asks about the chosen screen, and shows that screen's title and
    //       preview. False if it asks about another, or shows no preview, or another one.
    // WHY-THIS-SHAPE: the picture is graded by its address here: this engine refuses to load any, as the lock screen's does.
    //       That it is drawn is graded in config_pane_desktop_test.cpp.
    // CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: fetchPicture() asked about "DP-9" -> "about the chosen
    //       screen"; the heading's `root.title` made "" -> "the title of the screen's wallpaper"; previewSource
    //       always "" -> "and its preview".
    function test_the_chosen_screens_title_and_picture_are_shown() {
        const item = pageFor("DP-1");
        compare(readsOf(item).length, 1, "the page asked once");
        compare(lastRead(item).output, "DP-1", "about the chosen screen");
        compare(saysOf(item), [], "nothing is said before the answer");

        answer(item, called("Rainy Street", suite.bluePixels));
        compare(saysOf(item), ["Rainy Street", suite.lineFor("DP-1")], "the title of the screen's wallpaper");
        verify(item.previewSource.toString().endsWith(suite.bluePixels), "and its preview");
        compare(buttonOf(item).text, "Change it in WallpaperX", "and the button is of it");
    }

    // GOAL: S15.1431 -- after a switch to another screen the page shows that one's, and nothing of the earlier screen:
    //       not what was shown, and not an answer that comes late. False if either stays or appears.
    // CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: `root.answer = null;` deleted from onConnectorChanged ->
    //       "what was shown of the first screen is gone at once"; the `root.pending !== request` return deleted ->
    //       "the first screen's late answer is not shown".
    function test_a_switch_shows_nothing_of_the_earlier_screen() {
        const item = pageFor("DP-1");
        answer(item, called("Rainy Street", suite.bluePixels));
        item.watchItem.configChanged();
        const late = lastRead(item);
        compare(readsOf(item).length, 2, "a second question about the first screen is under way");

        item.screen = screenCalled("DP-2");
        compare(saysOf(item), [], "what was shown of the first screen is gone at once");
        verify(late.cancelled, "its question is given up");
        compare(lastRead(item).output, "DP-2", "the second screen is asked about at once");
        finish(late, "answered", 200, JSON.stringify(called("Late Street", suite.bluePixels)));
        compare(saysOf(item), [], "the first screen's late answer is not shown");
        answer(item, called("Calm Lake", suite.greenPixels));
        compare(saysOf(item), ["Calm Lake", suite.lineFor("DP-2")], "the second screen's is");
        compare(readsOf(item).length, 3, "and no more was asked");
    }

    // GOAL: S15.1432 -- for all screens together, and in the lock screen's settings, the page asks about no screen, names no
    //       wallpaper, and its button opens the app without one. False if it says what one screen shows.
    // CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: everyScreen made false -> "no screen is asked about";
    //       connector "DP-1" where neither a screen nor a desktop is known -> the lock screen row red; the button's
    //       last text made "Change it in WallpaperX" -> "the button names no screen".
    function test_no_one_screen_names_no_wallpaper_data() {
        return [{ tag: "all screens", screen: "DP-1", all: true }, { tag: "lock screen", screen: "", all: false }];
    }
    function test_no_one_screen_names_no_wallpaper(row) {
        const item = pageFor(row.screen);
        if (row.all) {
            answer(item, called("Rainy Street", suite.bluePixels));
            compare(saysOf(item).length, 2, "one screen's wallpaper is named until all are chosen");
            item.configDialog = createTemporaryObject(settingsDialog, suite, { allScreens: true });
        }
        const asked = readsOf(item).length;
        item.watchItem.configChanged();
        compare(readsOf(item).length, asked, "no screen is asked about");
        compare(saysOf(item), [], "no wallpaper is named");
        compare(heading(item).text, "Each screen's wallpaper is chosen in WallpaperX", "the heading is of every screen");
        compare(buttonOf(item).text, "Open WallpaperX", "the button names no screen");
        compare(commandOf(item), "timeout 20 kstart --application com.wallpaperx.app", "and just opens the app");
    }

    // GOAL: S15.1433 -- each thing that can be wrong is said in its own words. False if one is said as another: a user told
    //       the service is not running, for one that is busy, starts what is already up.
    // CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: the test behind each reason made false (the text of
    //       "no answer in time" made "", what cannot be parsed taken for "none set") -> that reason's own row red, all 10.
    //       Busy no longer told apart -> "no two reasons read the same" too; none chosen with "Open WallpaperX" on the
    //       button -> "the button fits it". Test-side: the "updated" row deleted -> "every reason was compared".
    // COVERAGE-ASSERT: the sentences are compared with each other too, and their number asserted.
    function reasons() {
        const none = JSON.stringify({ set: false });
        const failed = JSON.stringify(Object.assign(called("Rainy Street", ""), { failed: true }));
        const before = called("Rainy Street", "/wAA".repeat(448 * 252));
        delete before.picture_width;
        return [
            { tag: "none set", outcome: "answered", status: 200, body: none, says: "No WallpaperX wallpaper for this screen yet", button: "Choose one in WallpaperX" },
            { tag: "not drawn", outcome: "answered", status: 200, body: failed, says: "could not be drawn", title: "Rainy Street" },
            { tag: "not running", outcome: "none", status: 0, body: "", absent: true, says: "service is not running" },
            { tag: "busy", outcome: "answered", status: 503, body: "{}", says: "service is busy", again: true },
            { tag: "older service", outcome: "answered", status: 404, body: "{}", says: "is an older one" },
            { tag: "no answer in time", outcome: "timedOut", status: 0, body: "", says: "did not say what this screen shows", again: true },
            { tag: "part missing", watch: null, says: "a part of WallpaperX could not be loaded" },
            { tag: "updated", watch: olderWatch, says: "Log out and in again" },
            // Two more ways to an answer above.
            { tag: "older service that has the page", like: true, outcome: "answered", status: 200, body: JSON.stringify(before), says: "is an older one" },
            { tag: "empty answer", like: true, outcome: "answered", status: 200, body: "", says: "did not say what this screen shows" }
        ];
    }
    function pageTold(row) {
        const item = pageFor("DP-1", row.watch);
        if (row.outcome !== undefined) {
            item.watchItem.absent = row.absent === true;
            finish(lastRead(item), row.outcome, row.status, row.body);
            compare(retryOf(item).running, row.again === true, "asked again only where that can help: " + row.tag);
        }
        return item;
    }
    function test_each_reason_is_said_plainly_data() { return reasons(); }
    function test_each_reason_is_said_plainly(row) {
        const item = pageTold(row);
        const says = saysOf(item);
        compare(says.length, row.title === undefined ? 1 : 3, "the lines shown: " + says);
        verify(says[0].indexOf(row.says) !== -1, "it says why -- looked for [" + row.says + "] in [" + says[0] + "]");
        compare(buttonOf(item).text, row.title !== undefined ? "Change it in WallpaperX" : row.button ?? "Open WallpaperX", "the button fits it");
        if (row.title !== undefined)
            compare(says[1], row.title, "and which wallpaper it is");
    }
    function test_no_two_reasons_read_the_same() {
        const said = reasons().filter(function (row) { return row.like !== true; }).map(function (row) { return saysOf(pageTold(row))[0]; });
        compare(said.length, 8, "every reason was compared");
        compare(new Set(said).size, said.length, "no two reasons read the same: " + said.join(" | "));
    }

    // GOAL: S15.1434 -- one question without an answer, whatever the way, takes nothing away; a second in a row does, and
    //       says so; and the next answer is shown. False if a single slow moment empties the page, or if what may no longer
    //       be true stays for good.
    // CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: `failedReads > 1` made `> 0` -> "one lost answer keeps
    //       what is shown", made `> 99` -> "a second takes it away"; take()'s last askLater() deleted -> "the page will
    //       ask again".
    function test_one_lost_answer_keeps_what_is_shown_data() {
        return [{ tag: "nothing in time", outcome: "timedOut", status: 0, says: "did not say" },
                { tag: "closed", outcome: "none", status: 0, says: "did not say" },
                { tag: "cut short", outcome: "unreadable", status: 200, says: "did not say" },
                { tag: "server error", outcome: "answered", status: 500, says: "did not say" },
                { tag: "busy", outcome: "answered", status: 503, says: "is busy" }];
    }
    function test_one_lost_answer_keeps_what_is_shown(row) {
        const item = pageFor("DP-1");
        answer(item, called("Rainy Street", suite.bluePixels));
        item.watchItem.configChanged();
        finish(lastRead(item), row.outcome, row.status, "");
        compare(saysOf(item), ["Rainy Street", suite.lineFor("DP-1")], "one lost answer keeps what is shown");
        verify(item.previewSource.toString() !== "", "the picture included");
        passWait(item, 2000);
        finish(lastRead(item), row.outcome, row.status, "");
        const says = saysOf(item);
        compare(says.length, 1, "a second takes it away: " + says);
        verify(says[0].indexOf(row.says) !== -1, "and it is said: [" + says[0] + "]");
        passWait(item, 4000);
        answer(item, called("Calm Lake", suite.greenPixels));
        compare(saysOf(item), ["Calm Lake", suite.lineFor("DP-1")], "the next answer is shown");
        verify(!retryOf(item).running, "and nothing more is asked");
    }

    // GOAL: S15.1435 -- a picture that could not be made is asked for again, three times at most, and appears once it can
    //       be. False if the page never asks, or never stops.
    // CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: `failedPictures < 3` made `< 99` -> "after three more times
    //       the page stops asking", made false -> "the page will ask again".
    function test_a_failed_picture_is_asked_for_three_times_at_most() {
        const item = pageFor("DP-1");
        const waits = [2000, 4000, 8000];
        for (let i = 0; i < waits.length; ++i) {
            answer(item, called("Rainy Street", null));
            compare(saysOf(item), ["Rainy Street", suite.lineFor("DP-1")], "the title is shown without it");
            passWait(item, waits[i]);
        }
        answer(item, called("Rainy Street", null));
        verify(!retryOf(item).running, "after three more times the page stops asking");
        compare(readsOf(item).length, 4, "four questions in all");

        item.watchItem.configChanged();
        answer(item, called("Rainy Street", null));
        passWait(item, 2000);
        answer(item, called("Rainy Street", suite.bluePixels));
        verify(item.previewSource.toString().endsWith(suite.bluePixels), "a picture that works the second time is shown");
        verify(!retryOf(item).running, "and not asked for again");
    }

    // GOAL: S15.1436, S15.1481 -- the page says which preview it holds; when the service then leaves the pixels out, or could not
    //       make them, the one held stays shown if it is of the same preview, and is not asked for again; it goes if the answer is
    //       of another. False if a megabyte is sent at each change for nothing, or a wallpaper is shown with the earlier one's.
    // CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: previewShown's comparison of the two previews made true
    //       -> "another preview's does not"; take()'s `?? root.still` deleted -> "the same preview's picture stays"; "" handed to
    //       fetchPicture() as the one held -> "then it says which it holds"; `!root.previewShown` deleted from noPicture ->
    //       "and is not asked for again".
    function test_a_picture_shown_stays_only_for_its_own_preview() {
        const item = pageFor("DP-1");
        answer(item, called("Rainy Street", suite.bluePixels, "preview 1"));
        const shown = item.previewSource.toString();
        verify(shown !== "", "a picture is shown");
        compare(lastRead(item).held, "", "at first the page holds none");
        item.watchItem.configChanged();
        compare(lastRead(item).held, "preview 1", "then it says which it holds");
        answer(item, called("Rainy Street", null, "preview 1"));
        compare(item.previewSource.toString(), shown, "the same preview's picture stays");
        verify(!retryOf(item).running, "and is not asked for again");
        item.watchItem.configChanged();
        answer(item, called("Calm Lake", null, "preview 2"));
        compare(item.previewSource.toString(), "", "another preview's does not");
    }

    // GOAL: S15.1479 -- where there is no picture of the desktop, as in System Settings, the preview is shown whole, as large as
    //       there is room for above the words but never over 1.5 times its size, over its blur, which fills the picture's place.
    //       False if it is cropped, squeezed, blown up, under the words, or shown with the black that fills up its square.
    // WHY-THIS-SHAPE: by the items' places, as this engine loads no picture; that it is drawn is in config_pane_desktop_test.cpp.
    //       "As large as there is room" as well as the limits, or a page that shows it tiny passes.
    // CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml's wallpaperxPreview and wallpaperxBackdrop: 1.5 made 3 ->
    //       "at most 1.5 times its size", made 1 -> "as large as there is room for"; its height made from the width -> "in its
    //       own shape"; sourceClipRect deleted -> "all of it, and nothing of the square around it"; the page's height in
    //       place of words.y -> "and clear of the words"; x at the right edge -> "inside the picture's place"; the blur not
    //       anchored -> "its blur fills the place", without a source -> "and is the one sent with it".
    function test_the_preview_is_whole_and_not_blown_up_data() {
        return [{ tag: "small", width: 100, height: 60 }, { tag: "wide", width: 512, height: 100 }, { tag: "tall", width: 100, height: 512 },
                { tag: "square", width: 512, height: 512 }];
    }
    function test_the_preview_is_whole_and_not_blown_up(row) {
        const item = pageFor("DP-1");
        answer(item, called("Rainy Street", suite.bluePixels, "preview 1", row.width, row.height));
        const preview = partOf(item, "wallpaperxPreview"), area = partOf(item, "wallpaperxScreenShows"), blur = partOf(item, "wallpaperxBackdrop");
        const words = buttonOf(item).parent;
        waitForPolish(suite.Window.window);
        verify(preview.width > 0 && preview.height > 0, "it has a size: " + preview.width + " x " + preview.height);
        const scale = preview.width / row.width;
        verify(scale <= 1.51, "at most 1.5 times its size: " + scale);
        fuzzyCompare(preview.height / row.height, scale, 0.02, "in its own shape");
        compare(preview.sourceClipRect, Qt.rect(0, 0, row.width, row.height), "all of it, and nothing of the square around it");
        verify(preview.x >= 0 && preview.y >= 0 && preview.x + preview.width <= area.width, "inside the picture's place");
        verify(preview.y + preview.height <= words.y, "and clear of the words: " + (preview.y + preview.height) + ", they begin at " + words.y);
        const room = 2 * Kirigami.Units.gridUnit + 2;
        verify(scale >= 1.49 || preview.width >= area.width - room || preview.height >= words.y - room, "as large as there is room for: " + scale);
        compare(Qt.size(blur.width, blur.height), Qt.size(area.width, area.height), "its blur fills the place");
        verify(blur.source.toString().endsWith(suite.blurPixels), "and is the one sent with it");
    }

    // GOAL: S15.1480 -- with no picture to show, the words and the button stand in the middle; over a picture they are at its foot.
    //       False if a page without a picture is an empty area with its words at the edge.
    // CONTROL: control_batch.sh 2026-12-23, each reverted: hero.plain in config.qml always false -> "in the middle, off by", always
    //       true -> "at the foot, off the middle".
    function test_words_without_a_picture_are_in_the_middle_data() {
        return [{ tag: "none chosen", told: { set: false }, middle: true }, { tag: "no picture", told: called("Rainy Street", null), middle: true },
                { tag: "failed", told: Object.assign(called("Rainy Street", null), { failed: true }), middle: true },
                { tag: "a picture", told: called("Rainy Street", suite.bluePixels), middle: false }];
    }
    function test_words_without_a_picture_are_in_the_middle(row) {
        const item = pageFor("DP-1");
        answer(item, row.told);
        waitForPolish(suite.Window.window);
        const area = partOf(item, "wallpaperxScreenShows"), words = buttonOf(item).parent;
        const off = words.y + words.height / 2 - area.height / 2;
        verify(words.height > 0 && area.height > words.height, "there is room to tell: " + words.height + " in " + area.height);
        if (row.middle)
            verify(Math.abs(off) <= 1, "in the middle, off by " + off);
        else
            verify(words.y + words.height > area.height - 2 * Kirigami.Units.gridUnit, "at the foot, off the middle by " + off);
    }

    // GOAL: S15.1437 -- whatever is on the port, Plasma opens no file and no address for it: a picture is taken as pixels of
    //       the exact length or not at all, and a title is plain characters. False if a name sent as a picture reaches the
    //       picture's address, or a title's markup is read, whose images Plasma would load.
    // WHY-THIS-SHAPE: a name filled up to the exact length is among them: a page that checks the length alone and hands the
    //       text on passes every other row.
    // CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: any length above 0 taken, in stillFrom() and pixels()
    //       both -> "there is no picture to open", in pixels() alone -> "nor is the blur behind it"; pixels() made to return the
    //       bare text -> "the picture is still only pixels"; the title's PlainText deleted -> "and read as plain characters".
    function test_a_picture_that_is_a_name_opens_nothing_data() {
        const whole = suite.bluePixels;
        return [{ tag: "file", picture: "file:///etc/hostname" }, { tag: "path", picture: "/etc/hostname" },
                { tag: "address", picture: "http://127.0.0.1:18462/config" },
                { tag: "other picture", picture: "data:image/svg+xml,<svg/>" },
                { tag: "one short", picture: whole.substring(1) }, { tag: "one long", picture: whole + "A" },
                { tag: "number", picture: 7 }, { tag: "object", picture: { length: whole.length } },
                { tag: "name of the exact length", picture: ("file:///etc/hostname?" + whole).substring(0, whole.length), exact: true }];
    }
    function test_a_picture_that_is_a_name_opens_nothing(row) {
        const title = "<img src='http://127.0.0.1:18462/config'>";
        const item = pageFor("DP-1");
        answer(item, called(title, row.picture));
        const address = item.previewSource.toString();
        if (row.exact === true)
            compare(address.substring(0, 22), "data:image/bmp;base64,", "the picture is still only pixels");
        else
            compare(address, "", "there is no picture to open");
        compare(saysOf(item), [title, suite.lineFor("DP-1")], "the title is shown as it was sent");
        item.watchItem.configChanged();
        const name48 = ("file:///etc/hostname?" + suite.blurPixels).substring(0, suite.blurPixels.length);
        answer(item, Object.assign(called(title, suite.greenPixels, "preview 2"), { backdrop: row.exact === true ? name48 : row.picture }));
        compare(item.backdropSource.toString().substring(0, 22), row.exact === true ? "data:image/bmp;base64," : "", "nor is the blur behind it");
        const lines = linesOf(item);
        for (let i = 1; i < lines.length; ++i)
            compare(lines[i].textFormat, Text.PlainText, "and read as plain characters: [" + lines[i].text + "]");
    }

    // GOAL: S15.1438 -- through the plugin's own read, a service from before the page, which has no such address, is said to
    //       be an older one. False if the page cannot use the read the plugin gives it.
    // WHY-THIS-SHAPE: the cases above play the read; this one alone shows that the page and the real one fit together.
    // CONTROL: control_batch.sh 2026-12-23, reverted: ConfigRead in backend/kde/config_read.cpp asking for /config where the page
    //       asks -> "an older service is named".
    function test_an_older_service_is_told_through_the_real_read() {
        if (!stubDaemon.available())
            skip(stubDaemon.unavailableReason());
        const item = pageFor("DP-1", realWatch);
        verify(item.pending !== null, "the page asked");
        tryVerify(function () { return item.pending === null; }, 5000, "the read ended");
        const says = saysOf(item);
        compare(says.length, 1, "one line: " + says);
        verify(says[0].indexOf("is an older one") !== -1, "an older service is named: [" + says[0] + "]");
    }

    // GOAL: S15.1439 -- the button opens the app on the page's screen, and a screen name that a shell would read as anything
    //       but a name never enters the command. False if it does: whoever names a screen would run what they like as the user.
    // CONTROL: control_batch.sh 2026-12-22, each reverted, in config.qml's launch(): any name but "" taken -> the "second command"
    //       row and 7 more red; {0,63} made {0,64} -> the "65 characters" row; the screen never put in -> the "DP-1" row.
    function test_only_a_harmless_screen_name_enters_the_command_data() {
        const most = "D".repeat(64);
        return [{ tag: "DP-1", name: "DP-1", taken: true }, { tag: "HDMI-A-1", name: "HDMI-A-1", taken: true },
                { tag: "64 characters", name: most, taken: true }, { tag: "65 characters", name: most + "D" },
                { tag: "second command", name: "DP-1;touch x" }, { tag: "substitution", name: "$(touch x)" },
                { tag: "space", name: "DP-1 sh" }, { tag: "new line", name: "DP-1\ntouch x" },
                { tag: "last new line", name: "DP-1\n" }, { tag: "option", name: "-S" }, { tag: "quote", name: "DP-1'" }];
    }
    function test_only_a_harmless_screen_name_enters_the_command(row) {
        const carried = row.taken === true ? " env WALLPAPERX_SCREEN=" + row.name : "";
        compare(commandOf(pageFor(row.name)), "timeout 20" + carried + " kstart --application com.wallpaperx.app",
                "the command for this screen name");
    }
}
