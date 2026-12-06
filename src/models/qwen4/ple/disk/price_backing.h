#pragma once

#include "core/io/file.h"
#include "core/price_refusal.h"
#include "models/common/speculative/price_resources.h"

#include <algorithm>
#include <array>
#include <fcntl.h>
#include <fstream>
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>

namespace ninfer::models::qwen4::ple::disk {
[[noreturn]] inline void refuse_price_backing(std::string_view detail) {
    throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedDisk, detail);
}

// The device number is only a sysfs lookup key. Re-enumerating a disk must
// not change its identity. Partitions inherit the parent disk's WWID.
inline std::string block_identity(const std::filesystem::path& sys_device) {
    std::error_code ec;
    auto disk = std::filesystem::canonical(sys_device, ec);
    if (ec) refuse_price_backing("Disk PLE requires visible block device topology");
    std::string start;
    const bool partition = std::filesystem::exists(disk / "partition", ec);
    if (ec) refuse_price_backing("cannot identify Disk PLE partition");
    if (partition) {
        if (!(std::ifstream(disk / "start") >> start) ||
            start.find_first_not_of("0123456789") != start.npos)
            refuse_price_backing("Disk PLE requires an identified partition offset");
        disk = disk.parent_path();
    }
    const std::filesystem::directory_iterator slaves(disk / "slaves", ec);
    if (ec || slaves != std::filesystem::directory_iterator{} ||
        std::filesystem::exists(disk / "dm", ec) || ec ||
        std::filesystem::exists(disk / "md", ec) || ec)
        refuse_price_backing("Disk PLE requires a non-stacked block device");
    // Hyper-V reports the guest disk ID, which survives moving the VHDX to another disk.
    std::string vendor, model, type;
    if ((std::ifstream(disk / "device/vendor") >> vendor) && vendor == "Msft" &&
        (std::ifstream(disk / "device/model") >> model >> type) && model == "Virtual" && type == "Disk")
        refuse_price_backing(
            "Disk PLE backing is a WSL virtual disk whose physical disk cannot be identified; "
            "use Host or Device PLE, or capture without Disk PLE");
    for (const auto attribute : {"wwid", "device/wwid"}) {
        std::string wwid;
        if (std::getline(std::ifstream(disk / attribute), wwid) && !wwid.empty())
            return start.empty() ? wwid : wwid + "/sector:" + start;
    }
    refuse_price_backing("Disk PLE requires a persistent block device identity");
}

using VolumeUuid = std::array<std::uint8_t, 16>;

inline VolumeUuid descriptor_uuid(int fd, long type) {
    // Linux UAPI, including when compiling with pre-6.9 userspace headers.
    struct { std::uint8_t len; VolumeUuid uuid; } fs{};
    if (::ioctl(fd, _IOR(0x15, 0, decltype(fs)), &fs) == 0 && fs.len == fs.uuid.size())
        return fs.uuid;
    if (type == EXT4_SUPER_MAGIC) {
        // EXT4_IOC_GETFSUUID encodes only the header size. UUID bytes follow it.
        struct Header { std::uint32_t len, flags; };
        struct { Header header; VolumeUuid uuid; } ext{{16, 0}, {}};
        if (::ioctl(fd, _IOR('f', 44, Header), &ext) == 0 && ext.header.len == ext.uuid.size())
            return ext.uuid;
    } else if (type == XFS_SUPER_MAGIC) {
        // XFS_IOC_FSGEOMETRY_V4, without a build dependency on xfsprogs.
        struct { std::uint32_t sizes[8]; std::uint64_t blocks[4]; VolumeUuid uuid;
                 std::uint32_t geometry[8]; } xfs{};
        static_assert(sizeof(xfs) == 112 && offsetof(decltype(xfs), uuid) == 64);
        if (::ioctl(fd, _IOR('X', 124, decltype(xfs)), &xfs) == 0) return xfs.uuid;
    }
    return {};
}

inline speculative::DiskPriceFile price_file(io::FileView file) {
    struct stat st{};
    const int flags = ::fcntl(file.descriptor, F_GETFL);
    if (file.mode != io::ReadMode::Direct || flags < 0 || !(flags & O_DIRECT) ||
        ::fstat(file.descriptor, &st) || !S_ISREG(st.st_mode) ||
        !file.memory_alignment || !file.offset_alignment)
        refuse_price_backing("Disk PLE requires an open direct-I/O backing file with known alignment");
    // A stacked filesystem may return its own UUID while routing different files
    // to different underlying volumes. Only attest to single-data-device layouts.
    struct statfs volume{};
    struct fsxattr attrs{};
    if (::fstatfs(file.descriptor, &volume) ||
        !(volume.f_type == EXT4_SUPER_MAGIC ||
          (volume.f_type == XFS_SUPER_MAGIC && ::ioctl(file.descriptor, FS_IOC_FSGETXATTR, &attrs) == 0 &&
           !(attrs.fsx_xflags & FS_XFLAG_REALTIME))))
        refuse_price_backing("Disk PLE requires a known single-device backing filesystem");
    const auto bytes = descriptor_uuid(file.descriptor, volume.f_type);
    std::string uuid;
    if (bytes != VolumeUuid{}) {
        constexpr char hex[] = "0123456789abcdef";
        for (const auto v : bytes) {
            uuid += hex[v >> 4];
            uuid += hex[v & 15];
        }
    } else {
        // Older kernels: resolve a block volume by device number, never by the
        // artifact path (which may have been replaced since the table was opened).
        std::error_code ec;
        for (std::filesystem::directory_iterator entry("/dev/disk/by-uuid", ec), end;
             !ec && entry != end; entry.increment(ec)) {
            struct stat volume{};
            if (::stat(entry->path().c_str(), &volume) == 0 && S_ISBLK(volume.st_mode) &&
                volume.st_rdev == st.st_dev) {
                uuid = entry->path().filename().string();
                std::erase(uuid, '-');
                break;
            }
        }
    }
    if (uuid.empty()) refuse_price_backing("Disk PLE requires a known volume UUID");
    auto device = std::to_string(major(st.st_dev)) + ":" + std::to_string(minor(st.st_dev));
    return {block_identity(std::filesystem::path("/sys/dev/block") / device), std::move(uuid),
            file.memory_alignment, file.offset_alignment};
}

inline std::vector<speculative::DiskPriceFile> price_backing(std::span<const io::FileView> files) {
    if (files.empty()) refuse_price_backing("Disk PLE requires direct-I/O files");
    std::vector<speculative::DiskPriceFile> backing;
    backing.reserve(files.size());
    for (const auto& file : files) backing.push_back(price_file(file));
    return backing;
}
} // namespace ninfer::models::qwen4::ple::disk
