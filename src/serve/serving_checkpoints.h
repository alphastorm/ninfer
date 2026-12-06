#pragma once

#include <nlohmann/json.hpp>
#include <cstdint>
#include <functional>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <stdexcept>
#include <string_view>

namespace ninfer { class GenerationHandle; }

namespace ninfer::serve {

class OpenAIResponsesStore;
class SessionCheckpointService;
struct StoredOpenAIResponse;

// A submitted tag must settle exactly once, even if an SSE provider is
// discarded without being invoked. Store/abandon execute outside the DAG lock.
class ResponsePublication {
public:
    using Abandon = std::function<void(std::string_view, std::string_view)>;
    ResponsePublication(OpenAIResponsesStore&, SessionCheckpointService&, Abandon,
                        std::string session, std::string tag);
    ~ResponsePublication();
    ResponsePublication(const ResponsePublication&) = delete;
    ResponsePublication& operator=(const ResponsePublication&) = delete;
    void submitted(const GenerationHandle& generation);
    void put(StoredOpenAIResponse, std::uint32_t frontier, const std::function<void()>& check_connection = {});
    const std::string& tag() const { return tag_; }
private:
    OpenAIResponsesStore& store_;
    SessionCheckpointService& service_;
    Abandon abandon_;
    std::string session_, tag_;
    bool pending_ = true;
    std::uint64_t order_ = 0;
};

class ServingCheckpoints {
public:
    using Set = std::function<void(std::shared_ptr<SessionCheckpointService>)>;
    static void attach(std::unique_ptr<ServingCheckpoints>& attached, const std::filesystem::path& directory,
                       OpenAIResponsesStore& responses, auto&& build_service, Set handler, Set oracle) {
        if (directory.empty()) return;
        if (attached) throw std::logic_error("checkpoint service already attached");
        attached = std::make_unique<ServingCheckpoints>(build_service(), responses, std::move(handler), std::move(oracle));
    }
    ServingCheckpoints(std::shared_ptr<SessionCheckpointService>, OpenAIResponsesStore&, Set handler, Set oracle);
    ~ServingCheckpoints();
    ServingCheckpoints(const ServingCheckpoints&) = delete;
    ServingCheckpoints& operator=(const ServingCheckpoints&) = delete;
    SessionCheckpointService& service() const { return *service_; }
    std::unique_ptr<ResponsePublication> publication(bool store, const std::optional<std::string>& session,
                                                      const std::string& tag, ResponsePublication::Abandon);
private:
    std::shared_ptr<SessionCheckpointService> service_;
    OpenAIResponsesStore& responses_;
    Set handler_, oracle_;
};

// The service constructs closed-schema, redacted receipts. A short or failed
// write must never acknowledge pressure loss.
bool emit_checkpoint_receipt(const nlohmann::json&);

int serving_exit_status(bool listening_ok, SessionCheckpointService*, const std::function<void()>& drain_engine);

} // namespace ninfer::serve
