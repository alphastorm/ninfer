#include "ops/sampling/kernels/sparse_draw.h"
#include "ops/sampling/kernels/support.h"

#include <bit>
#include <limits>

int main() {
    using namespace ninfer::ops;
    using namespace sampling_detail;
    const SamplingConfig cfg{.temperature = 0.75f}; // legacy DFlash2
    for (const float edge : {std::numeric_limits<float>::infinity(),
                             std::numeric_limits<float>::quiet_NaN()}) {
        const float maximum = std::fmax(1.0f, edge);
        const auto weight = [&](float x) {
            return std::exp(common::scaled_score_difference(x, maximum, cfg.temperature));
        };
        const float w[]{weight(1), weight(edge)};
        const SparseMass mass{w[0] + w[1]};
        const float q[]{mass.probability(w[0]), mass.probability(w[1])};
        const unsigned positive = (q[0] > 0) | (unsigned(q[1] > 0) << 1);
        const auto pick = SparsePick::from_rank(int(std::bit_width(positive)) - 1);
        if (pick.present || pick.rank != 0 || pick.token(nullptr) != 0 ||
            mass.confidence(cfg.check_numerics) != 0 || q[0] != 0 || q[1] != 0)
            return 1;

        // Even a target that assigns probability to the in-range scratch ID must
        // reject the absent draft. With q=0 the residual is exactly the target.
        const int ids[]{0, 71};
        const float target[]{0.25f, 0.75f};
        const bool reject = reject_sparse_proposal(target[0], q[0], 0.5f, positive == 0);
        if (!reject || sampling_pick_from_support(ids, target, 2, -1, 0.5f) != 71) return 1;
    }
}
