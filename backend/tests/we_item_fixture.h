// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A synthetic Steam library holding Wallpaper Engine scene items, for tests that give the daemon an
// item folder: <root>/steamapps/workshop/content/431960/<id>/ with project.json and scene.pkg, and
// <root>/steamapps/common/wallpaper_engine/assets/ standing for the install. Written from
// docs/phase4/spec_pkg.md and spec_tex.md, as we_render_test.cpp's own fixtures are.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace wallpaperx::testing::we_item {

using Files = std::vector<std::pair<std::string, std::string>>;

struct Rgba {
    std::uint8_t r, g, b, a;
};

inline void u32(std::string& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out += char((v >> (8 * i)) & 0xff);
}

inline std::string packageBytes(const Files& files) {
    std::string out;
    u32(out, 8);
    out += "PKGV0018";
    u32(out, std::uint32_t(files.size()));
    std::uint32_t offset = 0;
    for (const auto& [name, bytes] : files) {
        u32(out, std::uint32_t(name.size()));
        out += name;
        u32(out, offset);
        u32(out, std::uint32_t(bytes.size()));
        offset += std::uint32_t(bytes.size());
    }
    for (const auto& [name, bytes] : files) out += bytes;
    return out;
}

// A one-level RGBA8 .tex of one colour, `side` x `side`, nearest filter and clamped.
inline std::string texture(Rgba colour, std::uint32_t side = 1) {
    const auto tag = [](std::string& out, const char* text) {
        out += text;
        out += '\0';
    };
    std::string out;
    tag(out, "TEXV0005");
    tag(out, "TEXI0001");
    for (std::uint32_t v : {0u, 3u, side, side, side, side, 0xff000000u}) u32(out, v);
    tag(out, "TEXB0003");
    u32(out, 1);
    u32(out, std::uint32_t(-1));
    u32(out, 1);
    const std::uint32_t pixels = side * side;
    for (std::uint32_t v : {side, side, 0u, pixels * 4, pixels * 4}) u32(out, v);
    for (std::uint32_t i = 0; i < pixels; ++i) out += {char(colour.r), char(colour.g), char(colour.b), char(colour.a)};
    return out;
}

inline std::string model(const std::string& name) { return R"({"material": "materials/)" + name + R"(.json"})"; }

// A model and a one-pass material named `name`, the pass written as `pass` (a JSON object's insides).
inline void addLayerKind(Files& files, const std::string& name, const std::string& pass) {
    files.emplace_back("models/" + name + ".json", model(name));
    files.emplace_back("materials/" + name + ".json", R"({"passes": [{)" + pass + "}]}");
}

inline constexpr const char* kVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;
attribute vec3 a_Position;
attribute vec2 a_TexCoord;
varying vec2 v_TexCoord;
void main() {
    gl_Position = mul(vec4(a_Position, 1.0), g_ModelViewProjectionMatrix);
    v_TexCoord = a_TexCoord;
}
)";

inline constexpr const char* kPlain = R"(
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = texSample2D(g_Texture0, v_TexCoord);
}
)";

// Tints its texture by a constant the material sets.
inline constexpr const char* kTinted = R"(
uniform sampler2D g_Texture0;
uniform vec3 g_Tint; // {"material":"tint","default":"0 1 0"}
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = vec4(texSample2D(g_Texture0, v_TexCoord).rgb * g_Tint, 1.0);
}
)";

// Moves with g_Time: one tenth of full red a second.
inline constexpr const char* kClock = R"(
uniform float g_Time;
void main() {
    gl_FragColor = vec4(g_Time * 0.1, 0.0, 0.0, 1.0);
}
)";

// A 100 x 50 canvas cleared to (0.1, 0.2, 0.3), with `objects` (a JSON list's insides).
inline std::string sceneJson(const std::string& objects) {
    return R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"},
               "general": {"clearcolor": "0.1 0.2 0.3", "orthogonalprojection": {"width": 100, "height": 50}},
               "objects": [)" +
           objects + "]}";
}

inline bool writeFile(const std::filesystem::path& file, const std::string& bytes) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::ofstream out(file, std::ios::binary);
    out << bytes;
    out.close();
    return !ec && bool(out);
}

class Library {
public:
    explicit Library(std::filesystem::path root) : m_root(std::move(root)) {}

    std::filesystem::path assets() const { return m_root / "steamapps/common/wallpaper_engine/assets"; }
    std::filesystem::path item(const std::string& id) const { return m_root / "steamapps/workshop/content/431960" / id; }

    // A file of the install's own.
    bool addAsset(const std::string& name, const std::string& bytes) const { return writeFile(assets() / name, bytes); }

    // An item whose package holds `files` and `scene` as scene.json.
    bool addItem(const std::string& id, const std::string& project, Files files, const std::string& scene) const {
        files.emplace_back("scene.json", scene);
        return writeFile(item(id) / "project.json", project) && writeFile(item(id) / "scene.pkg", packageBytes(files));
    }

private:
    std::filesystem::path m_root;
};

// A moving scene: one layer over the whole canvas whose red follows the scene's clock (kClock).
inline bool addClockItem(const Library& library, const std::string& id) {
    Files files = {{"shaders/clock.vert", kVertex}, {"shaders/clock.frag", kClock}};
    addLayerKind(files, "clock", R"("shader": "clock", "blending": "normal")");
    return library.addItem(id, R"({"type": "scene", "file": "scene.json", "title": "Clock"})", files,
                           sceneJson(R"({"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "100 50"})"));
}

}  // namespace wallpaperx::testing::we_item
