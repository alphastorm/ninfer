#pragma once

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <string_view>
#include <system_error>

namespace ninfer::price_profile {

// Missing, inaccessible, or unsupported evidence can be refused. Unexpected
// system errors (including resource exhaustion) must not admit adaptive startup.
inline bool unavailable_probe(std::error_code error) noexcept {
    using std::errc;
    return error == errc::no_such_file_or_directory || error == errc::not_a_directory ||
           error == errc::is_a_directory || error == errc::filename_too_long ||
           error == errc::too_many_symbolic_link_levels || error == errc::permission_denied ||
           error == errc::operation_not_permitted || error == errc::no_such_device ||
           error == errc::no_such_device_or_address || error == errc::operation_not_supported ||
           error == errc::function_not_supported;
}

inline void check_probe_error(std::error_code error, const char* operation) {
    if (!error) return;
    if (error == std::errc::not_enough_memory) throw std::bad_alloc();
    if (!unavailable_probe(error)) throw std::system_error(error, operation);
}

inline void check_probe_errno(int error, const char* operation) {
    check_probe_error({error, std::generic_category()}, operation);
}

struct CloseProbeFile {
    void operator()(std::FILE* file) const noexcept { std::fclose(file); }
};
using ProbeFile = std::unique_ptr<std::FILE, CloseProbeFile>;

inline ProbeFile open_probe_file(const char* path, const char* operation) {
    ProbeFile file(std::fopen(path, "rb"));
    if (!file) check_probe_errno(errno, operation);
    return file;
}

// Capture the read/getline error before parsing or closing the stream, including
// when libc returned a partial line. The buffer is reused for successive lines.
class ProbeLine {
public:
    ProbeLine() = default;
    ~ProbeLine() { std::free(bytes_); }
    ProbeLine(const ProbeLine&) = delete;
    ProbeLine& operator=(const ProbeLine&) = delete;

    std::optional<std::string_view> read(std::FILE* file, const char* operation,
                                         int unavailable_errno = 0) {
        errno = 0;
        const auto count = ::getline(&bytes_, &capacity_, file);
        const int error = errno;
        const bool failed = std::ferror(file);
        if (count < 0 || failed) {
            if (error || failed || !std::feof(file)) {
                const int code = error ? error : EIO;
                if (code != unavailable_errno) check_probe_errno(code, operation);
            }
            return std::nullopt;
        }
        std::string_view line(bytes_, static_cast<std::size_t>(count));
        if (line.ends_with('\n')) line.remove_suffix(1);
        return line;
    }

private:
    char* bytes_ = nullptr;
    std::size_t capacity_ = 0;
};

} // namespace ninfer::price_profile
