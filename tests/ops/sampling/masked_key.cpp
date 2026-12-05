#include "ops/sampling/kernels/bf16_key.h"
#include "ops/sampling/kernels/support.h"

#include <algorithm>
#include <array>
#include <cstdio>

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
    int failures = best != ((0xbf80u << 12) | (4095u - 1));
    for (unsigned bits = 0; bits <= 0xffffu; ++bits) {
        // The default selector must retain the original total order, including NaN payloads.
        const auto canonical = (bits & 0x7fffu) ? bits : 0u;
        const auto ordered = canonical & 0x8000u ? (~canonical & 0xffffu) : canonical ^ 0x8000u;
        if (sampling_bf16_tile_sort_key<Tile>(bits, 1, true) != ((ordered << 12) | 4094u)) {
            std::fprintf(stderr, "legacy candidate order changed at %#x\n", bits);
            ++failures;
            break;
        }
    }
    const auto losing = sampling_bf16_tile_sort_key<Tile>(0xff80u, 0, true);
    const auto winner = sampling_bf16_tile_sort_key<Tile>(0x42c8u, 1, true); // 100
    if (losing >= winner) {
        std::fprintf(stderr, "unmasked -Inf beat a finite winner\n");
        ++failures;
    }
    // Compare the consumer of the gathered FP32 penalty/compact winner as well:
    // even a winning infinity or NaN kept its original ID under the default policy.
    using ninfer::ops::sampling_detail::usable_winner;
    const ninfer::ops::SamplingConfig legacy{};
    for (const auto high : {0x007fffffu, 0xff800000u, 0x003fffffu, 0xffffffffu}) {
        const auto key = (static_cast<unsigned long long>(high) << 32) | 0xfffffffeu;
        if (!usable_winner(key, legacy.check_numerics) || usable_winner(key, true)) ++failures;
    }
    return failures;
}
