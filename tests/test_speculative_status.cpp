#include "serve/request_log.h"

#include <nlohmann/json.hpp>

#include <iostream>
#include <stdexcept>

namespace {
using namespace ninfer;
using State = SpeculativeCostTableState;
using Policy = SpeculativeCostTablePolicy;
using Json = nlohmann::json;

void check(const StartupReport& startup, std::string_view state, std::string_view policy,
           bool pinned, const Json& expected, const Json& loaded, const Json& reason) {
    const product::ServeOptions options;
    EngineOptions engine;
    engine.context_cache.host_capacity_bytes = 0;
    const auto status = Json::parse(serve::format_status_json(options, engine, "model", {}, startup, {}));
    const auto record = Json::parse(serve::format_server_start_json(
        "instance", 0, options, engine, {}, "model", {}, startup, {}, {}, {}));
    const auto& spec = status.at("speculative");
    if (status.at("status") != "ok" || record.at("event") != "server_start" ||
        record.at("resources").at("speculative") != spec ||
        spec.at("state") != state || spec.at("on_refusal") != policy ||
        spec.at("costs_pinned") != pinned || spec.at("expected_sha256") != expected ||
        spec.at("loaded_sha256") != loaded || spec.at("refusal_reason") != reason)
        throw std::runtime_error("startup cost table outcome was not reported consistently: " + spec.dump());
}
} // namespace

int main() {
    try {
        StartupReport startup;
        check(startup, "unpinned", "error", false, nullptr, nullptr, nullptr);
        auto& spec = startup.speculative.emplace();
        spec.costs_pinned = true;
        spec.state = State::Captured;
        check(startup, "captured", "error", true, nullptr, nullptr, nullptr);
        const std::string digest(64, 'a');
        spec.state = State::Loaded;
        spec.expected_sha256 = spec.loaded_sha256 = digest;
        check(startup, "loaded", "error", true, digest, digest, nullptr);
        spec.on_refusal = Policy::Adaptive;
        check(startup, "loaded", "adaptive", true, digest, digest, nullptr);
        spec.costs_pinned = false;
        spec.loaded_sha256.clear();
        spec.state = State::Degraded;
        spec.refusal_reason = SpeculativeCostTableRefusal::UnattestedTransport;
        check(startup, "degraded", "adaptive", false, digest, nullptr, "unattested_transport");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
