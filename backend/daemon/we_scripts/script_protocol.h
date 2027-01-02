// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The wallpaperx-scene-scripts process, which runs one scene's scripts, and what it and the daemon
// (scene_scripts.h) say to each other. The scripts are strangers', and share the process with what speaks
// for it, so nothing it says is believed unchecked.
//
//   standard input    a stream socket. The daemon sends requests, each answered before the next is sent;
//                     the process ends when the daemon's side closes. Numbers are in this machine's order.
//                       request: u32 bytes that follow; f64 the scene's seconds; u32 sound levels that follow, 0 for
//                         silence or kScriptSoundLevels, f32 each: SoundLevels' left, then its right (sound_levels.h); JSON,
//                         or nothing: what happened since the last request (script_library.js, turn())
//                       answer: u32 bytes that follow; f64 when to ask next, below 0 for not before something
//                         happens; u8 what the scripts read, kScriptRead*; u32 changes, each
//                         a u32 field, a u8 ScriptType and its value (a bool as a f64 0 or 1, 1 to 4 f64, text as
//                         a u32 length and its bytes, or nothing for None); u32 things that play otherwise than before, each a u32
//                         place among them and its Playback (playback.h) as a u8, kScriptRun*, and three f64; u32 particle layers that run otherwise,
//                         each a u32 place among them and its ParticleRun (particle_motion.h) as a u8 and two u64; u32 sound layers asked for something
//                         else, each a u32 place among them and its SoundRun (scene_values.h) as a u8 and a u64; u32 bones
//                         scripts set for the frame, by layer and bone, each the layer's u32 place in the scene, a u32 bone, a u8, 1 for a place in the scene
//                         and 0 for one in its parent's space, and the three first rows of that place as a matrix, twelve f64 by column; u32 resets
//                         and pushes of bones' physics, in the order scripts asked for them, each the same two places, a u8, 1 for a reset and 0 for a push,
//                         and two f64 vectors of three, units and radians a second: how a push goes, and 0 and not read for a reset; u32 notes, each a u8
//                         ScriptNoteKind, a i32 script or -1 and text; u32 members asked for that are not there or do nothing, each a
//                         i32 script, a u8 ScriptObject and the member's name as text; u32 changes of what localStorage holds, each a
//                         u8 ScriptLocation, the name as text and a u8, 1 with the value's JSON as text after it or 0 for one taken out
//   standard output   a memory file of one u32, shared with the daemon: 1 + the script running now, 0 for none.
//                     What it says when the process is gone is which script to leave out of the next one.
//   environment       the language and the time zone; kScriptZonesVariable, whatever its value, when a script may name
//                     another zone

#include "sound_levels.h"

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace wallpaperx::we {

// The address space the process may take once confined, for all its scripts together: past it the process ends. A whole scene
// takes a few MiB, and the largest request there may be still fits.
inline constexpr std::uint64_t kScriptMemoryBytes = 128ull << 20;

// Processor time, so that a busy machine stops no script. Of all one script's calls in one request; and of its loading,
// and of its calls in the first request besides:
inline constexpr std::chrono::milliseconds kScriptCallLimit{250};
inline constexpr std::chrono::milliseconds kScriptStartLimit{1'000};
// of a whole frame: past it this many frames in a row, the script that took most is stopped;
inline constexpr std::chrono::milliseconds kScriptFrameLimit{50};
inline constexpr int kScriptSlowFrames = 10;
// of one request, held by the kernel against what no script limit can interrupt: the first, which loads them
// all, and any other.
inline constexpr std::chrono::seconds kScriptFirstTurnLimit{20};
inline constexpr std::chrono::seconds kScriptTurnLimit{5};

inline constexpr std::size_t kMaxScriptRequestBytes = 32u << 20;
inline constexpr std::uint32_t kScriptSoundLevels = 2 * SoundLevels::kBands;
// Of what localStorage holds, in each of its locations: the values' JSON text together, as the reference limits it; the
// names together, which it says nothing of; and how many of them.
inline constexpr std::size_t kMaxScriptStoredBytes = 100'000;
inline constexpr std::size_t kMaxScriptStoredNames = 4096;
// The most one answer tells of it: in both locations every name taken out and as many put there.
inline constexpr std::size_t kMaxScriptStoredAnswerBytes = 2 * (3 * kMaxScriptStoredBytes + 2 * kMaxScriptStoredNames * 10);
inline constexpr std::size_t kMaxScriptAnswerBytes = (4u << 20) + kMaxScriptStoredAnswerBytes;
// One text value's: what scene.json may hold of one.
inline constexpr std::size_t kMaxScriptTextBytes = 64u << 10;
// One note's text.
inline constexpr std::size_t kMaxScriptNoteBytes = 512;
// The name of a member a process tells of; how many it tells of is MembersTold's (script_members.h).
inline constexpr std::size_t kMaxScriptMemberBytes = 64;
// The most a number of what scripts set of a bone may be, either way.
inline constexpr double kMaxScriptBoneNumber = 1e9;
// What scripts may say to the console, of one process.
inline constexpr int kMaxScriptConsoleLines = 20;

// Asks the process to have the system's time zones ready. Only then, as they take a few milliseconds and some memory.
inline constexpr const char* kScriptZonesVariable = "WALLPAPERX_SCRIPT_ZONES";

// Bool, a number, a vector of two to four, or text. script_library.js's Field has these numbers written out. None: no
// script's value stands any more, and the field is what the scene makes of it.
enum class ScriptType : std::uint8_t { Bool = 0, Number = 1, Two = 2, Three = 3, Four = 4, Text = 5, None = 6 };

// What an answer's u8 says the scripts read: the screen's size, ever; the pointer, by a script still running (a cursor event
// it has, or input's pointer read), as of this answer; and that a localStorage.set() was refused for want of room, ever.
inline constexpr std::uint8_t kScriptReadScreen = 1;
inline constexpr std::uint8_t kScriptReadPointer = 2;
inline constexpr std::uint8_t kScriptStorageFull = 4;
// And what one says of something that plays: Playback::playing and Playback::once.
inline constexpr std::uint8_t kScriptRunPlays = 1;
inline constexpr std::uint8_t kScriptRunOnce = 2;

// What a note tells (ScriptNote, scene_scripts.h). The last two are the daemon's own.
enum class ScriptNoteKind : std::uint8_t { Stopped, Failed, Console, Broken, Process, Asked };

// The two of localStorage: what scripts keep for the screen, and for the wallpaper on every screen.
enum class ScriptLocation : std::uint8_t { Screen, Global };
inline constexpr std::size_t kScriptLocations = 2;

// What scripts are given, or give, that a member may be asked of. Layer: one of no kind with members of its own here, a group or a
// 3D scene's. Event: what an event function is handed; Handler: such a function.
enum class ScriptObject : std::uint8_t {
    Scene, ImageLayer, TextLayer, SoundLayer, ParticleLayer, Layer, ParticleInstance, Effect, Material,
    Animation, PictureAnimation, AnimationLayer, Video, Engine, Input, LocalStorage, Console,
    ScriptProperties, AudioBuffers, Constant, Event, Handler, Module, Date,
    Vec2, Vec3, Vec4, Mat3, Mat4,
    Count
};

// The exit status of the process.
enum class ScriptExit : int {
    Done = 0,
    NotConfined = 3, // before it read anything
    SocketFailed = 4,
    RanAway = 5, // a script in a way that could not be interrupted
    OutOfMemory = 6,
    NotPrepared = 7, // the engine, or the library scripts find around them, did not start
    NotLoaded = 127, // the system loader's own
};

} // namespace wallpaperx::we
