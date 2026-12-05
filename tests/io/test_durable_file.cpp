#include "core/io/durable_file.h"
#include "fixtures/durable/file_faults.h"
#include "fixtures/durable/posix_test.h"

#include <algorithm>
#include <span>
#include <system_error>

using namespace durable_test;
using ninfer::io::DurableDirectory;

namespace {
int faults(Fault op, std::string_view file) {
    static bool interrupted = false;
    if (file.ends_with("/payload") && op == Fault::Write) {
        if (!interrupted) {
            interrupted = true;
            return EINTR;
        }
        return -1; // Real, repeatedly short writes, followed by the final byte.
    }
    if (file.ends_with("/full-close") && op == Fault::Close) return ENOSPC;
    if (file.ends_with("/bad-sync") && op == Fault::Sync) return EIO;
    return 0;
}

void exercise() {
    Temp temp;
    const auto dir = DurableDirectory::open_root(temp.path / "nested" / "root", true);
    auto original = dir.create_exclusive("live");
    auto output = original.create_file("payload");
    constexpr std::string_view data = "partial-and-interrupted";
    hook.store(faults);
    output.write_exact(std::as_bytes(std::span(data)));
    output.sync();
    output.close();
    auto full = original.create_file("full-close");
    try { full.close(); throw std::logic_error("close hid a deferred disk-full error"); }
    catch (const std::system_error& error) {
        check(error.code() == std::errc::no_space_on_device, "close lost disk-full errno");
    }
    auto bad = original.create_file("bad-sync");
    try { bad.sync(); throw std::logic_error("sync hid an I/O error"); }
    catch (const std::system_error& error) {
        check(error.code() == std::errc::io_error, "sync lost errno");
    }
    hook.store(nullptr);
    auto read_fd = original.open_read("payload");
    std::array<std::byte, data.size()> landed;
    check(read_fd.read_exact(landed) && std::ranges::equal(landed, std::as_bytes(std::span(data))),
          "partial writes lost bytes");
    std::array<std::byte, data.size() + 1> beyond;
    check(!read_fd.read_exact(beyond), "past EOF was accepted as an exact read");
    std::filesystem::create_directory(temp.path / "foreign");
    write(temp.path / "foreign" / "keep", "keep");
    std::filesystem::rename(temp.path / "nested" / "root" / "live", temp.path / "nested" / "root" / "moved");
    std::filesystem::create_directory_symlink(temp.path / "foreign", temp.path / "nested" / "root" / "live");
    auto pinned = original.create_file("only-pinned");
    pinned.close();
    check(std::filesystem::exists(temp.path / "nested" / "root" / "moved" / "only-pinned"),
          "pinned directory was looked up again by path");
    try { (void)dir.directory("live").open_read("keep"); throw std::logic_error("ancestor link was followed"); }
    catch (const std::system_error&) {}
    check(dir.remove_tree("live") && read(temp.path / "foreign" / "keep") == "keep",
          "removal traversed a final symlink");
    check(!dir.remove_tree("live"), "missing removal was reported as a mutation");
    dir.rename("moved", dir, "renamed", false);
    dir.sync();
    check(dir.directory("renamed").tree_bytes() == data.size(), "miscounted anchored disk usage");
}
} // namespace

int main() { return run(exercise); }
