// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "device.h"
#include "memory.h"

namespace wallpaperx {

// Frees the buffer one upload reads from, which is local to the upload, so nothing else ever would.
//
// Asking whether the GPU has finished is not redundant with the wait immediateSubmit() already did: the
// path that gets here by that wait failing leaves the upload running, still reading the buffer. The
// buffer is left behind then, and Device leaks itself rather than have VMA abort over the orphan.
struct StagingGuard {
    Device& device;
    AllocatedBuffer& buffer;
    const char* const label;

    // Set just before the upload, the one batch that reads the buffer, is submitted. Until then the newest
    // batch is another's, which may still be running and says nothing of the buffer. After it nothing else
    // may be submitted while the guard lives, so that lastSubmission() names the upload, or an older batch
    // if the upload was refused.
    bool read = false;

    StagingGuard(Device& device, AllocatedBuffer& buffer, const char* label) : device(device), buffer(buffer), label(label) {}
    ~StagingGuard() {
        if (!read || device.safeToFree(label, device.lastSubmission())) device.memory().destroyBuffer(buffer);
    }
    StagingGuard(const StagingGuard&) = delete;
    StagingGuard& operator=(const StagingGuard&) = delete;
};

}  // namespace wallpaperx
