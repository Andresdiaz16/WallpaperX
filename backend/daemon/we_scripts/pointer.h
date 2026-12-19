// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The pointer over a screen's desktop, as scenes are told of it: what the Plasma plugin reports (SetOutputPointer), what
// the daemon holds of it until a scene's clock takes it, and what that scene's scripts are told.

#include <algorithm>
#include <array>
#include <cstddef>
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

// The states a pointer went through since they were last taken, as few as still tell every arrival, departure, press and
// release: the moves between two of those come to the last of them. `Over` has a `leftDown`. Past kMost the oldest go.
template <class Over> class PointerTrail {
public:
    static constexpr std::size_t kMost = 16;

    void add(const std::optional<Over>& next)
    {
        if (m_count > 0) {
            std::optional<Over>& last = m_states[m_count - 1];
            if (last.has_value() == next.has_value() && (!next || last->leftDown == next->leftDown)) {
                last = next;
                return;
            }
        }
        if (m_count == kMost) {
            std::shift_left(m_states.begin(), m_states.end(), 1);
            --m_count;
        }
        m_states[m_count++] = next;
    }
    std::span<const std::optional<Over>> states() const { return {m_states.data(), m_count}; }
    bool empty() const { return m_count == 0; }
    void clear() { m_count = 0; }

private:
    std::array<std::optional<Over>, kMost> m_states{};
    std::size_t m_count = 0;
};

} // namespace wallpaperx::we
