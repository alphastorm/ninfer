#pragma once

#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <string_view>

namespace durable_test {

enum class Fault { Write, Close, Sync, BeforeRename, AfterRename, OpenDirectory, StageNamed };
using FaultHook = int (*)(Fault, std::string_view);
inline std::atomic<FaultHook> hook = nullptr;

inline int file_fault(Fault fault, int fd) {
    if (const auto observe = hook.load()) {
        const auto name = "/proc/self/fd/" + std::to_string(fd);
        std::array<char, 4096> path;
        const int previous = errno;
        const auto size = ::readlink(name.c_str(), path.data(), path.size());
        errno = previous;
        if (size >= 0) return observe(fault, {path.data(), static_cast<std::size_t>(size)});
    }
    return 0;
}

} // namespace durable_test

#ifdef NINFER_TEST_WRAP_OPENAT
extern "C" int __real_renameat2(int, const char*, int, const char*, unsigned);
extern "C" int __wrap_renameat2(int source, const char* name, int destination, const char* target, unsigned flags) {
    const int result = __real_renameat2(source, name, destination, target, flags);
    if (result == 0 && std::string_view(name).starts_with(".staging-"))
        if (const auto observe = durable_test::hook.load()) observe(durable_test::Fault::StageNamed, target);
    return result;
}
extern "C" int __real_openat(int, const char*, int, ...);
extern "C" int __wrap_openat(int fd, const char* name, int flags, ...) {
    if (flags & O_DIRECTORY) {
        const auto error = durable_test::file_fault(durable_test::Fault::OpenDirectory, fd);
        if (error > 0) { errno = error; return -1; }
    }
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list args;
        va_start(args, flags);
        const auto mode = va_arg(args, mode_t);
        va_end(args);
        return __real_openat(fd, name, flags, mode);
    }
    return __real_openat(fd, name, flags);
}
#endif

extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* bytes, size_t count) {
    const auto error = durable_test::file_fault(durable_test::Fault::Write, fd);
    if (error > 0) { errno = error; return -1; }
    if (error < 0 && count > 1) count /= 2;
    return __real_write(fd, bytes, count);
}

extern "C" int __real_close(int);
extern "C" int __wrap_close(int fd) {
    const auto error = durable_test::file_fault(durable_test::Fault::Close, fd);
    const auto result = __real_close(fd);
    if (error > 0) { errno = error; return -1; }
    return result;
}

extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    const auto error = durable_test::file_fault(durable_test::Fault::Sync, fd);
    if (error > 0) { errno = error; return -1; }
    return __real_fsync(fd);
}

extern "C" int __real_renameat(int, const char*, int, const char*);
extern "C" int __wrap_renameat(int source, const char* name, int destination, const char* target) {
    using namespace durable_test;
    const auto observe = hook.load();
    if (observe) {
        const auto error = observe(Fault::BeforeRename, target);
        if (error > 0) { errno = error; return -1; }
    }
    const auto result = __real_renameat(source, name, destination, target);
    if (result == 0 && observe) {
        const auto error = observe(Fault::AfterRename, target);
        if (error > 0) { errno = error; return -1; }
    }
    return result;
}
