#include "fixtures/durable/store_test.h"
#include "models/registry.h"
#include "runtime/engine/checkpoint_identity.h"
#include "runtime/engine/instance.h"
#include "serve/generation_service.h"

using namespace ninfer;
models::qwen::LoadedFrontendIdentity qwen4_fixture_loaded_identity(bool);

namespace {
// resolve_architecture is the artifact startup dispatcher; the report uses its registry display name.
const auto architecture = models::resolve_architecture("Qwen4MoeForConditionalGeneration", "qwen4_moe");
}

namespace ninfer {
class Engine::Impl { public: EngineOptions options; };
Engine::Engine(EngineOptions o) : impl_(std::make_shared<Impl>(Impl{std::move(o)})) {}
Engine::~Engine() = default;
const EngineOptions& Engine::options() const { return impl_->options; }
const StartupReport& Engine::startup_report() const {
    static const StartupReport report = [] {
        StartupReport r;
        runtime::describe_loaded_model(r.load, architecture, "q4-ninfer");
        return r;
    }();
    return report;
}
const EngineDescription& Engine::description() const {
    static const EngineDescription report{.context_pools = {
        {.domain = ContextMemoryDomain::Host, .capacity_bytes = 4096},
        {.domain = ContextMemoryDomain::Device, .capacity_bytes = 8192}}};
    return report;
}
models::Architecture runtime::CheckpointEngineAccess::loaded_architecture(const Engine&) {
    return architecture;
}
runtime::DurableFrontendIdentity runtime::CheckpointEngineAccess::frontend_identity(const Engine& engine) {
    return checkpoint_frontend_identity(qwen4_fixture_loaded_identity(engine.options().enable_vision));
}
runtime::DurableEngineIdentity runtime::CheckpointEngineAccess::engine_identity(const Engine& engine) {
    return checkpoint_engine_identity(engine.options(), engine.description());
}
runtime::DurableNativeLayout runtime::CheckpointEngineAccess::checkpoint_layout(const Engine&) {
    return durable_test::native_layout();
}
} // namespace ninfer

int main() {
    return durable_test::run([] {
        for (bool vision : {false, true}) {
            product::ServeOptions options;
            options.api_key = durable_test::bearer;
            options.artifact_sha256 = serve::checkpoint_sha256(durable_test::bytes("loaded artifact"));
            options.binary_sha256 = serve::checkpoint_sha256(durable_test::bytes("loaded executable"));
            options.deployment_profile = "local";
            options.launch.engine.prefill_chunk = 128;
            options.launch.engine.enable_vision = vision;
            serve::GenerationService service(options);
            const auto& report = service.startup_report().load;
            const auto identity = service.checkpoint_identity(report.model_name);
            const auto& fp = identity.runtime();
            durable_test::check(fp.model.architecture == "qwen4" && fp.model.model_id == report.model_name &&
                fp.model.weights_id == options.artifact_sha256 && fp.engine.context_capacity_bytes == 8192 &&
                (vision ? serve::checkpoint_digest(fp.frontend.vision_preprocessing)
                        : fp.frontend.vision_preprocessing == "disabled"),
                "loaded Qwen4 identity lost a runtime binding");
        }
    });
}
