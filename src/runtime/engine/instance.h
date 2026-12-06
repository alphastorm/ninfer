#pragma once

#include "models/registry.h"
#include "ninfer/observability/snapshot.h"
#include "runtime/engine/context_capacity.h"
#include "runtime/executor/executor.h"

#include <memory>
#include <utility>

namespace ninfer::runtime {

inline void describe_loaded_model(LoadSummary& report, models::Architecture architecture, std::string_view name) {
    report.architecture = models::architecture_name(architecture);
    report.model_name = name;
}

struct StartupMemorySummary {
    std::vector<ContextCapacityResolution> context_capacities;
    std::size_t device_budget_bytes = 0;
    std::optional<GraphMemorySummary> cuda_graph;
    std::int64_t startup_retained_bytes = 0;
    std::vector<RankMemoryBudget> rank_budgets;
};

template <class Types>
struct InferenceInstance : StartupMemorySummary {
    using ModelContract = Types;
    const models::Architecture architecture;
    const std::shared_ptr<const typename Types::ModelDefinition> definition;
    typename Types::Frontend frontend;
    std::unique_ptr<Executor<typename Types::ExecutionTypes>> executor;
    std::unique_ptr<typename Types::Session> session;

    InferenceInstance(models::Architecture architecture, std::shared_ptr<const typename Types::ModelDefinition> definition,
                      typename Types::Frontend frontend,
                      std::unique_ptr<Executor<typename Types::ExecutionTypes>> executor,
                      typename Types::PreparedSession prepared_session, StartupMemorySummary memory)
        : StartupMemorySummary(std::move(memory)), architecture(architecture), definition(std::move(definition)),
          frontend(std::move(frontend)), executor(std::move(executor)),
          session(std::make_unique<typename Types::Session>(std::move(prepared_session),
                                                            *this->executor)) {}

    ~InferenceInstance() {
        try {
            executor->bind_to_current_thread();
            executor->drain();
        } catch (...) {}
        session.reset();
        executor.reset();
    }

    InferenceInstance(const InferenceInstance&)            = delete;
    InferenceInstance& operator=(const InferenceInstance&) = delete;
};

} // namespace ninfer::runtime
