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

} // namespace

std::expected<PictureProcess, std::string> PictureProcess::start(std::string_view request, std::string_view held, std::size_t bytes,
                                                                 std::chrono::seconds limit)
{
    const auto broken = [](std::string_view what, int error) {
        return std::unexpected("pictures cannot be read: " + std::string(what) + " (" + manifest::systemError(error) + ")");
    };
    PictureProcess load;
    UniqueFd file(::memfd_create("album-picture", MFD_CLOEXEC));
    if (!file || ::ftruncate(file.get(), off_t(std::max(bytes, held.size()))) != 0) {
        return broken("no shared memory", errno);
    }
    if (!held.empty() && ::pwrite(file.get(), held.data(), held.size(), 0) != ssize_t(held.size())) return broken("no shared memory", errno);
    load.m_file = UniqueFd(::fcntl(file.get(), F_DUPFD_CLOEXEC, 0));
    if (!load.m_file) return broken("no descriptor", errno);
    UniqueFd theirs;
    if (!we::socketPair(SOCK_STREAM, load.m_socket, theirs)) return broken("no socket pair", errno);
    // Far less than a socket holds, so it goes at once.
    const ssize_t sent = ::send(load.m_socket.get(), request.data(), request.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent != ssize_t(request.size()) || ::shutdown(load.m_socket.get(), SHUT_WR) != 0) return broken("its path could not be given", errno);
    const auto started = we::startHelper(defaultAlbumPicturePath(), std::move(theirs), std::move(file));
    if (!started) return broken(started.error().what, started.error().error);
    load.m_pid = *started;
    load.m_deadline = std::chrono::steady_clock::now() + limit;
    return load;
}

PictureProcess::PictureProcess(PictureProcess&& other) noexcept
    : m_pid(std::exchange(other.m_pid, -1)), m_socket(std::move(other.m_socket)), m_file(std::move(other.m_file)), m_deadline(other.m_deadline)
{
}

PictureProcess& PictureProcess::operator=(PictureProcess&& other) noexcept
{
    if (this == &other) return *this;
    end();
    m_pid = std::exchange(other.m_pid, -1);
    m_socket = std::move(other.m_socket);
    m_file = std::move(other.m_file);
    m_deadline = other.m_deadline;
    return *this;
}

PictureProcess::~PictureProcess() { end(); }

void PictureProcess::end() noexcept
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

AlbumPictureExit PictureProcess::exit()
{
    // It has closed its socket, so it is past anything it could wait for.
    const int status = we::endHelper(std::exchange(m_pid, -1));
    return WIFEXITED(status) ? AlbumPictureExit(WEXITSTATUS(status)) : AlbumPictureExit::Failed;
}

std::optional<std::string_view> wordsOf(AlbumPictureExit exit)
{
    switch (exit) {
        case AlbumPictureExit::Read: return std::nullopt;
        case AlbumPictureExit::NotFound: return "its file is not found";
        case AlbumPictureExit::NotAFile: return "it is not a file that can be read here";
        case AlbumPictureExit::TooLarge: return "it is too large";
        case AlbumPictureExit::NotAPicture: return "it is not a PNG, JPEG or GIF, or a broken one";
        case AlbumPictureExit::Video: return "it is a video";
        default: return kPictureReadFailed;
    }
}

bool PictureProcess::read(void* into, std::size_t size, std::size_t offset) const
{
    auto* at = static_cast<char*>(into);
    while (size > 0) {
        const ssize_t n = ::pread(m_file.get(), at, size, off_t(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += n;
        offset += std::size_t(n);
        size -= std::size_t(n);
    }
    return true;
}

std::expected<AlbumPictureLoad, std::string> AlbumPictureLoad::start(From from, std::string_view text)
{
    auto process = from == From::File ? PictureProcess::start(text, {}, kAlbumFileBytes, kLoadLimit)
                                      : PictureProcess::start({}, text, kAlbumFileBytes, kLoadLimit);
    if (!process) return std::unexpected(std::move(process.error()));
    return AlbumPictureLoad(std::move(*process));
}

std::expected<std::shared_ptr<const we::MediaPicture>, std::string_view> AlbumPictureLoad::finish()
{
    if (const auto why = wordsOf(m_process.exit())) return std::unexpected(*why);
    AlbumPictureHeader header;
    if (!m_process.read(&header, sizeof header, 0)) return std::unexpected(kPictureReadFailed);
    if (header.width < 1 || header.height < 1 || header.width > kAlbumSide || header.height > kAlbumSide) return std::unexpected(kPictureReadFailed);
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
    if (!m_process.read(picture->levels.data(), picture->levels.size(), sizeof header)) return std::unexpected(kPictureReadFailed);
    return picture;
}

} // namespace wallpaperx
