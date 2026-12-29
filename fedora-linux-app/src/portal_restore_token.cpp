#include "portal_restore_token.h"

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <system_error>
#include <vector>

namespace sr::fedora {
namespace {

constexpr std::size_t kMaxTokenLength = 4096;
constexpr mode_t kPrivateDirectoryMode = S_IRWXU;
constexpr mode_t kPrivateFileMode = S_IRUSR | S_IWUSR;

bool make_private_parent(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) return false;

    struct stat info {};
    const auto parent = path.parent_path();
    if (::lstat(parent.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::getuid()) {
        return false;
    }
    return ::chmod(parent.c_str(), kPrivateDirectoryMode) == 0;
}

bool write_all(int fd, std::string_view contents) {
    while (!contents.empty()) {
        const ssize_t written = ::write(fd, contents.data(), contents.size());
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        contents.remove_prefix(static_cast<std::size_t>(written));
    }
    return true;
}

}  // namespace

bool is_valid_portal_restore_token(std::string_view token) {
    if (token.empty() || token.size() > kMaxTokenLength) return false;
    return std::ranges::all_of(token, [](unsigned char value) {
        return value >= 0x21 && value <= 0x7e;
    });
}

std::optional<std::string> load_portal_restore_token(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return std::nullopt;

    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::getuid() ||
        (info.st_mode & (S_IRWXG | S_IRWXO)) != 0 || info.st_size <= 0 ||
        static_cast<std::uint64_t>(info.st_size) > kMaxTokenLength) {
        ::close(fd);
        return std::nullopt;
    }

    std::string token(static_cast<std::size_t>(info.st_size), '\0');
    std::size_t offset = 0;
    while (offset < token.size()) {
        const ssize_t count = ::read(fd, token.data() + offset, token.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(fd);
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(count);
    }
    ::close(fd);
    if (!is_valid_portal_restore_token(token)) return std::nullopt;
    return token;
}

bool save_portal_restore_token(const std::filesystem::path& path, std::string_view token) {
    if (!is_valid_portal_restore_token(token) || !make_private_parent(path)) return false;

    std::string temp_path = path.string() + ".tmp.XXXXXX";
    std::vector<char> temp_buffer(temp_path.begin(), temp_path.end());
    temp_buffer.push_back('\0');
    const int fd = ::mkstemp(temp_buffer.data());
    if (fd < 0) return false;
    const std::filesystem::path temporary_path(temp_buffer.data());

    bool success = ::fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
                   ::fchmod(fd, kPrivateFileMode) == 0 &&
                   write_all(fd, token) && ::fsync(fd) == 0;
    if (::close(fd) != 0) success = false;
    if (success) success = ::rename(temporary_path.c_str(), path.c_str()) == 0;
    if (!success) ::unlink(temporary_path.c_str());
    return success;
}

void clear_portal_restore_token(const std::filesystem::path& path) noexcept {
    ::unlink(path.c_str());
}

}  // namespace sr::fedora
