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
// CONTROL (control_batch.sh, T62a, re-run T65a on the new reference rule, each held and restored green),
//       backend/daemon/sound_spectrum.cpp: see each check below.
void sidesApart()
{
    SoundSpectrum spectrum;
    const std::vector<float> quiet(SoundSpectrum::windowFor(kRate), 0.0f);
    std::size_t at = 0;
    for (int i = 0; i < 20; ++i, at += 2400) spectrum.take(tone(440, 0.5, at), quiet, kRate, kStep);
    Levels levels = spectrum.take(tone(440, 0.5, at), quiet, kRate, kStep);
    // CONTROL: take() handing the left's samples to the right's hear() too -> "FAIL: a tone on the left alone gives the right no
    //       levels" and "...on the right alone gives the right levels".
    check(loudest(levels.left) > 0.5f, "a tone on the left alone gives the left levels");
    check(allZero(levels.right), "a tone on the left alone gives the right no levels");
    for (int i = 0; i < 40; ++i, at += 2400) levels = spectrum.take(quiet, tone(440, 0.5, at), kRate, kStep);
    check(loudest(levels.right) > 0.5f, "a tone on the right alone gives the right levels");
    check(allZero(levels.left), "a tone on the right alone gives the left no levels, once the left's have fallen");
    // CONTROL: the level's fall per update made a hundredth of its rise (levels[b] - most * 0.01f) -> "FAIL: two seconds of
    //       silence bring every level on both sides back to 0", and "...gives the left no levels, once the left's have fallen".
    for (int i = 0; i < 40; ++i) levels = spectrum.take(quiet, quiet, kRate, kStep);
    check(allZero(levels.left) && allZero(levels.right) && levels.silent(), "two seconds of silence bring every level on both sides back to 0");
}

// GOAL (P4.482): sound above the silence threshold but too quiet to set a reference, coming after silence, gives no level: a
//       scene does not jump at a near-silent hiss after a pause.
// WHY-THIS-SHAPE: a 50 Hz tone at 1.2e-4 is louder than HeardSound::kSilence, so it is analysed (it is not dropped as silence),
//       while its weighted band stays under the 1e-4 a first reference needs; a check that the hiss was analysed at all is the
//       control: with the `reference > 0` guard gone the same input drives the levels up, which only analysed input can.
// CONTROL: backend/daemon/sound_spectrum.cpp hear(): `&& reference > 0` removed from the ratio -> "FAIL: near-silence after
//       silence gives no level on either side (largest 40.000000)"; re-run T65a, same line.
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

// Bin k of the analysis is k times this (sound_spectrum.h: 22.97 Hz apart). Each tone below sits on a bin, in the group named.
constexpr double kBinHertz = 48000.0 / 2090;
constexpr double kBassHertz = 4 * kBinHertz;     // bin 4, band 3, group 0
constexpr double kMiddleHertz = 20 * kBinHertz;  // bin 20, band 19, group 2
constexpr double kTrebleHertz = 150 * kBinHertz; // bin 150, band 44, group 5
// What a full-scale sine reads at those bands, before the reference (sound_spectrum.cpp kWeights): the amplitudes below are
// a band's value over these, so the mixes say how loud each group is.
constexpr double kBassWeight = 0.60021, kMiddleWeight = 0.99859, kTrebleWeight = 5.27576;

struct Part {
    double hertz;
    double amplitude;
};

std::vector<float> mix(std::initializer_list<Part> parts, std::size_t at)
{
    std::vector<float> out(SoundSpectrum::windowFor(kRate), 0.0f);
    for (const Part& part : parts) {
        const std::vector<float> one = tone(part.hertz, part.amplitude, at);
        for (std::size_t i = 0; i < out.size(); ++i) out[i] += one[i];
    }
    return out;
}

float groupPeak(const std::array<float, Levels::kBands>& side, std::size_t group)
{
    return *std::max_element(side.begin() + std::ptrdiff_t(group * 8), side.begin() + std::ptrdiff_t(group * 8 + 8));
}

// A steady mix for 8 s, long enough for every reference to settle from the first one, then each group's tallest bar averaged
// over the next 2 s, the left side.
std::array<float, 8> settledPeaks(std::initializer_list<Part> parts)
{
    SoundSpectrum spectrum;
    std::size_t at = 0;
    for (int i = 0; i < 160; ++i, at += 2400) {
        const std::vector<float> sound = mix(parts, at);
        spectrum.take(sound, sound, kRate, kStep);
    }
    std::array<float, 8> sum{};
    constexpr int kMeasured = 40;
    for (int i = 0; i < kMeasured; ++i, at += 2400) {
        const std::vector<float> sound = mix(parts, at);
        const Levels& levels = spectrum.take(sound, sound, kRate, kStep);
        for (std::size_t g = 0; g < 8; ++g) sum[g] += groupPeak(levels.left, g);
    }
    for (float& s : sum) s /= kMeasured;
    return sum;
}

// GOAL (P4.503): in a bright mix, where two higher groups are each louder than the bass and only one of them is the loudest
//       anywhere, both higher groups' bars stand at least as tall as the bass's.
// WHY-THIS-SHAPE: the mix has to have a higher group loud but not loudest (treble at 0.75 of the middle, bass at 0.5): with a
//       single loud treble tone, the loudest group reads 1 under the removed rule too and the check could not fail. All three
//       settle near 1 (measured 0.990, 0.995, 0.995 averaged over 2 s), so "as tall" allows 3 % for the block-to-block wobble;
//       the removed rule puts the treble at 0.75, far outside it.
//       The loudest, middle group is printed in the message but not compared: the removed rule left it at 1 as well.
// CONTROL: backend/daemon/sound_spectrum.cpp hear(): the removed P4-34L rule put back (groups 2 and up head for
//       min(loudest / 0.395584, top)) -> "FAIL: a bright mix's treble group stands at least as tall as its bass (bass 0.990091,
//       middle 0.994864, treble 0.745306)". The bass's own guard: kFloor[0] set to 1 -> "FAIL: a bright mix's bass reads at
//       all... (bass 0.497048...)".
void brightMix()
{
    const auto peaks = settledPeaks({{kBassHertz, 0.2 / kBassWeight},
                                     {kMiddleHertz, 0.4 / kMiddleWeight},
                                     {kTrebleHertz, 0.3 / kTrebleWeight}});
    const std::string read = " (bass " + std::to_string(peaks[0]) + ", middle " + std::to_string(peaks[2]) + ", treble " +
                             std::to_string(peaks[5]) + ")";
    constexpr float kWobble = 0.97f;
    check(peaks[0] > 0.5f, ("a bright mix's bass reads at all, so the comparison below means something" + read).c_str());
    check(peaks[5] >= kWobble * peaks[0], ("a bright mix's treble group stands at least as tall as its bass" + read).c_str());
}

// GOAL (P4.504): with a higher group loudest, bass a fifth as loud reads clearly, and taller than a treble group exactly as
//       quiet next to the loudest: the bass is read against its own, lower share of the loudest band.
// WHY-THIS-SHAPE: bass and treble at the same 0.2 of the loudest, so the only thing setting them apart is each group's share;
//       comparing the bass to a fixed height alone would pass with the bass read on the shared share. The 0.4 and 1.1 bounds
//       sit between the model (about 0.61, and 1.2 times the treble) and each break below, not at the measured numbers.
// CONTROL: backend/daemon/sound_spectrum.cpp kFloor[0] set to 1 (bass read against the loudest anywhere) -> "FAIL: with a
//       higher group loudest, bass a fifth as loud reads clearly (bass 0.200029, treble 0.505333)". kFloor[0] set to 0.395584,
//       the others' share -> "FAIL: ... bass reads taller than treble equally far below the loudest (bass 0.505681, treble
//       0.505333)". Unbroken: bass 0.613, treble 0.505.
void bassReads()
{
    const auto peaks = settledPeaks({{kBassHertz, 0.08 / kBassWeight},
                                     {kMiddleHertz, 0.4 / kMiddleWeight},
                                     {kTrebleHertz, 0.08 / kTrebleWeight}});
    const std::string read = " (bass " + std::to_string(peaks[0]) + ", treble " + std::to_string(peaks[5]) + ")";
    check(peaks[0] >= 0.4f, ("with a higher group loudest, bass a fifth as loud reads clearly" + read).c_str());
    check(peaks[5] > 0 && peaks[0] >= 1.1f * peaks[5],
          ("with a higher group loudest, bass reads taller than treble equally far below the loudest" + read).c_str());
}

// GOAL (P4.505): a scene asking for 64 bars shows its end bars shorter than the 32 and 16 rows show the same sound, each from
//       its own band's level, the two ends alike, and every bar outside the outer eight on each side at full height.
// WHY-THIS-SHAPE: two inputs. All levels 1, for the comparison with the 32 and 16 rows, which take the loudest of a span and
//       so read 1 everywhere; and levels that differ per band, so a 64-row bar read from its neighbour's level fails. The
//       factors' own values are not checked, only that the ends are shorter, not hidden (at least half), and grow inward.
// CONTROL: backend/daemon/we_scripts/sound_levels.h band(): the factor not applied -> "FAIL: the 64 row's end bars are shorter
//       than the 32 and 16 rows'"; the middle factor 0.95 -> "FAIL: the 64 row's bars outside the outer eight ... full height";
//       only the low end shortened -> "FAIL: the 64 row's two ends are shortened alike"; a bar read from the next band's
//       level -> "FAIL: each of the 64 row's bars is its own band's level shortened..."; the outer two factors swapped (0.9 at
//       the ends, 0.8 inside) and, apart, the ends at 0.3 -> "FAIL: the 64 row's end bars grow toward the middle...".
void endBars()
{
    std::array<float, Levels::kBands> ones{};
    ones.fill(1.0f);
    std::array<float, Levels::kBands> ramp{};
    for (std::size_t b = 0; b < Levels::kBands; ++b) ramp[b] = 0.5f + float(b) / 128;
    std::array<float, Levels::kBands> factor{};
    bool middleFull = true, ownLevel = true, alike = true, inward = true, visible = true;
    for (std::size_t b = 0; b < Levels::kBands; ++b) {
        const float bar = Levels::band(ones, 64, b);
        const bool rowsAgree = Levels::band(ones, 32, b / 2) == 1.0f && Levels::band(ones, 16, b / 4) == 1.0f;
        if (b >= 8 && b < 56 && (bar != 1.0f || !rowsAgree)) middleFull = false;
        factor[b] = bar;
        if (Levels::band(ramp, 64, b) != ramp[b] * bar) ownLevel = false;
        if (bar < 0.5f) visible = false;
    }
    for (std::size_t b = 0; b < 8; ++b) {
        if (factor[b] != factor[Levels::kBands - 1 - b]) alike = false;
        if (b > 0 && factor[b] < factor[b - 1]) inward = false;
    }
    check(factor[0] < 1.0f && factor[Levels::kBands - 1] < 1.0f, "the 64 row's end bars are shorter than the 32 and 16 rows'");
    check(middleFull, "the 64 row's bars outside the outer eight on each side are at full height, as the 32 and 16 rows'");
    check(alike, "the 64 row's two ends are shortened alike");
    check(inward && visible, "the 64 row's end bars grow toward the middle and none is shown at under half height");
    check(ownLevel, "each of the 64 row's bars is its own band's level shortened, not a neighbour's");
}

}  // namespace

int main()
{
    wallpaperx::testing::g_testName = "sound_spectrum_test";
    try {
        sidesApart();
        nearSilence();
        brightMix();
        bassReads();
        endBars();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++wallpaperx::testing::g_failures;
    }
    if (wallpaperx::testing::reportCheckFailures()) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
