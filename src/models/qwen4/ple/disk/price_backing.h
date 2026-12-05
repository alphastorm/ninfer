#pragma once

#include "core/io/file.h"
#include "models/common/speculative/price_resources.h"

#include <algorithm>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>

namespace ninfer::models::qwen4::ple::disk {
inline speculative::DiskPriceFile price_file(io::FileView file) {
    struct stat st{};
    const int flags = ::fcntl(file.descriptor, F_GETFL);
    if (file.mode != io::ReadMode::Direct || flags < 0 || !(flags & O_DIRECT) ||
        ::fstat(file.descriptor, &st) || !S_ISREG(st.st_mode))
        throw std::invalid_argument("Disk PLE prices require an open direct-I/O backing file");
    // A stacked filesystem may return its own UUID while routing different files
    // to different underlying volumes. Only attest to single-data-device layouts.
    struct statfs volume{};
    struct fsxattr attrs{};
    if (::fstatfs(file.descriptor, &volume) ||
        !(volume.f_type == EXT4_SUPER_MAGIC ||
          (volume.f_type == XFS_SUPER_MAGIC && ::ioctl(file.descriptor, FS_IOC_FSGETXATTR, &attrs) == 0 &&
           !(attrs.fsx_xflags & FS_XFLAG_REALTIME))))
        throw std::invalid_argument("Disk PLE prices require a known single-device backing filesystem");
    // FS_IOC_GETFSUUID is the Linux UAPI for the external (blkid) UUID.
    // Older libc kernel headers can still run on a kernel providing the ioctl.
    struct { std::uint8_t len, uuid[16]; } fs{};
    constexpr auto get_uuid = _IOR(0x15, 0, decltype(fs));
    std::string uuid;
    if (::ioctl(file.descriptor, get_uuid, &fs) == 0 && fs.len && fs.len <= sizeof(fs.uuid) &&
        std::ranges::any_of(std::span(fs.uuid).first(fs.len), [](auto v) { return v != 0; })) {
        constexpr char hex[] = "0123456789abcdef";
        for (const auto v : std::span(fs.uuid).first(fs.len)) {
            uuid += hex[v >> 4];
            uuid += hex[v & 15];
        }
    } else {
        // Older kernels: resolve a block volume by device number, never by the
        // artifact path (which may have been replaced since the table was opened).
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator("/dev/disk/by-uuid", ec)) {
            struct stat volume{};
            if (::stat(entry.path().c_str(), &volume) == 0 && S_ISBLK(volume.st_mode) &&
                volume.st_rdev == st.st_dev) {
                uuid = entry.path().filename().string();
                std::erase(uuid, '-');
                break;
            }
        }
    }
    if (uuid.empty()) throw std::invalid_argument("Disk PLE prices require a known volume UUID");
    return {major(st.st_dev), minor(st.st_dev), std::move(uuid),
            file.memory_alignment, file.offset_alignment};
}

inline std::vector<speculative::DiskPriceFile> price_backing(std::span<const io::FileView> files) {
    if (files.empty()) throw std::invalid_argument("Disk PLE prices require direct-I/O files");
    std::vector<speculative::DiskPriceFile> backing;
    backing.reserve(files.size());
    for (const auto& file : files) backing.push_back(price_file(file));
    return backing;
}
} // namespace ninfer::models::qwen4::ple::disk
