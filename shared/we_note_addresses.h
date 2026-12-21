// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The web addresses in the notes of a Wallpaper Engine item's author, and cutting them out of a line, for
// we_project.h's noteLines(). Standard library only.

#include <string_view>
#include <vector>

namespace wallpaperx::we {

// One character of a line of an author's label, and how the author wrote it.
struct LabelCharacter {
    char32_t code = 0;
    // As itself, not through an entity.
    bool written = true;
    bool bold = false;
    // Tags stand between it and the character before it; one of them is a link's, opening or closing.
    bool afterTag = false;
    bool afterLink = false;
    // How many elements it stands in, and the fewest from the character before it to it. Only good to
    // compare within one label: a stray closing tag takes them below 0. A space has its tags counted to
    // the character after it.
    int depth = 0;
    int lowest = 0;
};
using LabelText = std::vector<LabelCharacter>;

// Whether `code` is a letter, in any script: no digit, punctuation, bullet, arrow or emoji.
bool isLetter(char32_t code);

// Whether `text` is one web address and nothing else.
bool isAddress(std::string_view text);

// Cuts every web address out of `line`, and with it whatever is then left with nothing to belong to: the brackets
// or quotes that held only it, the punctuation after it where no word comes before, a dash, bar, bullet or arrow that
// joined it to the rest, and the end of a tag the author broke around it. Markup the author wrote out to be read
// stays whole, the addresses in its attributes too. Returns whether anything was cut; `line` is then empty when no
// word is left in it.
//
// An address starts with a scheme, or a "www." that starts a word. It goes on through the tags that fall inside it,
// and ends where an element that holds all of it so far closes. A word joined right behind its path by an element of
// that word's own reads as more of the path, and goes with it.
bool cutAddresses(LabelText& line);

} // namespace wallpaperx::we
