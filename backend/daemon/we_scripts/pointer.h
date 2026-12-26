// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The pointer over a screen's desktop, as scenes are told of it: what the Plasma plugin reports (SetOutputPointer), what
// the daemon holds of it until a scene's clock takes it, and what that scene's scripts are told.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace wallpaperx::we {

// Where it is in fractions of the screen, x right and y down, and whether the left button is down.
struct PointerOver {
    double x = 0.5;
    double y = 0.5;
    bool leftDown = false;
    bool operator==(const PointerOver&) const = default;
};
// Nothing: away from the desktop -- over a window, on another screen, or gone -- which leaves no button down.
using Pointer = std::optional<PointerOver>;

// What a renderer knows of the pointer, for the one that goes on in its place (SceneRenderer::goOnFrom()).
struct PointerKept {
    // Where it last was over the screen, as fractions of it; and what the renderer was last told.
    std::array<double, 2> at{0.5, 0.5};
    Pointer told;
    // A press no frame has shown.
    bool pressDue = false;
    // Not told of it since: SceneRenderer::pointerStood().
    bool stood = true;
    void stand()
    {
        stood = true;
        pressDue = false;
    }
    std::uint64_t revision = 0;
    // Where the camera parallax is and where it eases to, each way -1 to 1 from the middle, y up; nothing where the scene has none.
    struct Camera {
        std::array<double, 2> at{};
        std::array<double, 2> aim{};
    };
    std::optional<Camera> camera;
};

// The states a pointer went through since they were last taken, in order: every arrival, departure, press and release where
// it happened, and after each the last of the moves that followed it. `Over` has a `leftDown`. At kMost, room is made by
// dropping the oldest move, else the oldest whole excursion that comes back to where it began -- a press with its release, or a
// departure with its return -- so that a press is never kept without its release, nor the other way round.
template <class Over> class PointerTrail {
public:
    static constexpr std::size_t kMost = 16;

    void add(const std::optional<Over>& next)
    {
        if (m_count > 0 && kindOf(m_states[m_count - 1]) == kindOf(next) && (!next || isMove(m_count - 1))) {
            m_states[m_count - 1] = next;
            return;
        }
        if (m_count == kMost) makeRoom();
        m_states[m_count++] = next;
    }
    std::span<const std::optional<Over>> states() const { return {m_states.data(), m_count}; }
    bool empty() const { return m_count == 0; }
    void clear()
    {
        m_count = 0;
        m_taken.reset();
    }
    void dropFirst()
    {
        if (m_count == 0) return;
        m_taken = kindOf(m_states[0]);
        erase(0, 1);
    }

private:
    enum class Kind { Away, Up, Down };
    static Kind kindOf(const std::optional<Over>& state) { return !state ? Kind::Away : state->leftDown ? Kind::Down : Kind::Up; }
    // The same kind as the state before it, the first's being the last taken: no arrival, departure, press or release.
    bool isMove(std::size_t i) const
    {
        const std::optional<Kind> before = i > 0 ? std::optional(kindOf(m_states[i - 1])) : m_taken;
        return before == kindOf(m_states[i]);
    }
    void erase(std::size_t from, std::size_t to)
    {
        std::shift_left(m_states.begin() + std::ptrdiff_t(from), m_states.begin() + std::ptrdiff_t(m_count), std::ptrdiff_t(to - from));
        m_count -= to - from;
    }
    // Once full there is always an excursion: of 16 states no two neighbours both down, a kind other than down comes back.
    void makeRoom()
    {
        for (std::size_t i = 0; i < m_count; ++i) {
            if (isMove(i)) return erase(i, i + 1);
        }
        for (std::size_t i = 1; i < m_count; ++i) {
            const Kind from = kindOf(m_states[i - 1]);
            if (from == Kind::Down) continue;
            for (std::size_t back = i + 1; back < m_count; ++back) {
                // The state it comes back with is then a move.
                if (kindOf(m_states[back]) == from) return erase(i, back);
            }
        }
        erase(0, 1);
    }

    std::array<std::optional<Over>, kMost> m_states{};
    std::size_t m_count = 0;
    // The kind of the last state dropFirst() took; nothing for not known.
    std::optional<Kind> m_taken;
};

} // namespace wallpaperx::we
