#include "core/io/durable_file.h"
#include "fixtures/durable/posix_test.h"
#include "runtime/platform/linux/io_uring_checkpoint_backend.h"

using namespace durable_test;

int main() {
    Temp temp;
    const auto root = ninfer::io::DurableDirectory::open_root(temp.path, false);
    const auto capability = ninfer::runtime::probe_io_uring_checkpoint_capability(root);
    if (!capability.available()) {
        std::cerr << "io_uring checkpoint capability unavailable: " << capability.error.message()
                  << " (errno " << capability.error.value() << ")\n";
        return 77;
    }
    return run([&] {
        write(temp.path / "payload", std::string(4096, 'w'));
        const auto file = root.open_read("payload");
        const auto evidence = ninfer::runtime::io_uring_checkpoint_test_delayed_teardown(file.fd());
        check(evidence.accepted == 2 && evidence.pending_at_failure != 0,
              "injected failure did not have an original request in flight");
        check(evidence.retired == evidence.accepted && evidence.poisoned_buffer_unchanged,
              "cancellation was mistaken for retirement of original CQEs");
    });
}
