// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The user's Wallpaper Engine items that use things WallpaperX does not do yet: the one list shared
// by we_compat, we_scene, we_shader and we_render's "real-items" entries. A row goes when what it
// needs is built; an item that fails through a fault of ours gets no row.

#include "tests/test_report.h"

#include <array>
#include <cstdio>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace wallpaperx::testing {

// What is refused: the whole scene, a texture or a shader named in the row, or the drawn picture.
enum class Refused { Scene, Texture, Shader, Picture };

struct KnownRealItem {
    std::string_view item;
    Refused kind;
    std::string_view what;   // the texture's file or the shader's name; empty for a scene or picture
    std::string_view reason; // part of the program's own words, without sizes or counts
};

constexpr std::string_view kVideoTexture = "bytes, where its format needs"; // an MP4 in a .tex

constexpr auto kKnownRealItems = std::to_array<KnownRealItem>({
    // AbyssGaming [岚玉]: keyframes of mode "mirror"
    {"3653641024", Refused::Scene, "", "origin has an animation whose mode is neither loop nor single"},
    // 实时太阳系 Live Solar System - SYKM
    {"3662790108", Refused::Scene, "", "it has no orthographic canvas, and perspective scenes are not read"},
    // Ender 2B NieR : Automata WUHD (4K): the fragment stage takes a wider v_TexCoord than the vertex stage gives
    {"3257043844", Refused::Shader, "effects/t2", "gives the stages' v_TexCoord different types"},
    // 塔露拉——雪地
    {"3833368980", Refused::Texture, "materials/塔露拉-明日方舟.tex", kVideoTexture},
    // 明日方舟国度ep 多场景切换 （b站 隔壁老天呀）: every visible layer is a video, so nothing is drawn
    {"3842760548", Refused::Texture, "materials/国度_出场.tex", kVideoTexture},
    {"3842760548", Refused::Texture, "materials/国度_坍缩.tex", kVideoTexture},
    {"3842760548", Refused::Texture, "materials/国度_坍缩出场.tex", kVideoTexture},
    {"3842760548", Refused::Texture, "materials/国度_正常.tex", kVideoTexture},
    {"3842760548", Refused::Texture, "materials/国度_燃烧.tex", kVideoTexture},
    {"3842760548", Refused::Texture, "materials/国度_燃烧入场.tex", kVideoTexture},
    {"3842760548", Refused::Picture, "", "one flat colour"},
});

// Holds one run's failures against the list. The test says what it graded of each item it found, so
// a row for an item the user no longer has, or for a kind another entry grades, is passed over.
// GOAL: a failure passes only while the list has that very thing refused for that reason; and a row
//       whose item is here and no longer fails turns the run red, so the list can only shrink.
// WHY-THIS-SHAPE: rows name the thing refused, not the item alone: one row per item would let a new
//       fault in a listed item pass, and one of its six videos start to work unseen.
// CONTROL: on this list, 2026-12-16 (T58a), all four real-items entries run on each, then restored
//       green: the first Scene, Texture, Shader and Picture rows removed -> all four red, each on its
//       own check, "... is not in known_real_items.h"; the same rows' reasons changed -> all four red,
//       "... is in known_real_items.h for another reason"; a row of each kind added for an item that
//       works -> all four red, "FAIL: every real item known to fail still fails", while the row added
//       with them for an item that is not in the library was not named.
class KnownFailures {
public:
    // That `item` was found and whatever of it is of `kind` was graded to the end.
    void graded(Refused kind, std::string_view item) { m_graded.emplace(kind, item); }

    // Whether this failure is on the list for this reason. Prints it either way.
    bool holds(Refused kind, std::string_view item, std::string_view what, std::string_view reason)
    {
        const char* verdict = "is not in known_real_items.h";
        bool known = false;
        for (std::size_t i = 0; i < kKnownRealItems.size(); ++i) {
            const KnownRealItem& row = kKnownRealItems[i];
            if (row.item != item || row.kind != kind || row.what != what) continue;
            m_failed.insert(i);
            known = known || reason.find(row.reason) != std::string_view::npos;
            verdict = known ? "is known" : "is in known_real_items.h for another reason";
        }
        std::fprintf(stderr, "  %s: %s%s%s -- this failure %s\n", std::string(item).c_str(), std::string(what).c_str(),
                     what.empty() ? "" : ": ", std::string(reason).c_str(), verdict);
        return known;
    }

    // Last, once every item has been graded.
    void checkAllStillFail() const
    {
        bool all = true;
        for (std::size_t i = 0; i < kKnownRealItems.size(); ++i) {
            const KnownRealItem& row = kKnownRealItems[i];
            if (m_failed.contains(i) || !m_graded.contains({row.kind, std::string(row.item)})) continue;
            all = false;
            std::fprintf(stderr, "  %s: %s no longer fails with \"%s\": take its row out of known_real_items.h\n",
                         std::string(row.item).c_str(),
                         row.what.empty() ? (row.kind == Refused::Scene ? "the scene" : "the picture") : std::string(row.what).c_str(),
                         std::string(row.reason).c_str());
        }
        check(all, "every real item known to fail still fails");
        std::printf("%s: real items: %zu rows of known_real_items.h failed\n", g_testName, m_failed.size());
    }

private:
    std::set<std::pair<Refused, std::string>> m_graded;
    std::set<std::size_t> m_failed;
};

} // namespace wallpaperx::testing
