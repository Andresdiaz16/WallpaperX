// SPDX-License-Identifier: GPL-3.0-or-later

#include "media_watch.h"

#include "album_picture.h"
#include "display_text.h"
#include "watch_bus.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace wallpaperx {

namespace {

using SteadyTime = std::chrono::steady_clock::time_point;
using Playback = we::MediaState::Playback;
using Values = std::map<std::string, sdbus::Variant>;

constexpr std::string_view kPrefix = "org.mpris.MediaPlayer2.";
constexpr const char* kPath = "/org/mpris/MediaPlayer2";
constexpr const char* kPlayer = "org.mpris.MediaPlayer2.Player";
// It repeats whichever player it last followed, which is followed here by itself.
constexpr std::string_view kRepeater = "playerctld";
constexpr std::string_view kBrowserExtension = "plasma-browser-integration";

constexpr std::size_t kMaxPlayers = 32;
constexpr std::size_t kMaxTextBytes = 512;
// Of an address without the picture in it.
constexpr std::size_t kMaxUrlBytes = 8192;
// Signals of one player within a second; a song skipped through quickly makes some ten.
constexpr int kMaxSignals = 200;
// One with a picture in it counts once more for each so many bytes: the largest takes some 25 ms to receive.
constexpr std::size_t kSignalBytes = 2u << 20;
// Scripts are told of each whole second, so this bounds how often that is (SceneScripts).
constexpr double kMaxRate = 4;

// A change is told of this long after it began, as a player tells of one song in several signals, and those may have the old
// song's playing beside the new one's title; that nothing plays any more, longer, as some stop between two songs.
constexpr std::chrono::milliseconds kSettle{100};
constexpr std::chrono::milliseconds kSettleStopped{400};
// How soon a player is asked again what it did not say, twice as long each time up to the last, and how often in a row it may
// refuse to: some take their name before they can answer, and some have no position.
constexpr std::chrono::milliseconds kAskAgain{250};
constexpr std::chrono::milliseconds kAskAgainLast{4000};
constexpr int kMaxRefusals = 5;
// Between two changes told of, and two pictures read.
constexpr std::chrono::milliseconds kApart{250};
// Between two pictures logged as not shown, songs skipped through quickly or not.
constexpr std::chrono::seconds kFaultsApart{1};

constexpr const char* kOwnerRule =
    "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',interface='org.freedesktop.DBus',"
    "member='NameOwnerChanged',arg0namespace='org.mpris.MediaPlayer2'";

// One line of at most kMaxTextBytes.
std::string cleaned(std::string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size() && out.size() < kMaxTextBytes;) {
        const utf8::Utf8Scalar scalar = utf8::decodeUtf8(text, i);
        if (scalar.valid && !utf8::isControl(scalar.code)) {
            out += text.substr(i, scalar.length);
        } else if (!out.empty() && out.back() != ' ') {
            out += ' ';
        }
        i += scalar.length;
    }
    return std::string(utf8::cut(out, kMaxTextBytes));
}

// What a player says of itself in one message.
struct Said {
    // But for "Metadata".
    Values values;
    // But for the picture's address.
    std::optional<Values> metadata;
    // A picture may be in it, so it is not copied: it is the message's, and lasts as long as that.
    std::string_view pictureUrl;
};

// Each entry of a dictionary of variants: `read` is given its name, and reads its value.
void readEntries(sdbus::Message& message, const std::function<void(const std::string&)>& read) {
    using Entry = sdbus::DictEntry<std::string, sdbus::Variant>;
    if (!message.enterContainer<Entry>()) return;
    while (message.enterDictEntry<std::string, sdbus::Variant>()) {
        std::string name;
        message >> name;
        read(name);
        message.exitDictEntry();
    }
    message.clearFlags();
    message.exitContainer();
}

sdbus::Message& operator>>(sdbus::Message& message, Said& said) {
    const auto holds = [&message](const char* type) {
        const auto [kind, contents] = message.peekType();
        return kind == 'v' && contents != nullptr && std::string_view(contents) == type;
    };
    const auto readInto = [&message](Values& values, const std::string& name) {
        sdbus::Variant value;
        message >> value;
        values.emplace(name, std::move(value));
    };
    readEntries(message, [&](const std::string& name) {
        if (name != "Metadata" || !holds("a{sv}")) return readInto(said.values, name);
        message.enterVariant("a{sv}");
        Values& metadata = said.metadata.emplace();
        readEntries(message, [&](const std::string& key) {
            if (key != "mpris:artUrl" || !holds("s")) return readInto(metadata, key);
            char* url = nullptr;
            message.enterVariant("s");
            message >> url;
            message.exitVariant();
            if (url != nullptr) said.pictureUrl = url;
        });
        message.exitVariant();
    });
    return message;
}

const sdbus::Variant* find(const Values& values, const char* name) {
    const auto it = values.find(name);
    return it == values.end() ? nullptr : &it->second;
}

std::string textOf(const sdbus::Variant* value) {
    if (value == nullptr) return {};
    if (value->containsValueOfType<std::string>()) return value->get<std::string>();
    if (value->containsValueOfType<sdbus::ObjectPath>()) return value->get<sdbus::ObjectPath>();
    return {};
}

// A list, joined; some players give one text instead.
std::string listOf(const sdbus::Variant* value, std::string_view between) {
    if (value == nullptr || !value->containsValueOfType<std::vector<std::string>>()) return cleaned(textOf(value));
    std::string out;
    for (const std::string& one : value->get<std::vector<std::string>>()) {
        const std::string text = cleaned(one);
        if (text.empty()) continue;
        if (!out.empty()) out += between;
        out += text;
        if (out.size() >= kMaxTextBytes) break;
    }
    return std::string(utf8::cut(out, kMaxTextBytes));
}

// Of whichever kind of number the player sends; nothing for none.
std::optional<double> numberOf(const sdbus::Variant* value) {
    if (value == nullptr) return std::nullopt;
    std::optional<double> out;
    const auto as = [&]<class T>(T) {
        if (!out && value->containsValueOfType<T>()) out = static_cast<double>(value->get<T>());
    };
    as(std::int64_t{});
    as(std::uint64_t{});
    as(double{});
    as(std::int32_t{});
    as(std::uint32_t{});
    return out && std::isfinite(*out) ? out : std::nullopt;
}

// Both on CLOCK_MONOTONIC. Up, or the last moment before it would be waited for in no time at all.
void wakeBy(sdbus::IConnection::PollData& data, SteadyTime due) {
    data.timeout = std::min(data.timeout, std::chrono::ceil<std::chrono::microseconds>(due.time_since_epoch()));
}

// Microseconds as seconds, from 0 to some thirty years.
double secondsOf(double microseconds) { return std::clamp(microseconds / 1e6, 0.0, 1e9); }

// What a player names as its song's picture.
struct NamedPicture {
    enum class Is { None, File, Base64, Unusable };
    Is is = Is::None;
    // The file's path as its address has it, the picture itself, or why it cannot be shown.
    std::string_view text;
};

NamedPicture pictureIn(std::string_view url) {
    using Is = NamedPicture::Is;
    const auto past = [&url](std::string_view beginning) {
        if (!url.starts_with(beginning)) return false;
        url.remove_prefix(beginning.size());
        return true;
    };
    if (url.empty()) return {};
    if (past("data:")) {
        // Whatever type it names: some players name the wrong one.
        const std::size_t comma = url.substr(0, kMaxUrlBytes).find(',');
        if (comma == std::string_view::npos || !url.substr(0, comma).ends_with(";base64")) return {Is::Unusable, "its address is of a kind not read here"};
        url.remove_prefix(comma + 1);
        if (url.size() > kMaxAlbumBase64Bytes) return {Is::Unusable, "it is too large"};
        return {Is::Base64, url};
    }
    if (url.size() > kMaxUrlBytes) return {Is::Unusable, "its address is too long"};
    if (url.starts_with("http://") || url.starts_with("https://")) return {Is::Unusable, "it is a web address, and nothing is fetched from the network"};
    if (!past("file://")) return {Is::Unusable, "its address is of a kind not read here"};
    if (url.starts_with("localhost/")) url.remove_prefix(std::string_view("localhost").size());
    if (!url.starts_with('/')) return {Is::Unusable, "it is not a file on this computer"};
    return {Is::File, url};
}

// The path in a file's address.
std::string pathOf(std::string_view text) {
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    std::string path;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '%' && i + 2 < text.size() && digit(text[i + 1]) >= 0 && digit(text[i + 2]) >= 0) {
            c = static_cast<char>(digit(text[i + 1]) * 16 + digit(text[i + 2]));
            i += 2;
        }
        // No file has one in its name, and a path would end there.
        if (c == '\0') return {};
        path += c;
    }
    return path;
}

// What a player has said.
struct Player {
    std::string unique;
    bool browserExtension = false;
    Playback playback = Playback::Stopped;
    // When it last began to be so, counted over every player.
    std::uint64_t since = 0;
    we::MediaState::Song song;
    std::string track;
    NamedPicture::Is pictureIs = NamedPicture::Is::None;
    // NamedPicture::text.
    std::string pictureText;
    // Another with each new song or picture address, so that a file written over is read again, and never one another player
    // had; 0 until the first.
    std::uint64_t pictureAsked = 0;
    // That this song's cannot be shown was logged.
    bool pictureFaultLogged = false;
    std::optional<double> duration;
    double rate = 1;
    double position = 0;
    SteadyTime positionAt;

    std::unique_ptr<sdbus::IProxy> proxy;
    std::vector<sdbus::Slot> matches;
    // A question of each kind: whether it is under way, and to be asked again once answered; and when it is asked again, its
    // answer having come to nothing, never while it is under way.
    struct Asked {
        bool waiting = false;
        bool again = false;
        std::optional<SteadyTime> at;
        std::chrono::milliseconds after = kAskAgain;
        int refusals = 0;

        // False with one under way.
        bool begin() {
            if (waiting) {
                again = true;
                return false;
            }
            waiting = true;
            at.reset();
            return true;
        }
        void end(const std::optional<sdbus::Error>& error) {
            waiting = false;
            if (!error) {
                after = kAskAgain;
                refusals = 0;
            } else if (unanswered(*error) || ++refusals <= kMaxRefusals) {
                // Without end where no answer came, but not at once: a player may send that error itself.
                at = std::chrono::steady_clock::now() + after;
                after = std::min(after * 2, kAskAgainLast);
            }
        }
    };
    Asked everything, where;
    // It has said all it plays once; until then its signals, which tell only what changed, are not enough.
    bool known = false;
    // Its signals since `countedFrom`, and whether there were too many.
    int signals = 0;
    SteadyTime countedFrom;
    bool flooding = false;

    double positionNow(SteadyTime now) const {
        const double ran = playback == Playback::Playing ? rate * std::chrono::duration<double>(now - positionAt).count() : 0;
        return position + ran;
    }
    void moveTo(double seconds, SteadyTime now) {
        position = seconds;
        positionAt = now;
    }
};

}  // namespace

}  // namespace wallpaperx

template <>
struct sdbus::signature_of<wallpaperx::Said> : sdbus::signature_of<wallpaperx::Values> {};

namespace wallpaperx {

// Everything below `stopFd` belongs to the thread.
struct MediaWatch::State {
    std::function<void(const std::string&)> log;
    std::function<void()> changed;
    mutable std::mutex mutex;
    std::shared_ptr<const we::MediaState> told = std::make_shared<const we::MediaState>();
    // Something was, past the nothing it begins with.
    bool anyTold = false;

    // Readable once the watch is ending, and never read, so every wait from then on returns at once.
    int stopFd = -1;

    sdbus::IConnection* connection = nullptr;
    std::unique_ptr<sdbus::IProxy> driver;
    // By their name on the bus.
    std::map<std::string, Player> players;
    std::uint64_t lastSince = 0;
    std::uint64_t lastPictureAsked = 0;
    bool tooManyLogged = false;
    bool pictureFailureLogged = false;
    SteadyTime faultLoggedAt{};

    // When something not told of yet changed, when a player last began to play or pause after being stopped, and when
    // something was last told of.
    std::optional<SteadyTime> movedAt;
    SteadyTime startedAt{};
    SteadyTime toldAt{};

    // The Player::pictureAsked of the picture asked for last. Then it, null for none or until it is read. Both stay while no
    // player is chosen, until that is told of.
    std::uint64_t pictureAsked = 0;
    std::shared_ptr<const we::MediaPicture> picture;
    std::optional<AlbumPictureLoad> load;
    SteadyTime loadedAt{};

    std::thread thread;

    ~State() {
        if (stopFd >= 0) ::close(stopFd);
    }
    void run();
    void serve();
    bool wait(sdbus::IConnection::PollData data);
    void list();
    void askOwner(const std::string& name);
    std::optional<SteadyTime> askLate(SteadyTime now);
    void follow(const std::string& name, const std::string& unique);
    void askEverything(const std::string& name);
    void askWhere(const std::string& name);
    void heard(const std::string& name, sdbus::Message message);
    void take(const std::string& name, Player& player, const Said& said);
    void letGoOfFlooding();
    void moved() {
        if (!movedAt) movedAt = std::chrono::steady_clock::now();
    }
    const std::pair<const std::string, Player>* chosen() const;
    bool isChosen(const Player& player) const {
        const auto* best = chosen();
        return best != nullptr && &best->second == &player;
    }
    std::optional<SteadyTime> followPicture(SteadyTime now);
    void logPictureFault(std::string_view why);
    std::optional<SteadyTime> tell(SteadyTime now);
    void tell(std::shared_ptr<const we::MediaState> next);
};

const std::pair<const std::string, Player>* MediaWatch::State::chosen() const {
    const std::pair<const std::string, Player>* best = nullptr;
    const auto rank = [](const Player& p) { return std::tuple(p.playback == Playback::Playing, !p.browserExtension, p.since); };
    for (const auto& entry : players) {
        if (entry.second.playback == Playback::Stopped || entry.second.flooding) continue;
        if (best == nullptr || rank(entry.second) > rank(best->second)) best = &entry;
    }
    return best;
}

void MediaWatch::State::take(const std::string& name, Player& player, const Said& said) {
    const Values& values = said.values;
    const SteadyTime now = std::chrono::steady_clock::now();
    const bool wasChosen = isChosen(player);
    // Something scenes are told changed.
    bool news = false;
    bool asksWhere = false;
    if (const auto* status = find(values, "PlaybackStatus")) {
        const std::string word = textOf(status);
        const Playback next = word == "Playing" ? Playback::Playing : word == "Paused" ? Playback::Paused : Playback::Stopped;
        if (next != player.playback) {
            player.moveTo(player.positionNow(now), now);
            if (player.playback == Playback::Stopped) startedAt = now;
            player.playback = next;
            player.since = ++lastSince;
            news = asksWhere = true;
        }
    }
    if (const auto* rate = find(values, "Rate")) {
        const double given = numberOf(rate).value_or(1);
        const double next = given > 0 ? std::min(given, kMaxRate) : 1;
        if (next != player.rate) {
            player.moveTo(player.positionNow(now), now);
            player.rate = next;
            news = true;
        }
    }
    if (said.metadata) {
        const Values& metadata = *said.metadata;
        we::MediaState::Song song{.title = cleaned(textOf(find(metadata, "xesam:title"))),
                                  .artist = listOf(find(metadata, "xesam:artist"), ", "),
                                  .album = cleaned(textOf(find(metadata, "xesam:album"))),
                                  .albumArtist = listOf(find(metadata, "xesam:albumArtist"), ", "),
                                  .genres = listOf(find(metadata, "xesam:genre"), ",")};
        std::string track = textOf(find(metadata, "mpris:trackid"));
        const NamedPicture named = pictureIn(said.pictureUrl);
        const bool another = track != player.track || song.title != player.song.title;
        const bool anotherPicture = named.is != player.pictureIs || named.text != player.pictureText;
        if (another || anotherPicture) player.pictureAsked = ++lastPictureAsked;
        if (another) player.pictureFaultLogged = false;
        // From its beginning, until the player says where it stands.
        if (another) player.moveTo(0, now);
        asksWhere = asksWhere || another;
        const std::optional<double> length = numberOf(find(metadata, "mpris:length"));
        const std::optional<double> duration = length && *length > 0 ? std::optional(secondsOf(*length)) : std::nullopt;
        news = news || another || song != player.song || duration != player.duration;
        player.duration = duration;
        player.song = std::move(song);
        player.track = std::move(track);
        player.pictureIs = named.is;
        // A new one each time: the room of a large one would stay.
        if (anotherPicture) player.pictureText = std::string(named.text);
    }
    if (const auto position = numberOf(find(values, "Position"))) {
        player.moveTo(secondsOf(*position), now);
        news = true;
    } else if (asksWhere) {
        askWhere(name);
    }
    if (news && (wasChosen || isChosen(player))) moved();
}

// Either question is put to the player's present owner by its unique name, which starts no service. Its answer comes once
// it does; the player's end takes the question with it.
void MediaWatch::State::askEverything(const std::string& name) {
    Player& player = players.at(name);
    if (!player.everything.begin()) return;
    player.proxy->callMethodAsync("GetAll")
        .onInterface("org.freedesktop.DBus.Properties")
        .withArguments(std::string(kPlayer))
        .uponReplyInvoke([this, name](std::optional<sdbus::Error> error, Said said) {
            Player& from = players.at(name);
            from.everything.end(error);
            try {
                if (!error) {
                    from.known = true;
                    take(name, from, said);
                }
                if (std::exchange(from.everything.again, false)) askEverything(name);
            } catch (const std::exception&) {
                // Not thrown out of a bus callback. The connection's own failure ends its loop.
            }
        });
}

void MediaWatch::State::askWhere(const std::string& name) {
    Player& player = players.at(name);
    if (!player.where.begin()) return;
    player.proxy->callMethodAsync("Get")
        .onInterface("org.freedesktop.DBus.Properties")
        .withArguments(std::string(kPlayer), std::string("Position"))
        .uponReplyInvoke([this, name](std::optional<sdbus::Error> error, sdbus::Variant value) {
            Player& from = players.at(name);
            from.where.end(error);
            try {
                if (std::exchange(from.where.again, false)) {
                    // It was of the song or the state before.
                    askWhere(name);
                } else if (const auto position = error ? std::nullopt : numberOf(&value)) {
                    from.moveTo(secondsOf(*position), std::chrono::steady_clock::now());
                    if (isChosen(from)) moved();
                }
            } catch (const std::exception&) {
                // Not thrown out of a bus callback. The connection's own failure ends its loop.
            }
        });
}

// A signal of the player's: its properties changed, or it jumped within the song.
void MediaWatch::State::heard(const std::string& name, sdbus::Message message) {
    const auto it = players.find(name);
    if (it == players.end() || it->second.flooding) return;
    Player& player = it->second;
    const SteadyTime now = std::chrono::steady_clock::now();
    if (now - player.countedFrom > std::chrono::seconds(1)) {
        player.countedFrom = now;
        player.signals = 0;
    }
    if (++player.signals > kMaxSignals) {
        if (isChosen(player)) moved();
        player.flooding = true;
        return;
    }
    try {
        if (std::string_view(message.getMemberName()) == "Seeked") {
            std::int64_t position = 0;
            message >> position;
            player.moveTo(secondsOf(static_cast<double>(position)), now);
            if (isChosen(player)) moved();
            return;
        }
        std::string interface;
        Said said;
        std::vector<std::string> invalidated;
        message >> interface >> said >> invalidated;
        player.signals += static_cast<int>(said.pictureUrl.size() / kSignalBytes);
        if (interface != kPlayer) return;
        take(name, player, said);
        const auto ours = [](const std::string& property) { return property == "PlaybackStatus" || property == "Metadata" || property == "Rate"; };
        if (std::ranges::any_of(invalidated, ours) || (!player.known && !player.everything.waiting)) askEverything(name);
    } catch (const std::exception&) {
        // Not what the specification has, so it says nothing.
    }
}

void MediaWatch::State::follow(const std::string& name, const std::string& unique) {
    const auto held = players.find(name);
    if (held != players.end()) {
        if (held->second.unique == unique) return;
        if (isChosen(held->second)) moved();
        // Cancels what it was asked.
        players.erase(held);
    }
    const std::string_view own = std::string_view(name).substr(std::min(kPrefix.size(), name.size()));
    if (unique.empty() || !name.starts_with(kPrefix) || own.starts_with(kRepeater)) return;
    if (players.size() >= kMaxPlayers) {
        if (!std::exchange(tooManyLogged, true)) log("more than " + std::to_string(kMaxPlayers) + " media players run, and the others are not followed");
        return;
    }
    Player& player = players[name];
    player.unique = unique;
    player.browserExtension = own.starts_with(kBrowserExtension);
    const auto hear = [this, name](sdbus::Message message) { heard(name, std::move(message)); };
    const std::string from = "type='signal',sender='" + unique + "',path='" + kPath + "',";
    // Before the question, so that nothing said after it is answered goes unheard.
    player.matches.push_back(connection->addMatchAsync(
        from + "interface='org.freedesktop.DBus.Properties',member='PropertiesChanged',arg0='" + kPlayer + "'", hear, {}, sdbus::return_slot));
    player.matches.push_back(
        connection->addMatchAsync(from + "interface='" + kPlayer + "',member='Seeked'", hear, {}, sdbus::return_slot));
    player.proxy = sdbus::createProxy(*connection, sdbus::ServiceName{unique}, sdbus::ObjectPath{kPath});
    askEverything(name);
}

// Outside its own signal's handler, which goes with it.
void MediaWatch::State::letGoOfFlooding() {
    for (auto& [name, player] : players) {
        if (!player.flooding || player.matches.empty()) continue;
        player.matches.clear();
        player.proxy.reset();
        log("a media player sends too many changes, and is not followed until it starts again");
    }
}

// Who is there already; those that come later are told of by kOwnerRule.
void MediaWatch::State::list() {
    driver->callMethodAsync("ListNames")
        .onInterface("org.freedesktop.DBus")
        .uponReplyInvoke([this](std::optional<sdbus::Error> error, std::vector<std::string> names) {
            try {
                if (error) {
                    if (unanswered(*error)) return list();
                    log("the session bus did not say which media players run, so only those that start from now on are followed: " +
                        error->getMessage());
                    return;
                }
                for (const std::string& name : names) {
                    if (name.starts_with(kPrefix)) askOwner(name);
                }
            } catch (const std::exception&) {
                // Not thrown out of a bus callback. The connection's own failure ends its loop.
            }
        });
}

// Follows the owner of a name there already.
void MediaWatch::State::askOwner(const std::string& name) {
    driver->callMethodAsync("GetNameOwner")
        .onInterface("org.freedesktop.DBus")
        .withArguments(name)
        .uponReplyInvoke([this, name](std::optional<sdbus::Error> error, std::string unique) {
            try {
                // The bus answers in order, so one that left meanwhile is told of after this.
                if (!error) {
                    follow(name, unique);
                } else if (unanswered(*error)) {
                    askOwner(name);
                }
            } catch (const std::exception&) {
                // Not thrown out of a bus callback. The connection's own failure ends its loop.
            }
        });
}

// Puts the questions whose Player::Asked::at has come; answers when the next one's does.
std::optional<SteadyTime> MediaWatch::State::askLate(SteadyTime now) {
    std::optional<SteadyTime> next;
    for (auto& [name, player] : players) {
        if (player.flooding) continue;
        if (player.everything.at && now >= *player.everything.at) askEverything(name);
        if (player.where.at && now >= *player.where.at) askWhere(name);
        for (const auto& at : {player.everything.at, player.where.at}) {
            if (at && (!next || *at < *next)) next = at;
        }
    }
    return next;
}

// Has the picture of the player chosen read, the one before it staying until it is. Answers when to look again.
std::optional<SteadyTime> MediaWatch::State::followPicture(SteadyTime now) {
    const auto* player = chosen();
    if (player != nullptr && pictureAsked != player->second.pictureAsked) {
        using Is = NamedPicture::Is;
        const Player& from = player->second;
        const bool readable = from.pictureIs == Is::File || from.pictureIs == Is::Base64;
        if (readable && now < loadedAt + kApart) return loadedAt + kApart;
        pictureAsked = from.pictureAsked;
        load.reset();
        if (from.pictureIs == Is::Unusable) logPictureFault(from.pictureText);
        if (readable) {
            loadedAt = now;
            auto started = from.pictureIs == Is::File ? AlbumPictureLoad::start(AlbumPictureLoad::From::File, pathOf(from.pictureText))
                                                      : AlbumPictureLoad::start(AlbumPictureLoad::From::Base64, from.pictureText);
            if (started) {
                load = std::move(*started);
            } else if (!std::exchange(pictureFailureLogged, true)) {
                log(started.error());
            }
        }
        if (!load && picture != nullptr) {
            picture.reset();
            moved();
        }
    }
    if (!load) return std::nullopt;
    if (now < load->deadline()) return load->deadline();
    load.reset();
    logPictureFault("reading it takes too long");
    if (picture != nullptr) {
        picture.reset();
        moved();
    }
    return std::nullopt;
}

// Of the picture asked for last.
void MediaWatch::State::logPictureFault(std::string_view why) {
    const auto of = std::ranges::find(players, pictureAsked, [](const auto& entry) { return entry.second.pictureAsked; });
    const SteadyTime now = std::chrono::steady_clock::now();
    if (of == players.end() || of->second.pictureFaultLogged || now < faultLoggedAt + kFaultsApart) return;
    of->second.pictureFaultLogged = true;
    faultLoggedAt = now;
    log("the picture of the song playing cannot be shown: " + std::string(why));
}

void MediaWatch::State::tell(std::shared_ptr<const we::MediaState> next) {
    {
        std::lock_guard<std::mutex> lock(mutex);
        told = std::move(next);
        anyTold = true;
    }
    changed();
}

// Tells of what changed, once it is time; else answers when that is.
std::optional<SteadyTime> MediaWatch::State::tell(SteadyTime now) {
    if (!movedAt) return std::nullopt;
    const auto* player = chosen();
    // Music that begins waits for its picture, or scripts would first be told it has none. followPicture() has the wait end.
    const bool begins = player != nullptr && told->playback == Playback::Stopped;
    if (begins && (load || pictureAsked != player->second.pictureAsked)) return std::nullopt;
    const bool stops = player == nullptr && told->playback != Playback::Stopped;
    // A player that goes on after a short stop begins another song, whose signals are to be gathered too; and one that stops
    // and goes on without end holds nothing up for longer than this.
    const SteadyTime settled = stops ? *movedAt + kSettleStopped
                                     : std::min(std::max(*movedAt, startedAt), *movedAt + kSettleStopped) + kSettle;
    const SteadyTime due = std::max(settled, toldAt + kApart);
    if (now < due) return due;
    movedAt.reset();

    auto next = std::make_shared<we::MediaState>();
    if (player != nullptr) {
        const Player& from = player->second;
        next->playback = from.playback;
        next->song = from.song;
        if (from.duration) {
            next->timeline = we::MediaState::Timeline{.position = from.position,
                                                      .at = from.positionAt,
                                                      .rate = from.playback == Playback::Playing ? from.rate : 0,
                                                      .duration = *from.duration};
        }
    } else {
        pictureAsked = 0;
        load.reset();
        picture.reset();
    }
    next->picture = told->picture;
    next->previousPicture = told->previousPicture;
    next->pictureSerial = told->pictureSerial;
    if (picture != told->picture) {
        static std::atomic<std::uint64_t> serial{0};
        next->previousPicture = std::exchange(next->picture, picture);
        next->pictureSerial = ++serial;
    }
    if (*next == *told) return std::nullopt;
    toldAt = now;
    tell(std::move(next));
    return std::nullopt;
}

// Returns once the watch is ending. Throws when the connection fails.
void MediaWatch::State::serve() {
    connection->addMatchAsync(kOwnerRule, [this](sdbus::Message message) {
        try {
            std::string name, before, after;
            message >> name >> before >> after;
            follow(name, after);
        } catch (const std::exception&) {
            // Not thrown out of a bus callback. The connection's own failure ends its loop.
        }
    }, {});
    driver = sdbus::createProxy(*connection, sdbus::ServiceName{"org.freedesktop.DBus"}, sdbus::ObjectPath{"/org/freedesktop/DBus"});
    list();
    for (;;) {
        (void)connection->processPendingEvent();
        letGoOfFlooding();
        const std::optional<SteadyTime> askAt = askLate(std::chrono::steady_clock::now());
        // After the questions, which it waits to be sent.
        sdbus::IConnection::PollData data = connection->getEventLoopPollData();
        if (askAt) wakeBy(data, *askAt);
        if (!wait(data)) return;
    }
}

// False once the watch is ending. Tells of what is due, and takes a picture that is read. Throws when it cannot wait.
bool MediaWatch::State::wait(sdbus::IConnection::PollData data) {
    const SteadyTime now = std::chrono::steady_clock::now();
    for (const std::optional<SteadyTime>& due : {followPicture(now), tell(now)}) {
        if (due) wakeBy(data, *due);
    }
    pollfd read{load ? load->fd() : -1, 0, 0};
    if (!pollBus(stopFd, data, &read)) return false;
    if (read.revents != 0) {
        const auto finished = load->finish();
        load.reset();
        if (!finished) logPictureFault(finished.error());
        std::shared_ptr<const we::MediaPicture> next = finished.value_or(nullptr);
        const bool same = next == picture || (next != nullptr && picture != nullptr && *next == *picture);
        if (!same) {
            picture = std::move(next);
            moved();
        }
    }
    return true;
}

void MediaWatch::State::run() {
    Bus bus;
    std::unique_ptr<sdbus::IConnection> made;
    std::optional<std::string> lost;
    try {
        int error = 0;
        bus = joinBus(sd_bus_open_user, [this](sdbus::IConnection::PollData data) { return wait(data); }, error);
        if (error != 0) {
            log(std::string("the session bus cannot be reached, so scenes do not show the music playing: ") + std::strerror(-error));
        }
        if (bus == nullptr) return;
        // A reference of its own: ours outlives the connection, so the bus is closed before the connection's end
        // flushes it.
        made = sdbus::createBusConnection(sd_bus_ref(bus.get()));
        connection = made.get();
        serve();
    } catch (const std::exception& e) {
        lost = e.what();
    }
    if (bus != nullptr) sd_bus_close(bus.get());
    // Before the connection they use goes.
    players.clear();
    driver.reset();
    connection = nullptr;
    made.reset();
    load.reset();
    if (!lost) return;
    log("lost the session bus, so scenes do not show the music playing: " + *lost);
    tell(std::make_shared<const we::MediaState>());
}

MediaWatch::MediaWatch(std::function<void(const std::string&)> log, std::function<void()> changed)
    : m_state(std::make_unique<State>()) {
    m_state->stopFd = ::eventfd(0, EFD_CLOEXEC);
    if (m_state->stopFd < 0) throw std::system_error(errno, std::generic_category(), "cannot make the stop signal");
    m_state->log = std::move(log);
    m_state->changed = std::move(changed);
    m_state->thread = std::thread([state = m_state.get()] { state->run(); });
}

MediaWatch::~MediaWatch() {
    // An eventfd write of 1 cannot block or fail: the counter is far from its limit.
    (void)::eventfd_write(m_state->stopFd, 1);
    m_state->thread.join();
}

std::shared_ptr<const we::MediaState> MediaWatch::state() const {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->anyTold ? m_state->told : nullptr;
}

}  // namespace wallpaperx
