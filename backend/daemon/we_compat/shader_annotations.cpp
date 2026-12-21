// SPDX-License-Identifier: GPL-3.0-or-later

#include "shader_annotations.h"

#include "json_document.h"
#include "shader_text.h"
#include "we_numbers.h"

#include <algorithm>
#include <cmath>

namespace wallpaperx::we {

namespace {

using Json = nlohmann::ordered_json;

// `json` with the zeros before a number's first other digit left out, as in "[0,01]", which JSON does
// not allow. Numbers in strings, fractions and exponents stay as they are.
std::string withoutLeadingZeros(std::string_view json)
{
    const auto digit = [&](std::size_t i) { return i < json.size() && json[i] >= '0' && json[i] <= '9'; };
    std::string out;
    out.reserve(json.size());
    bool inString = false;
    for (std::size_t i = 0; i < json.size(); ++i) {
        const char c = json[i];
        if (inString) {
            out += c;
            if (c == '\\' && i + 1 < json.size()) out += json[++i];
            inString = c != '"';
        } else if (digit(i)) {
            while (json[i] == '0' && digit(i + 1)) ++i;
            // The rest of the number at once, so that no digit after its first is taken for the start of one.
            for (; i < json.size() && (identifierPart(json[i]) || json[i] == '.' || json[i] == '+' || json[i] == '-'); ++i) out += json[i];
            --i;
        } else {
            out += c;
            inString = c == '"';
        }
    }
    return out;
}

std::optional<Json> annotation(std::string_view text)
{
    auto parsed = parseJsonDocument(text, "a shader annotation");
    if (!parsed) parsed = parseJsonDocument(withoutLeadingZeros(text), "a shader annotation");
    if (!parsed || !parsed->is_object()) return std::nullopt;
    return std::move(*parsed);
}

std::int64_t integerOf(const Json& value)
{
    if (value.is_number_integer()) return value.get<std::int64_t>();
    if (value.is_boolean()) return value.get<bool>() ? 1 : 0;
    return 0;
}

// Combos into `out`, uniforms into `uniforms`.
void scanAnnotations(std::string_view text, Annotations& out, std::map<std::string, Annotations::Uniform>& uniforms)
{
    forEachLine(text, [&](std::string_view line) {
        line = trimLeft(line);
        if (line.starts_with("//")) {
            const std::string_view rest = trimLeft(line.substr(2));
            for (std::string_view tag : {"[COMBO]", "[COMBO_OFF]"}) {
                if (!rest.starts_with(tag)) continue;
                const auto json = annotation(rest.substr(tag.size()));
                if (!json || !json->contains("combo") || !(*json)["combo"].is_string()) return;
                const std::string name = comboSymbol((*json)["combo"].get<std::string>());
                const bool known = std::any_of(out.combos.begin(), out.combos.end(),
                                               [&](const auto& combo) { return combo.first == name; });
                if (!known) out.combos.emplace_back(name, json->contains("default") ? integerOf((*json)["default"]) : 0);
            }
            return;
        }
        // The comment belongs to the statement it follows, the last one before it on the line.
        const std::size_t comment = line.find("//");
        if (comment == std::string_view::npos) return;
        std::string_view declaration = line.substr(0, comment);
        const std::size_t semicolon = declaration.rfind(';');
        if (semicolon == std::string_view::npos) return;
        declaration = declaration.substr(0, semicolon);
        if (const std::size_t previous = declaration.rfind(';'); previous != std::string_view::npos) {
            declaration.remove_prefix(previous + 1);
        }
        declaration = trimLeft(declaration);
        if (!declaration.starts_with("uniform") || declaration.size() == 7 || identifierPart(declaration[7])) return;
        const std::size_t bracket = declaration.find('[');
        declaration = declaration.substr(0, bracket);
        const auto takeLastWord = [&declaration] {
            while (!declaration.empty() && !identifierPart(declaration.back())) declaration.remove_suffix(1);
            std::size_t start = declaration.size();
            while (start > 0 && identifierPart(declaration[start - 1])) --start;
            std::string word(declaration.substr(start));
            declaration = declaration.substr(0, start);
            return word;
        };
        const std::string name = takeLastWord();
        if (!isIdentifier(name) || uniforms.contains(name)) return;
        if (auto json = annotation(line.substr(comment + 2))) {
            uniforms.emplace(name, Annotations::Uniform{takeLastWord(), bracket != std::string_view::npos, std::move(*json)});
        }
    });
}

bool sameSetting(const Annotations::Uniform& a, const Annotations::Uniform& b)
{
    const auto field = [](const Json& json, const char* key) { return json.contains(key) ? json[key] : Json(); };
    return a.type == b.type && a.array == b.array && field(a.json, "material") == field(b.json, "material") &&
           field(a.json, "default") == field(b.json, "default");
}

} // namespace

Annotations annotationsOf(const ProgramInput& input)
{
    Annotations out;
    scanAnnotations(input.vertex.bytes, out, out.uniforms);
    std::map<std::string, Annotations::Uniform> fragment;
    scanAnnotations(input.fragment.bytes, out, fragment);
    for (auto& [name, uniform] : fragment) {
        const auto vertex = out.uniforms.find(name);
        if (vertex == out.uniforms.end()) {
            out.uniforms.emplace(name, std::move(uniform));
        } else if (!sameSetting(vertex->second, uniform)) {
            out.fragmentOwn.emplace(name, std::move(uniform));
        }
    }
    for (const ProgramInput::File& include : input.includes) scanAnnotations(include.bytes, out, out.uniforms);
    return out;
}

std::optional<std::vector<double>> annotatedDefault(const Json& json)
{
    if (!json.contains("default")) return std::vector<double>{};
    const Json& value = json["default"];
    if (value.is_number() && std::isfinite(value.get<double>())) return std::vector<double>{value.get<double>()};
    if (value.is_boolean()) return std::vector<double>{value.get<bool>() ? 1.0 : 0.0};
    if (value.is_number()) return std::nullopt;
    return value.is_string() ? numberList(value.get_ref<const std::string&>(), 16) : std::vector<double>{};
}

std::string stringOf(const Json& json, const char* key)
{
    return json.contains(key) && json[key].is_string() ? json[key].get<std::string>() : std::string();
}

} // namespace wallpaperx::we
