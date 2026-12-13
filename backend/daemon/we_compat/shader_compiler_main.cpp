// SPDX-License-Identifier: GPL-2.0-or-later

// wallpaperx-shader-compiler: the compiler process (compiler_server.h). Started by CompilerClient,
// never by hand.

#include "compiler_server.h"
#include "shader_translate.h"
#include "translation_digest.h"

int main()
{
    using namespace wallpaperx::we;
    return int(serveCompiler({kTranslationDigest, prepareTranslation, answerRequest}));
}
