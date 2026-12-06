#include "fixtures/durable/file_faults.h"
#include "fixtures/durable/saturated_reads.h"
#include "runtime/resource_manager_fixture.h"
#include "ninfer/engine.h"
#include "serve/serving_checkpoints.h"
#include "serve/session_checkpoint_service.h"

#include <fcntl.h>
#include <future>
#include <map>
#include <random>
#include <semaphore>
#include <thread>

using namespace durable_test;
using State = rt::DurableExportState;
using Import = rt::DurableImportState;

namespace durable_test { void stop_ingress(std::shared_ptr<sv::SessionCheckpointService>); }

// Arm on the coordinator thread after its save refusal, for the next JSON object
// allocation (the loss receipt). No other thread's allocations are affected.
static thread_local std::atomic<unsigned>* fail_receipt_object = nullptr;
extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t bytes) {
    if (bytes == sizeof(Json::object_t) && fail_receipt_object) {
        ++*std::exchange(fail_receipt_object, nullptr);
        throw std::bad_alloc{};
    }
    return __real__Znwm(bytes);
}

namespace {
// Controlled boundary providers; service orchestration, receipts and disk I/O are production
// code. The final HTTP/Engine bindings are separately qualified with the real model.
class Authority {
public:
    std::map<std::string, sv::OpenAIResponseStoreSnapshot, std::less<>> live;
    std::uint64_t revision = 1;
    std::atomic<std::uint64_t> epoch{1};
    unsigned native_commits = 0, native_aborts = 0;
    std::function<void()> after_native_prepare;
    std::function<bool()> publish_native;
    std::function<Reason(std::string_view)> refuse_export;
    bool capacity_unlocked = false;
    unsigned publishing = 0;

    sv::SessionCheckpointBindings bind() {
        return {
            .session_epoch = [&](auto) { return rt::DurableSessionEpoch{epoch.load()}; },
            .export_session = [&](auto session, auto tag, auto& writer, const auto&, auto intent) {
                if (refuse_export) {
                    const auto refusal = refuse_export(session);
                    if (refusal != Reason::None) return rt::DurableExportResult{.reason = refusal};
                }
                if (intent == rt::DurableSaveIntent::Survivor && tag == "disk-only")
                    return rt::DurableExportResult{.reason = Reason::SessionNotIndexed};
                auto result = stream(writer);
                result.captured_epoch = {epoch.load()};
                return result;
            },
            .publish_export = [&](auto, auto, auto token, const auto& commit) {
                if (epoch.load() != token.value)
                    return rt::DurablePublicationResult{State::Stale, Reason::StalePublication};
                auto result = publish(token, commit);
                if (result.state == State::Exported) capacity_unlocked = true;
                return result;
            },
            .prepare_import = [&](const auto& target, const auto& reader, const auto&, const auto& stats, const auto&) {
                validate(reader);
                auto prepared = std::make_unique<Native>(*this, target.expected_epoch.value, stats);
                if (after_native_prepare) after_native_prepare();
                return rt::DurablePrepareResult{rt::DurablePrepareState::Prepared, Reason::None, std::move(prepared)};
            },
            .response_stored = [&](auto, auto) { ++epoch; },
            .response_deleted = [](auto, auto) {},
            .engine_progress = [&] { return epoch.load(); },
            .notify_engine = [] {},
            .snapshot = [&](std::string_view session) -> std::optional<sv::OpenAIResponseStoreSnapshot> {
                const auto it = live.find(session);
                if (it == live.end()) return std::nullopt;
                return it->second;
            },
            .latest_tag = [&](std::string_view digest) -> std::optional<sv::SessionCheckpointBindings::OrderedTag> {
                const auto it = live.find(digest);
                if (it == live.end()) return {};
                return sv::SessionCheckpointBindings::OrderedTag{it->second.latest_response_id,
                                                                  it->second.records.back().publication_order};
            },
            .session_digests = [&] {
                std::vector<std::string> result;
                for (const auto& [session, unused] : live) result.push_back(session);
                return result;
            },
            .publication = [&](auto session, auto tag) {
                const auto it = live.find(session);
                if (it != live.end() && it->second.latest_response_id == tag)
                    return sv::CheckpointResponsePublication::Stored;
                return publishing ? sv::CheckpointResponsePublication::Publishing : sv::CheckpointResponsePublication::Absent;
            },
            .begin_restore = [&](auto) { return std::make_unique<Restore>(*this); },
            .begin_delete = [&](auto digest, auto id) { return std::make_unique<Delete>(*this, digest, id); }
        };
    }

private:
    class Native final : public rt::DurableEngineImport {
    public:
        Native(Authority& owner, std::uint64_t epoch, rt::DurableCheckpointStats stats)
            : owner_(owner), epoch_(epoch), stats_(stats) {}
        ~Native() override { abort(); }
        rt::DurableImportResult commit() noexcept override {
            if (owner_.epoch.load() != epoch_) return {Import::IdentityMismatch, Reason::StaleRevision};
            if (owner_.publish_native && !owner_.publish_native()) return {Import::CapacityRefused, Reason::Capacity};
            ++owner_.epoch;
            ++owner_.native_commits;
            finished_ = true;
            return {Import::Imported, Reason::None, stats_};
        }
        void abort() noexcept override {
            if (!std::exchange(finished_, true)) ++owner_.native_aborts;
        }

    private:
        Authority& owner_;
        std::uint64_t epoch_;
        rt::DurableCheckpointStats stats_;
        bool finished_ = false;
    };
    class Restore final : public sv::CheckpointResponsesRestore {
    public:
        explicit Restore(Authority& owner) : owner_(owner), revision_(owner.revision) {}
        rt::DurableImportResult commit(sv::OpenAIResponseStoreSnapshot snapshot,
                                       rt::DurableEngineImport* native) override {
            if (owner_.publishing || owner_.revision != revision_)
                return {Import::IdentityMismatch, Reason::StaleRevision};
            const auto key = snapshot.client_session_sha256;
            auto candidate = owner_.live; // prebuild; the post-native swap cannot throw
            candidate.insert_or_assign(key, std::move(snapshot));
            auto result = native ? native->commit() : rt::DurableImportResult{Import::Imported, Reason::None};
            if (result.state == Import::Imported) owner_.live.swap(candidate);
            return result;
        }

    private:
        Authority& owner_;
        const std::uint64_t revision_;
    };
    class Delete final : public sv::CheckpointResponsesDelete {
    public:
        Delete(Authority& owner, std::string_view session, std::string_view id)
            : owner_(owner), session_(session), id_(id), revision_(owner.revision) {}
        sv::CheckpointDeletePreparation prepare(const sv::OpenAIResponseStoreSnapshot* disk) override {
            candidate_ = owner_.live;
            const auto live = candidate_.find(session_);
            if (live == candidate_.end()) return {};
            auto survivors = disk ? *disk : live->second;
            const bool found = std::erase_if(survivors.records, [&](const auto& record) { return record.id == id_; }) != 0;
            if (!found) return {};
            if (survivors.records.empty()) {
                candidate_.erase(live);
                return {.found = true};
            }
            survivors.latest_response_id = survivors.records.back().id;
            live->second = survivors;
            return {.found = true, .survivors = std::move(survivors)};
        }
        rt::DurablePublicationResult commit(bool replay, const std::function<rt::DurablePublicationResult()>& publish) override {
            if (owner_.publishing || revision_ != owner_.revision)
                return {State::Stale, Reason::StaleRevision};
            const auto result = publish();
            if (result.state == State::Exported) {
                const auto next = candidate_.find(session_);
                if (next != candidate_.end()) next->second.replay_only = replay;
                ++owner_.revision;
                owner_.live.swap(candidate_);
            }
            return result;
        }
    private:
        Authority& owner_;
        const std::string session_, id_;
        const std::uint64_t revision_;
        decltype(Authority::live) candidate_;
    };
};

sv::OpenAIResponseStoreSnapshot disk_lineage() {
    auto stored = snapshot(session, "latest");
    stored.records.front().publication_order = 2;
    stored.records.insert(stored.records.begin(), record(session, "disk-only"));
    return stored;
}

void rotated_origin_preserves_authority() {
    Temp temp;
    const auto options = store_options(temp.path);
    auto rotated = options;
    rotated.origin_key = sv::derive_checkpoint_origin_key("replacement-fixture-key");
    const auto queue = std::make_shared<FileReadQueue>();
    const auto seeded = save(sv::SessionCheckpointStore(options, identity(), queue), disk_lineage());
    check(seeded.committed(), "seed original origin");
    {
        Authority owner;
        sv::SessionCheckpointStore store(rotated, identity(), queue);
        const auto new_scope = "principal:" + std::string(64, 'e');
        sv::SessionCheckpointService service(store, owner.bind(), {.principal_scope = new_scope}, [](const Json&) { return true; });
        const auto status = service.status(session);
        check(status.at("state") != "available" && !status.contains("response_records") &&
              service.restore(session, "disk-only", new_scope, true, true).reason == Reason::OriginMacMismatch &&
              owner.live.empty() && !owner.native_commits, "replacement origin exposed original session");
        check(service.erase(session).reason == Reason::OriginMacMismatch &&
              service.erase_response(session, "disk-only").reason == Reason::OriginMacMismatch &&
              save(store, snapshot()).reason == Reason::OriginMacMismatch, "replacement origin mutated authority");
        store.collect_garbage();
    }
    sv::SessionCheckpointStore original(options, identity(), queue);
    const auto disk = original.load(session, "disk-only");
    check(disk.checkpoint && disk.checkpoint->generation == seeded.generation &&
          disk.checkpoint->responses.records.size() == 2, "original bearer lost its saved lineage");
    validate(*disk.checkpoint->engine);
}

void pinned_survivor_quota() {
    for (const bool unrelated : {false, true}) {
        Temp temp;
        auto options = store_options(temp.path);
        const auto queue = std::make_shared<FileReadQueue>();
        {
            sv::SessionCheckpointStore seed(options, identity(), queue);
            check(save(seed, disk_lineage()).committed(), "seed survivor rewrite");
            if (unrelated) check(save(seed, snapshot(foreign)).committed(), "seed unrelated current");
        }
        options.quota_bytes = ninfer::io::DurableDirectory::open_root(temp.path, false).tree_bytes();
        Authority owner;
        owner.live.emplace(session, snapshot(session, "latest"));
        sv::SessionCheckpointStore store(options, identity(), queue);
        sv::SessionCheckpointService service(store, owner.bind(), {.principal_scope = principal}, [](const Json&) { return true; });
        const auto removed = service.erase_response(session, "latest");
        check(!removed.erased && removed.reason == Reason::Quota && owner.live.at(session).latest_response_id == "latest" &&
              store.load(session, "disk-only").checkpoint->responses.latest_response_id == "latest" &&
              (!unrelated || store.load(foreign).checkpoint), "survivor rewrite borrowed pinned or unrelated authority");
        check(ninfer::io::DurableDirectory::open_root(temp.path, false).tree_bytes() == options.quota_bytes,
              "refused survivor rewrite left excess storage");
    }
}

void shutdown_reconciles_eviction() {
    Temp temp, measure;
    const auto queue = std::make_shared<FileReadQueue>();
    check(save(sv::SessionCheckpointStore(store_options(measure.path), identity(), queue), snapshot()).committed(),
          "measure one final generation");
    auto options = store_options(temp.path);
    options.quota_bytes = ninfer::io::DurableDirectory::open_root(measure.path, false).tree_bytes()
                          + std::filesystem::file_size(current(measure.path));
    Authority owner;
    owner.live.emplace(session, snapshot());
    owner.live.emplace(foreign, snapshot(foreign));
    sv::SessionCheckpointStore store(options, identity(), queue);
    unsigned published = 0;
    sv::SessionCheckpointService service(store, owner.bind(),
        {.principal_scope = principal, .shutdown_report = temp.path / "stop.json"},
        [&](const Json& value) { if (value.at("committed") == true) ++published; return true; });
    const auto complete = service.final_save();
    const auto report = Json::parse(read(temp.path / "stop.json"));
    check(published == 2 && !complete && report.at("complete") == false && report.at("saved") == 1 &&
          report.at("refused") == 1 && !store.load(session).checkpoint && store.load(foreign).checkpoint,
          "Stop counted a generation evicted by a subsequent successful final save");
}

void shutdown_report_durability() {
    Temp temp;
    const auto directory = std::filesystem::canonical(temp.path);
    constexpr std::string_view temporary_name = ".shutdown-", report_name = "stop.json";
    const auto temporary_prefix = directory / temporary_name;
    const auto report_path = directory / report_name;
    Authority owner; // No session can cause an independent Stop refusal.
    sv::SessionCheckpointStore store(store_options(directory), identity(), std::make_shared<FileReadQueue>());
    sv::SessionCheckpointServiceOptions options{
        .principal_scope = principal, .shutdown_report = report_path, .shutdown_launch_id = "faulted"};

    struct Step { Fault operation; std::string_view name; bool directory_sync = false; };
    struct Injection {
        const Step& step;
        std::string_view temporary_prefix, report_name, directory;
        bool closed_temporary = false, renamed = false, hit = false;

        int fail(Fault op, std::string_view path) {
            const bool temporary = path.starts_with(temporary_prefix);
            if (op == Fault::Close && temporary) closed_temporary = true;
            // The rename wrapper passes only the destination basename.
            const bool report = closed_temporary && path == report_name;
            if (op == Fault::AfterRename && report) renamed = true;
            if (op != step.operation) return 0;
            const bool matches = step.directory_sync ? renamed && path == directory
                               : op == Fault::BeforeRename ? report : temporary;
            if (!matches) return 0;
            hit = true;
            return EIO;
        }
    };
    static thread_local Injection* active = nullptr;

    // Directory sync is last: the renamed report may already be visible.
    for (const auto& step : {Step{Fault::Write, "write"}, Step{Fault::Sync, "file sync"},
                            Step{Fault::Close, "close"}, Step{Fault::BeforeRename, "before rename"},
                            Step{Fault::Sync, "directory sync", true}}) {
        const auto expect = [&step](bool condition, std::string_view message) {
            if (!condition) throw std::runtime_error(std::string(step.name) + ": " + std::string(message));
        };
        sv::SessionCheckpointService service(store, owner.bind(), options, [](const Json&) { return true; });
        Injection fault{step, temporary_prefix.native(), report_name, directory.native()};
        active = &fault;
        hook.store(+[](Fault op, std::string_view path) { return active ? active->fail(op, path) : 0; });
        const bool complete = service.final_save();
        hook.store(nullptr);
        active = nullptr;

        expect(fault.hit, "shutdown report fault was not reached");
        expect(!complete, "Stop succeeded despite a shutdown report fault");
        for (const auto& entry : std::filesystem::directory_iterator(directory))
            expect(!entry.path().filename().native().starts_with(temporary_name), "shutdown report temporary was left behind");
        const bool visible = std::filesystem::exists(report_path);
        if (step.directory_sync)
            std::cout << "shutdown report visible after directory sync fault: " << (visible ? "yes" : "no") << '\n';
        else
            expect(!visible, "shutdown report was published despite a fault before rename");
        expect(!service.final_save(), "Stop did not retain the cached failure");
    }

    options.shutdown_launch_id = "clean";
    sv::SessionCheckpointService service(store, owner.bind(), options, [](const Json&) { return true; });
    check(service.final_save(), "unfaulted Stop failed to write its shutdown report");
    const auto report = Json::parse(read(report_path));
    check(report.at("artifact_type") == "ninfer_serve_shutdown_report" && report.at("schema_version") == 1 &&
          report.at("launch_id") == options.shutdown_launch_id && report.at("complete") == true &&
          report.at("refused") == 0, "unfaulted Stop did not write a new complete shutdown report");
}

int fail_published_sync(Fault op, std::string_view path) {
    if (op == Fault::AfterRename && path == "current")
        hook.store(+[](Fault op, std::string_view path) { return op == Fault::Sync && path.ends_with(session) ? EIO : 0; });
    return 0;
}

void unconfirmed_pointer_is_not_coverage() {
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot());
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    sv::SessionCheckpointService service(store, owner.bind(),
        {.principal_scope = principal, .shutdown_report = temp.path / "stop.json"}, [](const Json&) { return true; });
    hook.store(fail_published_sync);
    const auto result = service.save(session);
    check(result.at("committed") == false && std::filesystem::exists(current(temp.path)),
          "expected visible, unacknowledged publication");
    check(service.pin_recoverable(session, "resp-a").status == rt::ProofStatus::Transient &&
          store.load(session).reason == Reason::IoUnavailable,
          "unsynced pointer supplied durable coverage");
    check(!service.final_save() && Json::parse(read(temp.path / "stop.json")).at("refused") == 1,
          "unconfirmed pointer authorized successful Stop");
    hook.store(nullptr);
    auto proof = service.pin_recoverable(session, "resp-a").proof;
    check(bool(proof), "could not reconcile visible publication after storage recovered");
    validate(*proof->reader());
    check(proof->attest() == rt::ProofStatus::Available && proof->try_guard_current(), "reconciled publication did not support reclaim");
}

struct PressureObserver {
    std::mutex mutex;
    std::condition_variable changed;
    unsigned notifications = 0;
    void notify() { std::lock_guard lock(mutex); ++notifications; changed.notify_all(); }
    void await(sv::SessionCheckpointService& service, rt::PressureCheckpointOutcome outcome, Reason reason,
               std::string_view digest = session, std::string_view tag = "resp-a",
               std::optional<rt::PressureEndpoint> endpoint = {}) {
        std::unique_lock lock(mutex);
        rt::PressureCheckpointVictim victim{.session_sha256 = digest, .checkpoint_tag = tag, .endpoint = endpoint};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (;;) {
            const auto observed = notifications;
            lock.unlock(); // consultation may itself publish a slot wake
            service.save_before_eviction(std::span(&victim, 1));
            if (victim.outcome != rt::PressureCheckpointOutcome::Pending) break;
            lock.lock();
            check(changed.wait_until(lock, deadline, [&] { return notifications != observed; }), "pressure did not settle");
        }
        if (victim.outcome != outcome || victim.reason != reason)
            throw std::runtime_error("expected " + std::to_string(int(outcome)) + "/" +
                std::string(rt::durable_reason_name(reason)) + ", got " + std::to_string(int(victim.outcome)) +
                "/" + std::string(rt::durable_reason_name(victim.reason)));
    }
    void await_saved(sv::SessionCheckpointService& service) {
        await(service, rt::PressureCheckpointOutcome::Settled, Reason::None);
    }
    std::binary_semaphore verifier_fence{0};
    sv::SessionCheckpointBindings bind(Authority& owner) {
        auto b = owner.bind();
        b.notify_engine = [&] { notify(); };
        b.publication = [this, original = std::move(b.publication)](auto key, auto tag) {
            if (key == "fence") verifier_fence.release();
            return original(key, tag);
        };
        return b;
    }
};

// A named native endpoint selected by real reclaim, backed by the service's queue and disk oracle.
struct PressureEndpoint {
    Fixture native{0};
    rt::CheckpointPressure pressure;
    rt::CheckpointPressure::Selection selection{&pressure, 1, rt::CheckpointPressure::Purpose::Admission};
    Handle point;
    std::shared_ptr<rt::CheckpointGate> session_gate = std::make_shared<rt::CheckpointGate>(session);
    unsigned fences = 0;
    explicit PressureEndpoint(const std::shared_ptr<sv::SessionCheckpointService>& service,
                              std::function<void()> wake = [] {}, std::function<void()> validated = {})
        : pressure([done = std::move(validated)](auto& proof, const auto&) {
              validate(*proof.reader());
              if (done) done();
              return rt::ProofStatus::Available;
          }, std::move(wake)) {
        pressure.handler(service);
        pressure.oracle(service);
        native.cache.pressure = &pressure;
        point = publish(session, 42);
    }
    Handle publish(const std::string& digest, unsigned token, const std::string& tag = "resp-a") {
        auto h = native.program.add({token}, {}, Role::Continuation);
        auto gate = digest == session ? session_gate : std::make_shared<rt::CheckpointGate>(digest);
        native.cache.finished_candidate(native.publish(h), gate, tag);
        native.cache.resolve_candidate(digest, tag, true);
        return h;
    }
    auto prepare_import(const std::string& tag) {
        auto h = native.program.add({42}, {}, Role::Continuation);
        struct Staged { Handle handle; rt::DurablePointRole role; rt::PrefixId prefix; };
        const std::array staged{Staged{h, rt::DurablePointRole::Continuation, native.program.checkpoint_prefix(h)}};
        auto plan = native.cache.prepare_adoption(session_gate, tag, 7, {}, staged);
        return [this, h, plan = std::move(plan)] {
            if (!native.cache.install_import(*plan, ++native.next_order, [] { return true; })) return false;
            point = h;
            return true;
        };
    }
    rt::CheckpointAccess consult() { return native.cache.permit({&point, 1}).access; }
    // Obtain the real weak turn without starting a service producer or retaining a
    // verifier verdict. Tests can now place its first consultation at an exact boundary.
    rt::PressureEndpoint witness(const std::shared_ptr<sv::SessionCheckpointService>& service) {
        struct Capture final : rt::PressureCheckpointHandler {
            rt::PressureEndpoint endpoint{};
            std::binary_semaphore copied{0};
            bool allows_pressure_loss() const noexcept override { return false; }
            rt::PressureCheckpointOutcome invalidate_saved(std::string_view, std::string_view) noexcept override {
                return rt::PressureCheckpointOutcome::Settled;
            }
            void save_before_eviction(std::span<rt::PressureCheckpointVictim> victims) noexcept override {
                endpoint = victims.front().endpoint.value();
                copied.release(); // victims remain Pending
            }
        };
        auto capture = std::make_shared<Capture>();
        pressure.handler(capture);
        (void)consult();
        check(capture->copied.try_acquire_for(std::chrono::seconds(2)), "no native turn witness");
        pressure.handler(service);
        return capture->endpoint;
    }
    rt::ReclaimProgress reclaim(std::size_t demand = 1) {
        native.cache.waiting_for_checkpoint = false;
        return native.cache.reclaim(native.program, native.program.pressure(demand));
    }
    rt::ReclaimProgress scan() {
        auto cursor = native.cache.begin_reclaim(native.program, {}, {rt::ReclaimPurpose::FreshAdmission, 1});
        return native.cache.reclaim(native.program, native.program.pressure(1), {}, cursor, 1, {
            [&](const auto&, const auto&) { return native.program.pressure(1); }});
    }
    void verify(PressureObserver& observer) {
        // The service cannot check publication for this distinct job until the single
        // engine verifier has installed the preceding job's verdict.
        (void)pressure.permit({{"fence", std::to_string(++fences)}});
        check(observer.verifier_fence.try_acquire_for(std::chrono::seconds(2)), "verifier did not reach fence");
    }
    bool pending() {
        return reclaim() == rt::ReclaimProgress::Deferred && native.cache.waiting_for_checkpoint &&
               native.program.valid_checkpoint(point) && native.program.released.empty();
    }
    void expect_release() {
        check(reclaim() == rt::ReclaimProgress::Changed && !native.cache.waiting_for_checkpoint &&
              !native.program.valid_checkpoint(point) && native.program.released == std::vector{point},
              "settlement failed to release just the selected native endpoint");
        check(reclaim() != rt::ReclaimProgress::Changed && !native.cache.waiting_for_checkpoint &&
              native.program.released == std::vector{point}, "release left pressure latched");
    }
};

void pinned_pressure_requires_exact_generation() {
    Temp temp;
    auto options = store_options(temp.path);
    const auto queue = std::make_shared<FileReadQueue>();
    check(save(sv::SessionCheckpointStore(options, identity(), queue), snapshot(foreign)).committed(),
          "seed pinned restore");
    options.quota_bytes = ninfer::io::DurableDirectory::open_root(temp.path, false).tree_bytes()
                          + std::filesystem::file_size(current(temp.path, foreign));
    sv::SessionCheckpointStore store(options, identity(), queue);
    auto other_reader = store.load(foreign).checkpoint;
    check(bool(other_reader), "missing pinned generation");
    Authority owner;
    owner.live.emplace(session, snapshot());
    PressureObserver observer;
    std::counting_semaphore<> refused{0};
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store, observer.bind(owner), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& value) { if (value.at("reason") == "quota") refused.release(); return true; });
    PressureEndpoint endpoint(service);
    check(endpoint.pending(), "pending save authorized native release");
    check(refused.try_acquire_for(std::chrono::seconds(2)), "restore pin did not obstruct quota");
    endpoint.pressure.notified();
    check(endpoint.pending(), "quota authorized native release");
    endpoint.verify(observer);
    check(endpoint.pending(), "unrelated restore pin licensed loss of the only native endpoint");

    other_reader.reset();
    observer.await_saved(*service);
    check(save(store, snapshot(session, "resp-b")).committed(), "replace cached coverage with a different tag");
    endpoint.pressure.notified();
    check(endpoint.pending(), "saved answer alone authorized native release");
    endpoint.verify(observer);
    check(endpoint.pending(), "wrong native generation licensed eviction");
    observer.await_saved(*service); // invalidation re-exported the exact tag
    endpoint.pressure.notified();
    check(endpoint.pending(), "matching generation was not checked off-worker");
    endpoint.verify(observer);
    endpoint.expect_release();
}

void explicit_save_supersedes_pressure_refusal() {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    owner.live.emplace(session, snapshot());
    PressureObserver observer;
    auto b = observer.bind(owner);
    b.export_session = [original = std::move(b.export_session)](auto session, auto tag, auto& writer,
                                                                const auto& limits, auto intent) {
        if (intent == rt::DurableSaveIntent::Automatic) return rt::DurableExportResult{.reason = Reason::Quota};
        return original(session, tag, writer, limits, intent);
    };
    std::function<void()> after_publish;
    b.publish_export = [&, original = std::move(b.publish_export)](auto session, auto tag, auto epoch, const auto& replace) {
        const auto result = original(session, tag, epoch, replace);
        if (result.state == State::Exported) after_publish();
        return result;
    };
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store, std::move(b), sv::SessionCheckpointServiceOptions{.principal_scope = principal}, [](const Json&) { return true; });
    PressureEndpoint endpoint(service);
    observer.await(*service, rt::PressureCheckpointOutcome::Settled, Reason::Quota);
    check(endpoint.pending(), "missing initial pressure consultation");
    endpoint.verify(observer);
    check(endpoint.reclaim() == rt::ReclaimProgress::Protected && !endpoint.native.cache.waiting_for_checkpoint &&
          endpoint.native.program.valid_checkpoint(endpoint.point), "terminal refusal parked or evicted the resident");
    after_publish = [&] {
        // The pointer is durable, but save() has not updated the cached refusal yet.
        endpoint.pressure.notified();
        check(endpoint.pending(), "unverified explicit save licensed release");
        endpoint.verify(observer);
        endpoint.expect_release();
    };
    check(service->save(session).at("committed") == true, "explicit publication failed to settle the victim");
    observer.await_saved(*service);
}

void explicit_handoff(bool running) {
    using namespace std::chrono_literals;
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot());
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    const auto held = running ? session : foreign;
    std::binary_semaphore entered{0}, resume{0};
    auto b = owner.bind();
    b.publication = [&, original = std::move(b.publication)](auto key, auto tag) {
        if (key == held) { entered.release(); resume.acquire(); }
        return original(key, tag);
    };
    std::function<void()> inspect;
    b.notify_engine = [&, writer = std::this_thread::get_id()] {
        if (writer == std::this_thread::get_id() && inspect) inspect();
    };
    sv::SessionCheckpointService service(store, std::move(b), {.principal_scope = principal}, [](const Json&) { return false; });
    struct Release { std::binary_semaphore& s; ~Release() { s.release(); } } release{resume};
    rt::PressureCheckpointVictim blocker{held, "resp-a"}, victim{session, "resp-a"};
    service.save_before_eviction({&blocker, 1});
    check(entered.try_acquire_for(2s), "coordinator did not enter held producer");
    service.save_before_eviction({&victim, 1});
    std::vector<rt::PressureCheckpointOutcome> observed;
    const auto before = store.terminal().storage();
    inspect = [&] {
        service.save_before_eviction({&victim, 1});
        if (store.terminal().storage() == before + 1) observed.push_back(victim.outcome);
    };
    const auto saved = service.save(session);
    inspect = {};
    check(saved.at("committed") == true && observed == std::vector{rt::PressureCheckpointOutcome::Pending,
          rt::PressureCheckpointOutcome::Settled} && victim.reason == Reason::None &&
          service.pin_recoverable(session, "resp-a").proof, "N1: queued answer lost its post-publication wake");
}

// Two ordinary generations fit. With the foreign one pinned, a larger response
// cannot fit even after reclaiming every unpinned byte, but an ordinary save can.
auto seed_reader(const Temp& temp, const std::shared_ptr<rt::ContinuationCheckpointReadQueue>& queue) {
    auto options = store_options(temp.path);
    check(save(sv::SessionCheckpointStore(options, identity(), queue), snapshot(foreign)).committed(),
          "seed foreign reader");
    options.quota_bytes = 2 * ninfer::io::DurableDirectory::open_root(temp.path, false).tree_bytes() + 512;
    return options;
}

auto large_snapshot(const std::string& digest) {
    auto turn = snapshot(digest);
    turn.records.front().response["instructions"] = std::string(2048, 'x');
    return turn;
}

void expect_explicit_without_producer(const std::shared_ptr<sv::SessionCheckpointService>& service) {
    std::counting_semaphore<> verdicts{0};
    PressureEndpoint endpoint(service, [&] { verdicts.release(); });
    check(endpoint.pending() && verdicts.try_acquire_for(std::chrono::seconds(2)) &&
          endpoint.reclaim() == rt::ReclaimProgress::Protected,
          "unadmitted victim without coverage was parked or released");
    check(service->save(session).at("committed") == true, "exact explicit save did not commit");
    endpoint.pressure.notified();
    check(endpoint.pending() && verdicts.try_acquire_for(std::chrono::seconds(2)), "exact proof was not consulted");
    endpoint.expect_release();
}

void disabled_pressure() {
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot());
    expect_explicit_without_producer(std::make_shared<sv::SessionCheckpointService>(
        sv::SessionCheckpointStore(store_options(temp.path), identity(), std::make_shared<FileReadQueue>()),
        owner.bind(), sv::SessionCheckpointServiceOptions{.principal_scope = principal, .pressure_save = false},
        [](const Json&) { return true; }));
}

template<class Verify>
void with_full_table(const Temp& temp, const std::shared_ptr<rt::ContinuationCheckpointReadQueue>& queue,
                     Verify verify) {
    sv::SessionCheckpointStore store(seed_reader(temp, queue), identity(), queue);
    const auto pin = store.load(foreign).checkpoint;
    check(bool(pin), "foreign reader missing");
    Authority owner;
    owner.live.emplace(session, snapshot());
    std::vector<rt::PressureCheckpointVictim> blocked;
    constexpr std::string_view hex = "0123456789abcdef";
    for (unsigned i = 0; i < 64; ++i) {
        auto key = std::string(62, i == 63 ? 'f' : '0') + hex[i / 16] + hex[i % 16];
        auto at = owner.live.emplace(key, large_snapshot(key)).first;
        blocked.push_back({at->first, "resp-a"});
    }
    PressureObserver observer;
    std::counting_semaphore<> refusals{0};
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store, observer.bind(owner), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& value) { if (value.at("reason") == "quota") refusals.release(); return true; });
    verify(service, observer, [&] {
        service->save_before_eviction(blocked);
        for (auto& v : blocked) {
            check(refusals.try_acquire_for(std::chrono::seconds(2)), "missing pinned quota refusal");
            check(v.outcome == rt::PressureCheckpointOutcome::Pending, "save was not admitted");
        }
    });
    service->save_before_eviction(blocked);
    for (auto& v : blocked)
        check(v.outcome == rt::PressureCheckpointOutcome::Pending, "full table discarded a waiting producer");
}

void full_pin_blocked_table(bool invalidate = false, bool erase_after_fill = false) {
    Temp temp;
    with_full_table(temp, std::make_shared<FileReadQueue>(), [&](const auto& service, auto& observer, const auto& fill) {
        if (!invalidate) {
            fill();
            expect_explicit_without_producer(service);
            return;
        }
        std::counting_semaphore<> verdicts{0};
        PressureEndpoint endpoint(service, [&] { verdicts.release(); });
        observer.await(*service, rt::PressureCheckpointOutcome::Settled, Reason::None, session, "resp-a",
                       endpoint.witness(service));
        if (!erase_after_fill) check(service->erase(session).erased, "could not invalidate parked coverage");
        fill();
        if (erase_after_fill) check(service->erase(session).erased, "late erase did not invalidate coverage");
        check(endpoint.pending() && verdicts.try_acquire_for(std::chrono::seconds(2)) &&
              endpoint.reclaim() == rt::ReclaimProgress::Protected && !endpoint.native.cache.waiting_for_checkpoint,
              "F2: invalidated coverage waited without a producer slot");
    });
}

void mixed_pinned_refusal(bool pending_first, bool erase_after_fill) {
    using namespace std::chrono_literals;
    Temp temp;
    with_full_table(temp, std::make_shared<FileReadQueue>(), [&](const auto& service, auto& observer, const auto& fill) {
        std::counting_semaphore<> verdicts{0};
        PressureEndpoint endpoint(service, [&] { verdicts.release(); });
        const auto turn = endpoint.witness(service);
        observer.await(*service, rt::PressureCheckpointOutcome::Settled, Reason::None, session, "resp-a", turn);
        const auto key = pending_first ? std::string(64, '0') : std::string(62, 'f') + "3f";
        const std::array closure{endpoint.point, endpoint.publish(key, 43)};
        if (!erase_after_fill) check(service->erase(session).erased, "could not invalidate saved owner");
        fill();
        if (erase_after_fill) check(service->erase(session).erased, "could not invalidate saved owner at capacity");
        const auto result = [&] {
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            for (;;) {
                auto permission = endpoint.native.cache.permit(closure, true);
                if (permission.access != rt::CheckpointAccess::Pending) return permission;
                // Late erase can trigger independent GC between a verdict and consumption.
                // Consume its real recheck; never release the pin or inject a notification.
                check(verdicts.try_acquire_until(deadline), "N2: stale saved owner parked on its pinned peer");
            }
        }();
        check(result.access == rt::CheckpointAccess::Protected && result.denied.size() == 1 &&
              result.denied.front().digest == session && result.denied.front().tag == "resp-a" &&
              result.denied.front().endpoint && result.denied.front().endpoint->current() &&
              result.denied.front().endpoint->publication_order == turn.publication_order &&
              !result.denied.front().endpoint->lifetime.owner_before(turn.lifetime) &&
              !turn.lifetime.owner_before(result.denied.front().endpoint->lifetime) &&
              endpoint.native.program.released.empty(), "N2: mixed closure denied the wrong native installation");
        rt::PressureCheckpointVictim peer{key, "resp-a"};
        service->save_before_eviction({&peer, 1});
        check(peer.outcome == rt::PressureCheckpointOutcome::Pending, "mixed denial settled a pinned peer");
    });
}

void reader_queue_retry(bool exhaust_immediate_retry) {
    using namespace std::chrono_literals;
    Temp temp;
    SaturatedReads readers(temp.path);
    with_full_table(temp, readers.queue, [&](const auto& service, auto&, const auto& fill) {
        fill();
        check(service->save(session).at("committed") == true, "exact save could not commit");
        const auto revision = service->terminal_revision();
        std::counting_semaphore<> verdict{0};
        PressureEndpoint endpoint(service, [&] { verdict.release(); });
        const auto scan = [&] { return endpoint.scan(); };
        // Park the first accepted read in dispatch, then fill the real pending
        // queue. A further submit and the verifier's DirectoryReader see EAGAIN.
        readers.fill();
        check(scan() == rt::ReclaimProgress::Deferred && verdict.try_acquire_for(2s),
              "full queue did not produce a proof-read verdict");
        if (exhaust_immediate_retry) {
            check(scan() == rt::ReclaimProgress::Deferred && verdict.try_acquire_for(2s) &&
                  scan() == rt::ReclaimProgress::Protected && scan() == rt::ReclaimProgress::Protected &&
                  endpoint.native.program.valid_checkpoint(endpoint.point),
                  "persistent reader contention spun or authorized release");
        }
        readers.drain();
        check(revision == service->terminal_revision(), "draining readers changed the proof epoch");
        endpoint.pressure.notified();
        check(scan() == rt::ReclaimProgress::Deferred, "transient read became an epoch-stable admission cut");
        check(verdict.try_acquire_for(2s) && scan() == rt::ReclaimProgress::Changed &&
              endpoint.native.program.released == std::vector{endpoint.point},
              "recovered queue failed to authorize just the covered victim");
    });
}

void descriptor_pressure(bool attesting, bool mixed, bool pending_first) {
    using namespace std::chrono_literals;
    Temp temp;
    with_full_table(temp, std::make_shared<FileReadQueue>(), [&](const auto& service, auto&, const auto& fill) {
        fill();
        check(service->save(session).at("committed") == true, "could not seed exact current");
        const auto revision = service->terminal_revision();
        static thread_local bool after_read;
        static std::atomic<bool> acquisition;
        acquisition = !attesting;
        std::counting_semaphore<> wakes{0};
        PressureEndpoint endpoint(service, [&] { wakes.release(); }, [] { after_read = true; });
        const auto key = pending_first ? std::string(64, '0') : std::string(62, 'f') + "3f";
        const std::string absent(64, 'c');
        std::vector<Handle> closure{endpoint.point};
        if (mixed) {
            closure.push_back(endpoint.publish(key, 43));
            closure.push_back(endpoint.publish(absent, 44));
        }
        hook.store(+[](Fault op, std::string_view path) {
            if (op != Fault::OpenDirectory || !path.ends_with(session)) return 0;
            if (!acquisition && !std::exchange(after_read, false)) return 0;
            return EMFILE;
        });
        struct Clear { ~Clear() { hook.store(nullptr); } } clear;
        auto permit = [&] { return endpoint.native.cache.permit(closure, true); };
        if (mixed) {
            check(permit().access == rt::CheckpointAccess::Pending && wakes.try_acquire_for(2s), "no initial verifier wake");
            const auto result = permit();
            check(result.access == rt::CheckpointAccess::Protected && result.denied.size() == 1 &&
                  result.denied[0].digest == absent && result.denied[0].endpoint->current(),
                  "mixed closure denied a transient or pending peer");
        } else {
            check(endpoint.scan() == rt::ReclaimProgress::Deferred && wakes.try_acquire_for(2s), "no admission verifier wake");
            check(endpoint.scan() == rt::ReclaimProgress::Deferred && wakes.try_acquire_for(2s),
                  "descriptor exhaustion installed a terminal cut instead of rechecking");
            check(endpoint.scan() == rt::ReclaimProgress::Protected && permit().denied.empty() &&
                  endpoint.native.program.released.empty(),
                  "exhausted descriptor recheck retained a denial or parked without work");
        }
        hook.store(nullptr);
        endpoint.pressure.notified();
        if (!mixed) {
            check(endpoint.scan() == rt::ReclaimProgress::Deferred && wakes.try_acquire_for(2s) &&
                  endpoint.scan() == rt::ReclaimProgress::Changed && endpoint.native.program.released == std::vector{endpoint.point} &&
                  revision == service->terminal_revision(), "ordinary wake did not reopen the admission scan");
            return;
        }
        closure.resize(1);
        check(permit().access == rt::CheckpointAccess::Pending && wakes.try_acquire_for(2s) &&
              permit().guards.size() == 1 && revision == service->terminal_revision(),
              "ordinary notification did not recover the exact live proof");
    });
}

enum class Stimulus { Acquire, Release, Storage, Explicit, Budget, Window, Stop, StorageAtBudget, StorageAtWindow };

// Enumerate each external event on either side of first pressure consultation,
// for each possible initial save result. Compare the observable verdict, receipt
// and attempt count at every quiescent prefix, including each tick of the budget.
void pressure_model_trace(Reason refusal, Stimulus event, bool promote_first) {
    using Outcome = rt::PressureCheckpointOutcome;
    using Clock = sv::AutomaticCheckpointQueue::Clock;
    Temp temp;
    const auto queue = std::make_shared<FileReadQueue>();
    auto options = seed_reader(temp, queue);
    if (refusal != Reason::Quota) options.quota_bytes = store_options(temp.path).quota_bytes;
    sv::SessionCheckpointStore store(options, identity(), queue);
    auto pin = store.load(foreign).checkpoint;
    decltype(pin) second_pin;
    check(bool(pin), "model needs a live pin");
    Authority owner;
    const std::string aux(64, 'd');
    owner.live.emplace(aux, snapshot(aux));
    owner.live.emplace(session, refusal == Reason::Quota ? large_snapshot(session) : snapshot());
    PressureObserver observer;
    auto bindings = observer.bind(owner);
    std::binary_semaphore held{0}, resume{0};
    bindings.publication = [&, original = std::move(bindings.publication)](auto key, auto tag) {
        if (key == "hold") { held.release(); resume.acquire(); }
        return original(key, tag);
    };
    std::atomic<unsigned> attempts{0}, receipts{0}, ms{0};
    std::atomic<bool> recover{false};
    bindings.export_session = [&, original = std::move(bindings.export_session)]
        (auto key, auto tag, auto& writer, const auto& limits, auto intent) {
        if (key == session && intent == rt::DurableSaveIntent::Automatic) {
            ++attempts;
            if (!recover && refusal != Reason::Quota && refusal != Reason::None)
                return rt::DurableExportResult{.reason = refusal};
        }
        return original(key, tag, writer, limits, intent);
    };
    bindings.session_digests = [] { return std::vector{session}; };
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store, std::move(bindings), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& r) { if (r.at("state") == "abandoned") ++receipts; return true; },
        [&] { return Clock::time_point{} + std::chrono::milliseconds(ms.load()); });
    unsigned fences = 0, expected_attempts = 1;
    bool pressed = false, stopped = false, lost = false, saved = refusal == Reason::None;
    PressureEndpoint model_endpoint(service);
    const auto turn = model_endpoint.witness(service);
    const bool persistent = refusal == Reason::Capacity || refusal == Reason::IoUnavailable;
    const auto ask = [&] {
        rt::PressureCheckpointVictim v{.session_sha256 = session, .checkpoint_tag = "resp-a",
                                      .endpoint = turn};
        service->save_before_eviction(std::span(&v, 1));
        return v;
    };
    const auto inspect = [&] {
        if (!stopped) {
            const auto tag = std::to_string(++fences);
            rt::PressureCheckpointVictim fence{"fence", tag};
            service->save_before_eviction(std::span(&fence, 1));
            check(observer.verifier_fence.try_acquire_for(std::chrono::seconds(2)), "missing model fence");
        }
        check(attempts == expected_attempts, "missing recovery attempt or spurious retry");
        check(receipts == unsigned(lost), "loss receipt without persistent exhaustion");
        if (saved) check(bool(service->pin_recoverable(session, "resp-a").proof), "settled tag has no exact generation");
        if (!pressed) return; // A query here would itself promote the automatic entry.
        const auto v = ask();
        const auto expected = stopped || saved ? Outcome::Settled : lost ? Outcome::Abandoned : Outcome::Pending;
        check(v.outcome == expected && v.reason == (stopped ? Reason::Cancelled :
                                                    expected == Outcome::Abandoned ? refusal : Reason::None),
              "pressure answer disagrees with available coverage, retry or Stop");
    };
    const auto promote = [&] {
        pressed = true;
        (void)ask();
        if (!stopped && !saved && persistent && expected_attempts == 1 + sv::kCheckpointRetryRearms) lost = true;
        inspect();
    };
    const auto tick = [&](unsigned elapsed) {
        if (!stopped && !saved && !lost && refusal != Reason::Quota) {
            if (pressed && persistent && elapsed == sv::kPressureRetryWindow.count()) lost = true;
            else if (pressed || expected_attempts <= sv::kCheckpointRetryRearms) {
                ++expected_attempts;
                if (recover) saved = true;
                else if (pressed && persistent && expected_attempts == 1 + sv::kCheckpointRetryRearms) lost = true;
            }
        }
        ms += elapsed;
        service->engine_progress_changed(); // wake, not a change in the admission counter
        inspect();
    };
    const auto stop = [&] {
        if (lost) {
            check(model_endpoint.pending(), "loss was not verified asynchronously");
            model_endpoint.verify(observer); // verifier has installed Ready; worker has not consumed it
        }
        (void)service->final_save();
        stopped = true;
        check(!service->allows_pressure_loss() && (!lost || model_endpoint.pending()), "Ready loss survived the Stop latch");
        inspect();
    };
    service->response_stored(session, "resp-a", 65);
    inspect();
    if (event == Stimulus::StorageAtBudget || event == Stimulus::StorageAtWindow) {
        if (event == Stimulus::StorageAtBudget) {
            for (unsigned i = 0; i < sv::kCheckpointRetryRearms; ++i) tick(sv::kCheckpointRetryFallback.count());
        } else promote();
        // Keep the worker off its wait lock while varying the order of the
        // limit decision and storage notification, rather than racing the scheduler.
        rt::PressureCheckpointVictim barrier{"hold", "tag"};
        service->save_before_eviction(std::span(&barrier, 1));
        check(held.try_acquire_for(std::chrono::seconds(2)), "missing model race barrier");
        const auto consult_at_limit = [&] {
            if (event == Stimulus::StorageAtWindow) ms += sv::kPressureRetryWindow.count();
            pressed = true;
            return ask().outcome;
        };
        Outcome before = Outcome::Pending;
        if (promote_first) before = consult_at_limit();
        recover = true;
        const bool storage_changed = service->save(aux).at("committed") == true;
        const auto pending = promote_first ? ask().outcome : consult_at_limit();
        resume.release();
        check(storage_changed && before == Outcome::Pending && pending == Outcome::Pending,
              "limit authorized loss with an unconsumed storage signal");
        ++expected_attempts;
        saved = true;
        inspect();
        return;
    }
    if (promote_first) promote();
    switch (event) {
    case Stimulus::Acquire:
        second_pin = store.load(foreign).checkpoint;
        check(bool(second_pin), "second pin unavailable");
        break;
    case Stimulus::Release:
        pin.reset();
        if (refusal == Reason::Quota) { ++expected_attempts; saved = true; }
        break;
    case Stimulus::Storage:
        check(service->save(aux).at("committed") == true, "storage change did not commit");
        if (persistent || refusal == Reason::Quota) ++expected_attempts;
        break;
    case Stimulus::Explicit:
        saved = refusal != Reason::Quota; // the large turn still cannot fit beside its reader
        check(service->save(session).at("committed") == saved, "unexpected explicit publication");
        break;
    case Stimulus::Budget:
        for (unsigned i = 0; i < sv::kCheckpointRetryRearms; ++i) tick(sv::kCheckpointRetryFallback.count());
        break;
    case Stimulus::Window: tick(sv::kPressureRetryWindow.count()); break;
    case Stimulus::Stop: stop(); break;
    case Stimulus::StorageAtBudget: case Stimulus::StorageAtWindow: std::terminate(); // handled at the barrier above
    }
    inspect();
    if (!promote_first) promote();
    // Exercise the promised trigger for every remaining park, without another completed turn.
    if (!saved && !lost && !stopped) {
        recover = true;
        if (refusal == Reason::Quota) {
            second_pin.reset();
            pin.reset();
            ++expected_attempts;
            saved = true;
            inspect();
        } else tick(sv::kCheckpointRetryFallback.count());
        check(saved, "victim had no live recovery trigger");
    }
    if (lost && !stopped) stop();
}

void pressure_model(Reason result) {
    for (auto event : {Stimulus::Acquire, Stimulus::Release, Stimulus::Storage, Stimulus::Explicit,
                       Stimulus::Budget, Stimulus::Window, Stimulus::Stop,
                       Stimulus::StorageAtBudget, Stimulus::StorageAtWindow}) {
        if ((event == Stimulus::StorageAtBudget || event == Stimulus::StorageAtWindow) &&
            result != Reason::Capacity && result != Reason::IoUnavailable) continue;
        for (bool first : {false, true}) {
            try { pressure_model_trace(result, event, first); }
            catch (const std::exception& e) {
                throw std::runtime_error(std::string(rt::durable_reason_name(result)) + ", event=" +
                    std::to_string(int(event)) + ", promote_first=" + std::to_string(first) + ": " + e.what());
            }
        }
    }
}

// Charge every rearm with real storage progress, but leave the exhausting
// refusal unsignalled. Progress in the receipt then pays for one final retry.
void withdrawn_receipt_trace(Reason initial, Reason retry, bool signal_in_retry, bool quota_evict) {
    using Outcome = rt::PressureCheckpointOutcome;
    Temp temp;
    const auto queue = std::make_shared<FileReadQueue>();
    auto options = store_options(temp.path);
    check(save(sv::SessionCheckpointStore(options, identity(), queue), snapshot(foreign)).committed(),
          "could not seed storage signal source");
    options.quota_bytes = ninfer::io::DurableDirectory::open_root(temp.path, false).tree_bytes() +
                          std::filesystem::file_size(current(temp.path, foreign));
    sv::SessionCheckpointStore store(options, identity(), queue);
    Authority owner;
    owner.live.emplace(session, snapshot());
    owner.live.emplace(foreign, snapshot(foreign));
    PressureObserver observer;
    auto b = observer.bind(owner);
    constexpr unsigned exhausted = 1 + sv::kCheckpointRetryRearms;
    std::atomic<unsigned> attempts{0}, receipts{0};
    std::atomic<bool> signals_ok{true};
    const bool can_probe = retry == Reason::IoUnavailable || retry == Reason::Capacity;
    bool await_probe = false;
    std::binary_semaphore probe_started{0};
    std::shared_ptr<sv::SessionCheckpointService> service;
    b.notify_engine = [&, notify = std::move(b.notify_engine), writer = std::this_thread::get_id()] {
        notify();
        // The commit wakes the coordinator before save() calls published().
        // Only the explicit writer can wait; the coordinator must keep running.
        if (std::this_thread::get_id() == writer && std::exchange(await_probe, false))
            (void)probe_started.try_acquire_for(std::chrono::milliseconds(200));
    };
    b.publication = [&, original = std::move(b.publication)](auto key, auto tag) {
        if (key == session) {
            const auto n = ++attempts;
            if (can_probe && n == exhausted + 2) probe_started.release();
            if (n < exhausted && service->save(foreign).at("committed") != true) signals_ok = false;
            if (n == exhausted + 1 && signal_in_retry && !service->erase(foreign).erased) signals_ok = false;
        }
        return original(key, tag);
    };
    b.export_session = [&, original = std::move(b.export_session)]
        (auto key, auto tag, auto& writer, const auto& limits, auto intent) {
        if (key == session && intent == rt::DurableSaveIntent::Automatic) {
            const auto reason = attempts <= exhausted ? initial : attempts == exhausted + 1 ? retry : Reason::IoUnavailable;
            if (reason != Reason::None) return rt::DurableExportResult{.reason = reason};
        }
        return original(key, tag, writer, limits, intent);
    };
    service = std::make_shared<sv::SessionCheckpointService>(
        store, std::move(b), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& r) {
            if (r.at("state") == "abandoned" && ++receipts == 1) {
                if (r.at("attempts") != exhausted || service->save(foreign).at("committed") != true) signals_ok = false;
            }
            return true;
        }, [] { return sv::AutomaticCheckpointQueue::Clock::time_point{}; });
    PressureEndpoint endpoint(service);
    observer.await(*service, Outcome::Settled, retry, session, "resp-a", endpoint.witness(service));
    check(attempts == exhausted + 1 && receipts == 1 && signals_ok,
          "progress across exhaustion and its receipt did not buy exactly one final retry");
    const auto before = attempts.load();
    await_probe = can_probe;
    const bool saved = service->save(session).at("committed") == true;
    await_probe = false;
    check(saved && service->pin_recoverable(session, "resp-a").proof,
          "same-turn explicit save did not provide exact coverage");
    observer.await_saved(*service);
    // Drain any recovery probe that the commit started before published()
    // superseded it. Keep this tag distinct from the verifier's numeric fences.
    rt::PressureCheckpointVictim fence{"fence", "explicit-save"};
    service->save_before_eviction(std::span(&fence, 1));
    check(observer.verifier_fence.try_acquire_for(std::chrono::seconds(2)), "missing explicit save fence");
    const auto probes = attempts - before;
    check(probes <= 1, "explicit save started more than one recovery probe");
    if (quota_evict) check(service->save(foreign).at("committed") == true, "quota replacement did not commit");
    else check(service->erase(session).erased, "explicit erase did not commit");
    check(!service->pin_recoverable(session, "resp-a").proof, "stale current survived disk removal");
    check(endpoint.pending(), "worker used a cached save without a generation proof");
    endpoint.verify(observer); // missing exact proof invalidates the saved answer
    observer.await(*service, Outcome::Settled, Reason::IoUnavailable);
    endpoint.pressure.notified();
    check(endpoint.pending(), "worker skipped verification after invalidation");
    endpoint.verify(observer);
    check(endpoint.reclaim() == rt::ReclaimProgress::Protected && !endpoint.native.cache.waiting_for_checkpoint &&
          endpoint.native.program.valid_checkpoint(endpoint.point) && endpoint.native.program.released.empty() &&
          receipts == 1 && attempts == exhausted + 2 + probes, "invalidated publication refunded a receipt or lost the endpoint");
}

void withdrawn_receipt_model(Reason initial) {
    for (auto retry : {Reason::IoUnavailable, Reason::Capacity, Reason::UnsupportedCodec, Reason::None})
        for (bool signal : {false, true})
            for (bool quota : {false, true}) {
                try { withdrawn_receipt_trace(initial, retry, signal, quota); }
                catch (const std::exception& e) {
                    throw std::runtime_error(std::string(rt::durable_reason_name(retry)) + ", retry_signal=" +
                        std::to_string(signal) + ", quota_evict=" + std::to_string(quota) + ": " + e.what());
                }
            }
}

// Each clock observation is a full refusal window later. Drive persistent I/O to
// exhaustion after one attempt without sleeps or fictitious storage progress.
auto window_clock(std::atomic<unsigned>& ticks) {
    return [&] { return sv::AutomaticCheckpointQueue::Clock::time_point{} + sv::kPressureRetryWindow * ticks++; };
}

void retired_receipts_model() {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    std::vector<std::string> victims{session};
    constexpr std::string_view hex = "0123456789abcdef";
    for (unsigned i = 1; i < 64; ++i) victims.push_back(std::string(62, '0') + hex[i / 16] + hex[i % 16]);
    for (const auto& key : victims) owner.live.emplace(key, snapshot(key));
    const std::string automatic(64, 'd');
    for (const auto& key : {automatic, foreign}) owner.live.emplace(key, snapshot(key));
    std::atomic<bool> recovered{false};
    owner.refuse_export = [&](auto) { return recovered ? Reason::None : Reason::IoUnavailable; };
    auto b = owner.bind();
    std::counting_semaphore<> wake{0}, saves{0};
    b.notify_engine = [&] { wake.release(); };
    std::atomic<unsigned> receipts{0}, ticks{0};
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store, std::move(b), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& r) {
            if (r.at("state") == "abandoned") ++receipts;
            if (r.at("committed") == true) saves.release();
            return true;
        }, window_clock(ticks));
    PressureEndpoint endpoint(service, [&] { wake.release(); });
    auto release = [&](Handle h) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (endpoint.reclaim() == rt::ReclaimProgress::Deferred) {
            check(wake.try_acquire_until(deadline), "released receipt left no producer or verifier wake");
            endpoint.pressure.notified();
        }
        check(!endpoint.native.program.valid_checkpoint(h), "pressure did not release selected endpoint");
    };
    for (unsigned i = 0; i < victims.size(); ++i) {
        release(i == 0 ? endpoint.point : endpoint.publish(victims[i], 42 + i));
        check(receipts == i + 1 && !store.may_hold(victims[i]), "loss was not receipted exactly once");
    }
    recovered = true;
    service->response_stored(automatic, "resp-a", 65);
    check(saves.try_acquire_for(std::chrono::seconds(2)) && service->pin_recoverable(automatic, "resp-a").proof,
          "retired receipts starved unrelated autosave after recovery");
    release(endpoint.publish(foreign, 200));
    check(service->pin_recoverable(foreign, "resp-a").proof && receipts == 64,
          "recovered pressure admission did not produce exact coverage");
}

void delayed_turn_model() {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    owner.live.emplace(session, snapshot());
    owner.live.emplace(foreign, snapshot(foreign));
    PressureObserver observer;
    auto b = observer.bind(owner);
    std::binary_semaphore copied{0}, resume{0};
    b.latest_tag = [&, original = std::move(b.latest_tag)](auto digest) {
        auto tag = original(digest);
        if (tag->tag == "resp-a") { copied.release(); resume.acquire(); }
        return tag;
    };
    std::atomic<unsigned> attempts{0}, receipts{0}, ticks{0};
    owner.refuse_export = [&](auto key) {
        if (key == session) { ++attempts; return Reason::IoUnavailable; }
        return Reason::None;
    };
    bool signalled = false;
    std::shared_ptr<sv::SessionCheckpointService> service;
    service = std::make_shared<sv::SessionCheckpointService>(
        store, std::move(b), sv::SessionCheckpointServiceOptions{.principal_scope = principal, .autosave = false},
        [&](const Json& r) {
            if (r.at("state") == "abandoned" && ++receipts == 1)
                signalled = service->save(foreign).at("committed") == true;
            return true;
        }, window_clock(ticks));
    PressureEndpoint endpoint(service);
    auto delayed = std::async(std::launch::async, [&] { service->response_stored(session, "resp-a", 65); });
    Handle newer;
    try {
        check(copied.try_acquire_for(std::chrono::seconds(2)), "older tag was not copied");
        newer = endpoint.publish(session, 43, "resp-b");
        owner.live.at(session) = snapshot(session, "resp-b");
        owner.live.at(session).records.back().publication_order = endpoint.session_gate->order;
        service->response_stored(session, "resp-b", 65);
        check(endpoint.native.cache.permit({&newer, 1}).access == rt::CheckpointAccess::Pending,
              "newer native turn skipped verification");
        endpoint.verify(observer); // verifier has consulted the service with the promoted native order
        observer.await(*service, rt::PressureCheckpointOutcome::Settled, Reason::IoUnavailable, session, "resp-b");
    } catch (...) { resume.release(); throw; }
    resume.release();
    delayed.get();
    observer.await(*service, rt::PressureCheckpointOutcome::Settled, Reason::IoUnavailable, session, "resp-b");
    endpoint.pressure.notified();
    (void)endpoint.native.cache.permit({&newer, 1});
    endpoint.verify(observer);
    check(endpoint.native.cache.permit({&newer, 1}).access == rt::CheckpointAccess::Protected &&
          endpoint.native.program.valid_checkpoint(newer) && signalled && attempts == 2 && receipts == 1,
          "delayed older response modified the newer turn's withdrawn receipt");
}

enum class DeliveryFault { Construction, Sink, Unacknowledged };
void receipt_failure_model(DeliveryFault fault, Reason refusal = Reason::IoUnavailable, bool retry = false) {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    owner.live.emplace(session, snapshot());
    owner.live.emplace(foreign, snapshot(foreign));
    std::atomic<bool> recovered{false};
    std::atomic<unsigned> attempts{0};
    owner.refuse_export = [&](auto key) {
        if (key != session) return Reason::None;
        ++attempts;
        return recovered ? Reason::None : refusal;
    };
    PressureObserver observer;
    std::atomic<unsigned> allocations_failed{0}, sink_calls{0}, ticks{0};
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store, observer.bind(owner), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& r) {
            if (r.at("state") != "abandoned") {
                if (fault == DeliveryFault::Construction && r.at("reason") == rt::durable_reason_name(refusal))
                    fail_receipt_object = &allocations_failed;
                return true;
            }
            ++sink_calls;
            if (fault == DeliveryFault::Sink) throw std::runtime_error("receipt write failed");
            return false;
        }, window_clock(ticks));
    PressureEndpoint endpoint(service);
    observer.await(*service, rt::PressureCheckpointOutcome::Settled, refusal, session, "resp-a", endpoint.witness(service));
    check(endpoint.pending(), "failed delivery bypassed verification");
    endpoint.verify(observer);
    check(endpoint.reclaim() == rt::ReclaimProgress::Protected && endpoint.native.program.valid_checkpoint(endpoint.point) &&
          !service->pin_recoverable(session, "resp-a").proof && allocations_failed == (fault == DeliveryFault::Construction) &&
          sink_calls == (fault != DeliveryFault::Construction), "failed receipt authorized unproved loss");
    if (retry) {
        auto before = attempts.load();
        recovered = true;
        check(service->save(foreign).at("committed") == true, "foreign recovery did not publish");
        observer.await_saved(*service);
        check(attempts == before + 1 && service->pin_recoverable(session, "resp-a").proof &&
              allocations_failed + sink_calls == 1, "recovery missed its bounded save or spent another receipt");
    }
}

void same_tag_import_regression() {
    using Outcome = rt::PressureCheckpointOutcome;
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot());
    std::atomic<bool> broken{true};
    owner.refuse_export = [&](auto) { return broken ? Reason::IoUnavailable : Reason::None; };
    PressureObserver observer;
    std::atomic<unsigned> losses{0}, ticks{0};
    auto service = std::make_shared<sv::SessionCheckpointService>(
        sv::SessionCheckpointStore(store_options(temp.path), identity(), std::make_shared<FileReadQueue>()),
        observer.bind(owner), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& r) { if (r.at("state") == "abandoned") ++losses; return true; }, window_clock(ticks));
    PressureEndpoint endpoint(service);
    (void)endpoint.consult();
    endpoint.verify(observer);
    observer.await(*service, Outcome::Settled, Reason::IoUnavailable); // unversioned observation cannot take the grant
    endpoint.pressure.notified();
    (void)endpoint.consult();
    endpoint.verify(observer);
    check(endpoint.consult() == rt::CheckpointAccess::Granted, "original installation did not get its receipt");
    endpoint.pressure.withdraw(1);
    broken = false;
    check(service->save(session).at("committed") == true, "explicit save after cancellation failed");
    check(endpoint.prepare_import("resp-a")(), "native adoption refused");
    broken = true;
    check(service->erase(session).erased, "disk erase after import failed");
    (void)endpoint.consult();
    endpoint.verify(observer);
    observer.await(*service, Outcome::Settled, Reason::IoUnavailable);
    check(losses == 1 && endpoint.native.program.valid_checkpoint(endpoint.point), "in-place import refunded a receipt");
}

void terminal_revision_tracks_progress() {
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot());
    owner.live.emplace(foreign, snapshot(foreign));
    owner.refuse_export = [](auto key) { return key == session ? Reason::UnsupportedCodec : Reason::None; };
    PressureObserver observer;
    sv::SessionCheckpointService service(
        sv::SessionCheckpointStore(store_options(temp.path), identity(), std::make_shared<FileReadQueue>()),
        observer.bind(owner), {.principal_scope = principal, .autosave = false}, [](const Json&) { return true; });
    auto revision = service.terminal_revision();
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::UnsupportedCodec);
    check(revision && service.terminal_revision() == revision, "terminal producer failure invalidated refusal");
    const auto advanced = [&] {
        auto next = service.terminal_revision();
        check(next > revision, "terminal revision missed real progress");
        revision = next;
    };
    check(service.save(foreign).at("committed") == true, "explicit publication failed");
    advanced();
    check(service.erase(foreign).erased, "explicit erase failed");
    advanced();
    service.response_stored(session, "resp-a", 65);
    advanced();
}

// Real staged manifests fail after dispatch returned the native export lease.
void capacity_feedback() {
    Temp temp;
    Authority owner;
    const std::array keys{session, std::string(64, 'c'), std::string(64, 'd')};
    for (auto& key : keys) owner.live.emplace(key, snapshot(key));
    owner.live.emplace(foreign, snapshot(foreign));
    PressureObserver observer;
    auto b = observer.bind(owner);
    std::array<std::atomic<unsigned>, 3> calls{};
    b.export_session = [&, original = std::move(b.export_session)](auto key, auto tag, auto& w, auto& lim, auto intent) {
        auto result = original(key, tag, w, lim, intent);
        if (key != foreign) {
            ++calls[std::ranges::find(keys, key) - keys.begin()];
            ++owner.epoch;
        }
        return result;
    };
    sv::SessionCheckpointService service(
        sv::SessionCheckpointStore(store_options(temp.path), identity(), std::make_shared<FileReadQueue>()),
        std::move(b), {.principal_scope = principal}, [](const Json&) { return false; },
        [] { return sv::AutomaticCheckpointQueue::Clock::time_point{}; });
    hook.store(+[](Fault op, std::string_view path) {
        return op == Fault::Write && path.ends_with("/manifest.json") && path.find(foreign) == path.npos ? ENOSPC : 0;
    });
    std::array<std::shared_ptr<std::atomic<std::uint64_t>>, 3> turns;
    std::array<rt::PressureCheckpointVictim, 3> victims;
    for (unsigned i = 0; i < keys.size(); ++i) {
        turns[i] = std::make_shared<std::atomic<std::uint64_t>>(1);
        victims[i] = {.session_sha256 = keys[i], .checkpoint_tag = "resp-a", .endpoint = rt::PressureEndpoint{1, turns[i]}};
    }
    service.save_before_eviction(victims);
    const auto fence = [&](std::string_view tag) {
        observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::RequiredResponseMissing, "barrier", tag);
    };
    fence("initial");
    std::array<unsigned, 3> before;
    for (unsigned i = 0; i < keys.size(); ++i) before[i] = calls[i];
    check(service.save(foreign).at("committed") == true, "missing real recovery commit");
    fence("recovery");
    hook.store(nullptr);
    for (unsigned i = 0; i < keys.size(); ++i)
        check(before[i] && calls[i] == before[i] + 1, "I6: one commit replayed settled capacity producers");
}

void settled_slot() {
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot());
    PressureObserver observer;
    auto b = observer.bind(owner);
    b.publication = [original = std::move(b.publication)](auto digest, auto tag) {
        return tag == "park" ? sv::CheckpointResponsePublication::Publishing : original(digest, tag);
    };
    std::atomic<bool> recover{false};
    std::atomic<unsigned> receipts{0}, ticks{0};
    owner.refuse_export = [&](auto) { return recover ? Reason::None : Reason::IoUnavailable; };
    sv::SessionCheckpointService service(
        sv::SessionCheckpointStore(store_options(temp.path), identity(), std::make_shared<FileReadQueue>()),
        std::move(b), {.principal_scope = principal}, [&](const Json& r) {
            if (r.at("state") == "abandoned") ++receipts;
            return false;
        }, window_clock(ticks));
    auto turn = std::make_shared<std::atomic<std::uint64_t>>(1);
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::IoUnavailable, session, "resp-a",
                   rt::PressureEndpoint{1, turn});
    recover = true;
    check(receipts == 1 && service.save(session).at("committed") == true, "did not save the spent live turn");
    std::array<std::string, 64> keys;
    std::array<rt::PressureCheckpointVictim, 64> waiting;
    for (unsigned i = 0; i < keys.size(); ++i) {
        keys[i] = "unrelated-" + std::to_string(i);
        waiting[i] = {keys[i], "park"};
    }
    service.save_before_eviction(waiting);
    for (const auto& v : waiting)
        check(v.outcome == rt::PressureCheckpointOutcome::Pending, "I5: saved receipted owner still occupied a slot");
}

void slot_revision() {
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot());
    owner.live.emplace(foreign, snapshot(foreign));
    owner.refuse_export = [](auto) { return Reason::UnsupportedCodec; };
    PressureObserver observer;
    auto b = observer.bind(owner);
    std::binary_semaphore entered{0}, release{0};
    b.publication = [&, original = std::move(b.publication)](auto digest, auto tag) {
        if (digest == session) { entered.release(); release.acquire(); }
        if (tag == "park") return sv::CheckpointResponsePublication::Publishing;
        return original(digest, tag);
    };
    sv::SessionCheckpointService service(
        sv::SessionCheckpointStore(store_options(temp.path), identity(), std::make_shared<FileReadQueue>()),
        std::move(b), {.principal_scope = principal}, [](const Json&) { return true; });
    std::array<std::string, 63> keys;
    std::vector<rt::PressureCheckpointVictim> victims{{session, "resp-a"}};
    for (unsigned i = 0; i < keys.size(); ++i) {
        keys[i] = "unrelated-" + std::to_string(i);
        victims.push_back({keys[i], "park"});
    }
    service.save_before_eviction(victims);
    const auto before = service.terminal_revision().value();
    rt::PressureCheckpointVictim denied{foreign, "resp-a"};
    service.save_before_eviction({&denied, 1});
    const bool blocked = entered.try_acquire_for(std::chrono::seconds(2));
    release.release();
    check(blocked && denied.reason == Reason::Capacity, "expected an unprunable full table");
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::UnsupportedCodec);
    check(service.terminal_revision() == before + 1, "I7: no revision for the first reusable producer slot");
    // This is a second full -> reusable edge, not one revision per failure or consultation.
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::UnsupportedCodec, foreign);
    const auto after = service.terminal_revision();
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::UnsupportedCodec, foreign);
    check(after == before + 2 && service.terminal_revision() == after, "I7: repeated terminal failure announced progress");
}

enum class ConfirmBy { Status, RestoreMissing, Pin, LoadMissing, ExactMissing, Inventory, RefusedSave, StaleErase,
                       MissingResponseDelete };

void proof_revision(ConfirmBy via = ConfirmBy::Status) {
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot());
    auto bindings = owner.bind();
    std::atomic<unsigned> wakes{0};
    std::binary_semaphore entered{0}, release{0};
    bindings.notify_engine = [&] { ++wakes; };
    bindings.publication = [&, original = std::move(bindings.publication)](auto key, auto tag) {
        if (key == "held") { entered.release(); release.acquire(); }
        return original(key, tag);
    };
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    sv::SessionCheckpointService service(store, std::move(bindings), {.principal_scope = principal},
                                         [](const Json&) { return true; });
    hook.store(fail_published_sync);
    const auto before = service.terminal_revision().value();
    const bool failed = service.save(session).at("committed") == false && !service.pin_recoverable(session, "resp-a").proof;
    const auto uncertain = service.terminal_revision();
    hook.store(nullptr);
    check(failed && uncertain == before && std::filesystem::exists(current(temp.path)), "failed rename was called a commit");
    rt::PressureCheckpointVictim held{"held", "pending"};
    service.save_before_eviction({&held, 1});
    check(entered.try_acquire_for(std::chrono::seconds(2)), "other producer did not start");
    struct Resume { std::binary_semaphore& held; ~Resume() { held.release(); } } resume{release};
    switch (via) {
    case ConfirmBy::Status: check(service.status(session).at("state") == "available", "status not reconciled"); break;
    case ConfirmBy::RestoreMissing:
        check(service.restore(session, "missing", principal, true, true).reason == Reason::RequiredResponseMissing &&
              !owner.native_commits, "unexpected restore commit"); break;
    case ConfirmBy::Pin: check(bool(service.pin_recoverable(session, "resp-a").proof), "oracle did not reconcile"); break;
    case ConfirmBy::LoadMissing:
        check(store.load(session, "missing").reason == Reason::RequiredResponseMissing, "unexpected disk response"); break;
    case ConfirmBy::ExactMissing:
        check(store.load_exact(session, "missing").native_coverage("missing") == Reason::RequiredResponseMissing,
              "unexpected exact disk coverage"); break;
    case ConfirmBy::Inventory: store.collect_garbage(); break;
    case ConfirmBy::RefusedSave:
        owner.refuse_export = [](auto) { return Reason::UnsupportedCodec; };
        check(service.save(session).at("committed") == false, "unexpected second commit"); break;
    case ConfirmBy::StaleErase:
        check(store.erase(session, {}).reason == Reason::StaleRevision, "unexpected erase"); break;
    case ConfirmBy::MissingResponseDelete:
        check(!service.erase_response(session, "missing").erased, "unexpected DELETE"); break;
    }
    check(service.terminal_revision() == before + 1 && wakes == 1,
          "F3: directory sync confirmed coverage without waking admission exactly once");
    for (unsigned i = 0; i < 3; ++i) {
        auto proof = service.pin_recoverable(session, "resp-a").proof;
        check(bool(proof), "confirmed pointer missing proof");
        validate(*proof->reader());
        check(proof->attest() == rt::ProofStatus::Available && proof->try_guard_current() && service.terminal_revision() == before + 1 && wakes == 1,
              "I7: reader pin changed the terminal revision");
    }
    if (via == ConfirmBy::Pin) {
        auto proof = service.pin_recoverable(session, "resp-a").proof;
        auto generation = read(current(temp.path));
        generation.pop_back(); // current ends in '\n'
        write(generations(temp.path) / generation / "engine/state/0.bin", std::string(16, 'x'));
        std::array<std::byte, 16> delivered;
        for (int i = 0; i < 2; ++i)
            check(!proof->reader()->read_file("engine/state/0.bin", 0, delivered) &&
                  proof->reader()->failure_reason() == Reason::PayloadDigestMismatch &&
                  service.terminal_revision() == before + 2 && wakes == 2,
                  "first corrupt read did not withdraw proof exactly once");
    }
}

enum class CleanupBy { SmallerSave, StandaloneGc, SurvivorSave };

void reclaimed_on_refusal(CleanupBy via = CleanupBy::SmallerSave) {
    Temp temp;
    const std::string stale_key(64, 'c'), healthy(64, 'd');
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    check(save(store, snapshot(healthy)).committed(), "seed racing reader");
    const auto old = save(store, large_snapshot(stale_key));
    check(old.committed() && store.erase(stale_key, store.load(stale_key).checkpoint->version).erased,
          "missing stale generation");
    const auto stale = generations(temp.path, stale_key) / old.generation;
    // The larger stage fails ENOSPC only while the pre-existing generation occupies its blocks.
    static const std::filesystem::path* occupied;
    occupied = &stale;
    hook.store(+[](Fault op, std::string_view path) {
        return op == Fault::Write && path.ends_with("/manifest.json") && path.find(session) != path.npos &&
               std::filesystem::exists(*occupied) ? ENOSPC : 0;
    });
    struct Clear { ~Clear() { hook.store(nullptr); } } clear;
    Authority owner;
    owner.live.emplace(session, large_snapshot(session));
    owner.live.emplace(foreign, snapshot(foreign));
    auto& lineage = owner.live.at(foreign).records;
    lineage.back().publication_order = 2;
    lineage.insert(lineage.begin(), record(foreign, "old"));
    PressureObserver observer;
    auto b = observer.bind(owner);
    b.publish_export = [&, original = std::move(b.publish_export)](auto key, auto tag, auto epoch, auto& replace) {
        if (key == foreign) check(store.status(healthy).at("state") == "available", "racing pin failed");
        return original(key, tag, epoch, replace);
    };
    std::atomic<unsigned> ticks{0};
    sv::SessionCheckpointService service(store, std::move(b), {.principal_scope = principal},
        [](const Json&) { return false; }, window_clock(ticks));
    auto turn = std::make_shared<std::atomic<std::uint64_t>>(1);
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::Capacity, session, "resp-a",
                   rt::PressureEndpoint{1, turn});
    if (via == CleanupBy::StandaloneGc) store.collect_garbage();
    else if (via == CleanupBy::SurvivorSave) {
        const auto erased = service.erase_response(foreign, "old");
        check(!erased.erased && erased.reason == Reason::TransactionBusy && owner.live.at(foreign).records.size() == 2,
              "refused survivor save changed the response set");
    } else {
        const auto result = service.save(foreign);
        check(result.at("committed") == false && result.at("reason") == "transaction_busy",
              "smaller save did not lose the catalog race");
    }
    check(!std::filesystem::exists(stale), "old generation was not reclaimed");
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::RequiredResponseMissing, "fence", "gc");
    check(bool(service.pin_recoverable(session, "resp-a").proof), "F1: freed bytes did not recover settled capacity");
}

void orphan_retry(bool larger_first, bool pre_pointer = false) {
    Temp temp;
    Authority owner;
    owner.live.emplace(session, larger_first ? large_snapshot(session) : snapshot());
    owner.live.emplace(foreign, larger_first ? snapshot(foreign) : large_snapshot(foreign));
    PressureObserver observer;
    auto bindings = observer.bind(owner);
    std::atomic<unsigned> opportunities{0};
    std::atomic<unsigned> calls[2]{}, ticks{0};
    bindings.export_session = [&, original = std::move(bindings.export_session)](
            auto key, auto tag, auto& writer, const auto& limits, auto intent) {
        if (intent == rt::DurableSaveIntent::Automatic) {
            if (!opportunities) return rt::DurableExportResult{.reason = Reason::IoUnavailable};
            // Stop a broken retry loop at its first extra attempt, rather than hanging this test.
            if (++calls[key == foreign] > opportunities) return rt::DurableExportResult{.reason = Reason::UnsupportedCodec};
        }
        return original(key, tag, writer, limits, intent);
    };
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    sv::SessionCheckpointService service(store, std::move(bindings), {.principal_scope = principal},
                                        [](const Json&) { return false; }, window_clock(ticks));
    for (const auto& key : {session, foreign})
        observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::IoUnavailable, key);
    static thread_local bool fail_cleanup;
    if (pre_pointer) hook.store(+[](Fault op, std::string_view path) {
        static thread_local bool named;
        if (op == Fault::StageNamed) named = true;
        if (op == Fault::Sync && path.ends_with("/generations") && std::exchange(named, false)) {
            fail_cleanup = true;
            return EIO;
        }
        if (op == Fault::OpenDirectory && path.ends_with("/generations") && std::exchange(fail_cleanup, false))
            return EMFILE;
        return 0;
    });
    else hook.store(+[](Fault op, std::string_view target) {
        return op == Fault::BeforeRename && target == "current" ? EIO : 0;
    });
    struct Clear { ~Clear() { hook.store(nullptr); } } clear;
    check(service.save(session).at("reason") == "io_unavailable" && !store.may_hold(session) &&
          !std::filesystem::is_empty(generations(temp.path)), "failed rename did not leave an unselected candidate");
    opportunities = 1;
    const auto before = store.terminal().storage();
    service.storage_changed(); // one externally reported recovery for both settled producers
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::RequiredResponseMissing, "fence", "after");
    check(calls[0] == 1 && calls[1] == 1 && store.terminal().storage() == before + 1 &&
          !store.may_hold(session) && !store.may_hold(foreign), "recycling failed output funded another producer probe");
    opportunities = 2;
    store.collect_garbage(); // an independent collector really frees the final orphan
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::RequiredResponseMissing, "fence", "collected");
    check(calls[0] == 2 && calls[1] == 2 && store.terminal().storage() == before + 2,
          "independent orphan collection did not buy exactly one new probe per producer");
}

// A writer refuses after naming its output, cannot remove it, and its process
// ends. A reopened catalog must still know that output is scratch.
void reopened_scratch(bool partial) {
    Temp temp;
    const auto options = store_options(temp.path);
    const auto queue = std::make_shared<FileReadQueue>();
    hook.store(+[](Fault op, std::string_view path) {
        static thread_local bool named, cleanup;
        if (op == Fault::StageNamed) named = true;
        if (op == Fault::Sync && path.ends_with("/generations") && std::exchange(named, false)) {
            cleanup = true;
            return EIO;
        }
        return op == Fault::OpenDirectory && path.ends_with("/generations") && std::exchange(cleanup, false) ? EMFILE : 0;
    });
    struct Clear { ~Clear() { hook.store(nullptr); } } clear;
    {
        sv::SessionCheckpointStore store(options, identity(), queue);
        check(save(store, snapshot()).reason == Reason::IoUnavailable, "writer failed to leave scratch");
    }
    const auto orphan = std::filesystem::directory_iterator(generations(temp.path))->path();
    // The state a kill leaves after private cleanup unlinked the manifest first.
    if (partial) check(std::filesystem::remove(orphan / "manifest.json"), "missing private cleanup target");
    sv::SessionCheckpointStore reopened(options, identity(), queue);
    const auto before = reopened.terminal().storage();
    if (partial) {
        reopened.collect_garbage();
        check(!std::filesystem::exists(orphan) && reopened.terminal().storage() == before + 1,
              "partial orphan stayed counted but unreclaimable after restart");
    } else {
        // A smaller producer also refuses after naming, and recycles the orphan.
        check(save(reopened, snapshot(foreign), "tiny").reason == Reason::IoUnavailable &&
              !std::filesystem::exists(orphan) && reopened.terminal().storage() == before,
              "a producer credited final-named scratch as old bytes after restart");
    }
}

// The live turn has a newer tag, not yet saved. Fail payload descriptors only
// after the older generation's manifest can be authenticated.
void exact_tag_descriptor() {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    auto older = snapshot(session, "resp-old");
    older.records.back().publication_order = 2;
    older.records.insert(older.records.begin(), record(session, "resp-first"));
    const auto saved = save(store, older);
    check(saved.committed(), "missing older authenticated current");
    static std::string generation;
    generation = "/" + saved.generation;
    hook.store(+[](Fault op, std::string_view parent) {
        return op == Fault::OpenDirectory && parent.ends_with(generation) ? EMFILE : 0;
    });
    struct Clear { ~Clear() { hook.store(nullptr); } } clear;
    check(store.load(session, "resp-first").state == sv::SessionCheckpointLoadState::Unavailable,
          "descriptor fault did not reach the payload reads");
    const auto lookup = store.pin_recoverable(session, "resp-new");
    check(lookup.status == rt::ProofStatus::Rejected && !lookup.proof &&
          store.load_exact(session, "resp-new").native_coverage("resp-new") == Reason::RequiredResponseMissing,
          "payload EMFILE turned an authenticated wrong tag into a transient proof");
    hook.store(nullptr);
    check(store.load(session, "resp-first").state == sv::SessionCheckpointLoadState::Available,
          "restore lost its historical required response");
}

void orphan_with_independent_gc() {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    check(save(store, snapshot(foreign)).committed(), "could not seed smaller old generation");
    const auto large = large_snapshot(session);
    hook.store(+[](Fault op, std::string_view target) {
        return op == Fault::BeforeRename && target == "current" ? EIO : 0;
    });
    struct Clear { ~Clear() { hook.store(nullptr); } } clear;
    check(save(store, large).reason == Reason::IoUnavailable &&
          store.erase(foreign, store.load(foreign).checkpoint->version).erased, "could not seed mixed GC");
    const auto before = store.terminal().storage();
    check(save(store, large).reason == Reason::IoUnavailable && store.terminal().storage() == before + 1,
          "rolling orphan masked independent bytes reclaimed by a refused publication");
    check(save(store, large).reason == Reason::IoUnavailable && store.terminal().storage() == before + 1,
          "repeat refused publication recycled the same credit");
}

void partial_unlink() {
    Temp temp;
    const std::string old_key(64, 'c');
    const auto queue = std::make_shared<FileReadQueue>();
    auto options = store_options(temp.path);
    check(save(sv::SessionCheckpointStore(options, identity(), queue), large_snapshot(old_key)).committed(),
          "could not seed old bytes");
    options.quota_bytes = ninfer::io::DurableDirectory::open_root(temp.path, false).tree_bytes() + 512;
    sv::SessionCheckpointStore store(options, identity(), queue);
    {
        auto pin = store.load(old_key).checkpoint;
        check(pin && store.erase(old_key, pin->version).erased, "could not erase old current");
        store.collect_garbage(); // leave only the pinned generation, no pointer tombstone to earn credit
    }
    static std::atomic<bool> removed;
    static thread_local bool deny_walk;
    removed = deny_walk = false;
    hook.store(+[](Fault op, std::string_view path) {
        if (!removed && op == Fault::Write && path.find(session) != path.npos && path.ends_with("/manifest.json"))
            return ENOSPC;
        if (path.find("/.tombstones") != path.npos) {
            if (op == Fault::Sync && path.ends_with("/engine/state") && !removed.exchange(true)) {
                deny_walk = true; // fsync after unlinking non-empty state/0.bin
                return EIO;
            }
            if (op == Fault::OpenDirectory && deny_walk) return EMFILE;
        }
        return 0;
    });
    struct Clear { ~Clear() { hook.store(nullptr); } } clear;
    Authority owner;
    owner.live.emplace(session, large_snapshot(session));
    owner.live.emplace(foreign, snapshot(foreign));
    PressureObserver observer;
    std::atomic<unsigned> ticks{0};
    sv::SessionCheckpointService service(store, observer.bind(owner), {.principal_scope = principal},
                                        [](const Json&) { return false; }, window_clock(ticks));
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::Capacity);
    check(service.save(foreign).at("reason") == "io_unavailable" && removed && deny_walk,
          "smaller writer did not refuse after partial old-byte reclamation");
    observer.await(service, rt::PressureCheckpointOutcome::Settled, Reason::RequiredResponseMissing, "fence", "partial");
    check(bool(service.pin_recoverable(session, "resp-a").proof), "N4: credited no old bytes after unlink and failed walk");
}

void unwitnessed_proof_only() {
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot());
    std::atomic<bool> broken{true};
    owner.refuse_export = [&](auto) { return broken ? Reason::IoUnavailable : Reason::None; };
    std::atomic<unsigned> receipts{0}, ticks{0};
    PressureObserver observer;
    auto service = std::make_shared<sv::SessionCheckpointService>(
        sv::SessionCheckpointStore(store_options(temp.path), identity(), std::make_shared<FileReadQueue>()),
        observer.bind(owner), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& r) { if (r.at("state") == "abandoned") ++receipts; return true; }, window_clock(ticks));
    observer.await(*service, rt::PressureCheckpointOutcome::Settled, Reason::IoUnavailable);
    rt::CheckpointPressure p([](auto& proof, const auto&) { validate(*proof.reader()); return rt::ProofStatus::Available; }, [] {});
    p.handler(service);
    p.oracle(service);
    rt::CheckpointPressure::Selection selection(&p, 1, rt::CheckpointPressure::Purpose::Admission);
    const auto verify = [&](const char* tag) {
        (void)p.permit({{session, "resp-a"}});
        (void)p.permit({{"fence", tag}});
        check(observer.verifier_fence.try_acquire_for(std::chrono::seconds(2)), "missing verifier barrier");
        return p.permit({{session, "resp-a"}});
    };
    check(verify("absent").access == rt::CheckpointAccess::Protected && !receipts, "unwitnessed loss was permitted");
    broken = false;
    check(service->save(session).at("committed") == true, "proof-only save refused");
    p.notified();
    const auto allowed = verify("present");
    check(allowed.access == rt::CheckpointAccess::Granted && allowed.guards.size() == 1 && !receipts,
          "unwitnessed exact proof did not grant guarded release");
}

void http_only_advance_regression() {
    Temp temp;
    Authority owner;
    PressureObserver observer;
    sv::OpenAIResponsesStore lru(2, 64U << 10U);
    auto bindings = observer.bind(owner);
    // Read the immutable records from the bounded store; neither reading a row nor
    // evicting it completes a new native turn.
    bindings.snapshot = [&](auto) -> std::optional<sv::OpenAIResponseStoreSnapshot> {
        for (const auto* id : {"resp-b", "resp-a"})
            if (auto r = lru.get_for_session(id, session))
                return sv::OpenAIResponseStoreSnapshot{session, id, {*r}};
        return {};
    };
    bindings.publication = [&, original = std::move(bindings.publication)](auto digest, auto tag) {
        if (digest != session) return original(digest, tag);
        return lru.get_for_session(std::string(tag), session) ? sv::CheckpointResponsePublication::Stored :
                                                                 sv::CheckpointResponsePublication::Absent;
    };
    std::binary_semaphore refused{0};
    auto export_native = std::move(bindings.export_session);
    bindings.export_session = [fn = std::move(export_native)](auto digest, auto tag, auto& w, const auto& l, auto i) {
        if (tag == "resp-b") return rt::DurableExportResult{.reason = Reason::TagMismatch};
        return fn(digest, tag, w, l, i);
    };
    auto service = std::make_shared<sv::SessionCheckpointService>(
        sv::SessionCheckpointStore(store_options(temp.path), identity(), std::make_shared<FileReadQueue>()),
        std::move(bindings), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& r) { if (r.at("reason") == "tag_mismatch") refused.release(); return true; },
        [] { return sv::AutomaticCheckpointQueue::Clock::time_point{}; });
    PressureEndpoint endpoint(service);
    lru.put(record(session, "resp-a", endpoint.session_gate->order));
    auto& f = endpoint.native;
    auto next = f.program.add({43}, {}, Role::Continuation);
    f.cache.finished_candidate(f.publish(next), endpoint.session_gate, "resp-b", std::chrono::milliseconds(0));
    lru.put(record(session, "resp-b", f.next_order));
    f.cache.resolve_candidate(session, "resp-b", true);
    check(endpoint.session_gate->tag == "resp-a", "late response promoted natively");
    auto b = snapshot(session, "resp-b");
    b.records.back().publication_order = f.next_order;
    owner.live.emplace(session, std::move(b));
    service->response_stored(session, "resp-b", 65);
    check(refused.try_acquire_for(std::chrono::seconds(2)), "late response did not try autosave");
    check(bool(lru.get_for_session("resp-a", session)), "native response missing from LRU");
    lru.put(record(foreign, "other"));
    check(!lru.get_for_session("resp-b", session), "LRU did not remove the nonpromoted response");
    (void)endpoint.consult();
    endpoint.verify(observer);
    check(endpoint.consult() != rt::CheckpointAccess::Protected, "HTTP-only advance refused live native endpoint");
    observer.await_saved(*service);
    check(bool(service->pin_recoverable(session, "resp-a").proof), "native endpoint did not regain exact coverage");
}

// Quiescent-prefix exploration. The environment has two completed turns, one
// admission, a one-generation disk quota, and one occurrence of each external
// action per suffix. Enumerate every enabled suffix, not a list of scenarios.
// Replay from scratch: equal HTTP/disk state need not mean equal queue state.
enum class Step { Finish, Miss, Store, Lru, Import, Retire, Save, Erase, Evict, Recover, Ask, Cancel };
constexpr std::array steps{Step::Finish, Step::Miss, Step::Store, Step::Lru, Step::Import, Step::Retire,
                          Step::Save, Step::Erase, Step::Evict, Step::Recover, Step::Ask, Step::Cancel};
constexpr std::array step_names{"finish", "miss", "store", "lru", "import", "retire", "save", "erase",
                                "quota-evict", "foreign-recovery", "ask", "cancel"};
using Path = std::vector<Step>;

// Observe the weak identity that the real resource manager gave the verifier.
// Forward the call unchanged; neither the probe nor a replay can keep a name alive.
class WitnessTap final : public rt::PressureCheckpointHandler {
public:
    explicit WitnessTap(sv::SessionCheckpointService& service) : service(service) {}
    std::optional<std::uint64_t> terminal_revision() const noexcept override { return service.terminal_revision(); }
    bool allows_pressure_loss() const noexcept override { return service.allows_pressure_loss(); }
    void save_before_eviction(std::span<rt::PressureCheckpointVictim> v) noexcept override {
        for (const auto& item : v)
            if (item.session_sha256 == session && item.endpoint) {
                std::lock_guard lock(mutex);
                witness = item.endpoint;
            }
        service.save_before_eviction(v);
    }
    rt::PressureCheckpointOutcome invalidate_saved(std::string_view key, std::string_view tag) noexcept override {
        return service.invalidate_saved(key, tag);
    }
    rt::PressureEndpoint copy() {
        std::lock_guard lock(mutex);
        return witness.value();
    }
private:
    sv::SessionCheckpointService& service;
    std::mutex mutex;
    std::optional<rt::PressureEndpoint> witness;
};

class Exploration {
    using Outcome = rt::PressureCheckpointOutcome;
    using Access = rt::CheckpointAccess;
    static constexpr std::array tags{"resp-a", "resp-b"};
    Temp temp;
    Authority owner;
    PressureObserver observer;
    sv::OpenAIResponsesStore lru{2, 64U << 10U};
    std::atomic<unsigned> ms{0}, automatic_attempts{0}, saving_turn{0};
    const std::array<std::string, 2> peer_keys{std::string(64, '6'), std::string(64, '7')};
    std::array<std::shared_ptr<std::atomic<std::uint64_t>>, 2> peer_turns;
    std::array<std::atomic<unsigned>, 2> peer_attempts{};
    std::atomic<unsigned> storage_events{0};
    std::array<std::atomic<unsigned>, 2> receipts{}, acks{};
    std::atomic<Reason> automatic_result;
    const unsigned delivery; // 0 = acknowledged, 1 = throw, 2 = false
    std::atomic<unsigned> native_turn{0};
    std::atomic<bool> resident{true}, block_slots{false};
    std::counting_semaphore<> queue_fences{0}, slot_finishes{0};
    std::shared_ptr<sv::SessionCheckpointService> service;
    std::shared_ptr<WitnessTap> tap;
    std::unique_ptr<PressureEndpoint> engine;
    unsigned fences = 0, http_turn = 0;
    std::uint64_t consulted_order = 0;
    bool finished = false, stored = false, evicted = false, active = true, orphan = false;
    Reason terminal = Reason::None;
    bool granted = false, covered = false;

    const char* native_tag() const { return tags[native_turn]; }
    bool saveable() const { return resident && http_turn == native_turn; }
    bool proof() const { return bool(service->pin_recoverable(session, native_tag()).proof); }
    void fence() {
        const auto tag = std::to_string(++fences);
        rt::PressureCheckpointVictim f{"queue-fence", tag};
        service->save_before_eviction({&f, 1});
        check(queue_fences.try_acquire_for(std::chrono::seconds(2)), "coordinator fence missed");
    }
    void check_permission(const rt::CheckpointPermission& p) {
        if (p.access == Access::Granted)
            check((p.guards.size() == 1 && proof()) || (p.guards.empty() && !orphan && acks[native_turn]),
                  "I2: release without current proof or acknowledged receipt");
    }
    auto permit() {
        auto p = engine->native.cache.permit({&engine->point, 1});
        check_permission(p);
        return p;
    }
    void check_prefix() {
        granted = false;
        if (active && resident) {
            terminal = Reason::None;
            (void)permit();
            engine->verify(observer);
            auto witness = tap->copy();
            consulted_order = witness.publication_order;
            check(witness.publication_order == engine->session_gate->order, "verifier consulted a different order");
            rt::PressureCheckpointVictim v{.session_sha256 = session, .checkpoint_tag = native_tag(), .endpoint = witness};
            // Let immediate work settle, then cross the persistent window. Busy
            // stays deferred; no sleep or advancing clock inside a callback.
            service->save_before_eviction({&v, 1});
            fence();
            ms += sv::kPressureRetryWindow.count();
            service->engine_progress_changed();
            fence();
            for (unsigned pass = 0; pass < 3; ++pass) {
                engine->pressure.notified();
                { auto p = permit(); granted = p.access == Access::Granted; }
                if (!granted) {
                    engine->verify(observer);
                    { auto p = permit(); granted = p.access == Access::Granted; }
                }
                fence(); // a verifier may have invalidated a stale saved answer
                service->save_before_eviction({&v, 1});
                if (v.outcome == Outcome::Pending && automatic_result != Reason::TransactionBusy) {
                    ms += sv::kPressureRetryWindow.count();
                    service->engine_progress_changed();
                    fence();
                    service->save_before_eviction({&v, 1});
                }
                check(!saveable() || v.outcome != Outcome::Settled || v.reason != Reason::TagMismatch,
                      "I4: HTTP-only ordering refused a saveable native name");
                if (v.outcome == Outcome::Settled) terminal = v.reason;
                if (granted || (v.outcome == Outcome::Settled && terminal != Reason::None) ||
                    (v.outcome == Outcome::Pending && automatic_result == Reason::TransactionBusy)) break;
            }
            check(!saveable() || automatic_result != Reason::None || granted, "I4: feasible endpoint had no release");
            if (orphan && !proof()) check(!granted, "orphan import took the loss path");
            if (granted) engine->verify(observer); // retire the consumed proof before a quota action
        } else {
            if (!resident || consulted_order != engine->session_gate->order) terminal = Reason::None;
            fence();
        }
        covered = bool(service->pin_recoverable(session, tags[http_turn]).proof);
        for (auto& n : receipts) check(n <= 1, "I1: second receipt for a completed turn");
    }
    void check_room() {
        // After retirement the old weak entry must not displace even the 64th
        // producer. Park 63 other names, then admit the independent last one.
        // verify() signals on entry to the fence's save; that producer itself
        // still occupies a slot until the coordinator installs its terminal answer.
        observer.await(*service, rt::PressureCheckpointOutcome::Settled, Reason::RequiredResponseMissing,
                       "fence", std::to_string(engine->fences));
        block_slots = true;
        const auto waiting_tag = "waiting-" + std::to_string(++fences);
        std::array<std::string, 63> keys;
        std::vector<rt::PressureCheckpointVictim> waiting;
        for (unsigned i = 0; i < keys.size(); ++i) {
            constexpr std::string_view hex = "0123456789abcdef";
            keys[i] = std::string(62, '0') + hex[i / 16] + hex[i % 16];
            waiting.push_back({keys[i], waiting_tag});
        }
        service->save_before_eviction(waiting);
        for (auto& v : waiting) check(v.outcome == Outcome::Pending, "I5: dead producer retained a slot");
        const std::string unrelated(64, 'e');
        rt::PressureCheckpointVictim last{unrelated, waiting_tag};
        service->save_before_eviction({&last, 1});
        check(last.outcome == Outcome::Pending, "I5: retired name starved an independent producer");
        block_slots = false;
        service->publication_changed();
        for (unsigned i = 0; i < keys.size(); ++i)
            check(slot_finishes.try_acquire_for(std::chrono::seconds(2)), "slot producer did not drain");
    }
public:
    Exploration(std::uint64_t quota, bool seeded, Reason reason, unsigned sink, bool multi = false)
        : automatic_result(reason), delivery(sink) {
        auto options = store_options(temp.path);
        options.quota_bytes = quota;
        owner.live.emplace(session, snapshot());
        owner.live.emplace(foreign, snapshot(foreign, "away-a"));
        lru.put(record(session, tags[0]));
        auto b = observer.bind(owner);
        if (multi) for (auto& key : peer_keys) owner.live.emplace(key, snapshot(key));
        b.publication = [&, original = std::move(b.publication)](auto key, auto tag) {
            if (key == "queue-fence") {
                queue_fences.release();
                return sv::CheckpointResponsePublication::Absent;
            }
            if (key.starts_with("0000")) {
                if (block_slots) return sv::CheckpointResponsePublication::Publishing;
                slot_finishes.release();
                return sv::CheckpointResponsePublication::Absent;
            }
            if (key == session) {
                saving_turn = tag == tags[1];
                // Both turns can be Stored even though only one is the latest
                // snapshot. Publication probes must not implicitly evict the other.
                return lru.get_for_session(std::string(tag), session) ? sv::CheckpointResponsePublication::Stored :
                                                                        sv::CheckpointResponsePublication::Absent;
            }
            return original(key, tag);
        };
        b.export_session = [&, original = std::move(b.export_session)]
            (auto key, auto tag, auto& w, const auto& limits, auto intent) {
            if (const auto at = std::ranges::find(peer_keys, key); at != peer_keys.end()) {
                const auto i = at - peer_keys.begin();
                ++peer_attempts[i];
                if (i) ++owner.epoch; // returning a lease is not storage recovery
                return rt::DurableExportResult{.reason = i ? Reason::Capacity : Reason::Quota};
            }
            if (key == session) {
                if (!resident || tag != native_tag()) return rt::DurableExportResult{.reason = Reason::TagMismatch};
                if (intent == rt::DurableSaveIntent::Automatic) {
                    ++automatic_attempts;
                    if (automatic_result != Reason::None) return rt::DurableExportResult{.reason = automatic_result.load()};
                }
            }
            return original(key, tag, w, limits, intent);
        };
        service = std::make_shared<sv::SessionCheckpointService>(
            sv::SessionCheckpointStore(options, identity(), std::make_shared<FileReadQueue>()), std::move(b),
            sv::SessionCheckpointServiceOptions{.principal_scope = principal},
            [&](const Json& r) {
                if (r.at("operation") == "save" && r.at("committed") == true) ++storage_events;
                if (r.at("state") != "abandoned") return true;
                ++receipts[saving_turn];
                if (delivery == 1) throw std::runtime_error("receipt sink unavailable");
                if (delivery == 2) return false;
                ++acks[saving_turn];
                return true;
            }, [&] { return sv::AutomaticCheckpointQueue::Clock::time_point{} + std::chrono::milliseconds(ms.load()); });
        engine = std::make_unique<PressureEndpoint>(service);
        tap = std::make_shared<WitnessTap>(*service);
        if (seeded) check(service->save(session).at("committed") == true, "initial publication failed");
        if (multi) {
            std::array<rt::PressureCheckpointVictim, 3> together;
            for (unsigned i = 0; i < peer_keys.size(); ++i) {
                peer_turns[i] = std::make_shared<std::atomic<std::uint64_t>>(1);
                together[i] = {.session_sha256 = peer_keys[i], .checkpoint_tag = "resp-a",
                               .endpoint = rt::PressureEndpoint{1, peer_turns[i]}};
            }
            together.back() = {.session_sha256 = session, .checkpoint_tag = tags[0], .endpoint = engine->witness(service)};
            service->save_before_eviction(together);
            for (auto& v : together) check(v.outcome == Outcome::Pending, "missing concurrent producer");
        }
        engine->pressure.handler(tap);
        check_prefix(); // the initial pressure request and selected save/receipt boundary result
    }
    bool enabled(Step s) const {
        switch (s) {
        case Step::Finish: case Step::Miss: return !finished;
        case Step::Store: return finished && !stored;
        case Step::Lru: return stored && !evicted;
        case Step::Import: return covered && (!resident || native_turn == http_turn) && !(finished && !stored);
        case Step::Retire: return granted;
        case Step::Save: return saveable() && !covered;
        case Step::Erase: case Step::Evict: return covered;
        case Step::Recover: return automatic_result != Reason::None;
        case Step::Ask: return !active && resident;
        case Step::Cancel: return active;
        }
        std::terminate();
    }
    void expect_exhausted_import(bool retired) {
        check(resident && orphan == retired && !proof() && !granted && terminal == Reason::IoUnavailable &&
              automatic_attempts && receipts[0] == (retired ? 0U : 1U),
              "import after erase did not protect through I/O exhaustion");
        // The no-loss veto is not permanent denial: the same import can still
        // acquire exact proof on a storage signal and retire with that proof.
        step(Step::Recover);
        check(covered && granted && receipts[0] == (retired ? 0U : 1U), "import never recovered exact coverage");
        step(Step::Retire);
    }
    void step(Step s) {
        auto& f = engine->native;
        const auto before_storage = storage_events.load();
        const auto before_revision = service->terminal_revision().value();
        const std::array before_peers{peer_attempts[0].load(), peer_attempts[1].load()};
        switch (s) {
        case Step::Finish: case Step::Miss: {
            const auto h = f.program.add({43}, {}, Role::Continuation);
            f.cache.finished_candidate(f.publish(h), engine->session_gate, tags[1],
                s == Step::Miss ? std::chrono::seconds(0) : std::chrono::seconds(30));
            next_point = h;
            finished = true;
            break;
        }
        case Step::Store: {
            auto fresh = snapshot(session, tags[1]);
            fresh.records.back().publication_order = f.next_order;
            lru.put(fresh.records.back());
            owner.live.at(session) = std::move(fresh);
            f.cache.resolve_candidate(session, tags[1], true);
            if (engine->session_gate->tag == tags[1]) {
                native_turn = 1; resident = true; orphan = false; engine->point = next_point;
            }
            http_turn = 1; stored = true;
            service->response_stored(session, tags[1], 65);
            break;
        }
        case Step::Lru:
            check(bool(lru.get_for_session(tags[0], session)), "cannot refresh prior response");
            lru.put(record(foreign, "lru"));
            check(!lru.get_for_session(tags[1], session), "LRU failed to evict HTTP successor");
            owner.live.at(session) = snapshot();
            http_turn = 0; evicted = true;
            service->publication_changed(); // an LRU mutation, not a completed turn
            break;
        case Step::Import: {
            auto install = engine->prepare_import(tags[http_turn]);
            owner.publish_native = [&] {
                if (!install()) return false;
                orphan |= !resident;
                resident = true; native_turn = http_turn;
                return true;
            };
            check(service->restore(session, tags[http_turn], principal, true, true).state == Import::Imported,
                  "authenticated restore failed");
            owner.publish_native = {};
            break;
        }
        case Step::Retire: {
            // A successful probe consumed a permission, not the native point. Get
            // a fresh real permission and hold its guards over the actual release.
            (void)permit();
            engine->verify(observer);
            auto p = permit();
            check(p.access == Access::Granted && f.cache.erase_permitted(f.program, engine->point, {}),
                  "covered/acknowledged endpoint did not retire");
            resident = false;
            check_room();
            break;
        }
        case Step::Save: check(service->save(session).at("committed") == true, "own publication failed"); break;
        case Step::Erase:
            check(service->erase(session).erased, "disk erase failed");
            ++storage_events;
            break;
        case Step::Evict:
            check(service->save(foreign).at("committed") == true && !service->pin_recoverable(session, tags[http_turn]).proof,
                  "quota did not replace the generation");
            break;
        case Step::Recover: {
            const bool owes_attempt = saveable() && !proof() &&
                (terminal == Reason::Capacity || terminal == Reason::IoUnavailable || terminal == Reason::Quota);
            const auto before = automatic_attempts.load();
            automatic_result = Reason::None;
            check(service->save(foreign).at("committed") == true, "foreign storage progress failed");
            fence(); // no new pressure consultation between the signal and this assertion
            if (owes_attempt)
                check(automatic_attempts == before + 1 && proof(), "I3: storage progress missed its bounded save");
            break;
        }
        case Step::Ask: active = true; break;
        case Step::Cancel: engine->pressure.withdraw(1); active = false; break;
        }
        check_prefix();
        if (peer_turns[0]) {
            fence();
            const auto events = storage_events.load() - before_storage;
            for (unsigned i = 0; i < peer_keys.size(); ++i) {
                const auto probes = peer_attempts[i].load() - before_peers[i];
                check(probes <= events, "I6: a settled peer amplified a real event");
                check(!events || probes, "I3: a resident peer missed every storage event");
            }
            const bool publication = s == Step::Lru || s == Step::Store || s == Step::Import || s == Step::Retire;
            // Retire exercises exactly one full -> reusable slot edge in check_room().
            check(service->terminal_revision() == before_revision + events + publication + (s == Step::Retire),
                  "I7: revision did not match the real events in this prefix");
        }
    }
private:
    Handle next_point{};
};

// Same enabled alphabet as the single-owner exhaustive shards. Preserve one
// representative per (depth, last action, repeated action present), not one per
// abstract heap: hidden retry budgets and in-flight identity are not equivalent.
void multi_producer_exploration(bool random) {
    constexpr unsigned depth = 8;
    Temp measure;
    check(save(sv::SessionCheckpointStore(store_options(measure.path), identity(), std::make_shared<FileReadQueue>()),
               snapshot()).committed(), "measure shared disk quota");
    const auto quota = ninfer::io::DurableDirectory::open_root(measure.path, false).tree_bytes() +
                       std::filesystem::file_size(current(measure.path));
    const auto repeated = [](const Path& p) {
        for (auto at = p.begin(); at != p.end(); ++at)
            if (std::find(p.begin(), at, *at) != at) return true;
        return false;
    };
    unsigned prefixes = 0;
    auto describe = [](const Path& path) {
        std::string text;
        for (auto s : path) text += std::string(" ") + step_names.at(static_cast<unsigned>(s));
        return text;
    };
    if (!random) {
        const Path witness{Step::Cancel, Step::Save, Step::Import, Step::Erase, Step::Ask};
        bool visited_witness = false;
        std::vector<Path> frontier(1);
        for (unsigned level = 0; level <= depth; ++level) {
            std::map<std::tuple<Step, bool, bool>, Path> next;
            for (const auto& path : frontier) {
                try {
                    Exploration e(quota, false, Reason::IoUnavailable, 2, true);
                    for (auto s : path) e.step(s);
                    visited_witness |= path == witness;
                    ++prefixes;
                    for (auto s : steps) if (e.enabled(s)) {
                        auto p = path;
                        p.push_back(s);
                        const bool on_witness = p.size() <= witness.size() &&
                            std::equal(p.begin(), p.end(), witness.begin());
                        next.try_emplace({s, repeated(p), on_witness}, std::move(p));
                    }
                } catch (const std::exception& ex) { throw std::runtime_error(describe(path) + ": " + ex.what()); }
            }
            check(!next.empty(), "empty multi-producer frontier");
            frontier.clear();
            for (auto& [unused, path] : next) frontier.push_back(std::move(path));
        }
        check(visited_witness, "deterministic search pruned the cancelled import history");
        std::cout << "producers=3 suffix_depth=" << depth << " representative_prefixes=" << prefixes
                  << " witness=" << describe(witness) << '\n';
        return;
    }
    for (unsigned seed : {152U, 162U, 7475U, 0x5eedU}) {
        std::mt19937 rng(seed);
        unsigned count = 0, longest = 0;
        while (count < 256) {
            Exploration e(quota, rng() % 2, Reason::IoUnavailable, 2, true);
            Path path;
            try {
                for (; count < 256; ++count) {
                    std::array<Step, steps.size()> enabled;
                    unsigned n = 0;
                    for (auto s : steps) if (e.enabled(s)) enabled[n++] = s;
                    if (!n) break;
                    auto s = enabled[rng() % n];
                    path.push_back(s);
                    e.step(s);
                }
            } catch (const std::exception& ex) {
                throw std::runtime_error("seed=" + std::to_string(seed) + describe(path) + ": " + ex.what());
            }
            check(!path.empty(), "random exploration stalled at its root");
            longest = std::max(longest, static_cast<unsigned>(path.size()));
        }
        std::cout << "producers=3 seed=" << seed << " steps=" << count << " longest=" << longest << '\n';
    }
}

void exhaustive_pressure(unsigned variant, bool seeded) {
    constexpr std::array refusals{Reason::None, Reason::Quota, Reason::TransactionBusy,
        Reason::IoUnavailable, Reason::IoUnavailable, Reason::IoUnavailable,
        Reason::Capacity, Reason::Capacity, Reason::Capacity};
    const auto start = std::chrono::steady_clock::now();
    Temp measure;
    check(save(sv::SessionCheckpointStore(store_options(measure.path), identity(), std::make_shared<FileReadQueue>()),
               snapshot()).committed(), "measure one checkpoint");
    const auto quota = ninfer::io::DurableDirectory::open_root(measure.path, false).tree_bytes() +
                       std::filesystem::file_size(current(measure.path));
    constexpr unsigned depth = 4; // first request + every enabled suffix of up to three distinct actions
    std::vector<Path> frontier(1);
    unsigned states = 0;
    bool checked_import = false;
    while (!frontier.empty()) {
        std::vector<Path> next;
        for (const auto& path : frontier) {
            try {
                Exploration e(quota, seeded, refusals.at(variant), variant < 3 ? 0 : (variant - 3) % 3);
                for (const auto action : path) e.step(action);
                if (variant == 3 && path == Path{seeded ? Step::Retire : Step::Save, Step::Import, Step::Erase}) {
                    e.expect_exhausted_import(seeded);
                    checked_import = true;
                }
                ++states;
                if (path.size() + 1 == depth) continue;
                for (const auto action : steps)
                    if (std::ranges::find(path, action) == path.end() && e.enabled(action)) {
                        next.push_back(path);
                        next.back().push_back(action);
                    }
            } catch (const std::exception& ex) {
                std::string what = "variant=" + std::to_string(variant) + (seeded ? ",disk:" : ",empty:");
                for (auto action : path) what += std::string(" ") + step_names.at(static_cast<unsigned>(action));
                throw std::runtime_error(what + ": " + ex.what());
            }
        }
        frontier.swap(next);
    }
    check(variant != 3 || checked_import, "missing spent or retired import witness");
    std::cout << "depth=" << depth << " prefix_states=" << states << " elapsed_ms=" <<
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count() << '\n';
}

void mixed_closure_trace(bool pending_first, bool stale_saved_peer) {
    using Outcome = rt::PressureCheckpointOutcome;
    const auto& pending = pending_first ? session : foreign;
    const auto& denied = pending_first ? foreign : session;
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    for (const auto& key : {session, foreign}) owner.live.emplace(key, snapshot(key));
    PressureObserver observer;
    auto b = observer.bind(owner);
    std::atomic<bool> publishing{!stale_saved_peer};
    b.publication = [&, original = std::move(b.publication)](auto key, auto tag) {
        if (key == pending && publishing) return sv::CheckpointResponsePublication::Publishing;
        return original(key, tag);
    };
    std::mutex native_export;
    std::unique_lock borrow(native_export, std::defer_lock);
    std::counting_semaphore<> observed_borrow{0};
    std::atomic<unsigned> ms{0};
    owner.refuse_export = [&](auto key) {
        if (key == denied) return Reason::UnsupportedCodec;
        std::unique_lock try_export(native_export, std::try_to_lock);
        if (!try_export) { observed_borrow.release(); return Reason::TransactionBusy; }
        return Reason::None;
    };
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store, std::move(b), sv::SessionCheckpointServiceOptions{.principal_scope = principal}, [](const Json&) { return true; },
        [&] { return sv::AutomaticCheckpointQueue::Clock::time_point{} + std::chrono::milliseconds(ms.load()); });
    observer.await(*service, Outcome::Settled, Reason::UnsupportedCodec, denied);
    if (stale_saved_peer) {
        observer.await(*service, Outcome::Settled, Reason::None, pending);
        check(service->erase(pending).erased, "could not invalidate saved peer");
        borrow.lock(); // the stored response remains Stored throughout proof replacement
    }
    std::counting_semaphore<> wakes{0};
    PressureEndpoint endpoint(service, [&] { wakes.release(); });
    const auto second = endpoint.publish(foreign, 43);
    const auto need_both = endpoint.native.program.physical_usage().occupied.device_bytes;
    auto reclaim = [&] { return endpoint.reclaim(need_both); };
    check(reclaim() == rt::ReclaimProgress::Deferred && wakes.try_acquire_for(std::chrono::seconds(2)),
          "uncovered terminal peer did not wake the worker while its peer was pending");
    check(reclaim() == rt::ReclaimProgress::Protected && !endpoint.native.cache.waiting_for_checkpoint &&
          endpoint.native.program.released.empty(), "mixed closure parked or partially evicted a resident");

    // An independent exact proof changes the terminal peer's rights without
    // changing its cached refusal. Publication or a busy native export can still block the peer.
    endpoint.verify(observer); // let any invalidated export leave the store transaction first
    check(save(store, snapshot(denied)).committed(), "missing independent coverage of refusal");
    endpoint.pressure.notified();
    check(reclaim() == rt::ReclaimProgress::Deferred, "covered refusal was not rechecked");
    endpoint.verify(observer);
    check(reclaim() == rt::ReclaimProgress::Deferred && endpoint.native.cache.waiting_for_checkpoint &&
          endpoint.native.program.released.empty(), "exact proof bypassed its pending peer");
    if (stale_saved_peer) {
        check(observed_borrow.try_acquire_for(std::chrono::seconds(2)), "replacement did not observe native borrow");
        borrow.unlock();
        ms += sv::kBusyPressureRetrySpacing.count();
        ++owner.epoch;
        service->engine_progress_changed();
    } else {
        publishing = false;
        service->publication_changed();
    }
    observer.await(*service, Outcome::Settled, Reason::None, pending);
    endpoint.pressure.notified();
    check(reclaim() == rt::ReclaimProgress::Deferred, "whole closure bypassed proof validation");
    endpoint.verify(observer);
    check(reclaim() == rt::ReclaimProgress::Changed && !endpoint.native.program.valid_checkpoint(endpoint.point) &&
          !endpoint.native.program.valid_checkpoint(second) && endpoint.native.program.released.size() == 2,
          "closure did not release both endpoints after both proofs became current");
}

void full_volume_pressure(bool other_progress) {
    using Outcome = rt::PressureCheckpointOutcome;
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    owner.live.emplace(session, snapshot());
    PressureObserver observer;
    auto b = observer.bind(owner);
    std::atomic<std::uint64_t> engine{0};
    b.engine_progress = [&] { return engine.load(); };
    b.export_session = [&](auto, auto, auto& writer, const auto&, auto) {
        auto result = stream(writer);
        (void)writer.finish();
        if (other_progress) ++engine; // E.g. a context operation retires while the export is borrowed.
        ++engine; // The prepared export synchronously returns its own native lease.
        result.returned_lease = true;
        return result;
    };
    unsigned refusals = 0, receipts = 0;
    Json receipt;
    std::atomic<unsigned> ticks{0};
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store, std::move(b), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& r) {
            if (r.at("operation") == "save" && r.at("reason") == "capacity") {
                ++refusals;
            } else if (r.at("operation") == "pressure") {
                receipt = r;
                ++receipts;
            }
            return true;
        }, [&] { return sv::AutomaticCheckpointQueue::Clock::time_point{} + sv::kCheckpointRetryFallback * ticks.load(); });
    PressureEndpoint endpoint(service);
    rt::PressureCheckpointVictim victim{.session_sha256 = session, .checkpoint_tag = "resp-a",
                                         .endpoint = endpoint.witness(service)};
    hook.store(+[](Fault op, std::string_view path) {
        return op == Fault::Write && path.ends_with("/engine/state/0.bin") ? ENOSPC : 0;
    });
    service->save_before_eviction(std::span(&victim, 1));
    const auto fence = [&](unsigned n) {
        const auto tag = std::to_string(n);
        rt::PressureCheckpointVictim barrier{"fence", tag};
        service->save_before_eviction(std::span(&barrier, 1));
        check(observer.verifier_fence.try_acquire_for(std::chrono::seconds(2)), "missing full-volume save fence");
    };
    fence(0);
    const auto immediate = refusals;
    if (!other_progress) {
        for (unsigned i = 1; i <= sv::kCheckpointRetryRearms; ++i) {
            ++ticks;
            service->engine_progress_changed(); // Wake to observe the timer, not Engine progress.
            fence(i);
        }
    }
    service->save_before_eviction(std::span(&victim, 1));
    hook.store(nullptr);
    if (other_progress) {
        check(refusals == 2 + sv::kCheckpointRetryRearms && !receipts &&
              victim.outcome == Outcome::Settled && victim.reason == Reason::Capacity,
              "full-volume export masked independent Engine progress or authorized loss");
    } else {
        check(receipts == 1 && receipt.at("state") == "abandoned" && receipt.at("reason") == "capacity" &&
              receipt.at("limit") == "budget" && receipt.at("attempts") == refusals &&
              refusals == 1 + sv::kCheckpointRetryRearms && immediate == 1 &&
              victim.outcome == Outcome::Abandoned && victim.reason == Reason::Capacity,
              "full-volume export spent its own lease return as progress instead of granting one receipted loss: " +
              std::to_string(refusals) + " refusals, " + std::to_string(receipts) + " receipts");
    }
}

void receipted_pressure_and_stop(bool stop, bool ingress = false) {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    owner.live.emplace(session, snapshot());
    PressureObserver observer;
    auto b = observer.bind(owner);
    std::function<void()> enumerating;
    b.session_digests = [&, original = std::move(b.session_digests)] { enumerating(); return original(); };
    std::atomic<unsigned> remaining_signals{0};
    owner.refuse_export = [&](auto) {
        if (remaining_signals) { --remaining_signals; ++owner.epoch; }
        return Reason::Capacity;
    };
    std::atomic<unsigned> losses{0};
    std::counting_semaphore<> retries{0};
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store, std::move(b), sv::SessionCheckpointServiceOptions{.principal_scope = principal},
        [&](const Json& value) {
            if (value.at("state") == "abandoned") ++losses;
            else if (value.at("reason") == "capacity") retries.release();
            return true;
        });
    PressureEndpoint endpoint(service);
    check(endpoint.pending() && retries.try_acquire_for(std::chrono::seconds(2)), "first refusal not reached");
    endpoint.verify(observer);
    check(endpoint.pending(), "retryable capacity licensed loss");
    remaining_signals = sv::kCheckpointRetryRearms - 1;
    ++owner.epoch;
    service->engine_progress_changed();
    observer.await(*service, rt::PressureCheckpointOutcome::Settled, Reason::Capacity);
    endpoint.pressure.notified();
    check(endpoint.pending(), "abandonment skipped verifier");
    endpoint.verify(observer); // The verifier has accepted the loss; the worker has not consumed it.
    check(losses == 1, "expected exactly one abandonment receipt");
    if (!stop) {
        endpoint.expect_release();
        return;
    }
    bool no_new_loss = false, unused_revoked = false;
    auto consume = [&] {
        rt::PressureCheckpointVictim victim{session, "resp-a"};
        service->save_before_eviction(std::span(&victim, 1));
        no_new_loss = victim.outcome == rt::PressureCheckpointOutcome::Settled && victim.reason == Reason::Cancelled;
        unused_revoked = endpoint.pending();
    };
    if (ingress) {
        stop_ingress(service);
        consume(); // Before HTTP join, the Engine retire barrier, or final_save.
        enumerating = [] {};
    } else enumerating = consume;
    owner.refuse_export = [&](auto) {
        return endpoint.native.program.valid_checkpoint(endpoint.point) ? Reason::None : Reason::SessionNotIndexed;
    };
    const bool saved = service->final_save();
    check(no_new_loss, "Stop exposed abandonment while enumerating its final saves");
    check(unused_revoked && saved && store.pin_recoverable(session, "resp-a").proof,
          "ready abandonment outlived Stop and lost the final native export");
}

void delete_named(bool replay) {
    Temp tmp;
    sv::SessionCheckpointStore store(store_options(tmp.path), identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    auto b = owner.bind();
    sv::OpenAIResponsesStore responses(4, 1U << 20);
    responses.bind_checkpoints(b);
    Fixture native{0};
    rt::CheckpointSessions sessions;
    auto gate = sessions.get(session);
    auto put = [&](const char* id, unsigned token) {
        const auto point = native.program.add({token}, {}, Role::Continuation);
        native.cache.finished_candidate(native.publish(point), gate, id);
        native.cache.resolve_candidate(session,id,true);
        responses.put(record(session,id,native.next_order));
        return point;
    };
    b.export_session = [&](auto,auto id,auto& writer,const auto&,auto) {
        if (gate->tag != id || native.cache.export_points(*gate).empty())
            return rt::DurableExportResult{.reason=Reason::TagMismatch};
        return stream(writer);
    };
    b.response_deleted = [&](auto digest, auto id) {
        if (auto target = sessions.find(digest)) native.cache.retire_name(*target,id);
    };
    auto service = std::make_shared<sv::SessionCheckpointService>(store,std::move(b),
        sv::SessionCheckpointServiceOptions{.principal_scope=principal}, [](const auto&){return true;});
    if (replay) put("survivor",1);
    const auto deleted = put("gone",2);
    const auto captured = sessions.epoch(session);
    responses.begin_publication(session,"concurrent");
    check(!service->erase_response(session,"gone").erased &&
          native.cache.permit({&deleted,1}).access == rt::CheckpointAccess::Protected,
          "failed DELETE cleared native ownership");
    responses.end_publication(session,"concurrent");
    check(service->erase_response(session,"gone").erased, "DELETE did not commit");
    auto loaded = store.load(session);
    check(replay ? loaded.checkpoint && loaded.checkpoint->responses.replay_only : !loaded.checkpoint,
          "wrong DELETE replacement");
    check(native.program.valid_checkpoint(deleted), "DELETE released ordinary cache reference");
    check(sessions.publish(session,"gone",captured,[]{return true;})
              .reason == Reason::StalePublication, "DELETE did not invalidate an in-flight export");
    // Demand the entire occupied allocation; releasing only an older unnamed
    // owner cannot satisfy this admission.
    const auto demand = native.program.physical_usage().occupied.device_bytes;
    const auto request = native.program.pressure(demand).demand;
    auto cursor = native.cache.begin_reclaim(native.program,{}, {rt::ReclaimPurpose::FreshAdmission,3});
    while (!native.program.assess(request).ready() &&
           native.cache.reclaim(native.program,native.program.assess(request),{},cursor) == rt::ReclaimProgress::Changed) {}
    check(!native.program.valid_checkpoint(deleted) && native.program.assess(request).ready(),
          "deleted native name blocks the next admission");
    const auto next = put("newer",3);
    check(!native.cache.retire_name(*gate,"gone") && gate->tag == "newer" &&
          native.cache.permit({&next,1}).access == rt::CheckpointAccess::Protected,
          "delayed retirement cleared a different acknowledged name");
}

void evicted_name(bool before_ack) {
    Temp tmp;
    Authority owner;
    auto b = owner.bind();
    sv::OpenAIResponsesStore responses(1,1U<<20);
    responses.bind_checkpoints(b);
    Fixture native{0};
    rt::CheckpointSessions sessions;
    const auto gate = sessions.get(session);
    const auto point = native.program.add({42},{},Role::Continuation);
    native.cache.finished_candidate(native.publish(point),gate,"gone");
    auto evict = [&] {
        auto other = record(foreign,"other");
        other.client_session_sha256.reset();
        responses.put(std::move(other));
    };
    b.response_stored = [&](auto digest,auto id) {
        if (before_ack) evict();
        native.cache.resolve_candidate(digest,std::string(id),true);
    };
    b.response_deleted = [&](auto digest,auto id) {
        if (auto target = sessions.find(digest)) native.cache.retire_name(*target,id);
    };
    auto service = std::make_shared<sv::SessionCheckpointService>(
        sv::SessionCheckpointStore(store_options(tmp.path),identity(),std::make_shared<FileReadQueue>()),
        std::move(b),sv::SessionCheckpointServiceOptions{.principal_scope=principal,.autosave=false},
        [](const auto&){return true;});
    sv::ServingCheckpoints attached(service,responses,[](auto){},[](auto){});
    ninfer::Engine engine({});
    auto p = attached.publication(true,session,"gone",[&](auto s,auto t){native.cache.resolve_candidate(s,std::string(t),false);});
    p->submitted(engine.submit({},{}));
    p->put(record(session,"gone"),4);
    if (!before_ack) {
        check(gate->tag=="gone","fixture failed to promote stored candidate");
        evict();
    }
    check(!responses.get_for_session("gone",session) && native.program.valid_checkpoint(point),
          "LRU failed to discard Responses row or released an ordinary cache reference");
    const auto demand = native.program.pressure(native.program.physical_usage().occupied.device_bytes).demand;
    auto cursor = native.cache.begin_reclaim(native.program,{}, {rt::ReclaimPurpose::FreshAdmission,3});
    check(native.cache.reclaim(native.program,native.program.assess(demand),{},cursor)==rt::ReclaimProgress::Changed &&
          native.program.assess(demand).ready() && !native.program.valid_checkpoint(point),
          "discarded Responses name blocks the next admission");
}

void late_proof_detach() {
    Temp tmp;
    Authority owner;
    owner.live.emplace(session,snapshot());
    auto b = owner.bind();
    std::atomic<unsigned> wakes{0}, progress_reads{0};
    b.notify_engine = [&]{++wakes;};
    b.engine_progress = [&]{++progress_reads; return owner.epoch.load();};
    auto service = std::make_shared<sv::SessionCheckpointService>(
        sv::SessionCheckpointStore(store_options(tmp.path),identity(),std::make_shared<FileReadQueue>()),
        std::move(b),sv::SessionCheckpointServiceOptions{.principal_scope=principal},[](const auto&){return true;});
    check(service->save(session).at("committed")==true,"seed exact native generation");
    auto proof = service->pin_recoverable(session,"resp-a").proof;
    check(bool(proof),"cannot pin generation for late verifier");
    auto generation = read(current(tmp.path));
    generation.pop_back();
    write(generations(tmp.path)/generation/"engine/state/0.bin",std::string(16,'x'));
    sv::OpenAIResponsesStore responses(1,1U<<20);
    bool corrupt = false, notified = false, called_engine = false;
    {
        sv::ServingCheckpoints attached(service,responses,[](auto){},[&](auto provider) {
            if (provider) return;
            const auto before = wakes.load();
            const auto revision = service->terminal_revision().value();
            std::array<std::byte,16> delivered;
            corrupt = !proof->reader()->read_file("engine/state/0.bin",0,delivered) &&
                      proof->reader()->failure_reason()==Reason::PayloadDigestMismatch &&
                      service->terminal_revision()==revision+1;
            notified = wakes!=before;
            const auto reads = progress_reads.load();
            rt::PressureCheckpointVictim victim{session,"resp-a"};
            service->save_before_eviction({&victim,1});
            called_engine = progress_reads!=reads || victim.reason!=Reason::Cancelled;
        });
        service->request_stop();
    }
    check(corrupt && !notified,"late native proof fact called Engine notifier during detach");
    check(!called_engine,"detached pressure handler queried Engine progress");
}

void native_subset() {
    Temp tmp;
    Authority owner;
    PressureObserver observer;
    auto b = observer.bind(owner);
    sv::OpenAIResponsesStore responses(2,1U<<20);
    responses.bind_checkpoints(b);
    b.publication = [&,original=std::move(b.publication)](auto s,auto t) {
        if (s=="fence") observer.verifier_fence.release();
        return original(s,t);
    };
    PressureEndpoint* resident = nullptr;
    b.export_session = [&,export_native=std::move(b.export_session)](auto s,auto id,auto& w,const auto& l,auto i) {
        if (!resident || id!=resident->session_gate->tag || !resident->native.program.valid_checkpoint(resident->point))
            return rt::DurableExportResult{.reason=Reason::SessionNotIndexed};
        return export_native(s,id,w,l,i);
    };
    sv::SessionCheckpointStore store(store_options(tmp.path),identity(),std::make_shared<FileReadQueue>());
    auto service = std::make_shared<sv::SessionCheckpointService>(store,std::move(b),
        sv::SessionCheckpointServiceOptions{.principal_scope=principal,.shutdown_report=tmp.path/"report"},
        [](const auto&){return true;});
    PressureEndpoint endpoint(service);
    resident = &endpoint;
    responses.put(record(session,"older",1));
    responses.put(record(session,"resp-a",2));
    check(service->save(session).at("committed")==true,"seed two-row native generation");
    observer.await_saved(*service);
    check(endpoint.pending(),"reclaim skipped proof validation");
    endpoint.verify(observer);
    endpoint.expect_release();
    auto other = record(foreign,"other");
    other.client_session_sha256.reset();
    responses.put(std::move(other));
    check(!responses.get_for_session("older",session) && responses.get_for_session("resp-a",session),
          "eviction did not leave only the disk endpoint");
    check(service->final_save() && Json::parse(read(tmp.path/"report")).at("skipped")==1,
          "Stop refused covered endpoint after native reclaim and historical eviction");
}

void exhausted_automatic_save_recovers_under_pressure() {
    Temp temp;
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    owner.live.emplace(session, snapshot());
    std::atomic<unsigned> attempts{0};
    owner.refuse_export = [&](auto) {
        ++owner.epoch; // matching progress, so automatic retries do not wait on a timer
        return ++attempts <= 1 + sv::kCheckpointRetryRearms ? Reason::TransactionBusy : Reason::None;
    };
    PressureObserver observer;
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store, observer.bind(owner), sv::SessionCheckpointServiceOptions{.principal_scope = principal}, [](const Json&) { return true; });
    service->response_stored(session, "resp-a", 65);
    rt::PressureCheckpointVictim fence{"fence", "autosave"};
    service->save_before_eviction(std::span(&fence, 1));
    check(observer.verifier_fence.try_acquire_for(std::chrono::seconds(2)) && attempts == 1 + sv::kCheckpointRetryRearms,
          "automatic save did not exhaust on a busy transaction");
    PressureEndpoint endpoint(service);
    check(endpoint.pending(), "busy exhaustion licensed loss before pressure consulted");
    endpoint.verify(observer);
    observer.await_saved(*service);
    endpoint.pressure.notified();
    check(endpoint.pending(), "promoted save bypassed verification");
    endpoint.verify(observer);
    endpoint.expect_release();
    check(store.pin_recoverable(session, "resp-a").proof && attempts == 2 + sv::kCheckpointRetryRearms,
          "busy promotion did not save the endpoint on its first pressure retry");
}

void absent_response_retries_pointer_sync() {
    Temp temp;
    Authority owner; // The native victim's Response is no longer resident.
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    hook.store(fail_published_sync);
    check(save(store, snapshot()).reason == Reason::IoUnavailable && std::filesystem::exists(current(temp.path)),
          "expected disk-only unconfirmed checkpoint");
    PressureObserver observer;
    auto bindings = owner.bind();
    bindings.notify_engine = [&] { observer.notify(); };
    sv::SessionCheckpointService service(store, std::move(bindings), {.principal_scope = principal}, [](const Json&) { return true; });
    hook.store(+[](Fault op, std::string_view path) {
        if (op != Fault::Sync || !path.ends_with(session)) return 0;
        hook.store(nullptr);
        return EIO; // Only the first pressure reconciliation fails.
    });
    observer.await_saved(service);
    check(!hook.load() && service.pin_recoverable(session, "resp-a").proof, "disk-only retry failed to recover native coverage");
}

void rejected_native_proof_reexports(bool retain_pin) {
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot());
    auto options = store_options(temp.path);
    const auto queue = std::make_shared<FileReadQueue>();
    const auto first = save(sv::SessionCheckpointStore(options, identity(), queue), snapshot());
    check(first.committed(), "seed pressure coverage");
    options.quota_bytes = ninfer::io::DurableDirectory::open_root(temp.path, false).tree_bytes();
    sv::SessionCheckpointStore store(options, identity(), queue);
    PressureObserver observer;
    auto bindings = owner.bind();
    bindings.notify_engine = [&] { observer.notify(); };
    std::promise<Json> retry;
    std::atomic_flag seen;
    sv::SessionCheckpointService service(store, std::move(bindings), {.principal_scope = principal},
        [&](const Json& receipt) {
            if (receipt.at("operation") == "save" && !seen.test_and_set()) retry.set_value(receipt);
            return true;
        });
    observer.await_saved(service);
    auto proof = service.pin_recoverable(session, "resp-a").proof;
    check(bool(proof), "expected initial pressure proof");
    std::array<std::byte, 16> delivered;
    write(generations(temp.path) / first.generation / "engine/state/0.bin", std::string(delivered.size(), 'x'));
    check(!proof->reader()->read_file("engine/state/0.bin", 0, delivered) &&
          proof->reader()->failure_reason() == Reason::PayloadDigestMismatch, "verifier accepted changed native bytes");
    auto first_retry = retry.get_future();
    // Exercise both verifier orders: evidence must survive its last reader, but a
    // reader still alive when invalidation wakes the retry must not force quota loss.
    if (!retain_pin) proof.reset();
    service.invalidate_saved(session, "resp-a");
    if (retain_pin) {
        check(first_retry.wait_for(std::chrono::seconds(2)) == std::future_status::ready &&
              first_retry.get().at("reason") == "transaction_busy",
              "rejected proof pin turned temporary quota pressure terminal");
        proof.reset();
        ++owner.epoch;
        service.engine_progress_changed();
    }
    observer.await_saved(service);
    check(read(current(temp.path)) != first.generation + "\n", "pressure retry reused the rejected generation");
    auto fresh = service.pin_recoverable(session, "resp-a").proof;
    check(bool(fresh), "retry did not produce a new proof");
    validate(*fresh->reader());
    check(fresh->attest() == rt::ProofStatus::Available && fresh->try_guard_current(), "newly exported proof could not authorize reclaim");
}

void restore_during_snapshot_to_export() {
    Temp temp;
    Authority owner;
    owner.live.emplace(session, snapshot(session, "latest"));
    sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
    check(save(store, disk_lineage()).committed(), "seed disk-only response before overlapping restore");
    auto bindings = owner.bind();
    std::promise<void> captured, resume;
    auto go = resume.get_future();
    bindings.snapshot = [&, original = std::move(bindings.snapshot)](auto key) {
        auto captured_ram = original(key);
        captured.set_value();
        go.wait();
        return captured_ram;
    };
    sv::SessionCheckpointService service(store, std::move(bindings), {.principal_scope = principal}, [](const Json&) { return true; });
    auto saving = std::async(std::launch::async, [&] { return service.save(session); });
    captured.get_future().wait();
    const auto overlap = service.restore(session, "disk-only", principal, true, true);
    resume.set_value();
    const auto saved = saving.get();
    check(saved.at("committed") == true && overlap.reason == Reason::TransactionBusy && !owner.native_commits &&
          service.restore(session, "disk-only", principal, true, true).reason == Reason::RequiredResponseMissing,
          "restore published disk-only state inside an older RAM snapshot's export interval");
}

void guarded_restore_and_delete() {
    Temp temp;
    const auto options = store_options(temp.path);
    sv::SessionCheckpointStore store(options, identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    std::vector<Json> receipts;
    sv::SessionCheckpointService service(store, owner.bind(),
        {.principal_scope = principal, .autosave = false}, [&](const Json& value) { receipts.push_back(value); return true; });
    check(save(store, disk_lineage()).committed(), "seed scoped stored lineage");
    check(service.restore(session, "latest", "principal:" + std::string(64, 'e'), true, true).reason ==
          Reason::RequiredResponseMissing && owner.live.empty(), "foreign principal restored native state");
    check(service.restore(foreign, "latest", principal, true, true).state != Import::Imported,
          "foreign session performed a global lookup");
    check(service.restore(session, "latest", principal, true, false).reason == Reason::CacheDisabled,
          "checkpoint overrode no-store/cache-participation policy");
    std::promise<void> prepared, resume;
    auto prepared_event = prepared.get_future();
    auto resume_event = resume.get_future();
    owner.after_native_prepare = [&] { prepared.set_value(); resume_event.wait(); };
    auto restoring = std::async(std::launch::async, [&] { return service.restore(session, "latest", principal, true, true); });
    prepared_event.wait();
    ++owner.revision; // explicit barrier: a competing HTTP publication wins before commit
    owner.live.emplace(session, snapshot(session, "new-live"));
    resume.set_value();
    const auto changed = restoring.get();
    check(changed.reason == Reason::StaleRevision && owner.native_commits == 0 && owner.native_aborts == 1 &&
          owner.live.at(session).latest_response_id == "new-live",
          "losing a revision race changed live or native authority");
    owner.after_native_prepare = {};
    const auto adopted = service.restore(session, "latest", principal, true, true);
    check(adopted.state == Import::Imported && owner.native_commits == 1 &&
          adopted.stats.restored_tokens == 64 && receipts.back().at("origin") == "authenticated",
          "verified native import did not publish a truthful receipt");

    // The DELETE authority only has the endpoint in RAM. It must preserve authenticated disk-only siblings.
    owner.live[session] = snapshot(session, "latest");
    auto proof = store.pin_recoverable(session, "latest").proof;
    validate(*proof->reader());
    check(proof->attest() == rt::ProofStatus::Available, "seed proof for guarded DELETE");
    auto exclusion = proof->try_guard_current();
    const auto denied = service.erase_response(session, "latest");
    check(!denied.erased && denied.reason == Reason::TransactionBusy &&
          owner.live[session].latest_response_id == "latest", "failed DELETE erased RAM before durable publication");
    exclusion = {};
    const auto deleted = service.erase_response(session, "latest");
    check(deleted.erased && owner.live[session].latest_response_id == "disk-only",
          "DELETE dropped the persisted survivor");
    const auto reloaded = store.load(session);
    check(reloaded.checkpoint && reloaded.checkpoint->responses.replay_only && !reloaded.checkpoint->engine &&
          !store.pin_recoverable(session, "disk-only").proof &&
          store.load(session, "latest").reason == Reason::RequiredResponseMissing,
          "DELETE survivor exposed a wrong native owner or resurrected the deleted public ID");
    owner.live.clear();
    check(service.restore(session, "disk-only", principal, true, true).state == Import::Imported &&
          owner.native_commits == 1 && receipts.back().at("replay_only") == true &&
          receipts.back().at("restored_tokens") == 0 && !receipts.back().contains("dir_sync"),
          "replay-only restore claimed native adoption or pointer sync");
}

void shutdown_retries() {
    for (const bool can_unlock : {false, true}) {
        Temp temp;
        Authority authority;
        authority.live.emplace(session, snapshot());
        authority.live.emplace(foreign, snapshot(foreign, "other"));
        unsigned capacity_attempts = 0;
        authority.refuse_export = [&](std::string_view key) {
            if (key == session) {
                ++capacity_attempts;
                if (!authority.capacity_unlocked) return Reason::Capacity;
            }
            if (!can_unlock && key == foreign) throw std::system_error(EIO, std::generic_category());
            return Reason::None;
        };
        sv::SessionCheckpointService service(
            sv::SessionCheckpointStore(store_options(temp.path), identity(), std::make_shared<FileReadQueue>()),
            authority.bind(), {.principal_scope = principal, .shutdown_report = temp.path / "stop.json"},
            [](const Json&) { return true; });
        check(service.final_save() == can_unlock && service.final_save() == can_unlock,
              "Stop reported success without final checkpoint coverage");
        const auto report = Json::parse(read(temp.path / "stop.json"));
        check(capacity_attempts == (can_unlock ? 2U : 1U) &&
              report.at("saved") == (can_unlock ? 2 : 0) && report.at("refused") == (can_unlock ? 0 : 2),
              "Stop retried without prior publication or failed to account for per-session exceptions");
    }
}
} // namespace

int main(int argc, char** argv) {
    return run([&] {
        if (argc == 4 && std::string_view(argv[1]) == "explore") {
            exhaustive_pressure(std::stoul(argv[2]), std::string_view(argv[3]) == "covered");
            return;
        }
        if (argc == 2) {
            const std::string_view name = argv[1];
            if (name == "pinned_quota") pinned_pressure_requires_exact_generation();
            else if (name == "reader_queue_retry") {
                reader_queue_retry(false);
                reader_queue_retry(true);
            }
            else if (name == "descriptor_pressure") {
                descriptor_pressure(false, false, false);
                descriptor_pressure(true, false, false);
            }
            else if (name == "descriptor_mixed") {
                for (bool attest : {false, true})
                    for (bool first : {false, true}) descriptor_pressure(attest, true, first);
            }
            else if (name == "pre_pointer_scratch") orphan_retry(false, true);
            else if (name == "reopened_scratch") reopened_scratch(false);
            else if (name == "reopened_partial_scratch") reopened_scratch(true);
            else if (name == "exact_tag_descriptor") exact_tag_descriptor();
            else if (name == "explicit_coverage") explicit_save_supersedes_pressure_refusal();
            else if (name == "explicit_handoff") explicit_handoff(false);
            else if (name == "full_pin_blocked") full_pin_blocked_table();
            else if (name == "disabled") disabled_pressure();
            else if (name == "model_saved") pressure_model(Reason::None);
            else if (name == "model_quota") pressure_model(Reason::Quota);
            else if (name == "model_capacity") pressure_model(Reason::Capacity);
            else if (name == "model_busy") pressure_model(Reason::TransactionBusy);
            else if (name == "model_io") pressure_model(Reason::IoUnavailable);
            else if (name == "model_withdrawn_io") withdrawn_receipt_model(Reason::IoUnavailable);
            else if (name == "model_withdrawn_capacity") withdrawn_receipt_model(Reason::Capacity);
            else if (name == "full_volume_own_return") full_volume_pressure(false);
            else if (name == "full_volume_mixed_progress") full_volume_pressure(true);
            else if (name == "model_retired_receipts") retired_receipts_model();
            else if (name == "same_tag_import") same_tag_import_regression();
            else if (name == "terminal_revision") terminal_revision_tracks_progress();
            else if (name == "capacity_feedback") capacity_feedback();
            else if (name == "settled_slot") settled_slot();
            else if (name == "slot_revision") slot_revision();
            else if (name == "proof_revision") proof_revision();
            else if (name == "gc_refusal") reclaimed_on_refusal();
            else if (name == "mixed_pinned_refusal")
                for (bool first : {false, true}) mixed_pinned_refusal(first, false);
            else if (name == "orphan_retry") {
                orphan_retry(true);
                orphan_with_independent_gc();
            }
            else if (name == "partial_unlink") partial_unlink();
            else if (name == "invalidate_full") full_pin_blocked_table(true);
            else if (name == "restore_confirmation") proof_revision(ConfirmBy::RestoreMissing);
            else if (name == "confirmation_surface") {
                for (auto op : {ConfirmBy::Status, ConfirmBy::RestoreMissing, ConfirmBy::Pin, ConfirmBy::LoadMissing,
                                ConfirmBy::ExactMissing,
                                ConfirmBy::Inventory, ConfirmBy::RefusedSave, ConfirmBy::StaleErase,
                                ConfirmBy::MissingResponseDelete}) proof_revision(op);
            }
            else if (name == "unwitnessed_proof_only") unwitnessed_proof_only();
            else if (name == "multi_prefix") multi_producer_exploration(false);
            else if (name == "mutation_orders") {
                for (auto op : {CleanupBy::SmallerSave, CleanupBy::StandaloneGc, CleanupBy::SurvivorSave})
                    reclaimed_on_refusal(op);
                for (bool late : {false, true}) {
                    explicit_handoff(late); // explicit writer supersedes queued / running save
                    full_pin_blocked_table(true, late);  // erase before / after saturation
                    mixed_pinned_refusal(false, late);
                    mixed_pinned_refusal(true, late);
                    orphan_retry(late); // unequal output sizes, older/larger and younger/larger
                    orphan_retry(late, true);
                    descriptor_pressure(late, true, false);
                    descriptor_pressure(late, true, true);
                    proof_revision(late ? ConfirmBy::RestoreMissing : ConfirmBy::Status);
                }
                partial_unlink();
                orphan_with_independent_gc();
            }
            else if (name == "multi_stress") multi_producer_exploration(true);
            else if (name == "http_only_advance") http_only_advance_regression();
            else if (name == "delivery_recovery") {
                for (auto reason : {Reason::IoUnavailable, Reason::Capacity})
                    for (auto fault : {DeliveryFault::Construction, DeliveryFault::Sink, DeliveryFault::Unacknowledged})
                        receipt_failure_model(fault, reason, true);
            }
            else if (name == "model_delayed_turn") delayed_turn_model();
            else if (name == "model_receipt_failure") {
                for (auto fault : {DeliveryFault::Construction, DeliveryFault::Sink, DeliveryFault::Unacknowledged})
                    receipt_failure_model(fault);
            }
            else if (name == "model_mixed_closure") {
                for (bool first : {false, true})
                    for (bool stale : {false, true}) mixed_closure_trace(first, stale);
            } else if (name == "abandoned") receipted_pressure_and_stop(false);
            else if (name == "stop") receipted_pressure_and_stop(true);
            else if (name == "shutdown_report_durability") shutdown_report_durability();
            else if (name == "ingress_stop") receipted_pressure_and_stop(true,true);
            else if (name == "delete_last_name" || name == "delete_replay_name") delete_named(name == "delete_replay_name");
            else if (name == "eviction_before_ack" || name == "eviction_after_ack") evicted_name(name=="eviction_before_ack");
            else if (name == "late_proof_detach") late_proof_detach();
            else if (name == "native_subset") native_subset();
            else if (name == "busy_promotion") exhausted_automatic_save_recovers_under_pressure();
            else throw std::invalid_argument("unknown pressure case");
            return;
        }
        rotated_origin_preserves_authority();
        pinned_survivor_quota();
        shutdown_reconciles_eviction();
        unconfirmed_pointer_is_not_coverage();
        absent_response_retries_pointer_sync();
        rejected_native_proof_reexports(true);
        rejected_native_proof_reexports(false);
        restore_during_snapshot_to_export();
        guarded_restore_and_delete();
        shutdown_retries();
    });
}
