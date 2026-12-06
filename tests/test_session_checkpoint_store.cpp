#include "fixtures/durable/file_faults.h"
#include "fixtures/durable/store_test.h"
#include "runtime/platform/linux/io_uring_checkpoint_backend.h"

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>

using namespace durable_test;
using Load = sv::SessionCheckpointLoadState;

namespace {
const std::string_view new_state = "changed--state!!";
std::atomic<int> failure{0};
std::atomic<bool> pointer_renamed{false};
int barrier_fd = -1;
Fault barrier = Fault::BeforeRename;

int pointer_fault(Fault op, std::string_view name) {
    if (name == "current" && op == Fault::AfterRename) pointer_renamed = true;
    if (barrier_fd >= 0 && name == "current" && op == barrier) {
        const char marker = 'W';
        (void)__real_write(barrier_fd, &marker, 1);
        for (;;) ::pause();
    }
    if (failure == 1 && op == Fault::Close && name.ends_with("/manifest.mac")) return EDQUOT;
    if (failure == 2 && op == Fault::BeforeRename && name == "current") return ENOSPC;
    if (failure == 3 && pointer_renamed && op == Fault::Sync && name.ends_with(session)) return EIO;
    return 0;
}

void kill_at_pointer(const sv::SessionCheckpointStoreOptions& options, Fault fault, std::string_view tag) {
    int notify[2];
    check(::pipe(notify) == 0, "create publication barrier pipe");
    const auto child = ::fork();
    if (child == 0) {
        ::close(notify[0]);
        failure = 0; // The kill barrier is the only injected fault in this writer.
        barrier_fd = notify[1];
        barrier = fault;
        hook.store(pointer_fault);
        sv::SessionCheckpointStore store(options, identity(), std::make_shared<FileReadQueue>());
        const auto result = save(store, snapshot(session, std::string(tag)), new_state);
        const char done = result.committed() ? 'A' : 'R';
        (void)__real_write(notify[1], &done, 1);
        ::_exit(1);
    }
    check(child > 0, "fork publication writer");
    ::close(notify[1]);
    pollfd event{notify[0], POLLIN, 0};
    char marker = '\0';
    const bool reached = ::poll(&event, 1, 2000) == 1 && ::read(notify[0], &marker, 1) == 1;
    ::close(notify[0]);
    bool excluded = false;
    try {
        sv::SessionCheckpointStore rival(options, identity(), std::make_shared<FileReadQueue>());
        rival.collect_garbage();
    } catch (const sv::CheckpointFailure& e) { excluded = e.reason == Reason::TransactionBusy; }
    const auto killed = ::kill(child, SIGKILL);
    int status = 0;
    const auto joined = ::waitpid(child, &status, 0);
    check(reached && marker == 'W', "writer acknowledged or failed instead of reaching the publication barrier");
    check(!killed && joined == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "publication writer did not die at the barrier");
    check(excluded, "second catalog could collect a live publisher's unpublished generation");
}

void publication_faults() {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    const auto old = save(store, snapshot());
    check(old.committed(), "initial checkpoint was not published");
    const auto anchor = read(current(temp.path));
    auto proof = store.pin_recoverable(session, "resp-a").proof;
    validate(*proof->reader());
    check(proof->attest() == rt::ProofStatus::Available, "seed generation guard before rename failures");
    for (const int mode : {1, 2, 3}) {
        pointer_renamed = false;
        failure = mode;
        hook.store(pointer_fault);
        const auto result = save(store, snapshot(session, "resp-fault"), new_state);
        hook.store(nullptr);
        check(!result.committed() && result.generation.empty() &&
              result.reason == (mode == 3 ? Reason::IoUnavailable : Reason::Capacity), "fault was falsely acknowledged");
        if (mode < 3) {
            check(read(current(temp.path)) == anchor && proof->try_guard_current(),
                  "failed pre-publication changed current or left its guard permanently closed");
        } else {
            const auto loaded = store.load(session);
            check(loaded.checkpoint && loaded.checkpoint->responses.latest_response_id == "resp-fault",
                  "post-rename sync failure destructively undid an observed pointer");
            validate(*loaded.checkpoint->engine, new_state);
        }
    }
}

void restart_with_exclusive_root() {
    Temp temp;
    const auto queue = std::make_shared<FileReadQueue>();
    check(save(sv::SessionCheckpointStore(store_options(temp.path), identity(), queue),
               snapshot(session, "resp-fault"), new_state).committed(), "seed restart generation");
    for (const auto gate : {Fault::BeforeRename, Fault::AfterRename}) {
        kill_at_pointer(store_options(temp.path), gate, "resp-after-kill");
        sv::SessionCheckpointStore reopened(store_options(temp.path), identity(), queue);
        const auto load = reopened.load(session);
        const auto expected = gate == Fault::BeforeRename ? "resp-fault" : "resp-after-kill";
        check(load.checkpoint && load.checkpoint->responses.latest_response_id == expected,
              "reopen chose an incomplete or unpublished generation");
        validate(*load.checkpoint->engine, new_state);
        reopened.collect_garbage();
        for (const auto& entry : std::filesystem::directory_iterator(current(temp.path).parent_path()))
            check(!entry.path().filename().string().starts_with(".current-"),
                  "restart cleanup leaked an unpublished pointer");
    }
}

void gc_requires_confirmed_pointer() {
    for (const bool deleting : {false, true}) {
        Temp temp;
        sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
        const auto first = save(store, snapshot());
        check(first.committed(), "seed acknowledged generation");
        failure = 3;
        pointer_renamed = deleting;
        if (deleting) {
            const auto old = store.load(session);
            hook.store(pointer_fault);
            check(store.erase(session, old.checkpoint->version).reason == Reason::IoUnavailable &&
                  !std::filesystem::exists(current(temp.path)), "expected visible, unconfirmed deletion");
        } else {
            hook.store(pointer_fault);
            check(save(store, snapshot(session, "resp-b")).reason == Reason::IoUnavailable &&
                  read(current(temp.path)) != first.generation + "\n", "expected visible, unconfirmed replacement");
        }
        // No load or physical pin on the old generation. Exercise both the quota scan and direct GC.
        check(save(store, snapshot(foreign)).committed(), "unrelated session with spare quota could not save");
        store.collect_garbage();
        const auto old_dir = generations(temp.path) / first.generation;
        check(std::filesystem::exists(old_dir), "GC removed the last acknowledged generation before pointer sync");
        if (deleting) check(store.load(session).reason == Reason::IoUnavailable, "unconfirmed absence reported missing");
        hook.store(nullptr);
        store.collect_garbage();
        check(!std::filesystem::exists(old_dir), "confirmed retirement did not reclaim the old generation");
        const auto disk = store.load(session);
        check(deleting ? disk.state == Load::Missing : disk.checkpoint && disk.checkpoint->responses.latest_response_id == "resp-b",
              "confirmed pointer did not select the expected checkpoint");
    }
}

void origin_and_read_failures() {
    Temp temp;
    const auto queue = std::make_shared<FileReadQueue>();
    const auto options = store_options(temp.path);
    const auto saved = save(sv::SessionCheckpointStore(options, identity(), queue), snapshot());
    check(saved.committed(), "save for origin test failed");
    {
        sv::SessionCheckpointStore changed_dtype(options, identity("fp32"), queue);
        check(changed_dtype.load(session).reason == Reason::FingerprintMismatch &&
              std::filesystem::exists(current(temp.path)), "different effective dtype exposed a reader or mutated disk");
    }
    sv::SessionCheckpointStore store(options, identity(), queue);
    const auto root = generations(temp.path) / saved.generation;
    const auto original = read(root / "manifest.json");
    const auto mac = read(root / "manifest.mac");
    write(root / "manifest.json", R"({"nested":{"schema_version":3},"schema_version":2})");
    write(root / "manifest.mac", std::string(64, '0'));
    check(store.load(session).reason == Reason::IncompatibleSchema && std::filesystem::exists(current(temp.path)),
          "legacy schema refusal trusted or mutated an unauthenticated manifest");
    write(root / "manifest.json", original);
    std::filesystem::remove(root / "manifest.mac");
    check(store.load(session).reason == Reason::OriginRequired && std::filesystem::exists(current(temp.path)),
          "missing origin was treated as corruption");
    write(root / "manifest.mac", mac);
    auto loaded = store.load(session, "resp-a");
    check(loaded.checkpoint && loaded.checkpoint->origin_authenticated, "authenticated load failed");
    std::array<std::byte, index_bytes.size()> data;
    queue->fail_reads = true;
    check(!loaded.checkpoint->engine->read_file("engine/index.cbor", 0, data) &&
          loaded.checkpoint->engine->failure_reason() == Reason::IoUnavailable &&
          store.load(session).state == Load::Available, "transient I/O was classified as corruption");
    queue->fail_reads = false;
    auto fresh = loaded.checkpoint->engine->fresh_reader();
    write(root / "engine" / "index.cbor", std::string(index_bytes.size(), 'x'));
    check(!fresh->read_file("engine/index.cbor", 0, data) &&
          fresh->failure_reason() == Reason::PayloadDigestMismatch && data.front() == std::byte{'x'},
          "reader did not hash the bytes actually delivered");
    check(store.load(session).state == Load::Corrupt && !std::filesystem::exists(current(temp.path)),
          "verified corruption did not retire its own pointer");

    const auto replacement = save(store, snapshot(session, "resp-valid"));
    check(replacement.committed(), "replacement after quarantine failed");
    const auto replacement_root = generations(temp.path) / replacement.generation;
    const auto duplicate = "{\"schema_version\":3," + read(replacement_root / "manifest.json").substr(1);
    write(replacement_root / "manifest.json", duplicate);
    write(replacement_root / "manifest.mac", sv::checkpoint_manifest_mac(*options.origin_key, duplicate));
    check(store.load(session).reason == Reason::InvalidManifest, "duplicate key passed after origin authentication");
}

void pinned_current_and_quota() {
    Temp temp;
    auto options = store_options(temp.path);
    const auto queue = std::make_shared<FileReadQueue>();
    const auto first = save(sv::SessionCheckpointStore(options, identity(), queue), snapshot());
    options.quota_bytes = 2 * ninfer::io::DurableDirectory::open_root(temp.path, false).tree_bytes();
    sv::SessionCheckpointStore store(options, identity(), queue);
    auto proof = store.pin_recoverable(session, "resp-a").proof;
    check(first.committed() && proof && !proof->try_guard_current(), "generation pin alone authorized reclaim");
    check(!store.pin_recoverable(session, "different-tag").proof && !store.pin_recoverable(foreign, "resp-a").proof,
          "store granted proof for a wrong owner/tag");
    validate(*proof->reader());
    check(proof->attest() == rt::ProofStatus::Available, "complete same-tag proof failed re-attestation");
    auto guard = proof->try_guard_current();
    check(static_cast<bool>(guard), "complete proof failed to acquire exclusion");
    const auto prior = store.load(session);
    const auto blocked = save(store, snapshot(session, "resp-b"), new_state);
    check(!blocked.committed() && blocked.reason == Reason::TransactionBusy &&
          store.erase(session, prior.checkpoint->version).reason == Reason::TransactionBusy,
          "replace or DELETE crossed a guarded destructive turn");
    check(store.load(session).checkpoint->generation == first.generation, "guarded generation was replaced");
    const auto too_large_for_both = save(store, snapshot(foreign, "resp-other"), std::string(4000, 'l'));
    check(!too_large_for_both.committed() && too_large_for_both.reason == Reason::Quota &&
          store.load(session).checkpoint->generation == first.generation,
          "quota revoked an outstanding proof pin");
    guard = {};
    check(save(store, snapshot(session, "resp-b"), new_state).committed(), "valid replacement refused");
    check(!proof->try_guard_current() && proof->attest() == rt::ProofStatus::Rejected &&
          store.erase(session, prior.checkpoint->version).reason == Reason::StaleRevision,
          "freshness guard still authorized a replaced generation");
    auto reread = proof->reader()->fresh_reader();
    validate(*reread);
    store.collect_garbage();
    check(std::filesystem::exists(generations(temp.path) / first.generation),
          "GC revoked an old physical generation pin");
}

void confined_root() {
    Temp temp, outside;
    const auto root = temp.path / "configured";
    const auto moved = temp.path / "retained";
    const auto queue = std::make_shared<FileReadQueue>();
    sv::SessionCheckpointStore store(store_options(root), identity(), queue);
    std::filesystem::rename(root, moved);
    std::filesystem::create_directory_symlink(outside.path, root);
    const auto result = save(store, snapshot());
    check(result.committed() && !std::filesystem::exists(outside.path / "sessions") &&
          std::filesystem::exists(current(moved)), "store followed replacement path instead of pinned root");
}

void exact_fit_replacement() {
    Temp temp;
    auto options = store_options(temp.path);
    const auto queue = std::make_shared<FileReadQueue>();
    check(save(sv::SessionCheckpointStore(options, identity(), queue), snapshot()).committed(), "seed exact fit");
    options.quota_bytes = ninfer::io::DurableDirectory::open_root(temp.path, false).tree_bytes();
    sv::SessionCheckpointStore store(options, identity(), queue);
    const auto second = save(store, snapshot(session, "resp-b"));
    check(second.committed() && store.load(session).checkpoint->generation == second.generation &&
          ninfer::io::DurableDirectory::open_root(temp.path, false).tree_bytes() == options.quota_bytes,
          "replacement charged the retired pointer against its exact-fit quota");
}

void reopened_quota(bool making_space) {
    Temp temp;
    auto options = store_options(temp.path);
    const auto queue = std::make_shared<FileReadQueue>();
    const std::string larger(4096, 'r');
    const auto first = save(sv::SessionCheckpointStore(options, identity(), queue), snapshot(), larger);
    check(first.committed(), "could not seed acknowledged current");
    const auto root = ninfer::io::DurableDirectory::open_root(temp.path, false);
    options.quota_bytes = root.tree_bytes();
    kill_at_pointer(options, Fault::BeforeRename, "resp-b");
    sv::SessionCheckpointStore reopened(options, identity(), queue);
    if (making_space) {
        const auto next = save(reopened, snapshot(session, "resp-c"));
        check(next.committed(), "make_space charged an already unlinked scratch marker");
        const auto disk = reopened.load(session, "resp-c");
        check(disk.checkpoint && disk.checkpoint->generation == next.generation, "replacement is not current");
        validate(*disk.checkpoint->engine);
    } else {
        reopened.collect_garbage(); // No reader or protected digest.
        const auto disk = reopened.load(session, "resp-a");
        check(disk.checkpoint && disk.checkpoint->generation == first.generation,
              "scratch collection evicted an acknowledged exact-fit current");
        validate(*disk.checkpoint->engine, larger);
    }
    check(root.tree_bytes() <= options.quota_bytes, "reopened scratch cleanup left usage above quota");
}

void scratch_marker_sync_fit(bool fits) {
    Temp temp;
    auto options = store_options(temp.path);
    const auto queue = std::make_shared<FileReadQueue>();
    const auto first = save(sv::SessionCheckpointStore(options, identity(), queue), snapshot());
    check(first.committed(), "could not seed acknowledged current");
    const auto root = ninfer::io::DurableDirectory::open_root(temp.path, false);
    const auto live = root.tree_bytes();
    // Two identical live footprints fit, even if the unlinked marker returns.
    options.quota_bytes = 2 * live + std::filesystem::file_size(current(temp.path)) - !fits;
    kill_at_pointer(options, Fault::BeforeRename, "resp-b");
    sv::SessionCheckpointStore reopened(options, identity(), queue);
    check(reopened.load(session).checkpoint.value().generation == first.generation, "could not cache current");
    static bool faulted;
    faulted = false;
    hook.store(+[](Fault op, std::string_view name) {
        if (op == Fault::Sync && name.ends_with(session) && !std::exchange(faulted, true)) return EIO;
        return 0;
    });
    const auto next = save(reopened, snapshot(foreign));
    hook.store(nullptr);
    check(faulted, "did not reach marker directory sync");
    if (fits) {
        check(next.committed(), "marker sync error skipped independently sufficient tombstone cleanup");
        check(reopened.load(foreign).checkpoint.value().generation == next.generation, "new current was not retained");
    } else {
        check(!next.committed() && next.reason == Reason::IoUnavailable && reopened.load(foreign).state == Load::Missing,
              "unconfirmed marker unlink proved a fit");
    }
    check(reopened.load(session).checkpoint.value().generation == first.generation, "scratch cleanup lost old current");
}

void retained_marker_credit() {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    check(save(store, snapshot()).committed(), "could not seed reclaimable generation");
    const auto root = ninfer::io::DurableDirectory::open_root(temp.path, false);
    const auto bytes = root.tree_bytes();
    check(store.erase(session, store.load(session).checkpoint->version).erased, "could not retire current");
    const auto before = store.terminal().storage();
    hook.store(+[](Fault op, std::string_view name) { return op == Fault::BeforeRename && name == "current" ? EIO : 0; });
    const auto failed = save(store, snapshot());
    hook.store(nullptr);
    check(failed.reason == Reason::IoUnavailable && !store.may_hold(session) && root.tree_bytes() == bytes,
          "failed replacement did not retain exactly the independently reclaimed footprint");
    check(store.terminal().storage() == before, "surviving marker funded a storage retry without freeing space");

    // Repeat with the same footprint, but fail just after the pointer move.
    // The marker now replaces the prior current pointer; those bytes really left.
    store.collect_garbage();
    check(save(store, snapshot(foreign)).committed() && save(store, snapshot()).committed() &&
          store.erase(session, store.load(session).checkpoint->version).erased, "could not reseed reclaimed bytes");
    const auto occupied = root.tree_bytes();
    const auto prior = store.terminal().storage();
    hook.store(+[](Fault op, std::string_view name) { return op == Fault::AfterRename && name == "current" ? EIO : 0; });
    const auto moved = save(store, snapshot(foreign));
    hook.store(nullptr);
    check(moved.reason == Reason::IoUnavailable && root.tree_bytes() == occupied - read(current(temp.path, foreign)).size() &&
          store.terminal().storage() == prior + 1, "displaced current pointer hid real net reclamation");
}

void durable_marker_cleanup() {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    // Refuse before the pointer move. Private removal unlinks the generation
    // but cannot sync its parent, leaving the original marker in place.
    const auto failed = store.save(snapshot(), [](auto& w) { return stream(w); }, [](auto, const auto&) {
        hook.store(+[](Fault op, std::string_view name) { return op == Fault::Sync && name.ends_with("/generations") ? EIO : 0; });
        return rt::DurablePublicationResult{};
    });
    const auto dir = generations(temp.path);
    std::filesystem::path marker;
    for (const auto& entry : std::filesystem::directory_iterator(dir.parent_path()))
        if (entry.path().filename().string().starts_with(".current-")) marker = entry.path();
    check(!failed.committed() && std::filesystem::is_empty(dir) && !marker.empty(), "missing unconfirmed removal");
    store.collect_garbage();
    hook.store(nullptr);
    check(std::filesystem::exists(marker), "sweep removed the marker without syncing the absent generation");
    store.collect_garbage();
    check(!std::filesystem::exists(marker), "confirmed removal failed to release its marker");
}

void export_proof_survives_quota_planning() {
    Temp temp;
    auto options = store_options(temp.path);
    options.quota_bytes = 9000;
    sv::SessionCheckpointStore store(options, identity(), std::make_shared<FileReadQueue>());
    check(save(store, snapshot()).committed(), "could not seed quota victim proof");
    auto proof = store.pin_recoverable(session, "resp-a").proof;
    validate(*proof->reader());
    check(proof->attest() == rt::ProofStatus::Available, "victim proof could not re-attest");
    auto only_pin = proof->reader();
    proof.reset();
    const std::string large(4000, 'l');
    const auto refused = store.save(snapshot(foreign, "resp-other"), [&](auto& writer) {
        auto exported = stream(writer, large);
        exported.proof_pins.push_back(std::move(only_pin)); // no outside owner left
        return exported;
    }, publish);
    check(!refused.committed() && refused.reason == Reason::Quota && store.load(session).checkpoint,
          "staging dropped its victim proof before quota planning");
    const auto replacement = save(store, snapshot(foreign, "resp-other"), large);
    check(replacement.committed() && store.load(session).state == Load::Missing,
          "unrelated current was not reclaimed after an acknowledged, unpinned quota replacement");
}

void unavailable_queue_has_no_fallback() {
    Temp temp;
    const auto root = ninfer::io::DurableDirectory::open_root(temp.path, false);
    const auto capability = rt::probe_io_uring_checkpoint_capability(root);
    if (capability.available()) return; // Facility tests exercise the actual queue in this case.
    try {
        (void)sv::SessionCheckpointStore(store_options(temp.path), identity());
        throw std::logic_error("unavailable native read queue silently fell back");
    } catch (const sv::CheckpointFailure& error) {
        check(error.reason == Reason::IoUnavailable || error.reason == Reason::DurabilityUnsupported,
              "unavailable native queue did not preserve a typed refusal");
    }
}
} // namespace

int main(int argc, char** argv) {
    return run([&] {
        if (argc == 2) {
            const std::string_view name = argv[1];
            if (name == "reopened_gc_quota") return reopened_quota(false);
            if (name == "reopened_save_quota") return reopened_quota(true);
            if (name == "scratch_marker_sync_fit") {
                scratch_marker_sync_fit(false);
                return scratch_marker_sync_fit(true);
            }
            if (name == "retained_marker_credit") return retained_marker_credit();
            if (name == "durable_marker_cleanup") return durable_marker_cleanup();
            throw std::runtime_error("unknown checkpoint store case");
        }
        publication_faults();
        gc_requires_confirmed_pointer();
        restart_with_exclusive_root();
        origin_and_read_failures();
        pinned_current_and_quota();
        confined_root();
        exact_fit_replacement();
        export_proof_survives_quota_planning();
        unavailable_queue_has_no_fallback();
    });
}
