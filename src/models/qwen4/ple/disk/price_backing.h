#pragma once

#include "core/io/file.h"
#include "core/price_attestation_io.h"
#include "core/price_refusal.h"
#include "models/common/speculative/price_resources.h"

#include <algorithm>
#include <array>
#include <fcntl.h>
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

inline bool backing_exists(const std::filesystem::path& path, const char* refusal) {
    std::error_code error;
    const bool found = std::filesystem::exists(path, error);
    if (error) {
        price_profile::check_probe_error(error, "probe Disk PLE block device");
        refuse_price_backing(refusal);
    }
    return found;
}

inline std::optional<std::string_view> backing_attribute(const std::filesystem::path& path,
                                                         price_profile::ProbeLine& line,
                                                         int unavailable_read_errno = 0) {
    constexpr auto operation = "read Disk PLE sysfs attribute";
    auto file = price_profile::open_probe_file(path.c_str(), operation);
    return file ? line.read(file.get(), operation, unavailable_read_errno) : std::nullopt;
}

inline std::string_view backing_word(std::string_view& value) {
    constexpr std::string_view whitespace = " \t\r\n\f\v";
    value.remove_prefix(std::min(value.find_first_not_of(whitespace), value.size()));
    const auto end = std::min(value.find_first_of(whitespace), value.size());
    const auto word = value.substr(0, end);
    value.remove_prefix(end);
    return word;
}

// The device number is only a sysfs lookup key. Re-enumerating a disk must
// not change its identity. Partitions inherit the parent disk's WWID.
inline std::string block_identity(const std::filesystem::path& sys_device) {
    std::error_code ec;
    auto disk = std::filesystem::canonical(sys_device, ec);
    price_profile::check_probe_error(ec, "resolve Disk PLE block device");
    if (ec) refuse_price_backing("Disk PLE requires visible block device topology");
    price_profile::ProbeLine line;
    std::string start;
    if (backing_exists(disk / "partition", "cannot identify Disk PLE partition")) {
        auto attribute = backing_attribute(disk / "start", line);
        const auto offset = attribute ? backing_word(*attribute) : std::string_view{};
        if (offset.empty() || offset.find_first_not_of("0123456789") != offset.npos)
            refuse_price_backing("Disk PLE requires an identified partition offset");
        start = offset;
        disk = disk.parent_path();
    }
    constexpr auto non_stacked = "Disk PLE requires a non-stacked block device";
    const std::filesystem::directory_iterator slaves(disk / "slaves", ec);
    price_profile::check_probe_error(ec, "inspect Disk PLE device stack");
    if (ec || slaves != std::filesystem::directory_iterator{} ||
        backing_exists(disk / "dm", non_stacked) || backing_exists(disk / "md", non_stacked))
        refuse_price_backing(non_stacked);
    // Hyper-V reports the guest disk ID, which survives moving the VHDX to another disk.
    if (auto vendor = backing_attribute(disk / "device/vendor", line);
        vendor && backing_word(*vendor) == "Msft") {
        if (auto model = backing_attribute(disk / "device/model", line);
            model && backing_word(*model) == "Virtual" && backing_word(*model) == "Disk")
            refuse_price_backing(
                "Disk PLE backing is a WSL virtual disk whose physical disk cannot be identified; "
                "use Host or Device PLE, or capture without Disk PLE");
    }
    for (const std::string_view attribute : {"wwid", "device/wwid"}) {
        // SCSI returns EINVAL when its VPD page supplies no usable LUN identifier.
        const int unavailable = attribute == "device/wwid" ? EINVAL : 0;
        if (auto wwid = backing_attribute(disk / attribute, line, unavailable); wwid && !wwid->empty()) {
            std::string identity(*wwid);
            if (!start.empty()) identity.append("/sector:").append(start);
            return identity;
        }
    }
    refuse_price_backing("Disk PLE requires a persistent block device identity");
}

using VolumeUuid = std::array<std::uint8_t, 16>;

inline bool backing_ioctl(int fd, unsigned long request, void* output) {
    if (::ioctl(fd, request, output) == 0) return true;
    const int error = errno;
    // Kernel/filesystem UAPI differences can leave this evidence unavailable.
    if (error != ENOTTY && error != EINVAL)
        price_profile::check_probe_errno(error, "query Disk PLE filesystem");
    return false;
}

inline VolumeUuid descriptor_uuid(int fd, long type) {
    // Linux UAPI, including when compiling with pre-6.9 userspace headers.
    struct { std::uint8_t len; VolumeUuid uuid; } fs{};
    if (backing_ioctl(fd, _IOR(0x15, 0, decltype(fs)), &fs) && fs.len == fs.uuid.size())
        return fs.uuid;
    if (type == EXT4_SUPER_MAGIC) {
        // EXT4_IOC_GETFSUUID encodes only the header size. UUID bytes follow it.
        struct Header { std::uint32_t len, flags; };
        struct { Header header; VolumeUuid uuid; } ext{{16, 0}, {}};
        if (backing_ioctl(fd, _IOR('f', 44, Header), &ext) && ext.header.len == ext.uuid.size())
            return ext.uuid;
    } else if (type == XFS_SUPER_MAGIC) {
        // XFS_IOC_FSGEOMETRY_V4, without a build dependency on xfsprogs.
        struct { std::uint32_t sizes[8]; std::uint64_t blocks[4]; VolumeUuid uuid;
                 std::uint32_t geometry[8]; } xfs{};
        static_assert(sizeof(xfs) == 112 && offsetof(decltype(xfs), uuid) == 64);
        if (backing_ioctl(fd, _IOR('X', 124, decltype(xfs)), &xfs)) return xfs.uuid;
    }
    return {};
}

inline speculative::DiskPriceFile price_file(io::FileView file) {
    constexpr auto direct = "Disk PLE requires an open direct-I/O backing file with known alignment";
    if (file.mode != io::ReadMode::Direct || !file.memory_alignment || !file.offset_alignment)
        refuse_price_backing(direct);
    const int flags = ::fcntl(file.descriptor, F_GETFL);
    if (flags < 0) {
        price_profile::check_probe_errno(errno, "read Disk PLE file flags");
        refuse_price_backing(direct);
    }
    if (!(flags & O_DIRECT)) refuse_price_backing(direct);
    struct stat st{};
    if (::fstat(file.descriptor, &st) != 0) {
        price_profile::check_probe_errno(errno, "stat Disk PLE file");
        refuse_price_backing(direct);
    }
    if (!S_ISREG(st.st_mode)) refuse_price_backing(direct);
    // A stacked filesystem may return its own UUID while routing different files
    // to different underlying volumes. Only attest to single-data-device layouts.
    struct statfs volume{};
    struct fsxattr attrs{};
    constexpr auto single_device = "Disk PLE requires a known single-device backing filesystem";
    if (::fstatfs(file.descriptor, &volume) != 0) {
        price_profile::check_probe_errno(errno, "stat Disk PLE filesystem");
        refuse_price_backing(single_device);
    }
    if (!(volume.f_type == EXT4_SUPER_MAGIC ||
          (volume.f_type == XFS_SUPER_MAGIC && backing_ioctl(file.descriptor, FS_IOC_FSGETXATTR, &attrs) &&
           !(attrs.fsx_xflags & FS_XFLAG_REALTIME))))
        refuse_price_backing(single_device);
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
            if (::stat(entry->path().c_str(), &volume) != 0) {
                price_profile::check_probe_errno(errno, "stat Disk PLE volume UUID link");
                continue;
            }
            if (S_ISBLK(volume.st_mode) && volume.st_rdev == st.st_dev) {
                uuid = entry->path().filename().string();
                std::erase(uuid, '-');
                break;
            }
        }
        price_profile::check_probe_error(ec, "iterate Disk PLE volume UUID links");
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
