// SPDX-License-Identifier: GPL-3.0-or-later

// A scripts' process (backend/daemon/we_scripts/script_protocol.h) that was taken over, for we_render_test: it runs nothing, asks
// to be asked again at once, and says in each answer as much as it can, each time something new. The members it tells of are of the
// field its scene's script names, "field=N;". Where that says "wrong=N;" too, answer N, from 0, is of the wrong form.

#include "daemon/we_scripts/script_members.h"
#include "daemon/we_scripts/script_protocol.h"

#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

using namespace wallpaperx::we;

namespace {

template <class T> void put(std::string& out, T value) { out.append(reinterpret_cast<const char*>(&value), sizeof(value)); }
void put(std::string& out, std::string_view text)
{
    put(out, std::uint32_t(text.size()));
    out += text;
}

bool whole(bool reads, char* at, std::size_t left)
{
    while (left > 0) {
        const ssize_t done = reads ? ::read(STDIN_FILENO, at, left) : ::write(STDIN_FILENO, at, left);
        if (done <= 0) return false;
        at += done;
        left -= std::size_t(done);
    }
    return true;
}

} // namespace

int main()
{
    constexpr std::uint32_t kNotes = 2000;
    constexpr ScriptNoteKind kKinds[] = {ScriptNoteKind::Stopped, ScriptNoteKind::Failed, ScriptNoteKind::Console, ScriptNoteKind::Broken};
    std::int32_t field = 0;
    std::optional<std::uint64_t> wrong;
    for (std::uint64_t turn = 0;; ++turn) {
        std::uint32_t bytes = 0;
        if (!whole(true, reinterpret_cast<char*>(&bytes), sizeof(bytes)) || bytes > kMaxScriptRequestBytes) return 0;
        std::string request(bytes, '\0');
        if (!whole(true, request.data(), request.size())) return 0;
        if (const std::size_t at = request.find("field="); at != std::string::npos) field = std::int32_t(std::strtol(request.c_str() + at + 6, nullptr, 10));
        if (const std::size_t at = request.find("wrong="); at != std::string::npos) wrong = std::strtoull(request.c_str() + at + 6, nullptr, 10);
        std::string answer;
        put(answer, 0.0);
        put(answer, std::uint8_t(0));
        for (int none = 0; none < 6; ++none) put(answer, std::uint32_t(0));
        put(answer, kNotes);
        for (std::uint32_t i = 0; i < kNotes; ++i) {
            put(answer, std::uint8_t(kKinds[i % std::size(kKinds)]));
            put(answer, std::int32_t(-1));
            put(answer, std::string_view(std::format("note {} of turn {}", i, turn)));
        }
        put(answer, std::uint32_t(MembersTold::kMost));
        for (std::size_t i = 0; i < MembersTold::kMost; ++i) {
            put(answer, field);
            put(answer, std::uint8_t(ScriptObject::Engine));
            put(answer, std::string_view(std::format("made{}up{}", turn, i)));
        }
        // Nothing kept.
        put(answer, std::uint32_t(0));
        // Past its end.
        if (turn == wrong) answer += '!';
        std::string sent;
        put(sent, std::uint32_t(answer.size()));
        sent += answer;
        if (!whole(false, sent.data(), sent.size())) return 0;
    }
}
