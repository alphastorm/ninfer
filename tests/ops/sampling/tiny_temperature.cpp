#include "ops/sampling/kernels/support.h"

#include <cmath>

int main() {
    using namespace ninfer::ops;
    const SamplingConfig cfg{.temperature = 0x1.8p-26f, .top_k = 2, .top_p = 1, .check_numerics = true};
    const float inverse = 1.0f / cfg.temperature, scaled_maximum = 100 * inverse;
    const int ids[]{17, 3};
    float weights[]{100, -5};
    for (auto& score : weights)
        score = std::exp(sampling_detail::sampling_score_offset(cfg, score, 100, inverse, scaled_maximum));
    if (weights[0] != 1.0f) return 1;
    int size = 2;
    sampling_detail::sampling_finalize_support_weights(cfg, weights, &size, 2);
    return sampling_detail::sampling_pick_from_support(ids, weights, size, -1, 0.75f) != ids[0];
}
