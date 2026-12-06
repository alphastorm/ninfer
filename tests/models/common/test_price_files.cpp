#include "fixtures/durable/posix_test.h"
#include "models/common/speculative/loaded_build.h"
#include "models/qwen4/ple/disk/price_backing.h"

#include <cstdarg>
#include <cstring>

namespace {
namespace spec = ninfer::models::speculative;
namespace disk = ninfer::models::qwen4::ple::disk;
using durable_test::check;
using durable_test::write;
constexpr disk::VolumeUuid uuid{0x31, 0x82, 0x1c, 0x08, 0xa9, 0xff, 0x19, 0x88,
                                0x41, 0x56, 0x39, 0xed, 0x21, 0x2b, 0x19, 0xc1};
}

// Model the old kernel's two different identity spaces without needing a
// particular filesystem under the test runner. The VM mappings remain real.
extern "C" int __real_fstat(int, struct stat*);
extern "C" int __wrap_fstat(int fd, struct stat* st) {
    const int rc = __real_fstat(fd, st);
    if (!rc && S_ISREG(st->st_mode)) st->st_dev ^= 1;
    return rc;
}

// 6.6 kernel UAPI: no generic UUID query, ext4 returns 16 bytes following
// the caller-sized header, XFS returns them at byte 64 of its v4 geometry.
extern "C" int __wrap_ioctl(int, unsigned long request, ...) {
    va_list args;
    va_start(args, request);
    auto* out = static_cast<unsigned char*>(va_arg(args, void*));
    va_end(args);
    if (request == _IOC(_IOC_READ, 'f', 44, 8)) {
        std::uint32_t header[2];
        std::memcpy(header, out, sizeof(header));
        if (header[0] == 16 && header[1] == 0) {
            std::memcpy(out + 8, uuid.data(), 16);
            return 0;
        }
    } else if (request == _IOC(_IOC_READ, 'X', 124, 112)) {
        std::memcpy(out + 64, uuid.data(), 16);
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

int main() {
    return durable_test::run([] {
        const auto exe = durable_test::read("/proc/self/exe");
        const auto expected = ninfer::crypto::sha256_hex(
            ninfer::crypto::sha256(std::as_bytes(std::span(exe))));
        check(spec::loaded_build().executable == expected, "unchanged mapped executable was not identified");
        for (auto type : {EXT4_SUPER_MAGIC, XFS_SUPER_MAGIC})
            check(disk::descriptor_uuid(0, type) == uuid, "failed to resolve legacy filesystem UUID");

        durable_test::Temp tmp;
        const auto device = tmp.path / "devices" / "disk";
        const auto partition = device / "part";
        std::filesystem::create_directories(device / "slaves");
        std::filesystem::create_directories(device / "device");
        std::filesystem::create_directories(partition);
        write(device / "device/wwid", "naa.1234\n");
        write(partition / "partition", "1\n");
        write(partition / "start", "2048\n");
        const auto before = tmp.path / "8:17", after = tmp.path / "8:65";
        std::filesystem::create_directory_symlink(partition, before);
        const auto first = disk::block_identity(before);
        std::filesystem::rename(before, after);
        check(disk::block_identity(after) == first, "disk re-enumeration changed the price key");
        write(device / "device/wwid", "naa.5678\n");
        check(disk::block_identity(after) != first, "replacement medium kept the price key");
        const auto refused = [&] {
            try { (void)disk::block_identity(after); }
            catch (const ninfer::price_profile::Refusal& error) {
                check(error.reason() == ninfer::SpeculativeCostTableRefusal::UnattestedDisk,
                      "backing failure lost its typed refusal");
                return;
            }
            throw std::runtime_error("unidentified physical backing was accepted");
        };
        for (auto stack : {"dm", "md", "slaves/child"}) {
            std::filesystem::create_directory(device / stack);
            refused();
            std::filesystem::remove(device / stack);
        }
        std::filesystem::remove(device / "device/wwid");
        refused();
    });
}
