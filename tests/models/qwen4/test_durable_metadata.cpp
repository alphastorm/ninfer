#include "models/qwen4/session/durable_layout.h"
#include "models/qwen4/program/planning.h"

#include <algorithm>
#include <iostream>

namespace {
using namespace ninfer;
using namespace models::qwen4;
namespace codec = models::context::durable;
using namespace runtime;
void check(bool ok, const char* what) { if (!ok) throw std::runtime_error(what); }
template<class Test> void rejects(Test test) {
    try { test(); } catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("accepted incompatible continuation");
}

void metadata_test() {
    DurableModelPolicy model{128, 20, 19, true, true, 2, 4};
    DurablePoint point{.main_frontier = 1, .mtp_frontier = 0, .ple_raw_tail = {{19, 3}},
                       .histories = {{0, 1}, {1, 0}}};
    DurableIdentity id{.ledger = {3}, .token_types = {0}};
    validate_durable_metadata(point, id, model);
    point.ple_raw_tail = {{3, 19}};
    rejects([&] { validate_durable_metadata(point, id, model); });
    point.main_frontier = 3; point.mtp_frontier = 2; point.ple_raw_tail = {{5, 2}};
    point.histories = {{0, 3}, {1, 2}};
    id.ledger = {3, 5, 2}; id.token_types = {0, 1, 1};
    id.vision_items.push_back({.modality = "image", .temporal = 1, .height = 2, .width = 4,
                               .patch_count = 8, .token_spans = {{1, 2}}});
    validate_durable_metadata(point, id, model);
    id.vision_items[0].token_spans[0].count--;
    rejects([&] { validate_durable_metadata(point, id, model); });
    id.vision_items.clear(); id.token_types = {0, 0, 0};
    point.mtp_frontier = 3; point.histories[1].frontier = 3;
    rejects([&] { validate_durable_metadata(point, id, model); });
    point.mtp_frontier = 2; point.histories[1].frontier = 2; id.ledger[0] = 20;
    rejects([&] { validate_durable_metadata(point, id, model); });
}

void layout_test() {
    Config c{};
    c.text.hidden = 256;
    c.text.hc = {4, 32};
    c.text.gdn = {2, 2, 16, 16, 4};
    c.text.qsa = {24, 2, 256, 4, 128, 4, 512, 1e7F, 1, 64, {11, 11, 10}, true};
    c.text.gdn_layers = c.text.qsa_layers = 2;
    c.mtp = true;
    PersistentLayout p{};
    p.state = plan_state_image(c, c.text.gdn, LinearStateDType::BFloat16);
    LayoutBuilder builder;
    p.main = plan_qsa_cache(builder, c.text.qsa, 2, 128, 1, KvCacheStorage::Fp8KeyNvfp4Value);
    p.mtp = plan_qsa_cache(builder, c.text.qsa, 1, 128, 1, KvCacheStorage::BFloat16);
    ExecutionShape shape{.draft_tokens = 1, .purpose = EnginePurpose::Generation,
                         .speculative = SpeculativeBackend::Mtp};
    const auto layout = durable_layout(p, shape);
    check(layout.pools.size() == 2 && layout.pools[0].planes.size() == 10 &&
              layout.pools[0].planes[3].role == "value_scale" &&
              layout.pools[0].planes[9].role == "index_key" &&
              layout.pools[1].planes.size() == 3, "wrong native pool geometry");
    const auto covers = [](const auto& runs, auto offset) {
        return std::ranges::any_of(runs, [=](auto r) {
            return offset >= r.offset && offset - r.offset < r.bytes;
        });
    };
    auto runs = durable_state_runs(layout, {.main_frontier = 4, .mtp_frontier = 3});
    const auto field = [](const auto& l, const char* role) -> const DurableStateField& {
        const auto it = std::ranges::find(l.state_fields, role, &DurableStateField::role);
        if (it == l.state_fields.end()) throw std::runtime_error("missing field");
        return *it;
    };
    check(!covers(runs, field(layout, "main_qsa_raw").offset) &&
              covers(runs, field(layout, "mtp_qsa_coordinates").offset), "QSA tail uses wrong frontier");
    shape.speculative = SpeculativeBackend::None;
    rejects([&] { (void)durable_layout(p, shape); });
    c.mtp = false; p.mtp.reset();
    c.draft.emplace();
    c.draft->num_hidden_layers = 2; c.draft->sliding_window = 5;
    c.draft->attention.num_key_value_heads = 2; c.draft->attention.head_dim = 128;
    p.state = plan_state_image(c, c.text.gdn, LinearStateDType::Float32);
    shape.speculative = SpeculativeBackend::DFlash2;
    rejects([&] { (void)durable_layout(p, shape); });
    shape.draft_tokens = 7;
    const auto ring = durable_layout(p, shape);
    check(ring.pools.size() == 1 && ring.draft_ring.size() == 1, "phantom draft pool");
    const auto& draft = field(ring, "draft_key");
    const auto stride = draft.bytes / 2;
    for (auto frontier : {1U, 3U, 4U, 5U, 6U, 65U}) {
        auto visible = durable_state_runs(ring, {.main_frontier = frontier});
        for (unsigned head = 0; head < 2; ++head)
            for (unsigned slot = 0; slot < 128; ++slot)
                check(covers(visible, draft.offset + draft.layer_stride + head * stride +
                                      slot * stride / 128) == (slot < std::min(5U, frontier)),
                      "draft ring leaks padding or discarded a committed slot");
    }
    // A valid single-token wire index projected from the loaded DFlash2 rank. Refusals
    // below must originate from loaded geometry, not a malformed table later in validation.
    const auto& kv = ring.pools.front();
    const std::string digest(64, 'a');
    DurableCheckpointSet set{.architecture = "qwen4", .native_codec = ring.continuation_codec,
        .state_layout_sha256 = ring.state_layout_sha256,
        .points = {{.main_frontier = 1, .histories = {{0, 1}}}},
        .identities = {{.ledger = {4}, .token_types = {0}, .positions = {{{0}, {0}, {0}}}}},
        .histories = {{0, {0}, 1}}, .states = {{ring.state_layout_sha256, 1, 0, ring.state_bytes}},
        .pools = {{kv, {{0, 0, kv.page_bytes, 1}}}},
        .payloads = {{"engine/kv/0.bin", kv.page_bytes, digest, kv.alignment},
                     {"engine/state/0.bin", ring.state_bytes, digest, ring.state_alignment}}};
    codec::validate(set, ring, {});
    const auto incompatible = [&](const DurableNativeLayout& active) {
        try { codec::validate(set, active, {}); }
        catch (const codec::Error& e) {
            check(e.reason == DurableReason::FingerprintMismatch, "unclassified layout refusal");
            return;
        }
        throw std::runtime_error("accepted a foreign loaded layout");
    };
    incompatible(layout);
    p.state = plan_state_image(c, c.text.gdn, LinearStateDType::BFloat16);
    incompatible(durable_layout(p, shape));
    set.pools.front().layout.planes.back().tokens_per_row = 2;
    incompatible(ring);
}
}
int main() {
    try { metadata_test(); layout_test(); return 0; }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
