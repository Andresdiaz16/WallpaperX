// SPDX-License-Identifier: GPL-3.0-or-later

// SoundSpectrum (daemon/sound_spectrum.h) driven with made-up samples: what the scenes are given of the sound, left and right
// apart, nothing in silence, and nothing for sound too quiet to measure. The model's constants are not tested.

#include "daemon/sound_spectrum.h"
#include "tests/test_report.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <exception>
#include <numbers>
#include <string>
#include <vector>

namespace {

using wallpaperx::SoundSpectrum;
using wallpaperx::testing::check;
using Levels = wallpaperx::we::SoundLevels;

constexpr std::uint32_t kRate = 48000;
// One update every 50 ms, as the daemon's clock asks.
constexpr double kStep = 0.05;

std::vector<float> tone(double hertz, double amplitude, std::size_t at)
{
    std::vector<float> out(SoundSpectrum::windowFor(kRate));
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = float(amplitude * std::sin(2 * std::numbers::pi * hertz * double(at + i) / kRate));
    }
    return out;
}

float loudest(const std::array<float, Levels::kBands>& side)
{
    float most = 0;
    for (float level : side) most = std::max(most, level);
    return most;
}

bool allZero(const std::array<float, Levels::kBands>& side) { return loudest(side) == 0; }

// GOAL (P4.481): a tone on the left alone gives the left levels and the right none, the other way round too, and silence
//       afterwards brings both sides back to 0.
// WHY-THIS-SHAPE: each side is checked in both runs, so a spectrum that mixed the two, or gave both the same, fails one; the
//       silence is long enough (2 s) for a level to fall from any value the tone gave, so 0 is what it must reach.
// CONTROL (control_batch.sh, T62a, each held and restored green), backend/daemon/sound_spectrum.cpp: see each check below.
void sidesApart()
{
    SoundSpectrum spectrum;
    const std::vector<float> quiet(SoundSpectrum::windowFor(kRate), 0.0f);
    std::size_t at = 0;
    for (int i = 0; i < 20; ++i, at += 2400) spectrum.take(tone(440, 0.5, at), quiet, kRate, kStep);
    Levels levels = spectrum.take(tone(440, 0.5, at), quiet, kRate, kStep);
    // CONTROL: take() handing the left's samples to the right's hear() too -> "FAIL: a tone on the left alone gives the right no
    //       levels", "...on the right alone gives the right levels" and "...gives the left no levels...".
    check(loudest(levels.left) > 0.5f, "a tone on the left alone gives the left levels");
    check(allZero(levels.right), "a tone on the left alone gives the right no levels");
    for (int i = 0; i < 40; ++i, at += 2400) levels = spectrum.take(quiet, tone(440, 0.5, at), kRate, kStep);
    check(loudest(levels.right) > 0.5f, "a tone on the right alone gives the right levels");
    check(allZero(levels.left), "a tone on the right alone gives the left no levels, once the left's have fallen");
    // CONTROL: the level's fall per update made a hundredth of its rise (levels[b] - most * 0.01f) -> "FAIL: two seconds of
    //       silence bring every level on both sides back to 0".
    for (int i = 0; i < 40; ++i) levels = spectrum.take(quiet, quiet, kRate, kStep);
    check(allZero(levels.left) && allZero(levels.right) && levels.silent(), "two seconds of silence bring every level on both sides back to 0");
}

// GOAL (P4.482): sound above the silence threshold but too quiet to set a reference, coming after silence, gives no level: a
//       scene does not jump at a near-silent hiss after a pause.
// WHY-THIS-SHAPE: a 50 Hz tone at 1.2e-4 is louder than HeardSound::kSilence, so it is analysed (it is not dropped as silence),
//       while its weighted band stays under the 1e-4 a first reference needs; a check that the hiss was analysed at all is the
//       control: with the `reference > 0` guard gone the same input drives the levels up, which only analysed input can.
// CONTROL: backend/daemon/sound_spectrum.cpp hear(): `&& reference > 0` removed from the ratio -> "FAIL: near-silence after
//       silence gives no level on either side (largest 40.000000)".
// COVERAGE-ASSERT: 40 updates of the hiss (2 s), a fixed count in the source.
void nearSilence()
{
    SoundSpectrum spectrum;
    const std::vector<float> quiet(SoundSpectrum::windowFor(kRate), 0.0f);
    for (int i = 0; i < 20; ++i) spectrum.take(quiet, quiet, kRate, kStep);
    float most = 0;
    std::size_t at = 0;
    for (int i = 0; i < 40; ++i, at += 2400) {
        const std::vector<float> hiss = tone(50, 1.2e-4, at);
        const Levels& levels = spectrum.take(hiss, hiss, kRate, kStep);
        most = std::max({most, loudest(levels.left), loudest(levels.right)});
    }
    check(most == 0, ("near-silence after silence gives no level on either side (largest " + std::to_string(most) + ")").c_str());
}

}  // namespace

int main()
{
    wallpaperx::testing::g_testName = "sound_spectrum_test";
    try {
        sidesApart();
        nearSilence();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++wallpaperx::testing::g_failures;
    }
    if (wallpaperx::testing::reportCheckFailures()) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
