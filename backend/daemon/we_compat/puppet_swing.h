// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The bones of a puppet that swing (BoneSwing), running: hair, ropes and capes that stay behind what moves them, spring back and hang down.
// Each keeps only how far it is off where its animation has it, and how fast that changes; its place follows from both.
//
// Time is gone in steps of kStep whatever the frames are, what moves the bones going evenly from one frame to the next, and what is left up to
// a frame is gone for that frame alone: so the motion is the same at any rate. A spring with its friction is gone exactly over each step, so no
// stiffness makes it run away.

#include "puppet.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace wallpaperx::we {

// Which bones of a skeleton swing: what PuppetSwing moves, and what the wallpaper is told of as not done, are both this.
struct SwingPlan {
    struct Rope {
        // From the first down to its end, two or more.
        std::vector<std::size_t> bones;
        // The first is a bone of a rope before it in `ropes`, which has it: this one only hangs from there.
        bool hung = false;
    };
    // Those that swing by themselves.
    std::vector<std::size_t> free;
    std::vector<Rope> ropes;
    // Some bone asks to swing in a way that the above does not have it do.
    bool leftOut = false;

    bool swings() const { return !free.empty() || !ropes.empty(); }
};
// Of bones whose parents come before them.
SwingPlan swingPlan(std::span<const PuppetBone> bones);

class PuppetSwing {
public:
    static constexpr double kStep = 1.0 / 120;

    explicit PuppetSwing(std::vector<PuppetBone> bones);
    const std::vector<PuppetBone>& bones() const { return m_bones; }
    // Whether some rope hangs in the scene's Air, by which nothing else goes.
    bool hangs() const { return !m_ropes.empty(); }

    // The gravity and wind of a scene, its strengths as Scene::Physics has them.
    struct Air {
        // In units per second squared for each of a rope's mass; and which way the wind blows, in units per second.
        std::array<double, 3> gravity{};
        std::array<double, 3> wind{};
        bool operator==(const Air&) const = default;
    };
    static Air airOf(const std::array<double, 3>& gravityDirection, double gravityStrength, bool windOn, const std::array<double, 3>& windDirection, double windStrength);

    // What moves them at a moment of the scene.
    struct Drive {
        double seconds = 0;
        // Where the puppet lies in the scene, but for how a screen sees it.
        PuppetMatrix layer{};
        // Each bone's place in its parent's space, or the root's in the puppet's, as its animations have it.
        std::span<const PuppetMatrix> local;
        // Some animation layer plays or stands on it, which ropes run by.
        bool animated = false;
        Air air;
    };
    // Brings them to that moment, and gives the places its swinging bones take instead: swung() of every bone.
    // At the first, or after more than kLongestGap without one, they hang as they come to rest there. Within that before the last given, as where
    // screens take turns with one, they stand as they were then; further before it they begin anew.
    // False where they only stand as they were.
    bool advance(const Drive& drive);
    // Whether it has had a moment to stand at: until then swung() holds no places.
    bool begun() const { return m_was.has_value(); }
    // What scripts can do to a bone.
    struct Yields {
        // By the first of them, those that are reset with it: itself alone, or its whole rope. Nothing for one that does not swing.
        std::optional<std::size_t> resetWith;
        // What a push can make faster: its place, and its turn about each axis; and whether only while the drive is `animated`.
        bool moves = false;
        std::array<bool, 3> turns{};
        bool byAnimation = false;
    };
    Yields yields(std::size_t bone) const;
    bool swings(std::size_t bone) const { return m_moved[bone].kind != Moved::Kind::Held; }
    // What scripts do to them, after advance(): what moves nothing wakes nothing. `places`: every bone's in its parent's space as the frame shows
    // them, those that scripts set among them.
    // It is at its one of `places` instead, and goes on from there as fast as it was going: the spring of one that is held pulls on.
    void hold(std::size_t bone, std::span<const PuppetMatrix> places);
    // Faster by so much: along a way of the scene, in units a second, and about its parent's axes, in radians a second.
    void push(std::size_t bone, const std::array<double, 3>& way, const std::array<double, 3>& turn, std::span<const PuppetMatrix> places);
    // Those bones, each with its whole rope, at rest where the animation has them, from this frame on: right after its advance(), and before any push or
    // hold, which then counts. What hangs from them goes along, swinging as it did. Where no other bone swings, the jump of a layer that they were still
    // to come after is over too; else it goes on, as the others are still in it. Once more with another place of a bone that does not swing, it lays what
    // hangs from that there.
    void reset(std::span<const std::size_t> bones, const Drive& drive);
    // No frame shows them, so the changes from here on are not given to advance(): if they last, the bones hang as they come to rest there.
    void unseen() { m_resting = false; }
    // In its parent's space, as advance() left it.
    std::span<const PuppetMatrix> swung() const { return m_swung; }

    // Nothing moves until the drive does: every frame from here on is as the last.
    bool resting() const { return m_resting; }
    double time() const { return m_was ? m_was->seconds : 0; }

    static constexpr double kLongestGap = 1;

private:
    using Vec = std::array<double, 3>;

    // How far a bone's turn or place is off along each axis, and how fast that changes.
    struct Off {
        Vec by{};
        Vec speed{};
    };
    // Turns about x, then y, then z, as a pose does.
    class Turned {
    public:
        Turned() = default;
        explicit Turned(const Vec& angles);
        Vec operator()(Vec v) const;
        // The matrix with its axes turned, where it is.
        PuppetMatrix axesOf(PuppetMatrix m) const;

    private:
        Vec m_cosines{1, 1, 1};
        Vec m_sines{};
    };
    struct Free {
        std::size_t bone = 0;
        // Where its tip lies in its own space.
        Vec tip{};
        // How far from it the picture it moves may reach.
        double reach = 0;
        Off turn;
        Off move;
        // By `turn`.
        Turned turned;
        // What it hung from at the end of the last step: that in the scene, and in its space where the animation has the bone, where it is, its tip
        // from there but for `turn`, and the way it is pulled.
        struct Aim {
            PuppetMatrix above{};
            Vec rest{};
            Vec at{};
            Vec tip{};
            Vec pull{};
        };
        Aim was;
    };
    // Of one part of a rope: what is right of the diagonal and what is asked for, as elimination leaves them; and its pull so far.
    struct Row {
        double beside = 0;
        double asked = 0;
        double pull = 0;
    };
    struct Rope {
        SwingPlan::Rope of;
        // Of each of its bones, in the scene; empty until its first step, and where its numbers would not bear one.
        std::vector<Vec> place;
        std::vector<Vec> speed;
        // For one step: how long each part is, and the working room of straighten().
        std::vector<double> length;
        std::vector<Vec> before;
        std::vector<Vec> ways;
        std::vector<Row> rows;

        // The first of `of.bones` that is its own to place.
        std::size_t own() const { return of.hung ? 1 : 0; }
    };
    // What pulls each loose part of a rope, in units per second squared: always, and by the gust.
    struct Pulls {
        Vec steady{};
        Vec gusty{};
    };
    // What the bone at a place in m_order is: placed as its animation has it, by itself, or as the first of a rope's own, with the rest of it.
    struct Moved {
        enum class Kind { Held, Free, Rope };
        Kind kind = Kind::Held;
        std::size_t index = 0;
        bool operator==(const Moved&) const = default;
    };
    // The drive as it last was, by which the next steps go.
    struct Was {
        double seconds = 0;
        PuppetMatrix layer{};
        std::vector<PuppetMatrix> local;
        bool animated = false;
        Air air;
    };
    struct Step;

    // All but its time.
    void take(const Drive& drive);
    void begin(const Drive& drive);
    void settle(const Drive& drive);
    void rest();
    void step(const Step& step);
    // `above`: what it hangs from, in the scene.
    void stepFree(Free& free, const Step& step, const PuppetMatrix& above);
    void stepRope(Rope& rope, const Step& step, const PuppetMatrix& above);
    // As it hangs from `above`, whose inverse is `back`, where its animation has it at `local`.
    Free::Aim aimOf(const Free& free, const PuppetMatrix& above, const std::optional<PuppetMatrix>& back, const PuppetMatrix& local) const;
    // Its bones' m_aims, local(bone) being where the animation has each in its parent's space; and their m_scene by those and its places.
    template <class Local> void aim(const Rope& rope, const PuppetMatrix& above, Local&& local);
    void hang(const Rope& rope, bool animated);
    const BoneSwing::Rope& settingsOf(const Rope& rope) const { return *m_bones[rope.of.bones.back()].swing->rope; }
    // Its loose parts are place[1] to place[looseOf()]: neither what it hangs from nor an end that is held.
    std::size_t looseOf(const Rope& rope) const { return rope.of.bones.size() - (settingsOf(rope).freeEnd ? 1 : 2); }
    // Nothing for one without loose parts.
    Pulls pullsOn(const Rope& rope, const Air& air) const;
    // Moves the rope's places so that each part has its length, or as near to it as it stretches.
    void straighten(Rope& rope, double give, bool endHeld, int times);
    // Into m_swung: place() all but the bones of ropes that run, show() those too, by m_scene.
    void place(std::span<const PuppetMatrix> local);
    void show(std::span<const PuppetMatrix> local);
    static PuppetMatrix swungFrom(const Free& free, const PuppetMatrix& local);
    bool still(const Drive& drive) const;
    bool sound() const;
    // Where the bones' scene has it, or what the roots hang from for none.
    PuppetMatrix sceneOf(std::optional<std::size_t> bone, std::span<const PuppetMatrix> places) const;
    // Which place of the rope the bone is, where that is one a script can move: none of a rope that is not run.
    std::optional<std::size_t> looseAt(const Rope& rope, std::size_t bone) const;
    // Calls of(its Free or Rope) as it is now, and as the next frame goes on from.
    template <class Change> void change(std::size_t bone, Change&& of);

    std::vector<PuppetBone> m_bones;
    std::vector<Free> m_free;
    std::vector<Rope> m_ropes;
    // Those that swing and whatever they hang from, parents first; those of a rope at the first of its own.
    struct Placed {
        std::size_t bone = 0;
        Moved moved;
    };
    std::vector<Placed> m_order;
    // By bone.
    std::vector<Moved> m_moved;
    std::optional<Was> m_was;
    // Where the bones take the layer to be, which comes after it a little; and where the drive had it then.
    PuppetMatrix m_layer{};
    PuppetMatrix m_driven{};
    // What the above and the bones were after the last whole step, from which the next frame goes on; they themselves are as of the last frame.
    // None while they rest, which can last any time: what ends a rest goes on from that frame.
    struct Stepped {
        double seconds = 0;
        std::vector<Free> free;
        std::vector<Rope> ropes;
        PuppetMatrix layer{};
        PuppetMatrix driven{};
    };
    std::optional<Stepped> m_stepped;
    std::vector<PuppetMatrix> m_swung;
    // Each bone's place in the scene during a step, of those in m_order.
    std::vector<PuppetMatrix> m_scene;
    // The same of a rope's bones as the animations have them, but for what the rope they are of hangs from.
    std::vector<PuppetMatrix> m_aims;
    // What pulls each loose part of the rope in hand, for one step.
    std::vector<Vec> m_pulled;
    // The most anything still moved in the last step, in units a second and per second squared.
    double m_speed = 0;
    double m_pace = 0;
    bool m_resting = false;
};

// Those of a scene, by their layers' ids, held apart from what draws them so that another renderer of the same scene goes on with them.
struct SceneSwings {
    std::map<std::int64_t, std::shared_ptr<PuppetSwing>> puppets;

    // The latest scene time any of them stands at.
    double time() const;
};

} // namespace wallpaperx::we
