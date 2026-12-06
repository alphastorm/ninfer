#include "test_durable_gpu_fixture.h"
#include <array>
#include <iostream>
#include <optional>

namespace {
using namespace ninfer;
using namespace test::checkpoint;

constexpr std::array<std::uint32_t, 2> fork_lengths{20, 16};

EngineOptions pin_prices(std::uint64_t host_bytes, const fs::path& table) {
    // Price pins require Adaptive. Use this only for the matched Host ID comparison.
    auto o = options(host_bytes);
    o.speculative.length_policy = SpeculativeLengthPolicy::Adaptive;
    o.save_speculative_cost_table = table;
    {
        Engine calibration(o);
        const auto& startup = calibration.startup_report().speculative;
        require(startup && startup->calibrated && startup->costs_pinned,
                "DFlash2 startup did not measure and pin prices");
    }
    o.save_speculative_cost_table.clear();
    o.speculative_cost_table.path = table;
    return o;
}

auto submit_forks(Engine& engine) {
    return std::array{engine.submit(named(engine), generation(fork_lengths[0])),
                      engine.submit(named(engine, " Then list the next two."), generation(fork_lengths[1]))};
}

void require_fixed_verification(const EngineOptions& o, const GenerationResult& result) {
    if (o.speculative.length_policy != SpeculativeLengthPolicy::Fixed) return;
    const auto& stats = result.stats.speculative;
    require(stats.proposed_tokens && stats.drafted_tokens && stats.rounds,
            "fixed DFlash2 C2 fork did not draft and verify a proposal");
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
struct Snapshot {
    RuntimeFingerprintV2 fingerprint;
    DurableCheckpointStats stats;
};
using ForkIds = std::array<std::vector<TokenId>, fork_lengths.size()>;
struct Reference {
    Snapshot snapshot;
    std::array<std::uint32_t, 2> reused;
    std::optional<ForkIds> ids{};
};
Reference run(const fs::path& root, const EngineOptions& o, bool capture_ids = false) {
    require(fs::create_directory(root), "gate requires a fresh output directory");
    Engine engine(o);
    seed(engine);
    HeldWriter writer(root);
    auto export_job = std::async(std::launch::async, [&] {
        return Access::export_session(engine, digest, seed_tag, writer,
                                      {.staging_bytes = 1 << 20}, DurableSaveIntent::Explicit);
    });
    require(writer.borrowing.try_acquire_for(90s), "native writer did not reach a borrowed chunk");
    // Two real requests share the named input while its committed endpoint remains leased.
    auto forks = submit_forks(engine);
    auto result_a = forks[0].wait(), result_b = forks[1].wait();
    writer.resume.release();
    const auto exported = export_job.get();
    require(result_a.generated_token_ids.size() == fork_lengths[0] &&
            result_b.generated_token_ids.size() == fork_lengths[1] &&
            result_a.stats.reused_prompt_tokens && result_b.stats.reused_prompt_tokens &&
            exported.state == DurableExportState::Exported, "fork or export failed under C2");
    require_fixed_verification(o, result_a);
    require_fixed_verification(o, result_b);
    bool replaced = false;
    require(Access::publish_export(engine, digest, seed_tag, exported.captured_epoch,
        [&] { replaced = true; return true; }).state == DurableExportState::Stale && !replaced,
        "overlapping submission failed to invalidate export epoch");
    require(exported.reclaim.prepare_attempts <= 2, "retried a full snapshot without arena progress");
    const auto host_bytes = o.context_cache.host_capacity_bytes.value();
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
    Reference reference{{identity(engine), exported.stats},
        {result_a.stats.reused_prompt_tokens, result_b.stats.reused_prompt_tokens}};
    if (capture_ids)
        reference.ids = ForkIds{std::move(result_a.generated_token_ids), std::move(result_b.generated_token_ids)};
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

void import_seed(Engine& engine, const fs::path& root, const Snapshot& ref) {
    Reader reader(root);
    auto prepared = Access::prepare_import(engine, {digest, std::string(seed_tag),
        Access::session_epoch(engine, digest), "principal:" + std::string(64, 'c'), true, true},
        reader, ref.fingerprint, ref.stats, {});
    require(prepared.state == DurablePrepareState::Prepared, "fresh engine failed native prepare");
    require(prepared.prepared->commit().state == DurableImportState::Imported,
            "fresh engine did not commit the complete native owner");
}

void restore_contention(const fs::path& root, const EngineOptions& o, const Reference& ref) {
    Engine engine(o);
    import_seed(engine, root, ref.snapshot);
    {
        RoundTripWriter bytes(root);
        auto exported = Access::export_session(engine, digest, seed_tag, bytes, {}, DurableSaveIntent::Explicit);
        require(exported.state == DurableExportState::Exported, "immediate re-export of restored owner failed");
        bytes.require_equal();
    }

    // This pair is the first inference on the cold imported owner.
    auto next = submit_forks(engine);
    bool ids_match = true;
    for (std::size_t i = 0; i < next.size(); ++i) {
        auto r = next[i].wait();
        require(r.stats.reused_prompt_tokens == ref.reused[i] &&
                r.generated_token_ids.size() == fork_lengths[i],
                "restored request did not reuse or finish its fork");
        require_fixed_verification(o, r);
        if (ref.ids && r.generated_token_ids != (*ref.ids)[i]) {
            std::cerr << root.filename().string() << " C2 fork " << i + 1 << ": restored IDs differ from live\n";
            ids_match = false;
        }
    }
    require(ids_match, "restored C2 IDs diverged from live");
}

void serial_control(const fs::path& root, std::uint64_t export_host_bytes, std::uint64_t restore_host_bytes) {
    require(fs::create_directory(root), "gate requires a fresh serial control directory");
    auto o = options(export_host_bytes);
    o.speculative = {};
    const auto [snapshot, expected] = [&] {
        Engine live(o);
        seed(live);
        // Read the tagged live seed without taking it over. The export still captures that owner.
        auto serial = sample(live);
        Writer writer(root);
        auto saved = Access::export_session(live, digest, seed_tag, writer, {}, DurableSaveIntent::Explicit);
        require(saved.state == DurableExportState::Exported, "serial control did not export the live seed");
        return std::pair{Snapshot{identity(live), saved.stats}, std::move(serial)};
    }();
    o.context_cache.host_capacity_bytes = restore_host_bytes;
    Engine restored(o);
    import_seed(restored, root, snapshot);
    require(sample(restored) == expected, "serial continuation diverged from live seed");
}

void fragment(const EngineOptions& o) {
    Engine engine(o);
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
        require(argc == 4, "usage: durable_contention_real OUTPUT_DIRECTORY HOST_BYTES FRAGMENT_BYTES");
        const fs::path root = argv[1];
        const auto host_bytes = std::stoull(argv[2]), fragment_bytes = std::stoull(argv[3]);
        require(host_bytes && fragment_bytes, "restore and fragmentation require Host arenas");
        const auto* compare = std::getenv("NINFER_TEST_COMPARE_CONCURRENT_IDS");
        const bool compare_ids = compare && std::string_view(compare) == "1";

        const auto host = options(host_bytes);
        const auto host_root = root / "host", staged_root = root / "staged";
        restore_contention(host_root, host, run(host_root, host));
        restore_contention(staged_root, host, run(staged_root, options(0)));

        const auto host_serial = root / "host-serial", staged_serial = root / "staged-serial";
        serial_control(host_serial, host_bytes, host_bytes);
        serial_control(staged_serial, 0, host_bytes);
        require(load(host_serial / "inventory.json") == load(staged_serial / "inventory.json"),
                "Host and Device-staged serial descriptors or delivered bytes differ");
        fragment(options(fragment_bytes));

        if (compare_ids) {
            const auto pinned = pin_prices(host_bytes, root / "host-prices.json");
            const auto pinned_root = root / "host-pinned";
            restore_contention(pinned_root, pinned, run(pinned_root, pinned, true));
        }
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
