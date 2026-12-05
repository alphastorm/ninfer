#include "fixtures/durable/store_test.h"
#include "serve/session_checkpoint_service.h"

#include <future>
#include <map>

using namespace durable_test;
using State = rt::DurableExportState;
using Import = rt::DurableImportState;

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
            .engine_progress = [&] { return epoch.load(); },
            .notify_engine = [] {},
            .snapshot = [&](std::string_view session) -> std::optional<sv::OpenAIResponseStoreSnapshot> {
                const auto it = live.find(session);
                if (it == live.end()) return std::nullopt;
                return it->second;
            },
            .latest_tag = [&](std::string_view digest) -> std::optional<std::string> {
                const auto it = live.find(digest);
                return it == live.end() ? std::nullopt : std::optional(it->second.latest_response_id);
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

void guarded_restore_and_delete() {
    Temp temp;
    const auto options = store_options(temp.path);
    sv::SessionCheckpointStore store(options, identity(), std::make_shared<FileReadQueue>());
    Authority owner;
    std::vector<Json> receipts;
    sv::SessionCheckpointService service(store, owner.bind(),
        {.principal_scope = principal, .autosave = false}, [&](const Json& value) { receipts.push_back(value); });
    auto stored = snapshot(session, "latest");
    stored.records.front().publication_order = 2;
    stored.records.insert(stored.records.begin(), record(session, "disk-only"));
    check(save(store, stored).committed(), "seed scoped stored lineage");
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
    auto proof = store.pin_recoverable(session, "latest");
    validate(*proof->reader());
    check(proof->attest(), "seed proof for guarded DELETE");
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
          !store.pin_recoverable(session, "disk-only") &&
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
            [](const Json&) {});
        check(service.final_save() == can_unlock && service.final_save() == can_unlock,
              "Stop reported success without final checkpoint coverage");
        const auto report = Json::parse(read(temp.path / "stop.json"));
        check(capacity_attempts == (can_unlock ? 2U : 1U) &&
              report.at("saved") == (can_unlock ? 2 : 0) && report.at("refused") == (can_unlock ? 0 : 2),
              "Stop retried without prior publication or failed to account for per-session exceptions");
    }
}
} // namespace

int main() { return run([] { guarded_restore_and_delete(); shutdown_retries(); }); }
