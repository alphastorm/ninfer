#include "models/qwen4/session/durable_layout.h"
#include "models/common/frontend/media.h"

#include <algorithm>

namespace ninfer::models::qwen4 {
namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw context::durable::Error(runtime::DurableReason::InvalidIndex, reason);
}
} // namespace

void validate_durable_metadata(const runtime::DurablePoint& p, const runtime::DurableIdentity& id,
                               const DurableModelPolicy& model) {
    const auto f = p.main_frontier;
    require(f && f <= model.max_context && f == id.ledger.size() &&
                id.token_types.size() == f && p.histories.size() == (model.mtp ? 2u : 1u) &&
                p.histories.front().frontier == f, "invalid Qwen4 main frontier");
    require(std::ranges::all_of(id.ledger, [&](auto token) {
                return token >= 0 && static_cast<std::uint32_t>(token) < model.public_tokens;
            }), "Qwen4 identity contains a non-public token");
    require(p.ple_raw_tail.has_value() == model.ple, "Qwen4 PLE layout mismatch");
    if (model.ple)
        require(*p.ple_raw_tail == std::array{f > 1 ? id.ledger[f - 2] : model.eos,
                                              id.ledger.back()},
                "Qwen4 PLE tail differs from consumed tokens");
    require(p.mtp_frontier.has_value() == model.mtp, "Qwen4 MTP layout mismatch");
    if (model.mtp)
        require(*p.mtp_frontier == mtp_history_frontier(f) &&
                    p.histories[1].frontier == *p.mtp_frontier, "invalid Qwen4 MTP frontier");

    std::size_t cursor = 0;
    std::uint64_t patches = 0;
    for (const auto& item : id.vision_items) {
        const auto merge = model.vision_merge;
        const bool image = item.modality == "image";
        require(merge && (image || item.modality == "video") && item.temporal > 0 &&
                    (!image || item.temporal == 1) && item.height > 0 && item.width > 0 &&
                    item.height % merge == 0 && item.width % merge == 0 &&
                    item.token_spans.size() == static_cast<std::size_t>(item.temporal),
                "Qwen4 vision grid is not checkpointable");
        const auto plane = std::uint64_t(item.height) * item.width;
        const auto features = plane / merge / merge;
        require(features <= model.vision_max_features && plane <= INT32_MAX &&
                    item.patch_begin == patches && item.patch_count == plane * item.temporal &&
                    item.patch_count <= UINT64_MAX - patches,
                "Qwen4 vision patch range is incomplete");
        patches += item.patch_count;
        const auto type = static_cast<std::uint8_t>(image ? frontend::Modality::Image
                                                          : frontend::Modality::Video);
        for (const auto& span : item.token_spans) {
            require(span.begin >= cursor && span.begin <= f && span.count == features &&
                        span.count <= f - span.begin, "partial Qwen4 vision item");
            require(std::all_of(id.token_types.begin() + cursor, id.token_types.begin() + span.begin,
                                [](auto v) { return v == 0; }) &&
                        std::all_of(id.token_types.begin() + span.begin,
                                    id.token_types.begin() + span.begin + span.count,
                                    [type](auto v) { return v == type; }),
                    "Qwen4 vision token type mismatch");
            cursor = std::size_t(span.begin) + span.count;
        }
    }
    require(std::all_of(id.token_types.begin() + cursor, id.token_types.end(),
                        [](auto v) { return v == 0; }), "Qwen4 media identity missing");
}

std::vector<context::durable::ByteRun>
durable_state_runs(const runtime::DurableNativeLayout& layout, const ContinuationMetadata& point) {
    std::vector<context::durable::ByteRun> runs;
    const auto add = [&](std::uint64_t begin, std::uint64_t bytes, std::uint16_t mask) {
        if (!bytes) return;
        if (!runs.empty() && runs.back().offset + runs.back().bytes == begin &&
            runs.back().finite_exponent_mask == mask)
            runs.back().bytes += bytes;
        else
            runs.push_back({begin, bytes, mask});
    };
    for (const auto& field : layout.state_fields) {
        const std::uint16_t mask = field.role == "draft_key" ? 0x7f80
                                   : field.role == "draft_value" ? 0x7c00 : 0;
        std::uint64_t heads = 1, head_stride = field.bytes, visible = field.bytes;
        if (field.role.starts_with("draft_")) {
            const auto& ring = layout.draft_ring.at(0);
            heads = ring.kv_heads;
            head_stride = field.bytes / heads;
            // Before wrap, valid slots are [0,F). After wrap every actual slot (not the
            // padded tail) holds a member of [F-capacity,F), already in physical order.
            visible = head_stride / ring.padded_capacity *
                      std::min(point.main_frontier, ring.capacity);
        } else if (field.role.ends_with("_qsa_raw") || field.role.ends_with("_qsa_coordinates")) {
            const bool mtp = field.role.starts_with("mtp_");
            const auto f = mtp ? point.mtp_frontier.value() : point.main_frontier;
            const auto& pool = layout.pools.at(mtp ? 1 : 0);
            const auto compression = pool.planes.back().tokens_per_row;
            const auto remainder = f % compression;
            visible = field.role.ends_with("_raw") ? field.bytes / field.shape[1] * remainder
                                                   : (remainder ? field.bytes : 0);
        }
        for (std::uint32_t layer = 0; layer < field.layers; ++layer)
            for (std::uint64_t head = 0; head < heads; ++head)
                add(field.offset + layer * field.layer_stride + head * head_stride, visible, mask);
    }
    return runs;
}
} // namespace ninfer::models::qwen4
