// SPDX-License-Identifier: GPL-2.0-or-later

#include "scene_values.h"

#include "we_numbers.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wallpaperx::we {

namespace {

using Numbers = std::vector<double>;

// The most numbers any field takes: a shader constant's four.
constexpr std::size_t kMaxNumbers = 4;

const Setting* find(std::span<const Setting> settings, const std::string& name)
{
    for (const Setting& setting : settings) {
        if (setting.name == name) return &setting;
    }
    return nullptr;
}

std::optional<Numbers> settingNumbers(const Setting& setting)
{
    if (const bool* on = std::get_if<bool>(&setting.value)) return Numbers{*on ? 1.0 : 0.0};
    if (const double* number = std::get_if<double>(&setting.value)) return Numbers{*number};
    if (const Setting::Rgb* rgb = std::get_if<Setting::Rgb>(&setting.value)) return Numbers{(*rgb)[0], (*rgb)[1], (*rgb)[2]};
    if (const std::string* text = std::get_if<std::string>(&setting.value)) return numberList(*text, kMaxNumbers);
    return std::nullopt;
}

// A combo's chosen option against the condition; a number or checkbox against the number it names,
// and a checkbox also against "true" or "false".
std::optional<Numbers> conditionHolds(const Setting& setting, const std::string& condition)
{
    if (const std::string* text = std::get_if<std::string>(&setting.value)) return Numbers{*text == condition ? 1.0 : 0.0};
    if (const bool* on = std::get_if<bool>(&setting.value); on != nullptr && (condition == "true" || condition == "false")) {
        return Numbers{*on == (condition == "true") ? 1.0 : 0.0};
    }
    const auto value = settingNumbers(setting);
    const auto wanted = numberList(condition, 1);
    if (!value || !wanted || value->size() != 1) return std::nullopt;
    return Numbers{(*value)[0] == (*wanted)[0] ? 1.0 : 0.0};
}

std::optional<Numbers> bound(const Binding& binding, std::span<const Setting> settings)
{
    const Setting* setting = find(settings, binding.setting);
    if (setting == nullptr) return std::nullopt;
    return binding.condition ? conditionHolds(*setting, *binding.condition) : settingNumbers(*setting);
}

Numbers firstKeyframes(const Animation& animation, const Numbers& written)
{
    Numbers out = written;
    for (std::size_t i = 0; i < out.size() && i < animation.channels.size(); ++i) {
        if (animation.channels[i].empty()) continue;
        const double first = animation.channels[i].front().value;
        out[i] = animation.relative ? written[i] + first : first;
    }
    return out;
}

// `numbers` in place of `written`, when they suit it: one for every component, or as many. Nothing
// when they do not.
std::optional<Numbers> fitted(const Numbers& numbers, const Numbers& written, bool anyCount)
{
    if (numbers.size() == 1 && written.size() > 1) return Numbers(written.size(), numbers[0]);
    if (anyCount && !numbers.empty() && numbers.size() <= kMaxNumbers) return numbers;
    if (numbers.size() == written.size()) return numbers;
    return std::nullopt;
}

// The chain of sources outermost first, then the written value. `anyCount`: a shader constant, which
// takes as many numbers as the setting gives, unless one fills every component it is written with.
Numbers still(const Source& outer, const std::vector<FieldLayer>& within, const Numbers& written,
              std::span<const Setting> settings, bool anyCount)
{
    std::vector<const Source*> chain{&outer};
    for (const FieldLayer& layer : within) chain.push_back(&layer.source);
    for (const Source* source : chain) {
        if (const auto* animation = std::get_if<Animation>(source)) return firstKeyframes(*animation, written);
        if (const auto* both = std::get_if<BoundAndAnimated>(source)) return firstKeyframes(both->animation, written);
        if (const auto* binding = std::get_if<Binding>(source)) {
            if (const auto numbers = bound(*binding, settings)) {
                if (auto value = fitted(*numbers, written, anyCount)) return std::move(*value);
            }
        }
    }
    return written;
}

template <std::size_t N> std::array<double, N> asArray(const Numbers& numbers)
{
    std::array<double, N> out{};
    for (std::size_t i = 0; i < N; ++i) out[i] = numbers[i];
    return out;
}

} // namespace

double stillValue(const Field<double>& field, std::span<const Setting> settings)
{
    return still(field.source, field.within, {field.value}, settings, false)[0];
}

bool stillValue(const Field<bool>& field, std::span<const Setting> settings)
{
    return still(field.source, field.within, {field.value ? 1.0 : 0.0}, settings, false)[0] != 0.0;
}

Vec2 stillValue(const Field<Vec2>& field, std::span<const Setting> settings)
{
    return asArray<2>(still(field.source, field.within, {field.value.begin(), field.value.end()}, settings, false));
}

Vec3 stillValue(const Field<Vec3>& field, std::span<const Setting> settings)
{
    return asArray<3>(still(field.source, field.within, {field.value.begin(), field.value.end()}, settings, false));
}

Constant stillValue(const Field<Constant>& field, std::span<const Setting> settings)
{
    return still(field.source, field.within, field.value, settings, true);
}

} // namespace wallpaperx::we
