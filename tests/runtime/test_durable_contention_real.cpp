#include "test_durable_gpu_fixture.h"
#include <iostream>

namespace {
using namespace ninfer;
using namespace test::checkpoint;
class HeldWriter : public Writer {
public:
    using Writer::Writer;
    std::binary_semaphore borrowing{0}, resume{0};
    bool first = true;
    bool write_file(std::string_view path, std::uint64_t offset, std::uint64_t total,
                    std::span<const std::byte> bytes, std::uint32_t alignment) override {
        if (std::exchange(first, false)) {
            borrowing.release();
            if (!resume.try_acquire_for(90s)) return false;
        }
        return Writer::write_file(path, offset, total, bytes, alignment);
    }
};
void run(const fs::path& root, std::uint64_t host_bytes) {
    require(fs::create_directory(root), "gate requires a fresh output directory");
    Engine engine(options(host_bytes));
    seed(engine);
    HeldWriter writer(root);
    auto export_job = std::async(std::launch::async, [&] {
        return Access::export_session(engine, digest, seed_tag, writer,
                                      {.staging_bytes = 1 << 20}, DurableSaveIntent::Explicit);
    });
    require(writer.borrowing.try_acquire_for(90s), "native writer did not reach a borrowed chunk");
    // Two real requests share the named input while its committed endpoint remains leased.
    auto a = engine.submit(named(engine), generation(20));
    auto b = engine.submit(named(engine, " Then list the next two."), generation(16));
    const auto result_a = a.wait(), result_b = b.wait();
    writer.resume.release();
    const auto exported = export_job.get();
    require(result_a.generated_token_ids.size() == 20 && result_b.generated_token_ids.size() == 16 &&
            result_a.stats.reused_prompt_tokens && result_b.stats.reused_prompt_tokens &&
            exported.state == DurableExportState::Exported, "fork or export failed under C2");
    bool replaced = false;
    require(Access::publish_export(engine, digest, seed_tag, exported.captured_epoch,
        [&] { replaced = true; return true; }).state == DurableExportState::Stale && !replaced,
        "overlapping submission failed to invalidate export epoch");
    require(exported.reclaim.prepare_attempts <= 2, "retried a full snapshot without arena progress");
    if (!host_bytes)
        require(exported.reclaim.host_shortage == DurableHostShortage::NoHostArena &&
                exported.reclaim.prepare_attempts == 2, "did not exercise the single staged fallback");
    // K4 must reject a prepared transaction invalidated by a same-session submission.
    if (host_bytes) {
        Reader reader(root);
        auto prepared = Access::prepare_import(engine, {digest, std::string(seed_tag),
            Access::session_epoch(engine, digest), "principal:" + std::string(64, 'c'), true, true},
            reader, identity(engine), exported.stats, {});
        require(prepared.state == DurablePrepareState::Prepared, "Host-only restore did not prepare");
        auto c = engine.submit(named(engine), generation(4));
        require(prepared.prepared->commit().reason == DurableReason::StalePublication,
                "K4 published handles over a later submission");
        require(c.wait().generated_token_ids.size() == 4, "failed K4 commit disturbed inference");
    }
    HeldWriter draining;
    auto last = std::async(std::launch::async, [&] {
        return Access::export_session(engine, digest, seed_tag, draining, {}, DurableSaveIntent::Final);
    });
    require(draining.borrowing.try_acquire_for(90s), "no writer borrow before stop");
    auto running = engine.submit(named(engine), generation(100));
    engine.request_stop();
    try { (void)running.wait(); }
    catch (const RequestError& e) { require(e.kind() == RequestErrorKind::Unavailable ||
        e.kind() == RequestErrorKind::Cancelled, "unexpected terminal stop reason"); }
    draining.resume.release();
    require(last.get().reason == DurableReason::Cancelled, "stop did not cancel active transfer");
}
} // namespace
int main(int argc, char** argv) {
    try {
        require(argc == 3, "usage: durable_contention_real OUTPUT_DIRECTORY HOST_BYTES");
        run(argv[1], std::stoull(argv[2]));
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
