// SPDX-License-Identifier: GPL-3.0-or-later

#include "sound_spectrum.h"

#include "audio/heard_sound.h"

extern "C" {
#include <libavutil/mem.h>
#include <libavutil/tx.h>
}

#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <new>
#include <numbers>

namespace wallpaperx {

namespace {

constexpr std::size_t kBands = we::SoundLevels::kBands;

// At 48 kHz: the samples read, and the transform they are read at, the rest of it silence. Scaled at other rates.
constexpr double kSamples = 1393;
constexpr double kLength = 2090;
constexpr double kMeasuredRate = 48000;
// Bins 1 to kBins reach the bands, up to 14.7 kHz.
constexpr std::size_t kBins = 640;

// Wallpaper Engine updated 20 times a second where measured; the steps below are its per update, made per second.
constexpr double kUpdates = 20;
constexpr double kRise = 0.014619 * kUpdates;
constexpr double kFall = 0.007220 * kUpdates;
constexpr double kLevelStep = 1.0 * kUpdates;
// What a reference heads for: its group's loudest band, or this share of the loudest anywhere where that is more. The bass
// group's is lower: with a higher group loudest, Wallpaper Engine's bass reads about 1.25 times what the shared one gives.
constexpr std::array kFloor{0.326312, 0.395584, 0.395584, 0.395584, 0.395584, 0.395584, 0.395584, 0.395584};
// References all at 0 are set to this times the loudest band, once one is louder than kAudible.
constexpr double kFirst = 1.0438;
constexpr double kAudible = 1e-4;
// Longer between two updates is the analysis standing still, as Wallpaper Engine's does with the wallpaper paused.
constexpr double kLongestStep = 0.1;

// Per band, what its largest bin is multiplied by; a full-scale sine on a bin is 1 before it.
constexpr std::array<float, kBands> kWeights{
    0.59892f, 0.59487f, 0.59500f, 0.60021f, 0.61345f, 0.61326f, 0.63606f, 0.64023f,
    0.74457f, 0.76417f, 0.78638f, 0.79662f, 0.83543f, 0.84536f, 0.85806f, 0.89509f,
    0.89904f, 0.91861f, 0.96927f, 0.99859f, 1.01302f, 1.04895f, 1.06091f, 1.09163f,
    1.14747f, 1.15673f, 1.20577f, 1.21700f, 1.26729f, 1.30913f, 1.45713f, 1.59592f,
    1.67718f, 1.90686f, 2.12712f, 2.31335f, 2.67590f, 2.84914f, 3.23467f, 3.40505f,
    3.87856f, 4.08287f, 4.53423f, 5.09341f, 5.27576f, 5.85900f, 6.25431f, 6.93577f,
    7.49900f, 8.16506f, 8.55431f, 9.37893f, 9.82603f, 10.44235f, 11.11841f, 11.74637f,
    12.32069f, 12.80840f, 13.21824f, 14.05873f, 14.22851f, 14.51352f, 15.33384f, 15.38967f,
};

// Band b holds bins first[b] to first[b + 1] - 1: one each up to band 28, then wider.
const std::array<std::size_t, kBands + 1>& firstBins()
{
    static const auto first = [] {
        std::array<std::size_t, kBands + 1> of{};
        of.fill(kBins + 1);
        for (std::size_t k = kBins; k >= 1; --k) {
            const auto band = std::min(k - 1, std::size_t(std::floor(64 * std::pow(double(k - 1) / kBins, 0.25))));
            of[band] = k;
        }
        return of;
    }();
    return first;
}

}  // namespace

// The block's magnitudes at bins 1 to `bins` of a transform `length` long, by a chirp-z transform: `length` has odd factors
// too large for the FFT, and a power of two read at the nearest bin is not the same spectrum.
struct SoundSpectrum::Transform {
    std::uint32_t rate = 0;
    std::size_t size = 0;
    std::size_t bins = 0;
    // The FFT's, a power of two of at least size + bins.
    std::size_t length = 0;
    AVTXContext* forward = nullptr;
    AVTXContext* inverse = nullptr;
    av_tx_fn runForward = nullptr;
    av_tx_fn runInverse = nullptr;
    // The chirp the samples are multiplied by; the transformed filter, scaled so a full-scale sine on a bin reads 1; and two
    // FFT-long buffers.
    AVComplexFloat* chirp = nullptr;
    AVComplexFloat* filter = nullptr;
    AVComplexFloat* work = nullptr;
    AVComplexFloat* spectrum = nullptr;

    Transform(std::uint32_t rate, std::size_t size);
    ~Transform()
    {
        av_tx_uninit(&forward);
        av_tx_uninit(&inverse);
        for (AVComplexFloat* buffer : {chirp, filter, work, spectrum}) av_free(buffer);
    }
    Transform(const Transform&) = delete;
    Transform& operator=(const Transform&) = delete;

    // Into magnitude[1 .. bins].
    void magnitudes(std::span<const float> samples, std::span<float, kBins + 1> magnitude);
};

SoundSpectrum::Transform::Transform(std::uint32_t rate, std::size_t size) : rate(rate), size(size)
{
    const auto transformed = std::uint64_t(std::lround(rate * kLength / kMeasuredRate));
    bins = std::min<std::size_t>(kBins, transformed / 2);
    length = std::bit_ceil(size + bins);
    for (AVComplexFloat** buffer : {&chirp, &filter, &work, &spectrum}) {
        *buffer = static_cast<AVComplexFloat*>(av_calloc(length, sizeof(AVComplexFloat)));
    }
    const float one = 1;
    if (chirp == nullptr || filter == nullptr || work == nullptr || spectrum == nullptr ||
        av_tx_init(&forward, &runForward, AV_TX_FLOAT_FFT, 0, int(length), &one, 0) < 0 ||
        av_tx_init(&inverse, &runInverse, AV_TX_FLOAT_FFT, 1, int(length), &one, 0) < 0) {
        av_tx_uninit(&forward);
        av_tx_uninit(&inverse);
        for (AVComplexFloat* buffer : {chirp, filter, work, spectrum}) av_free(buffer);
        throw std::bad_alloc();
    }
    // e^(-i pi n^2 / transformed), with n^2 taken modulo 2 * transformed so that the angle stays exact.
    const auto turn = [transformed](std::uint64_t n, double sign) {
        const double angle = sign * std::numbers::pi * double(n * n % (2 * transformed)) / double(transformed);
        return AVComplexFloat{float(std::cos(angle)), float(std::sin(angle))};
    };
    for (std::size_t n = 0; n < size; ++n) chirp[n] = turn(n, -1);
    for (std::size_t m = 0; m <= bins; ++m) work[m] = turn(m, 1);
    for (std::size_t m = 1; m < size; ++m) work[length - m] = turn(m, 1);
    runForward(forward, filter, work, sizeof(AVComplexFloat));
    const float scale = float(2.0 / double(size) / double(length));
    for (std::size_t i = 0; i < length; ++i) filter[i] = {filter[i].re * scale, filter[i].im * scale};
}

void SoundSpectrum::Transform::magnitudes(std::span<const float> samples, std::span<float, kBins + 1> magnitude)
{
    for (std::size_t n = 0; n < size; ++n) work[n] = {samples[n] * chirp[n].re, samples[n] * chirp[n].im};
    std::fill(work + size, work + length, AVComplexFloat{});
    runForward(forward, spectrum, work, sizeof(AVComplexFloat));
    for (std::size_t i = 0; i < length; ++i) {
        const std::complex<float> product = std::complex<float>(spectrum[i].re, spectrum[i].im) * std::complex<float>(filter[i].re, filter[i].im);
        spectrum[i] = {product.real(), product.imag()};
    }
    runInverse(inverse, work, spectrum, sizeof(AVComplexFloat));
    for (std::size_t k = 1; k <= kBins; ++k) magnitude[k] = k <= bins ? std::hypot(work[k].re, work[k].im) : 0.0f;
}

std::size_t SoundSpectrum::windowFor(std::uint32_t rate)
{
    return std::size_t(std::lround(std::max<std::uint32_t>(rate, 8000) * kSamples / kMeasuredRate));
}

SoundSpectrum::SoundSpectrum() = default;
SoundSpectrum::~SoundSpectrum() = default;

void SoundSpectrum::hear(std::span<const float> samples, References& references, std::span<float, kBands> levels, double seconds)
{
    const auto silent = std::ranges::all_of(samples, [](float s) { return std::abs(s) <= HeardSound::kSilence; });
    std::array<float, kBands> value{};
    if (!silent && m_transform) {
        std::array<float, kBins + 1> magnitude;
        m_transform->magnitudes(samples, magnitude);
        const auto& first = firstBins();
        for (std::size_t b = 0; b < kBands; ++b) {
            const auto from = magnitude.begin() + std::ptrdiff_t(first[b]);
            value[b] = kWeights[b] * *std::max_element(from, magnitude.begin() + std::ptrdiff_t(first[b + 1]));
        }
    }
    std::array<float, kGroups> loudest{};
    for (std::size_t b = 0; b < kBands; ++b) loudest[b / 8] = std::max(loudest[b / 8], value[b]);
    const float top = std::ranges::max(loudest);

    const double step = std::min(seconds, kLongestStep);
    // A channel that read silence may have stood still since for that reason alone, with the references running down all along.
    if (std::ranges::all_of(levels, [](float level) { return level == 0; })) {
        for (float& reference : references) reference = std::max(0.0f, reference - float(kFall * (seconds - step)));
    }
    if (std::ranges::all_of(references, [](float reference) { return reference == 0; })) {
        if (top >= kAudible) references.fill(float(kFirst) * top);
    } else {
        static_assert(kFloor.size() == kGroups);
        for (std::size_t g = 0; g < kGroups; ++g) {
            const float toward = std::max(loudest[g], float(kFloor[g]) * top);
            references[g] += std::clamp(toward - references[g], float(-kFall * step), float(kRise * step));
        }
    }
    const float most = float(kLevelStep * step);
    for (std::size_t b = 0; b < kBands; ++b) {
        const float reference = references[b / 8];
        // None yet, as for sound too quiet to set one: nothing to read it against.
        const float ratio = value[b] > 0 && reference > 0 ? value[b] / reference : 0.0f;
        levels[b] = std::clamp(ratio, levels[b] - most, levels[b] + most);
    }
}

const we::SoundLevels& SoundSpectrum::take(std::span<const float> left, std::span<const float> right, std::uint32_t rate,
                                          double seconds)
{
    const std::size_t size = windowFor(rate);
    const bool heard = rate != 0 && left.size() == size && right.size() == size;
    if (heard && (!m_transform || m_transform->rate != rate)) m_transform = std::make_unique<Transform>(rate, size);
    seconds = std::max(seconds, 0.0);
    hear(heard ? left : std::span<const float>(), m_references[0], m_levels.left, seconds);
    hear(heard ? right : std::span<const float>(), m_references[1], m_levels.right, seconds);
    return m_levels;
}

}  // namespace wallpaperx
