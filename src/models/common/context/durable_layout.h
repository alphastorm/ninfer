#pragma once

#include "runtime/contract/runtime_fingerprint.h"
#include <nlohmann/json.hpp>

namespace ninfer::runtime {
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableStateField, role, dtype, shape, layers, offset,
                                   layer_stride, bytes, alignment)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableDraftRing, capacity, padded_capacity, layers, kv_heads,
                                   head_dim, storage_type, offset, bytes)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableKvPlane, role, layer, dtype, leading_extent, head_extent,
                                   tokens_per_row, offset, row_stride, head_stride, alignment)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableKvPoolLayout, pool_id, name, layout_sha256, storage_type,
                                   layers, tokens_per_page, kv_heads, head_dim, page_bytes,
                                   host_serialization_stride, alignment, planes)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableNativeLayout, continuation_codec, state_layout_sha256,
                                   state_bytes, state_alignment, state_fields, draft_ring, pools)
} // namespace ninfer::runtime
