#include "core/io/durable_file.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <limits>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace ninfer::io {
namespace {
constexpr unsigned kMaximumTreeDepth = 32;

[[noreturn]] void fail(const char* operation, int error = errno) {
    throw std::system_error(error, std::generic_category(), operation);
}

void check_component(const std::string& name) {
    if (name.empty() || name == "." || name == ".." ||
        name.find('/') != std::string::npos || name.find('\0') != std::string::npos)
        throw std::invalid_argument("invalid durable directory component");
}

template <class Call>
auto interrupted(Call call) {
    auto result = call();
    while (result < 0 && errno == EINTR) result = call();
    return result;
}

DurableFile open_directory(int parent, const std::string& name) {
    const auto fd = interrupted([&] {
        return ::openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    });
    if (fd < 0) fail("open durable directory");
    return DurableFile(fd);
}

struct DirectoryStreamDeleter {
    void operator()(DIR* stream) const noexcept { ::closedir(stream); }
};

void add_bytes(std::uint64_t& total, std::uint64_t bytes) {
    if (bytes > std::numeric_limits<std::uint64_t>::max() - total)
        throw std::overflow_error("durable disk usage overflows");
    total += bytes;
}

} // namespace

DurableFile::DurableFile(DurableFile&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

DurableFile& DurableFile::operator=(DurableFile&& other) noexcept {
    if (this != &other) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

DurableFile::~DurableFile() {
    if (fd_ >= 0) ::close(fd_);
}

struct stat DurableFile::status() const {
    struct stat info{};
    if (interrupted([&] { return ::fstat(fd_, &info); }) != 0) fail("stat durable file");
    return info;
}

bool DurableFile::read_exact(std::span<std::byte> bytes, std::uint64_t offset) const {
    constexpr auto max_offset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
    if (offset > max_offset || bytes.size() > max_offset - offset)
        throw std::length_error("durable read offset overflows");
    while (!bytes.empty()) {
        const auto count = std::min(bytes.size(), static_cast<std::size_t>(SSIZE_MAX));
        const auto done = interrupted([&] {
            return ::pread(fd_, bytes.data(), count, static_cast<off_t>(offset));
        });
        if (done < 0) fail("read durable file");
        if (!done) return false;
        bytes = bytes.subspan(static_cast<std::size_t>(done));
        offset += static_cast<std::uint64_t>(done);
    }
    return true;
}

void DurableFile::write_exact(std::span<const std::byte> bytes) const {
    while (!bytes.empty()) {
        const auto count = std::min(bytes.size(), static_cast<std::size_t>(SSIZE_MAX));
        const auto done = interrupted([&] { return ::write(fd_, bytes.data(), count); });
        if (done <= 0) fail("write durable file", done ? errno : EIO);
        bytes = bytes.subspan(static_cast<std::size_t>(done));
    }
}

void DurableFile::sync() const {
    if (interrupted([&] { return ::fsync(fd_); }) != 0) fail("sync durable file or directory");
}

void DurableFile::close() {
    if (fd_ >= 0 && ::close(std::exchange(fd_, -1)) != 0) fail("close durable file");
}

bool same_file(const struct stat& a, const struct stat& b) noexcept {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool same_file_version(const struct stat& a, const struct stat& b) noexcept {
    return same_file(a, b) && a.st_size == b.st_size &&
           a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

DurableDirectory::DurableDirectory(DurableFile file, dev_t device) noexcept
    : file_(std::move(file)), device_(device) {}

DurableDirectory DurableDirectory::open_root(const std::filesystem::path& path, bool create) {
    if (path.empty()) throw std::invalid_argument("empty durable root");
    const auto absolute = std::filesystem::absolute(path);
    for (const auto& component : absolute.relative_path())
        if (!component.empty() && component != ".") check_component(component.native());
    auto current = open_directory(AT_FDCWD, "/");
    // The configured root may itself live on a mount. Descendant operations cannot cross it.
    std::vector<DurableFile> created_parents;
    for (const auto& component : absolute.relative_path()) {
        if (component.empty() || component == ".") continue;
        const auto& name = component.native();
        check_component(name);
        bool created = false;
        if (create) {
            const auto result = interrupted([&] { return ::mkdirat(current.fd(), name.c_str(), 0700); });
            if (result < 0 && errno != EEXIST) fail("create durable root");
            created = result == 0;
        }
        auto next = open_directory(current.fd(), name);
        if (created) created_parents.push_back(std::move(current));
        current = std::move(next);
    }
    if (!created_parents.empty()) {
        current.sync();
        for (auto at = created_parents.rbegin(); at != created_parents.rend(); ++at) at->sync();
    }
    const auto device = current.status().st_dev;
    return DurableDirectory(std::move(current), device);
}

DurableDirectory DurableDirectory::directory(const std::filesystem::path& path, bool create) const {
    if (path.empty() || path.is_absolute()) throw std::invalid_argument("expected relative durable path");
    int parent = file_.fd();
    DurableFile current(-1);
    for (const auto& component : path) {
        const auto& name = component.native();
        check_component(name);
        if (create && interrupted([&] { return ::mkdirat(parent, name.c_str(), 0700); }) < 0 &&
            errno != EEXIST) fail("create durable directory");
        auto next = open_directory(parent, name);
        if (next.status().st_dev != device_) fail("durable directory crosses filesystem", EXDEV);
        parent = next.fd();
        current = std::move(next);
    }
    return DurableDirectory(std::move(current), device_);
}

DurableDirectory DurableDirectory::create_exclusive(const std::string& name) const {
    check_component(name);
    if (interrupted([&] { return ::mkdirat(file_.fd(), name.c_str(), 0700); }) < 0)
        fail("create exclusive durable directory");
    return directory(name);
}

DurableFile DurableDirectory::open_read(const std::string& name, bool direct) const {
    const auto before = entry(name);
    if (!before) fail("open missing durable file", ENOENT);
    if (!S_ISREG(before->st_mode) || before->st_dev != device_)
        fail("durable read expects a local regular file", EINVAL);
    const auto fd = interrupted([&] {
        return ::openat(file_.fd(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK |
                                                  (direct ? O_DIRECT : 0));
    });
    if (fd < 0) fail("open durable file for reading");
    DurableFile file(fd);
    const auto after = file.status();
    if (!S_ISREG(after.st_mode) || !same_file(*before, after))
        fail("durable file changed during open", ESTALE);
    return file;
}

DurableFile DurableDirectory::create_file(const std::string& name) const {
    check_component(name);
    const auto fd = interrupted([&] {
        return ::openat(file_.fd(), name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
                                                  O_CLOEXEC, 0600);
    });
    if (fd < 0) fail("create exclusive durable file");
    return DurableFile(fd);
}

std::optional<struct stat> DurableDirectory::entry(const std::string& name) const {
    check_component(name);
    struct stat info{};
    if (interrupted([&] { return ::fstatat(file_.fd(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW); }) == 0)
        return info;
    if (errno == ENOENT) return std::nullopt;
    fail("stat durable directory entry");
}

std::vector<std::string> DurableDirectory::entries() const {
    // A fresh file description, not dup(), so concurrent scans never share a stream offset.
    const auto fd = interrupted([&] {
        return ::openat(file_.fd(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    });
    if (fd < 0) fail("open durable directory scan");
    std::unique_ptr<DIR, DirectoryStreamDeleter> stream(::fdopendir(fd));
    if (!stream) {
        const auto error = errno;
        ::close(fd);
        fail("start durable directory scan", error);
    }
    std::vector<std::string> names;
    for (;;) {
        errno = 0;
        const auto* item = ::readdir(stream.get());
        if (!item) {
            if (errno) fail("scan durable directory");
            return names;
        }
        std::string_view name(item->d_name);
        if (name != "." && name != "..") names.emplace_back(name);
    }
}

std::uint64_t DurableDirectory::tree_bytes() const {
    return tree_bytes(kMaximumTreeDepth);
}

std::uint64_t DurableDirectory::tree_bytes(unsigned remaining_depth) const {
    if (remaining_depth == 0) fail("durable directory tree exceeds depth limit", ELOOP);
    std::uint64_t total = 0;
    for (const auto& name : entries()) {
        const auto info = entry(name);
        if (!info || info->st_dev != device_) fail("durable usage entry is uncertain", ESTALE);
        if (S_ISDIR(info->st_mode)) {
            const auto child = directory(name);
            if (!same_file(*info, child.status())) fail("durable usage entry changed", ESTALE);
            add_bytes(total, child.tree_bytes(remaining_depth - 1));
        }
        else if (S_ISREG(info->st_mode) && info->st_size >= 0)
            add_bytes(total, static_cast<std::uint64_t>(info->st_size));
        else fail("durable usage contains a nonregular entry", EINVAL);
    }
    return total;
}

void DurableDirectory::rename(const std::string& name, const DurableDirectory& destination,
                              const std::string& target, bool replace, bool* attempted) const {
    check_component(name);
    check_component(target);
    const auto source = entry(name);
    if (!source) fail("durable rename source is missing", ENOENT);
    if ((!S_ISREG(source->st_mode) && !S_ISDIR(source->st_mode)) ||
        source->st_dev != device_ || device_ != destination.device_)
        fail("invalid durable rename source", EINVAL);
    if (const auto old = destination.entry(target); old && (!S_ISREG(old->st_mode) || !replace))
        fail("invalid durable rename destination", EEXIST);
    if (attempted) *attempted = true;
    const auto result = replace ? ::renameat(file_.fd(), name.c_str(), destination.file_.fd(), target.c_str())
        : ::renameat2(file_.fd(), name.c_str(), destination.file_.fd(), target.c_str(), RENAME_NOREPLACE);
    if (result != 0) fail("rename durable entry");
}

bool DurableDirectory::remove_tree(const std::string& name, std::uint64_t* removed_bytes) const {
    return remove_tree(name, kMaximumTreeDepth, removed_bytes);
}

bool DurableDirectory::remove_tree(const std::string& name, unsigned remaining_depth, std::uint64_t* removed_bytes) const {
    if (remaining_depth == 0) fail("durable removal exceeds depth limit", ELOOP);
    const auto info = entry(name);
    if (!info) return false;
    if (info->st_dev != device_) fail("durable removal crosses filesystem", EXDEV);
    const bool is_directory = S_ISDIR(info->st_mode);
    if (is_directory) {
        const auto child = directory(name);
        if (!same_file(*info, child.status())) fail("durable removal entry changed", ESTALE);
        for (const auto& item : child.entries()) (void)child.remove_tree(item, remaining_depth - 1, removed_bytes);
    }
    const auto current = entry(name);
    if (!current || !same_file(*current, *info)) fail("durable removal name changed", ESTALE);
    if (::unlinkat(file_.fd(), name.c_str(), is_directory ? AT_REMOVEDIR : 0) != 0)
        fail("remove durable entry");
    if (removed_bytes && S_ISREG(current->st_mode) && current->st_size > 0)
        add_bytes(*removed_bytes, static_cast<std::uint64_t>(current->st_size));
    sync();
    return true;
}

} // namespace ninfer::io
