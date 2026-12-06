#include "serve/generation_service.h"
#include "serve/openai_responses_store.h"
#include "serve/session_checkpoint_service.h"

// Host-side device boundary. All prompt translation/acquisition, publication,
// event buffering and HTTP writes stay in the production serving code.
namespace durable_test {
std::vector<ninfer::OwnedMedia> consumed;
std::uint64_t completions = 0;
void stop_ingress(std::shared_ptr<ninfer::serve::SessionCheckpointService> service) {
    ninfer::serve::OpenAIResponsesStore responses(1, 4096);
    ninfer::serve::GenerationService ingress({});
    ingress.checkpoints_ = std::make_unique<ninfer::serve::ServingCheckpoints>(
        std::move(service), responses, [](auto){}, [](auto){});
    ingress.request_stop();
}
}

namespace ninfer {
class Engine::Impl { public: EngineOptions options; bool stopped = false; };
Engine::Engine(EngineOptions options) : impl_(std::make_shared<Impl>(Impl{std::move(options)})) {}
Engine::~Engine() = default;
bool Engine::is_available() const { return !impl_->stopped; }
void Engine::request_stop() noexcept { impl_->stopped = true; }
void Engine::reset_measurement_peaks() {
    if (!is_available()) throw std::logic_error("closed Engine before retire barrier");
}
const EngineOptions& Engine::options() const { return impl_->options; }
EngineSnapshot Engine::snapshot(SnapshotOptions) const { return {}; }
ModelSamplingDefaults Engine::sampling_defaults() const { return {}; }
const EngineDescription& Engine::description() const { static const EngineDescription d; return d; }
const StartupReport& Engine::startup_report() const { static const StartupReport r; return r; }
class PreparedPrompt::Impl {};
PreparedPrompt::PreparedPrompt() noexcept = default;
PreparedPrompt::~PreparedPrompt() = default;
PreparedPrompt::PreparedPrompt(PreparedPrompt&&) noexcept = default;
const PromptSummary& PreparedPrompt::summary() const noexcept { static const PromptSummary s{.prompt_tokens=4}; return s; }
const PromptPreparationStats& PreparedPrompt::preparation_stats() const noexcept { static const PromptPreparationStats s; return s; }
PreparedPrompt Engine::prepare(PromptInput input, const PreparationControl&) const {
    durable_test::consumed.clear();
    for (auto& turn : input.messages) for (auto& part : turn.parts)
        if (part.kind == MessagePartKind::Media) durable_test::consumed.push_back(std::move(part.media));
    return {};
}
std::uint32_t Engine::count_tokens(PromptInput, const PreparationControl&) const { return 4; }
class GenerationHandle::Impl { public: std::uint64_t order; };
GenerationHandle::GenerationHandle() noexcept = default;
GenerationHandle::~GenerationHandle() = default;
GenerationHandle::GenerationHandle(GenerationHandle&&) noexcept = default;
GenerationHandle& GenerationHandle::operator=(GenerationHandle&&) noexcept = default;
GenerationHandle Engine::submit(PreparedPrompt, RequestOptions, OutputConsumerMode, GenerationObservationOptions,
                                std::chrono::steady_clock::time_point) {
    static std::atomic<std::uint64_t> next{1};
    GenerationHandle h;
    h.impl_ = std::make_unique<GenerationHandle::Impl>(GenerationHandle::Impl{++next});
    return h;
}
std::uint64_t GenerationHandle::request_id() const noexcept { return impl_ ? impl_->order + 1000 : 0; }
const ResolvedSamplingParameters& GenerationHandle::resolved_sampling() const noexcept {
    static const ResolvedSamplingParameters s; return s;
}
void GenerationHandle::wait_for_admission(const CancellationView&) {}
GenerationResult GenerationHandle::wait(OutputSink*, const CancellationView&) {
    ++durable_test::completions;
    GenerationResult r;
    r.finish_reason = FinishReason::StopToken;
    r.content = "answer";
    r.generated_token_ids = {1};
    return r;
}
void runtime::CheckpointEngineAccess::set_checkpoint_tag(PreparedPrompt&, std::string_view) {}
std::uint64_t runtime::CheckpointEngineAccess::publication_order(const GenerationHandle& h) { return h.impl_->order; }
void runtime::CheckpointEngineAccess::response_abandoned(Engine&, std::string_view, std::string_view) noexcept {}
}
