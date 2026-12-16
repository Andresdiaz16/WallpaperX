// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The machine's fonts replaced, in this process, by ones a test makes: which font stands in for another
// then follows from the test, and no machine is without one.

#include <fontconfig/fontconfig.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace wallpaperx::testing {

// The system's fonts are `fonts`, written to `dir`, until destroyed; none at all where it is empty. They are
// listed here, so nothing scans a font file for them later.
class SystemFonts {
public:
    // Not set where the fonts could not be made the system's: the harness's fault.
    bool ready = false;

    SystemFonts(const std::filesystem::path& dir, const std::vector<std::string>& fonts) {
        static int made = 0;
        FcConfig* only = FcConfigCreate();
        ready = only != nullptr;
        for (std::size_t i = 0; ready && i < fonts.size(); ++i) {
            const std::filesystem::path path = dir / ("system" + std::to_string(made++) + ".ttf");
            std::ofstream out(path, std::ios::binary);
            out << fonts[i];
            out.close();
            ready = out && FcConfigAppFontAddFile(only, reinterpret_cast<const FcChar8*>(path.c_str()));
        }
        ready = ready && FcConfigSetCurrent(only);
        if (only != nullptr) FcConfigDestroy(only);
    }
    ~SystemFonts() {
        FcConfigSetCurrent(m_before);
        FcConfigDestroy(m_before);
    }
    SystemFonts(const SystemFonts&) = delete;
    SystemFonts& operator=(const SystemFonts&) = delete;

private:
    FcConfig* m_before = FcConfigReference(nullptr);
};

}  // namespace wallpaperx::testing
