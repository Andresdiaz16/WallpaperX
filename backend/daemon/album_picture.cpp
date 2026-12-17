// SPDX-License-Identifier: GPL-3.0-or-later

#include "album_picture.h"

#include "scene_wallpaper.h"
#include "system_error.h"
#include "we_compat/helper_process.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <exception>
#include <thread>
#include <utility>

namespace wallpaperx {

namespace {

constexpr std::chrono::seconds kLoadLimit{5};

bool readAt(int file, void* into, std::size_t size, off_t offset)
{
    auto* at = static_cast<char*>(into);
    while (size > 0) {
        const ssize_t n = ::pread(file, at, size, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += n;
        offset += n;
        size -= std::size_t(n);
    }
    return true;
}

} // namespace

std::expected<AlbumPictureLoad, std::string> AlbumPictureLoad::start(From from, std::string_view text)
{
    const auto broken = [](std::string_view what, int error) {
        return std::unexpected("album pictures cannot be read: " + std::string(what) + " (" + manifest::systemError(error) + ")");
    };
    AlbumPictureLoad load;
    UniqueFd file(::memfd_create("album-picture", MFD_CLOEXEC));
    if (!file || ::ftruncate(file.get(), off_t(std::max(kAlbumFileBytes, from == From::Base64 ? text.size() : 0))) != 0) {
        return broken("no shared memory", errno);
    }
    if (from == From::Base64) {
        if (::pwrite(file.get(), text.data(), text.size(), 0) != ssize_t(text.size())) return broken("no shared memory", errno);
        text = {};
    }
    load.m_file = UniqueFd(::fcntl(file.get(), F_DUPFD_CLOEXEC, 0));
    if (!load.m_file) return broken("no descriptor", errno);
    UniqueFd theirs;
    if (!we::socketPair(SOCK_STREAM, load.m_socket, theirs)) return broken("no socket pair", errno);
    // Far less than a socket holds, so it goes at once.
    const ssize_t sent = ::send(load.m_socket.get(), text.data(), text.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent != ssize_t(text.size()) || ::shutdown(load.m_socket.get(), SHUT_WR) != 0) return broken("its path could not be given", errno);
    const auto started = we::startHelper(defaultAlbumPicturePath(), std::move(theirs), std::move(file));
    if (!started) return broken(started.error().what, started.error().error);
    load.m_pid = *started;
    load.m_deadline = std::chrono::steady_clock::now() + kLoadLimit;
    return load;
}

AlbumPictureLoad::AlbumPictureLoad(AlbumPictureLoad&& other) noexcept
    : m_pid(std::exchange(other.m_pid, -1)), m_socket(std::move(other.m_socket)), m_file(std::move(other.m_file)), m_deadline(other.m_deadline)
{
}

AlbumPictureLoad& AlbumPictureLoad::operator=(AlbumPictureLoad&& other) noexcept
{
    if (this == &other) return *this;
    end();
    m_pid = std::exchange(other.m_pid, -1);
    m_socket = std::move(other.m_socket);
    m_file = std::move(other.m_file);
    m_deadline = other.m_deadline;
    return *this;
}

AlbumPictureLoad::~AlbumPictureLoad() { end(); }

void AlbumPictureLoad::end() noexcept
{
    if (m_pid <= 0) return;
    const pid_t pid = std::exchange(m_pid, -1);
    ::kill(pid, SIGKILL);
    if (::waitpid(pid, nullptr, WNOHANG) != 0) return;
    // One the kernel holds in a read is gone only once that ends, so a thread waits for it.
    try {
        std::thread([pid] { we::endHelper(pid); }).detach();
    } catch (const std::exception&) {
        // It stays a name in the process list until this process ends.
    }
}

std::expected<std::shared_ptr<const we::MediaPicture>, std::string_view> AlbumPictureLoad::finish()
{
    constexpr std::string_view kFailed = "reading it failed";
    // It has closed its socket, so it is past anything it could wait for.
    const int status = we::endHelper(std::exchange(m_pid, -1));
    switch (WIFEXITED(status) ? AlbumPictureExit(WEXITSTATUS(status)) : AlbumPictureExit::Failed) {
        case AlbumPictureExit::Read: break;
        case AlbumPictureExit::NotFound: return std::unexpected("its file is not found");
        case AlbumPictureExit::NotAFile: return std::unexpected("it is not a file that can be read here");
        case AlbumPictureExit::TooLarge: return std::unexpected("it is too large");
        case AlbumPictureExit::NotAPicture: return std::unexpected("it is not a PNG or JPEG, or a broken one");
        default: return std::unexpected(kFailed);
    }
    // Its word is a stranger's too.
    AlbumPictureHeader header;
    if (!readAt(m_file.get(), &header, sizeof header, 0)) return std::unexpected(kFailed);
    if (header.width < 1 || header.height < 1 || header.width > kAlbumSide || header.height > kAlbumSide) return std::unexpected(kFailed);
    auto picture = std::make_shared<we::MediaPicture>();
    picture->width = header.width;
    picture->height = header.height;
    we::Color* const colors[] = {&picture->primary, &picture->secondary, &picture->tertiary, &picture->text, &picture->highContrast};
    for (std::size_t i = 0; i < std::size(colors); ++i) {
        for (std::size_t c = 0; c < 3; ++c) {
            const double value = header.colors[i][c];
            (*colors[i])[c] = std::isfinite(value) ? std::clamp(value, 0.0, 1.0) : 0;
        }
    }
    picture->levels.resize(albumLevelBytes(header.width, header.height));
    if (!readAt(m_file.get(), picture->levels.data(), picture->levels.size(), sizeof header)) return std::unexpected(kFailed);
    return picture;
}

} // namespace wallpaperx
