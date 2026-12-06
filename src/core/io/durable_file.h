#pragma once

#include <sys/stat.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ninfer::io {

class DurableFile {
public:
    explicit DurableFile(int fd) noexcept : fd_(fd) {}
    DurableFile(DurableFile&&) noexcept;
    DurableFile& operator=(DurableFile&&) noexcept;
    ~DurableFile();

    [[nodiscard]] int fd() const noexcept { return fd_; }
    [[nodiscard]] struct stat status() const;
    // False only for a short read ending at EOF. Errors preserve their OS code.
    [[nodiscard]] bool read_exact(std::span<std::byte> bytes, std::uint64_t offset = 0) const;
    void write_exact(std::span<const std::byte> bytes) const;
    void sync() const;
    // Unlike destructor cleanup, reports deferred write errors. Linux closes even on EINTR.
    void close();

private:
    int fd_;
};

[[nodiscard]] bool same_file(const struct stat&, const struct stat&) noexcept;
[[nodiscard]] bool same_file_version(const struct stat&, const struct stat&) noexcept;

// Pinned POSIX directory capability. Only open_root accepts an absolute path; remaining
// operations resolve relative to the held fd, never through a reconstructed absolute path.
class DurableDirectory {
public:
    // Newly created components and their parents are synced bottom-up.
    [[nodiscard]] static DurableDirectory open_root(const std::filesystem::path&, bool create);
    [[nodiscard]] DurableDirectory directory(const std::filesystem::path&, bool create = false) const;
    [[nodiscard]] DurableDirectory create_exclusive(const std::string& name) const;
    [[nodiscard]] DurableFile open_read(const std::string& name, bool direct = false) const;
    [[nodiscard]] DurableFile create_file(const std::string& name) const;
    [[nodiscard]] std::optional<struct stat> entry(const std::string& name) const;
    [[nodiscard]] std::vector<std::string> entries() const;
    [[nodiscard]] std::uint64_t tree_bytes() const;
    // Exactly one rename. Both parents are already pinned; call sync() as needed afterwards.
    void rename(const std::string& name, const DurableDirectory& destination,
                const std::string& target, bool replace, bool* attempted = nullptr) const;
    // A final symlink is unlinked, never traversed. Syncs the parent on successful removal.
    // Counts regular-file bytes immediately after unlink, even if a later operation fails.
    [[nodiscard]] bool remove_tree(const std::string& name, std::uint64_t* removed_bytes = nullptr) const;
    void sync() const { file_.sync(); }
    [[nodiscard]] struct stat status() const { return file_.status(); }
    [[nodiscard]] int fd() const noexcept { return file_.fd(); }

private:
    DurableDirectory(DurableFile file, dev_t device) noexcept;
    [[nodiscard]] std::uint64_t tree_bytes(unsigned remaining_depth) const;
    [[nodiscard]] bool remove_tree(const std::string& name, unsigned remaining_depth, std::uint64_t* removed_bytes) const;
    DurableFile file_;
    dev_t device_;
};

} // namespace ninfer::io
