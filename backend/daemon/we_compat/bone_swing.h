// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// How a puppet's bone swings: the settings a .mdl gives it beside its place, as Wallpaper Engine's Bone Constraints dialog makes them.

#include <array>
#include <cstddef>
#include <optional>
#include <string_view>

namespace wallpaperx::we {

struct BoneSwing {
    // Its turn or its place, held back where its animation takes it.
    struct Motion {
        // About or along x, y and z.
        std::array<bool, 3> axes{false, false, true};
        // Per second squared, 0 for a rigid bone; and per second.
        double stiffness = 0;
        double friction = 0;
        // How much of what its animation or its parents do it stays behind of: 0 to 1.
        double inertia = 0;
        bool operator==(const Motion&) const = default;
    };
    // By itself. Neither for a rope.
    std::optional<Motion> turn;
    std::optional<Motion> move;
    // The furthest it moves.
    double furthest = 0;
    // Pulled down by gravity of its own: which way in the scene, and how strongly.
    struct Pull {
        std::array<double, 3> direction{0, -1, 0};
        double mass = 0;
        bool operator==(const Pull&) const = default;
    };
    std::optional<Pull> pull;
    // Which way its tip lies, against its only child or its x axis; and how far, 0 for as far as its child.
    std::array<double, 3> forward{1, 0, 0};
    double size = 0;
    // The least and most it turns, in radians, about each axis.
    std::optional<std::array<std::array<double, 3>, 2>> limits;
    // The strongest anything turns it.
    std::optional<double> mostTorque;

    // It is the end of a rope of the bones above it.
    struct Rope {
        std::size_t bones = 0;
        bool stretches = true;
        bool freeEnd = false;
        // How strongly the scene's gravity pulls it, 0 for not at all.
        double mass = 0;
        double friction = 0;
        bool operator==(const Rope&) const = default;
    };
    std::optional<Rope> rope;
    bool operator==(const BoneSwing&) const = default;
};

struct BoneSettings {
    // Nothing for a bone that only its animation moves.
    std::optional<BoneSwing> swing;
    // They ask for something that is not done, or not understood.
    bool leftOut = false;
    // It is of a limb with inverse kinematics. No file seen has one, so neither what it reaches for nor whether its
    // animations hold its movement already is known.
    bool reaches = false;
};

// Every number read is finite and within what PuppetSwing holds steady at.
BoneSettings readBoneSettings(std::string_view json);

} // namespace wallpaperx::we
