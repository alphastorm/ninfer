#include "test_durable_gpu_fixture.h"
#include <array>
#include <iostream>

namespace {
using namespace ninfer;
using namespace test::checkpoint;

constexpr std::array<std::uint32_t, 2> fork_lengths{20, 16};

EngineOptions contention_options(std::uint64_t host_bytes) {
    auto o = options(host_bytes);
    o.speculative = {};
    return o;
}

struct SerialSample {
    std::uint32_t reused;
    std::vector<TokenId> ids;
    bool operator==(const SerialSample&) const = default;
};

SerialSample sample(Engine& engine) {
    auto input = named_input();
    input.context_cache.update_session_index = false;
    input.context_cache.allow_engine_automatic_shared_prefixes = false;
    input.context_cache.markers.clear();
    auto result = engine.generate(engine.prepare(std::move(input)), generation(fork_lengths[0]));
    require(result.stats.reused_prompt_tokens && result.generated_token_ids.size() == fork_lengths[0],
            "serial continuation did not reuse or finish the short fork");
    return {result.stats.reused_prompt_tokens, std::move(result.generated_token_ids)};
}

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
    SerialSample serial;
    std::array<std::uint32_t, 2> reused;
};
Reference run(const fs::path& root, std::uint64_t host_bytes) {
    require(fs::create_directory(root), "gate requires a fresh output directory");
    Engine engine(contention_options(host_bytes));
    seed(engine);
    // The tagged seed is the only live owner so far. Sample without taking it over;
    // the writer below will export that same owner, not the serial fork's output.
    auto serial = sample(engine);
    HeldWriter writer(root);
    auto export_job = std::async(std::launch::async, [&] {
        return Access::export_session(engine, digest, seed_tag, writer,
                                      {.staging_bytes = 1 << 20}, DurableSaveIntent::Explicit);
    });
    require(writer.borrowing.try_acquire_for(90s), "native writer did not reach a borrowed chunk");
    // Two real requests share the named input while its committed endpoint remains leased.
    auto a = engine.submit(named(engine), generation(fork_lengths[0]));
    auto b = engine.submit(named(engine, " Then list the next two."), generation(fork_lengths[1]));
    auto result_a = a.wait(), result_b = b.wait();
    writer.resume.release();
    const auto exported = export_job.get();
    require(result_a.generated_token_ids.size() == fork_lengths[0] &&
            result_b.generated_token_ids.size() == fork_lengths[1] &&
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
    Reference reference{identity(engine), exported.stats, std::move(serial),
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

void import_seed(Engine& engine, const fs::path& root, const Reference& ref) {
    Reader reader(root);
    auto prepared = Access::prepare_import(engine, {digest, std::string(seed_tag),
        Access::session_epoch(engine, digest), "principal:" + std::string(64, 'c'), true, true},
        reader, ref.fingerprint, ref.stats, {});
    require(prepared.state == DurablePrepareState::Prepared, "fresh engine failed native prepare");
    require(prepared.prepared->commit().state == DurableImportState::Imported,
            "fresh engine did not commit the complete native owner");
}

void restore_contention(const fs::path& root, std::uint64_t host_bytes, const Reference& ref) {
    Engine engine(contention_options(host_bytes));
    import_seed(engine, root, ref);
    {
        RoundTripWriter bytes(root);
        auto exported = Access::export_session(engine, digest, seed_tag, bytes, {}, DurableSaveIntent::Explicit);
        require(exported.state == DurableExportState::Exported, "immediate re-export of restored owner failed");
        bytes.require_equal();
    }

    // This pair is the first inference on the cold imported owner.
    std::array next{engine.submit(named(engine), generation(fork_lengths[0])),
                    engine.submit(named(engine, " Then list the next two."), generation(fork_lengths[1]))};
    for (std::size_t i = 0; i < next.size(); ++i) {
        auto r = next[i].wait();
        require(r.stats.reused_prompt_tokens == ref.reused[i] &&
                r.generated_token_ids.size() == fork_lengths[i],
                "restored request did not reuse or finish its fork");
    }
}

void restore_serial(const fs::path& root, std::uint64_t host_bytes, const Reference& ref) {
    Engine engine(contention_options(host_bytes));
    import_seed(engine, root, ref);
    require(sample(engine) == ref.serial, "serial continuation diverged from live seed");
}

void fragment(std::uint64_t host_bytes) {
    require(host_bytes != 0, "fragmentation needs a real Host arena");
    Engine engine(options(host_bytes));
    bool reclaimed = false, staged = false;
    // Alternating sizes leave private Host holders of different physical extents. Replacing
    // a stored turn removes its durable name, not its independently retained cache points.
    // The last turn needs a second Host KV block even after redundant replicas are released.
    constexpr std::array<unsigned, 13> lengths{
        48, 1200, 192, 1600, 72, 600, 144, 1400, 240, 900, 96, 1700, 7100};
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
    require(reclaimed, "fragmented Host arena did not exercise measured recovery");
    require(staged, "fragmented Host arena did not exercise residual staged fallback");
}
} // namespace
int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--fragment") {
            fragment(std::stoull(argv[2]));
        } else {
            require(argc == 4, "usage: durable_contention_real OUTPUT_DIRECTORY EXPORT_HOST_BYTES RESTORE_HOST_BYTES"
                               " | --fragment HOST_BYTES");
            auto reference = run(argv[1], std::stoull(argv[2]));
            // Import needs a Host arena even when the canonical export was Device-staged.
            const auto restore_host_bytes = std::stoull(argv[3]);
            restore_contention(argv[1], restore_host_bytes, reference);
            restore_serial(argv[1], restore_host_bytes, reference);
        }
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
