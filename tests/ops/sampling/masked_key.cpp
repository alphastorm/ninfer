#include "ops/sampling/kernels/bf16_key.h"

#include <algorithm>
#include <array>

namespace {
struct Tile {
    static constexpr unsigned kSamplingTileIndexBits = 12, kSamplingTileIndexMask = 4095;
};
} // namespace

int main() {
    using ninfer::ops::sampling_detail::sampling_bf16_tile_sort_key;
    // Masked -Inf, tied finite winners, a smaller finite value and masked NaN.
    // This is the production compact selector used by Qwen3.5 Vocabulary.
    constexpr std::array logits{0xff80u, 0x3f80u, 0x3f80u, 0xbf80u, 0x7fc0u};
    unsigned best = 0;
    for (unsigned i = 0; i < logits.size(); ++i)
        best = std::max(best, sampling_bf16_tile_sort_key<Tile>(logits[i], i, i != 0 && i != 4));
    return best != ((0xbf80u << 12) | (4095u - 1));
}
