#include "test_durable_gpu_fixture.h"
#include <atomic>
#include <iostream>

namespace {
using namespace ninfer;
using namespace test::checkpoint;
struct Generation {
    fs::path root;
    DurableCheckpointStats stats;
    DurableLimits limits;
    RuntimeFingerprintV2 identity;
    std::atomic<bool> current{true}, invalidated{false};
};
class Oracle final : public ReclaimableSessionOracle, public PressureCheckpointHandler {
    struct Proof final : ReclaimableSessionProof {
        std::shared_ptr<Generation> generation;
        std::shared_ptr<const Reader> pinned;
        auto reader() const noexcept -> std::shared_ptr<const ContinuationCheckpointReader> override { return pinned; }
        auto expected_stats() const noexcept -> const DurableCheckpointStats& override { return generation->stats; }
        auto fingerprint() const noexcept -> const RuntimeFingerprintV2& override { return generation->identity; }
        auto limits() const noexcept -> const DurableLimits& override { return generation->limits; }
        ProofStatus attest() noexcept override { return pinned->verify_complete() ? ProofStatus::Available : ProofStatus::Rejected; }
        CurrentGenerationGuard try_guard_current() const noexcept override {
            // DELETE wins immediately before the destructive worker turn.
            generation->current = false;
            return {};
        }
    };
public:
    bool allows_pressure_loss() const noexcept override { return true; }
    std::shared_ptr<Generation> generation;
    std::binary_semaphore stale{0};
    ProofLookup pin_recoverable(std::string_view s, std::string_view t) const noexcept override {
        if (s != digest || t != seed_tag || !generation->current) return {};
        try {
            auto proof = std::make_unique<Proof>();
            proof->generation = generation;
            proof->pinned = std::make_shared<Reader>(generation->root);
            return {ProofStatus::Available, std::move(proof)};
        } catch (...) { return {ProofStatus::Transient}; }
    }
    void save_before_eviction(std::span<PressureCheckpointVictim> victims) noexcept override {
        for (auto& v : victims) {
            if (v.session_sha256 != digest || v.checkpoint_tag != seed_tag) continue;
            v.outcome = PressureCheckpointOutcome::Settled;
            if (generation->invalidated) {
                v.outcome = PressureCheckpointOutcome::Abandoned;
                v.reason = DurableReason::Capacity;
            }
        }
    }
    PressureCheckpointOutcome invalidate_saved(std::string_view s, std::string_view t) noexcept override {
        if (s == digest && t == seed_tag && !generation->invalidated.exchange(true)) stale.release();
        return PressureCheckpointOutcome::Pending;
    }
};

void run(const fs::path& dir, unsigned context_tokens, std::uint64_t host_bytes) {
    require(std::getenv("NINFER_TEST_QWEN4_DEVICE_BYTES"), "set a tight Device budget");
    require(fs::create_directory(dir), "gate requires a fresh output directory");
    Engine engine(options(host_bytes));
    seed(engine);
    Writer writer(dir);
    auto saved = Access::export_session(engine, digest, seed_tag, writer, {}, DurableSaveIntent::Explicit);
    require(saved.state == DurableExportState::Exported, "failed to save pressure proof");
    auto policy = std::make_shared<Oracle>();
    auto g = policy->generation = std::make_shared<Generation>();
    g->stats = saved.stats;
    g->root = dir;
    g->identity = identity(engine);
    Access::set_reclaimable_session_oracle(engine, policy);
    Access::set_pressure_checkpoint_handler(engine, policy);
    auto fill = [&](TokenId token) {
        return engine.submit(engine.prepare_tokens(std::vector<TokenId>(context_tokens, token)),
                             generation(256));
    };
    auto paused = fill(11);
    auto other = fill(12);
    require(policy->stale.try_acquire_for(120s) && !g->current,
            "geometry did not force re-attestation of a stale generation");
    // Refusing the second attestation must not strand the earlier plan or the worker.
    Access::notify_checkpoint_progress(engine);
    auto fresh = engine.submit(engine.prepare_tokens({13,14,15}), generation(3), OutputConsumerMode::Aggregate,
        {}, std::chrono::steady_clock::now() + 15s);
    try { require(fresh.wait().generated_token_ids.size() == 3, "fresh work did not decode"); }
    catch (const RequestError& e) {
        require(e.kind() == RequestErrorKind::QueueTimeout || e.kind() == RequestErrorKind::Overloaded,
                "unclassified fresh arrival refusal");
    }
    auto a = paused.wait(), b = other.wait();
    require(a.generated_token_ids.size() == 256 && b.generated_token_ids.size() == 256 &&
            a.stats.scheduling.preemptions + b.stats.scheduling.preemptions &&
            a.stats.scheduling.replay_restores + b.stats.scheduling.replay_restores,
            "geometry did not exercise C2 preemption and replay to completion");
    auto keep = engine.submit(engine.prepare_tokens({31,9}), generation(7));
    auto cancel = engine.submit(engine.prepare_tokens({23,8}), generation(200));
    try { require(cancel.wait(nullptr, CancellationView([] { return true; })).finish_reason ==
                  FinishReason::Cancelled, "cancelled request was not retired"); }
    catch (const RequestError& e) { require(e.kind() == RequestErrorKind::Cancelled, "wrong cancellation reason"); }
    require(keep.wait().generated_token_ids.size() == 7, "sibling failed after cancellation");
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 4, "usage: durable_pressure_real NEW_DIRECTORY PROMPT_TOKENS HOST_BYTES");
        run(argv[1], std::stoul(argv[2]), std::stoull(argv[3]));
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
