#include "core/io/durable_file.h"
#include "fixtures/durable/posix_test.h"
#include "runtime/platform/linux/io_uring_checkpoint_backend.h"

#include <algorithm>
#include <span>
#include <vector>

using namespace durable_test;
using namespace ninfer::runtime;

int main() {
    Temp temp;
    const auto root = ninfer::io::DurableDirectory::open_root(temp.path, false);
    const auto capability = probe_io_uring_checkpoint_capability(root);
    if (!capability.available()) {
        std::cerr << "io_uring checkpoint read queue unavailable: " << capability.error.message()
                  << " (errno " << capability.error.value() << ")\n";
        return 77;
    }
    return run([&] {
        std::string original((4U << 20U) + 111, 'x');
        for (std::size_t i = 0; i < original.size(); ++i) original[i] = static_cast<char>(i % 137);
        write(temp.path / "source", original);
        auto queue = make_io_uring_checkpoint_read_queue(root);
        const auto file = root.open_read("source");
        // Deliberately replace the path and reopen nothing after the producer hands off its fd.
        root.rename("source", root, "previous", false);
        write(temp.path / "source", std::string(original.size(), 'z'));
        std::vector<std::byte> landed(original.size() - 3, std::byte{0x7a});
        const ContinuationCheckpointReadRequest request{3, landed};
        io_uring_checkpoint_test_fail_next_handle_allocation();
        try { (void)queue->submit(file.fd(), std::span(&request, 1)); throw std::logic_error("fault was hidden"); }
        catch (const std::bad_alloc&) {}
        check(std::ranges::all_of(landed, [](auto b) { return b == std::byte{0x7a}; }),
              "handle allocation failure exposed a destination");

        auto pending = queue->submit(file.fd(), std::span(&request, 1));
        pending.reset(); // Destruction, not a cancel CQE, must join the actual delivery.
        check(std::ranges::equal(landed, std::as_bytes(std::span(original)).subspan(3)),
              "queued read did not deliver the pinned unaligned range through EOF");

        // A batch spans two 4 MiB segments. Force partial kernel acceptance and then failure.
        io_uring_checkpoint_test_fail_next_submitted_batch();
        auto partial = queue->submit(file.fd(), std::span(&request, 1));
        try { partial->wait(); throw std::logic_error("partial submission was acknowledged"); }
        catch (const std::system_error& error) {
            check(error.code() == std::errc::io_error, "partial submission lost the failure");
        }
        check(!queue->available(), "fatal kernel result left a broken queue open to more reads");
    });
}
