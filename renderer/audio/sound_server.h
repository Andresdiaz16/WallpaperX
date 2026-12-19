// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What every PipeWire connection of this library shares.

#include <chrono>
#include <string>
#include <string_view>

struct pw_context;
struct pw_loop;
struct pw_properties;
struct spa_dict;

namespace wallpaperx {

// The node name of every stream WallpaperX plays, by which its processes know each other's sound from
// another application's. The daemons of older versions carry it too.
inline constexpr const char* kSoundNodeName = "wallpaperx";

// How soon a server that refused, or went away with its socket left behind, is asked again, and a stream that
// failed is tried again.
inline constexpr std::chrono::seconds kSoundRetryAfter{5};

// The property's value; empty where there is none, or no properties.
std::string_view soundProperty(const spa_dict* props, const char* key);

// Any thread. Before anything else of libpipewire.
void initPipeWire();

// A context on `loop` that starts no realtime module and no D-Bus support: the module asks RTKit or the
// desktop portal for thread priority over D-Bus, which nothing else here uses. The cost is a stream callback
// at ordinary priority, which a loaded machine can make late. nullptr on failure, with errno set.
pw_context* newSoundContext(pw_loop* loop);

// The directory the server's socket is made in, watched for the socket appearing. One thread.
class SoundServerSocket {
public:
    // Watches at once: a socket made before that would go unseen.
    SoundServerSocket();
    ~SoundServerSocket();
    SoundServerSocket(const SoundServerSocket&) = delete;
    SoundServerSocket& operator=(const SoundServerSocket&) = delete;

    // Readable when takeEvents() is due; -1 while the directory cannot be watched, for good.
    int fd() const { return m_watching ? m_fd : -1; }
    // Returns whether the socket may have appeared, or may from now on without a word.
    bool takeEvents() noexcept;
    // Whether there is no socket and its appearing will be told. Asked after a connection failed.
    bool awaited() const noexcept;

private:
    int m_fd = -1;
    bool m_watching = false;
    std::string m_path;
    std::string m_name;
};

}  // namespace wallpaperx
