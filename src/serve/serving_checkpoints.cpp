#include "serve/serving_checkpoints.h"
#include "serve/session_checkpoint_service.h"
#include "serve/generation_service.h"
#include "ninfer/build_info.h"
#include "models/registry.h"

#include <cstdio>

namespace ninfer::serve {
using Access = runtime::CheckpointEngineAccess;

int serving_exit_status(bool listening_ok, SessionCheckpointService* service, const std::function<void()>& drain_engine) {
    if (service) {
        drain_engine();
        if (!service->final_save()) return 1;
    }
    return listening_ok ? 0 : 1;
}

void GenerationService::request_stop() noexcept {
    if (auto* service = checkpoints()) {
        service->request_stop();
        draining_.store(true);
    } else engine_->request_stop();
}

bool emit_checkpoint_receipt(const nlohmann::json& receipt) {
    auto line = receipt.dump();
    line.push_back('\n');
    ::flockfile(stderr);
    const bool ok = std::fwrite(line.data(), 1, line.size(), stderr) == line.size() &&
                    std::fflush(stderr) == 0 && !std::ferror(stderr);
    ::funlockfile(stderr);
    return ok;
}

ResponsePublication::ResponsePublication(OpenAIResponsesStore& store, SessionCheckpointService& service,
    Abandon abandon, std::string session, std::string tag)
    : store_(store), service_(service), abandon_(std::move(abandon)), session_(std::move(session)), tag_(std::move(tag)) {
    store_.begin_publication(session_, tag_);
}
ResponsePublication::~ResponsePublication() {
    if (pending_) {
        abandon_(session_, tag_);
        store_.end_publication(session_, tag_);
    }
}
void ResponsePublication::submitted(const GenerationHandle& generation) {
    order_ = Access::publication_order(generation);
}
void ResponsePublication::put(StoredOpenAIResponse response, std::uint32_t frontier,
                              const std::function<void()>& check_connection) {
    if (!order_) throw std::runtime_error("stored response has no Engine publication order");
    response.publication_order = order_;
    if (check_connection) {
        store_.put(std::move(response), [&] {
            check_connection();
            auto guard = service_.guard_response_insert();
            if (!guard) throw ClientDisconnected();
            return guard;
        });
    } else store_.put(std::move(response));
    service_.response_stored(session_, tag_, frontier);
    store_.end_publication(session_, tag_);
    pending_ = false;
}
ServingCheckpoints::ServingCheckpoints(std::shared_ptr<SessionCheckpointService> service,
    OpenAIResponsesStore& responses, Set handler, Set oracle)
    : service_(std::move(service)), responses_(responses), handler_(std::move(handler)), oracle_(std::move(oracle)) {
    service_->observe_responses(responses_);
    try {
        handler_(service_);
        try { oracle_(service_); }
        catch (...) { service_->detach(); handler_(nullptr); throw; }
    } catch (...) { service_->detach(); responses_.observe_publications({}); throw; }
}
ServingCheckpoints::~ServingCheckpoints() {
    service_->detach();
    oracle_(nullptr);
    handler_(nullptr);
    responses_.observe_publications({});
    responses_.on_miss({});
}
std::unique_ptr<ResponsePublication> ServingCheckpoints::publication(bool store,
    const std::optional<std::string>& session, const std::string& tag, ResponsePublication::Abandon abandon) {
    if (!store || !session) return {};
    return std::make_unique<ResponsePublication>(responses_, *service_, std::move(abandon), *session, tag);
}

CheckpointIdentity GenerationService::checkpoint_identity(const std::string& model) const {
    auto& engine = *engine_;
    if (!std::ranges::any_of(engine.description().context_pools, [](const auto& pool) {
        return pool.domain == ContextMemoryDomain::Host && pool.rank == 0 && pool.capacity_bytes > 0;
    })) throw std::invalid_argument("checkpoints require a nonzero Host context pool");
    const auto build = build_info();
    runtime::RuntimeFingerprintV2 fp;
    fp.build = {std::string(build.upstream_base_sha), std::string(build.patch_stack_sha), build.source_dirty,
        std::string(build.build_profile), std::string(build.build_type), options_.binary_sha256, "linux",
        std::string(build.cxx_compiler), std::string(build.cuda_compiler), std::string(build.cuda_toolkit),
        std::string(build.cuda_architecture)};
    if (Access::loaded_architecture(engine) != models::Architecture::Qwen4)
        throw std::invalid_argument("unsupported checkpoint model architecture");
    fp.model = {options_.artifact_sha256, "qwen4", model, options_.artifact_sha256};
    fp.frontend = Access::frontend_identity(engine);
    fp.native_layout = Access::checkpoint_layout(engine);
    fp.engine = Access::engine_identity(engine);
    fp.deployment.profile = options_.deployment_profile;
    return CheckpointIdentity(std::move(fp));
}

std::shared_ptr<SessionCheckpointService> GenerationService::build_checkpoint_service(
    OpenAIResponsesStore& responses, const std::string& model, const std::string& instance) {
    auto& engine = *engine_;
    SessionCheckpointStore store({.root = options_.checkpoint_directory, .quota_bytes = options_.checkpoint_quota,
        .short_session_tokens = options_.checkpoint_min_tokens,
        .limits = {.staging_bytes = options_.checkpoint_staging_capacity,
                   .write_buffer_bytes = options_.checkpoint_write_buffer_capacity},
        .max_response_records = options_.response_store_max_records,
        .origin_key = derive_checkpoint_origin_key(options_.api_key),
        .require_origin_auth = options_.checkpoint_require_origin_auth}, checkpoint_identity(model));
    SessionCheckpointBindings bindings;
    bindings.session_epoch = [&engine](auto s) { return Access::session_epoch(engine, s); };
    bindings.export_session = [&engine](auto s, auto t, auto& w, const auto& l, auto i) {
        return Access::export_session(engine, s, t, w, l, i);
    };
    bindings.publish_export = [&engine](auto s, auto t, auto e, const auto& p) {
        return Access::publish_export(engine, s, t, std::move(e), p);
    };
    bindings.prepare_import = [&engine](const auto& t, const auto& r, const auto& f, const auto& s, const auto& l) {
        return Access::prepare_import(engine, t, r, f, s, l);
    };
    bindings.response_stored = [&engine](auto s, auto t) { Access::response_stored(engine, s, t); };
    bindings.response_deleted = [&engine](auto s, auto t) { Access::response_deleted(engine, s, t); };
    bindings.engine_progress = [&engine] { return Access::checkpoint_progress(engine); };
    bindings.notify_engine = [&engine] { Access::notify_checkpoint_progress(engine); };
    responses.bind_checkpoints(bindings);
    SessionCheckpointServiceOptions config{.principal_scope = principal_reuse_scope_.value(),
        .shutdown_report = options_.shutdown_report,
        .shutdown_launch_id = options_.stop_event.empty() ? instance : options_.stop_event.substr(options_.stop_event.size()-32),
        .min_tokens = options_.checkpoint_min_tokens, .autosave = options_.checkpoint_autosave,
        .pressure_save = options_.checkpoint_pressure_save};
    return std::make_shared<SessionCheckpointService>(std::move(store), std::move(bindings),
                                                       std::move(config), emit_checkpoint_receipt);
}

void GenerationService::attach_checkpoints(OpenAIResponsesStore& responses, const std::string& model,
                                          const std::string& instance) {
    auto& engine = *engine_;
    ServingCheckpoints::attach(checkpoints_, options_.checkpoint_directory, responses,
        [&] { return build_checkpoint_service(responses, model, instance); },
        [&engine](auto s) { Access::set_pressure_checkpoint_handler(engine, std::move(s)); },
        [&engine](auto s) { Access::set_reclaimable_session_oracle(engine, std::move(s)); });
    if (!checkpoints_) return;
    responses.on_miss([this](auto session, auto id) {
        (void)checkpoints_->service().restore(session, id, principal_reuse_scope_,
                                              engine_->options().context_cache.enabled, true);
    });
}

std::unique_ptr<ResponsePublication> GenerationService::publication(bool store,
    const std::optional<std::string>& session, const std::string& tag) {
    return checkpoints_ ? checkpoints_->publication(store, session, tag,
        [this](auto s, auto t) { Access::response_abandoned(*engine_, s, t); }) : nullptr;
}

} // namespace ninfer::serve
