#pragma once

// Product-side adapter from one protocol-neutral generation request to the public Engine. Wire
// adapters normalize before this layer and render IDs, usage, and response events after it.

#include "ninfer/engine.h"
#include "product/config/options.h"
#include "serve/request.h"
#include "serve/serving_checkpoints.h"

#include <chrono>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ninfer::serve {

class CheckpointIdentity;
struct RequestLifetime;
struct RequestCapacity;

struct GenerationOutcome {
    std::string text;
    std::string reasoning;
    std::vector<ninfer::TokenId> generated_token_ids;
    std::vector<ninfer::GeneratedToolCall> tool_calls;
    ninfer::ToolCallParseDiagnostics tool_call_parse;
    int prompt_tokens                  = 0;
    int completion_tokens              = 0;
    int reasoning_tokens               = 0;
    ninfer::FinishReason finish_reason = ninfer::FinishReason::OutputLimit;
    std::optional<std::string> matched_stop_string;
    RequestStats stats;
    double service_prepare_seconds = 0.0;
};

// A transport may report an interrupted stream through a callback or is_cancelled().
// Generation still settles through Engine cancellation and returns its actual work statistics.
class ClientDisconnected final : public std::exception {
public:
    [[nodiscard]] const char* what() const noexcept override { return "client disconnected"; }
};

struct StreamSink {
    std::function<void(const ninfer::GenerationStart& start)> on_start;
    std::function<void(const ninfer::PromptProgress& progress)> on_progress;
    std::function<void(const ninfer::GenerationTimingObservation& timing)> on_timing;
    std::function<void(const std::string& delta_text)> on_content;
    std::function<void(const std::string& delta_text)> on_reasoning;
    std::function<void(const ninfer::ToolCallStart&)> on_tool_start;
    std::function<void(const ninfer::ToolArgumentsDelta&)> on_tool_arguments;
    std::function<void(const ninfer::ToolCallEnd&)> on_tool_end;
    std::function<bool()> is_cancelled;
};

enum class GenerationConsumerMode : std::uint8_t {
    Aggregate,
    Streaming,
};

// Translate Engine request failures into the shared protocol-neutral HTTP error contract.
ApiError
request_error_to_api_error(const ninfer::RequestError& exception,
                           std::string_view constraint_param = "structured_outputs.grammar",
                           std::span<const std::string> tool_schema_params = {});

// Preparation ends by synchronously submitting the owning prompt to the Engine FIFO. The returned
// request keeps its ingress/response lifetime reservation until the HTTP response is released and
// is consumed exactly once by run().
struct PreparedRequest {
    std::string constraint_param;
    std::vector<std::string> tool_schema_params;
    ninfer::GenerationHandle generation;
    ninfer::ResolvedSamplingParameters sampling;
    // Service input acquisition/bookkeeping; Engine timings own prompt and constraint preparation.
    double service_prepare_seconds = 0.0;
    double acquisition_seconds     = 0.0;
    PromptPreparationStats preparation;
    int prompt_tokens    = 0;
    bool enable_thinking = true;
    std::optional<std::uint32_t> thinking_budget;
    std::optional<ninfer::ReasoningEffort> reasoning_effort;
    std::optional<bool> preserve_thinking;
    std::shared_ptr<RequestLifetime> lifetime;
    std::unique_ptr<ResponsePublication> publication;
};

class GenerationService {
public:
    explicit GenerationService(product::ServeOptions options,
                               StartupObserver startup_observer = {});

    [[nodiscard]] const product::ServeOptions& options() const noexcept { return options_; }

    // Engine owns the once-normalized startup configuration. Serving diagnostics must use this
    // value instead of reinterpreting optional defaults from product::ServeOptions.
    [[nodiscard]] const ninfer::EngineOptions& engine_options() const { return engine_->options(); }

    [[nodiscard]] const EngineDescription& description() const { return engine_->description(); }

    [[nodiscard]] const StartupReport& startup_report() const { return engine_->startup_report(); }

    [[nodiscard]] EngineSnapshot snapshot(SnapshotOptions options = {}) const {
        return engine_->snapshot(options);
    }

    [[nodiscard]] bool is_available() const { return engine_->is_available(); }

    [[nodiscard]] ninfer::ModelSamplingDefaults sampling_defaults() const {
        return engine_->sampling_defaults();
    }

    [[nodiscard]] PreparedRequest prepare(const GenerationRequest& req,
                                          GenerationConsumerMode consumer_mode,
                                          ninfer::GenerationObservationOptions observation = {},
                                          std::function<bool()> is_cancelled               = {},
                                          ContextCacheHints context_cache = {},
                                          std::unique_ptr<ResponsePublication> publication = {},
                                          std::span<ChatTurn> retained_input = {}) const;
    [[nodiscard]] int count_prompt_tokens(const GenerationRequest& req,
                                          std::function<bool()> is_cancelled = {}) const;

    // Establishes admission before an HTTP adapter commits its streaming response.
    void wait_for_admission(PreparedRequest& prepared,
                            std::function<bool()> is_cancelled = {}) const;

    // Consumes prepared.generation. A PreparedRequest is single-use.
    GenerationOutcome run(PreparedRequest& prepared, const StreamSink* sink,
                          std::function<bool()> is_cancelled = {});

    void warmup();

    void attach_checkpoints(OpenAIResponsesStore&, const std::string& model, const std::string& instance);
    SessionCheckpointService* checkpoints() const { return checkpoints_ ? &checkpoints_->service() : nullptr; }
    std::unique_ptr<ResponsePublication> publication(bool, const std::optional<std::string>&, const std::string&);
    void request_stop() noexcept;
    bool draining() const noexcept { return draining_.load(); }
    int finish_serving(bool listening_ok) {
        // HTTP producers are joined. Retire their remaining device work at the
        // same synchronous Engine boundary used after warmup; keep its control
        // mailbox alive until all final exports and acknowledgements finish.
        return serving_exit_status(listening_ok, checkpoints(), [&]{ engine_->reset_measurement_peaks(); });
    }

private:
    CheckpointIdentity checkpoint_identity(const std::string& model) const;
    std::shared_ptr<SessionCheckpointService> build_checkpoint_service(OpenAIResponsesStore&,
        const std::string& model, const std::string& instance);
    [[nodiscard]] std::function<bool()>
    preparation_cancellation(std::function<bool()> external) const;

    enum class CacheParticipation : std::uint8_t {
        Disabled,
        ReadWrite,
    };

    enum class DeadlinePolicy : std::uint8_t {
        ClientPendingTimeout,
        UnboundedStartup,
    };

    [[nodiscard]] PreparedRequest
    prepare_impl(const GenerationRequest& req, GenerationConsumerMode consumer_mode,
                 ninfer::GenerationObservationOptions observation,
                 std::function<bool()> is_cancelled, ContextCacheHints context_cache,
                 CacheParticipation cache_participation, DeadlinePolicy deadline_policy,
                 std::unique_ptr<ResponsePublication> publication = {},
                 std::span<ChatTurn> retained_input = {}) const;
    [[nodiscard]] std::shared_ptr<RequestLifetime>
    acquire_request_lifetime(DeadlinePolicy deadline_policy) const;

    product::ServeOptions options_;
    std::optional<std::string> principal_reuse_scope_;
    std::unique_ptr<ninfer::Engine> engine_;
    std::shared_ptr<RequestCapacity> request_capacity_;
    std::unique_ptr<ServingCheckpoints> checkpoints_;
    std::atomic<bool> draining_{false};
};

} // namespace ninfer::serve
