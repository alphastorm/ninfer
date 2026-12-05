#include "models/qwen4/session/durable_layout.h"
#include "models/qwen4/program/planning.h"

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace ninfer::models::qwen4 {
namespace {
const char* dtype(DType type) {
    switch (type) {
    case DType::BF16: return "bf16";
    case DType::FP32: return "fp32";
    case DType::FP16: return "fp16";
    case DType::I32: return "i32";
    case DType::I8: return "i8";
    case DType::U8: return "u8";
    case DType::FP8_E4M3FN: return "fp8_e4m3fn";
    default: throw std::invalid_argument("unsupported Qwen4 continuation dtype");
    }
}

std::uint32_t alignment(std::size_t value) {
    if (!std::has_single_bit(value) || value > UINT32_MAX)
        throw std::logic_error("invalid native record alignment");
    return static_cast<std::uint32_t>(value);
}

runtime::DurableKvPoolLayout pool(const QsaCacheLayout& cache, std::uint32_t id) {
    const auto& pages = cache.pages;
    runtime::DurableKvPoolLayout out{
        .pool_id = id, .name = id ? "mtp" : "main",
        .storage_type = kv_cache_profile_info(cache.storage.storage).name,
        .layers = cache.layers, .tokens_per_page = pages.geometry.page_tokens,
        .kv_heads = static_cast<std::uint32_t>(cache.kv_heads),
        .head_dim = static_cast<std::uint32_t>(cache.head_dim), .page_bytes = pages.page_bytes,
        .host_serialization_stride = pages.page_bytes, .alignment = alignment(pages.alignment)};
    out.planes.reserve(pages.planes.size());
    for (std::uint32_t layer = 0; layer < cache.layers; ++layer) {
        const auto add = [&](const char* role) {
            const auto& p = pages.planes.at(out.planes.size());
            const auto& g = p.geometry;
            out.planes.push_back({role, layer, dtype(g.dtype),
                                  static_cast<std::uint32_t>(g.leading_extent),
                                  static_cast<std::uint32_t>(g.head_extent), g.tokens_per_row,
                                  p.tensor.region.offset, p.row_stride_bytes(),
                                  p.head_stride_bytes, alignment(g.alignment)});
        };
        add("key");
        add("value");
        if (cache.storage.key.has_scale()) add("key_scale");
        if (cache.storage.value.has_scale()) add("value_scale");
        add("index_key");
    }
    if (out.planes.size() != pages.planes.size())
        throw std::logic_error("unidentified native QSA plane");
    return out;
}
} // namespace

runtime::DurableNativeLayout durable_layout(const PersistentLayout& p, const ExecutionShape& shape) {
    const auto& s = p.state;
    const bool mtp = shape.speculative == SpeculativeBackend::Mtp;
    const bool draft = shape.speculative == SpeculativeBackend::DFlash2;
    if (shape.purpose != EnginePurpose::Generation ||
        (!mtp && !draft && shape.speculative != SpeculativeBackend::None) ||
        (draft && shape.draft_tokens != 7) || mtp != p.mtp.has_value() ||
        mtp != s.conditioning.has_value() || mtp != s.mtp_qsa.has_value() ||
        draft != s.draft.has_value())
        throw std::invalid_argument("unsupported Qwen4 continuation backend or plan");
    if (std::endian::native != std::endian::little)
        throw std::invalid_argument("Qwen4 continuation requires little-endian storage");

    runtime::DurableNativeLayout out{.continuation_codec = "qwen4-checkpoint-set/1",
                                     .state_bytes = s.images.image_bytes,
                                     .state_alignment = alignment(s.images.alignment)};
    out.state_fields.reserve(s.images.fields.size());
    const auto add = [&](const char* role, StateField id) {
        if (id.index != out.state_fields.size())
            throw std::logic_error("unidentified or reordered Qwen4 State field");
        const auto& f = s.images.fields.at(id.index);
        const auto& r = f.tensor.region;
        runtime::DurableStateField field{.role = role, .dtype = dtype(f.tensor.dtype),
                                         .layers = f.layers, .offset = r.offset,
                                         .layer_stride = f.layer_stride, .bytes = r.bytes,
                                         .alignment = alignment(r.alignment)};
        std::ranges::copy(f.tensor.shape, field.shape.begin());
        out.state_fields.push_back(std::move(field));
    };
    add("gdn_conv", s.gdn.conv);
    add("gdn_recurrent", s.gdn.recurrent);
    add("main_qsa_raw", s.main_qsa.raw_keys);
    add("main_qsa_coordinates", s.main_qsa.first_rope);
    if (s.ple_history) add("ple_history", *s.ple_history);
    add("sample_hidden", s.sample_hidden);
    if (mtp) {
        add("mtp_conditioning", *s.conditioning);
        add("mtp_qsa_raw", s.mtp_qsa->raw_keys);
        add("mtp_qsa_coordinates", s.mtp_qsa->first_rope);
    }
    if (draft) {
        const auto& d = *s.draft;
        out.draft_ring.push_back({d.capacity, d.padded_capacity, d.layers,
                                  static_cast<std::uint32_t>(d.num_kv_heads),
                                  static_cast<std::uint32_t>(d.head_dim),
                                  kv_cache_profile_info(d.storage).name, d.group.offset,
                                  d.group.bytes});
        add("draft_key", d.k);
        add("draft_value", d.v);
        if (d.has_scales()) {
            add("draft_key_scale", d.k_scales);
            add("draft_value_scale", d.v_scales);
        }
    }
    if (out.state_fields.size() != s.images.fields.size())
        throw std::logic_error("unidentified trailing Qwen4 State field");
    out.pools.push_back(pool(p.main, 0));
    if (mtp) out.pools.push_back(pool(*p.mtp, 1));
    context::durable::finalize_layout(out);
    return out;
}
} // namespace ninfer::models::qwen4
