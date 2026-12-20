// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace wallpaperx {

// Plasma keeps the plugin it loaded until it restarts, so after an update an older plugin talks to a newer
// daemon. With this number the same in both they work together, and the new plugin waits for the next login;
// with another number, or none, the app asks to restart Plasma.
//
// Raise it by one when a plugin from before your change would fail or show something wrong with the daemon
// from after it, or a daemon from before with the plugin from after: something one asks of the other (D-Bus,
// /config, the shared pictures) is gone, renamed, or means something else. Raise it too when something new
// needs both halves, as the mouse does: the old plugin would leave it silently not working until the next login.
// Leave it for a fix, for a change inside one of the two, and for something new only one half takes part in.
//
// The plugin carries it in its file name, where the daemon finds it also after the file is replaced.
// backend/CMakeLists.txt reads this line for that name.
inline constexpr int kPluginCompatibility = 2;

}  // namespace wallpaperx
