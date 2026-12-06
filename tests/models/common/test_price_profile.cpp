#include "runtime/engine/rank_price_profile.h"
#include "runtime/executor/rank_price_wire.h"
#include "distributed/communication.h"
#include "distributed/communication/price_profile.h"
#include "models/common/speculative/price_resources.h"
#include "distributed/communication/native/rdma.h"
#include "models/common/moe/offload/plan.h"
#include "models/common/speculative/cost_model.h"
#include "models/common/speculative/calibration.h"
#include "models/glm5next/program/planning.h"
#include "models/inkling2/program/planning.h"
#include "models/qwen3_5/program/planning/startup.h"
#include "models/qwen3_5/startup.h"
#include "models/qwen4/program/planning.h"
#include "models/qwen4/parallel/plan.h"
#include "models/qwen4/startup.h"

#include <iostream>

namespace {
using namespace ninfer;
using namespace ninfer::models;
namespace pp = price_profile;

// A rank program consumes an abstract schedule. Exercise that pointer boundary without
// creating CUDA resources; the concrete offload plan's fields are swept independently.
struct ScheduleFixture final : moe::Plan {
    moe::ScheduleDescription schedule;
    std::string price_fingerprint() const override { return pp::digest(schedule); }
    const moe::ScheduleDescription& description() const noexcept override { return schedule; }
    std::shared_ptr<const Plan> resolve(std::size_t, std::int32_t,
        std::span<const moe::TokenGeometry>, std::uint32_t) const override { std::terminate(); }
    std::size_t workspace_bytes(ExpertBankId, std::int32_t, std::int32_t, bool) const override {
        std::terminate();
    }
    moe::GraphPlan graph_plan(ExpertBankId, moe::TokenGeometry) const override { std::terminate(); }
    std::unique_ptr<moe::Schedule> create(std::span<const moe::Parameters* const>,
        std::span<const ExpertBankSource>, const DeviceContext&, moe::ResourcePurpose) const override {
        std::terminate();
    }
};

struct Census { unsigned keyed = 0, excluded = 0; };
struct Sweep {
    Census& count;
    std::function<std::string()> key;
    bool ignored = false;

    template<class F> void change(F mutate) const {
        const auto before = key();
        mutate();
        if ((before == key()) != ignored)
            throw std::runtime_error("resolved field mutation disagrees with price-key policy");
        ++(ignored ? count.excluded : count.keyed);
    }
    template<class T> void visit(T& v) const {
        if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>) {
            change([&] { v = v == T{} ? static_cast<T>(1) : T{}; });
        } else if constexpr (std::same_as<T, std::string> || std::same_as<T, std::filesystem::path> ||
                             std::same_as<T, std::string_view>) {
            change([&] { v = "different"; });
        } else if constexpr (pp::is_callback<T>) {
            change([&] { v = [](const auto&) {}; });
        } else if constexpr (std::is_pointer_v<T>) {
            using E = std::remove_const_t<std::remove_pointer_t<T>>;
            if constexpr (std::same_as<E, BatchExecutionPlan> || std::same_as<E, speculative::DecodeGraphRoutes>) {
                BatchExecutionPlan batch({1, 1, {1}});
                speculative::DecodeGraphRoutes routes(batch, SpeculativeBackend::Mtp, 1);
                auto& target = [&]() -> E& {
                    if constexpr (std::same_as<E, BatchExecutionPlan>) return batch;
                    else return routes;
                }();
                change([&] { v = &target; });
                visit(target);
                v = nullptr;
            } else {
                static E target{};
                change([&] { v = &target; });
            }
        } else if constexpr (pp::is_optional<T>) {
            v.reset();
            change([&] { v.emplace(); });
            visit(*v);
            v.reset();
        } else if constexpr (pp::is_shared<T>) {
            using E = std::remove_const_t<typename T::element_type>;
            auto object = [&] {
                if constexpr (std::same_as<E, moe::Plan>) return std::make_shared<ScheduleFixture>();
                else if constexpr (std::same_as<E, BatchExecutionPlan>)
                    return std::make_shared<E>(BatchExecutionSpec{1, 1, {1}});
                else if constexpr (std::same_as<E, speculative::DecodeGraphRoutes>)
                    return std::make_shared<E>(BatchExecutionPlan({1, 1, {1}}), SpeculativeBackend::Mtp, 1);
                else return std::make_shared<E>();
            }();
            change([&] { v = object; });
            if constexpr (std::same_as<E, moe::Plan>) visit(object->schedule);
            else visit(*object);
            v.reset();
        } else if constexpr (pp::is_variant<T>) {
            [&]<std::size_t... I>(std::index_sequence<I...>) {
                ([&] {
                    if (v.index() != I) change([&] { v.template emplace<I>(); });
                    visit(std::get<I>(v));
                }(), ...);
            }(std::make_index_sequence<std::variant_size_v<T>>{});
        } else if constexpr (requires { typename T::mapped_type; }) {
            // Reinstall the entry to test immutable map keys as well as mapped values.
            typename T::key_type k{};
            typename T::mapped_type m{};
            v.clear();
            const auto install = [&] { v.clear(); v.emplace(k, m); };
            change(install);
            const Sweep entries{count, [&] { install(); return key(); }, ignored};
            entries.visit(k);
            entries.visit(m);
        } else if constexpr (requires { v.emplace_back(); }) {
            v.clear();
            change([&] { v.emplace_back(); });
            visit(v.front());
            v.clear();
        } else if constexpr (requires { typename T::element_type; T::extent; }) {
            std::remove_const_t<typename T::element_type> element{};
            change([&] { v = {&element, 1}; });
            visit(element);
            v = {};
        } else if constexpr (std::same_as<T, ops::ActivationCalibrationView>) {
            change([&] { v = T::broadcast(ops::ActivationScaleOperation::Divide, 1); });
            visit(v.operation);
            float scalar = 1;
            change([&] { v = T::per_matrix(v.operation, {&scalar, 1}); });
            visit(scalar);
            change([&] { v.device_values = {&scalar, sizeof(float), Device::cpu()}; });
            v = {};
        } else if constexpr (requires { price_projection(v); }) {
            // These owners expose references to their fields, not a detached key. The
            // fixture object is mutable even when its public projection is read-only.
            auto members = price_projection(v);
            std::apply([&](const auto&... f) {
                (visit(const_cast<std::remove_cvref_t<decltype(f)>&>(f)), ...);
            }, members);
        } else if constexpr (requires { std::tuple_size<T>::value; }) {
            std::apply([&](auto&... f) { (visit(f), ...); }, v);
        } else {
            static_assert(std::is_aggregate_v<T>);
            pp::fields(v, [&](auto&... f) {
                (Sweep{count, key, ignored || pp::excluded(v, f)}.visit(f), ...);
            });
        }
    }
};

unsigned changed_schemas = 0;
template<class T> void check(const char* name, Census expected) {
    T value{};
    Census actual;
    Sweep{actual, [&] { return pp::digest(value); }}.visit(value);
    std::cout << name << ": " << actual.keyed << " keyed, " << actual.excluded << " excluded\n";
    if (actual.keyed != expected.keyed || actual.excluded != expected.excluded) {
        std::cerr << "classify the changed resolved schema: " << name << '\n';
        ++changed_schemas;
    }
}

void preexisting_v4_key() {
    EngineOptions options;
    options.speculative = {.backend = SpeculativeBackend::DFlash2, .draft_tokens = 7};
    EngineDescription execution;
    execution.ranks = {{.hardware = "GPU A"}};
    LoadSummary load;
    load.prefill_signature = "resident";
    load.price_rank_profiles = {"v4:" + std::string(64, 'a')};
    const std::array artifact{std::byte{42}};
    const std::array widths{1U, 4U, 8U};
    const speculative::CostModelConfig config{SpeculativeBackend::DFlash2, 7};
    const speculative::CalibrationConstraints constraints{};
    // Recorded with the pre-import-control v4 encoder for these exact inputs.
    constexpr std::string_view old_key = "596eb353fba34ad38c0565e9abb2fb5ac4aef6c60f6586cb4291f9bb4484c1aa";
    for (auto policy : {SpeculativeCostTablePolicy::Error, SpeculativeCostTablePolicy::Adaptive}) {
        options.speculative_cost_table = {"table.json", std::string(64, 'b'), policy};
        const auto key = pp::digest(std::span<const std::byte>(artifact), config, options, execution,
                                    load, std::span<const std::uint32_t>(widths), constraints);
        if (key != old_key) throw std::runtime_error("pin controls broke an existing v4 table key");
    }
}

void rank_price_refusals() {
    namespace wire = distributed::wire;
    using Refusal = SpeculativeCostTableRefusal;
    const auto reply = [](auto attest, std::uint32_t attempt = 2) {
        wire::Encoder out;
        out.u64(1);
        out.u32(attempt);
        runtime::encode_rank_price(out, attest);
        return wire::Payload{std::move(out).take()};
    };
    const auto first = "v4:" + std::string(64, 'a');
    const auto second = "v4:" + std::string(64, 'b');
    const std::array accepted{reply([&] { return first; }), reply([&] { return second; })};
    if (runtime::decode_rank_prices(accepted, 1, 2) != std::vector{first, second})
        throw std::runtime_error("rank price collection did not preserve rank order");
    for (auto reason : {Refusal::UnattestedRank, Refusal::UnattestedBuild,
                        Refusal::UnattestedDisk, Refusal::UnattestedTransport}) {
        std::array refused{reply([&] { return first; }),
                           reply([&]() -> std::string { throw pp::Refusal(reason); })};
        try {
            (void)runtime::decode_rank_prices(refused, 1, 2);
            throw std::logic_error("rank refusal certified a partial profile");
        } catch (const pp::Refusal& error) {
            if (error.reason() != reason) throw;
        }
        const std::array mixed{std::move(refused[1]), reply([&] { return second; }, 3)};
        try {
            (void)runtime::decode_rank_prices(mixed, 1, 2);
            throw std::logic_error("a rank reply for the wrong attempt was accepted");
        } catch (const pp::Refusal&) {
            throw std::logic_error("rank protocol failure was hidden by a pin refusal");
        } catch (const std::runtime_error&) {}
    }
}
} // namespace

int main() {
    preexisting_v4_key();
    rank_price_refusals();
    check<EngineOptions>("engine options", {57, 10});
    check<EngineDescription>("executor", {37, 1});
    check<LoadSummary>("load", {17, 7});
    check<speculative::CostModelConfig>("pricing", {6, 0});
    check<speculative::CalibrationConstraints>("calibration", {33, 0});
    check<runtime::PriceDevice>("physical device", {9, 0});
    check<CpuTopologyInfo>("CPU placement", {11, 0});
    check<BuildInfo>("executable", {9, 0});
    check<speculative::LoadedBuild>("loaded executable and libraries", {4, 0});
    check<speculative::PriceResources>("materialized CPU ISA and Disk PLE files", {7, 0});
    check<distributed::ResolvedGroupRoute>("selected transport", {25, 0});
    // Structural mutation alone cannot classify an unobservable delegate. Freeze
    // the accepted and refused collective × peer selections at the actual pin gate.
    const std::optional<CommunicationBackend> choices[]{
        {}, CommunicationBackend::Native, CommunicationBackend::Nccl};
    unsigned accepted = 0, refused = 0;
    for (auto collective : choices) for (auto peers : choices) {
        distributed::ResolvedGroupRoute route{};
        if (collective) route.routing.collectives.push_back({{}, *collective});
        route.routing.peers = peers;
        bool ok = true;
        try {
            pp::Fingerprint key;
            distributed::append_price_route(key, route);
        } catch (const pp::Refusal& error) {
            if (error.reason() != SpeculativeCostTableRefusal::UnattestedTransport) throw;
            ok = false;
        }
        if (ok != (collective != CommunicationBackend::Nccl && peers != CommunicationBackend::Nccl))
            throw std::runtime_error("unidentified NCCL transport price policy changed");
        ++(ok ? accepted : refused);
    }
    if (accepted != 4 || refused != 5) ++changed_schemas;
    namespace rdma = distributed::detail::native;
    check<rdma::DeviceView>("RDMA geometry", {5, 4});
    check<rdma::Port>("RDMA local port", {21, 0});
    check<rdma::RemoteRail>("RDMA remote rail", {19, 6});
    check<qwen4::ParallelPlan>("Qwen4 distributed", {65, 1});
    check<glm5next::ParallelPlan>("GLM5Next distributed", {67, 1});
    check<qwen4::Startup::ExecutionPlan>("Qwen4", {2142, 6});
    check<glm5next::ExecutionPlan>("GLM5Next", {1748, 3});
    check<inkling2::ExecutionPlan>("Inkling2", {1002, 3});
    // SequencePlan wraps this implementation in a noncopyable private unique_ptr.
    check<ExecutionPlan<qwen3_5::detail::SequencePlanImpl, qwen3_5::ExecutionPreparation>>(
        "Qwen3.5", {1546, 3});
    check<moe::offload::Plan>("expert offload", {113, 0});
    return changed_schemas != 0;
}
