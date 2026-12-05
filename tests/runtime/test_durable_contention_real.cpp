#include "test_durable_gpu_fixture.h"
#include <array>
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
struct Reference {
    RuntimeFingerprintV2 fingerprint;
    DurableCheckpointStats stats;
    std::array<std::vector<TokenId>,2> next_ids;
    std::array<std::uint32_t,2> reused;
};
Reference run(const fs::path& root, std::uint64_t host_bytes) {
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
    auto result_a = a.wait(), result_b = b.wait();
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
    Reference reference{identity(engine), exported.stats,
        {std::move(result_a.generated_token_ids), std::move(result_b.generated_token_ids)},
        {result_a.stats.reused_prompt_tokens, result_b.stats.reused_prompt_tokens}};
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
    return reference;
}

void restore(const fs::path& root, std::uint64_t host_bytes, const Reference& ref) {
    Engine engine(options(host_bytes));
    Reader reader(root);
    auto prepared = Access::prepare_import(engine, {digest, std::string(seed_tag),
        Access::session_epoch(engine, digest), "principal:" + std::string(64, 'c'), true, true},
        reader, ref.fingerprint, ref.stats, {});
    require(prepared.state == DurablePrepareState::Prepared, "fresh engine failed native prepare");
    require(prepared.prepared->commit().state == DurableImportState::Imported,
            "fresh engine did not commit the complete native owner");
    std::array next{engine.submit(named(engine), generation(20)),
                    engine.submit(named(engine, " Then list the next two."), generation(16))};
    for (std::size_t i = 0; i < next.size(); ++i) {
        auto r = next[i].wait();
        require(r.stats.reused_prompt_tokens == ref.reused[i] && r.generated_token_ids == ref.next_ids[i],
                "restored request diverged from its uninterrupted fork");
    }
}

void fragment(std::uint64_t host_bytes) {
    require(host_bytes != 0, "fragmentation needs a real Host arena");
    Engine engine(options(host_bytes));
    bool reclaimed = false, staged = false;
    // Alternating sizes leave private Host holders of different physical extents. Replacing
    // a stored turn removes its durable name, not its independently retained cache points.
    constexpr std::array<unsigned, 12> lengths{48, 1200, 192, 1600, 72, 600, 144, 1400, 240, 900, 96, 1700};
    for (unsigned i = 0; i < lengths.size(); ++i) {
        std::string text = "case " + std::to_string(i);
        for (unsigned t = 0; t < lengths[i]; ++t) text += " sample";
        auto prompt = named(engine, text);
        auto tag = "turn-" + std::to_string(i);
        Access::set_checkpoint_tag(prompt, tag);
        require(engine.generate(std::move(prompt), generation(7)).generated_token_ids.size() == 7,
                "arena fill failed to decode");
        Access::response_stored(engine, digest, tag);
        Writer bytes;
        auto save = Access::export_session(engine, digest, tag, bytes, {}, DurableSaveIntent::Explicit);
        require(save.state == DurableExportState::Exported && save.reclaim.prepare_attempts <= 2 &&
                !bytes.inventory.empty(), "partial or repeated full export in fragmented arena");
        reclaimed |= save.reclaim.considered && save.reclaim.reclaimed_host_bytes;
        staged |= save.reclaim.prepare_attempts == 2 &&
                  (save.reclaim.host_shortage == DurableHostShortage::HostContiguity ||
                   save.reclaim.host_shortage == DurableHostShortage::HostCapacity);
        if (reclaimed && staged) break;
    }
    require(reclaimed && staged, "geometry did not produce both measured recovery and a residual staged fallback");
}
} // namespace
int main(int argc, char** argv) {
    try {
        require(argc == 3, "usage: durable_contention_real OUTPUT_DIRECTORY HOST_BYTES");
        if (std::string_view(argv[1]) == "--fragment") fragment(std::stoull(argv[2]));
        else {
            auto host = std::stoull(argv[2]);
            auto reference = run(argv[1], host);
            if (host) restore(argv[1], host, reference);
        }
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
