#include "ops/softmax_attention/qsa/sparse_gqa/rtx5090/union_order.cuh"

#include <algorithm>
#include <array>
#include <barrier>
#include <cmath>
#include <cstdio>
#include <map>
#include <numeric>
#include <random>
#include <thread>
#include <vector>

namespace {
struct Block {
    int id;
    unsigned membership;
    bool operator==(const Block&) const = default;
};

// Emulate the CUB collective alone: gather each worker's registers, sort key/value pairs
// together, then scatter back striped. The hash-to-descriptor emitter is production code.
constexpr int slots = 2048, workers = 8, items = slots / workers;
using Pairs = std::array<std::pair<unsigned, unsigned>, slots>;

std::vector<Block> emit(const int (&ids)[slots], const unsigned (&masks)[slots], int used) {
    Pairs pairs;
    std::vector<Block> result(used);
    std::barrier barrier(workers, [&]() noexcept { std::sort(pairs.begin(), pairs.end()); });
    std::vector<std::jthread> threads;
    for (int t = 0; t < workers; ++t) {
        threads.emplace_back([&, t] {
            ninfer::ops::detail::qsa::emit_ordered_union<workers>(
                t, ids, masks, result.data(), used, [&](auto& keys, auto& values) {
                    for (int i = 0; i < items; ++i)
                        pairs[t * items + i] = {keys[i], values[i]};
                    barrier.arrive_and_wait();
                    for (int i = 0; i < items; ++i) {
                        const auto [id, mask] = pairs[t + i * workers];
                        keys[i] = id;
                        values[i] = mask;
                    }
                });
        });
    }
    for (auto& thread : threads) thread.join();
    return result;
}

// Tiled (64-row) online softmax with scalar represented queries, keys and values.
// This checks order sensitivity, not equivalence to the device MMA instructions.
std::array<float, 8> attention(const std::vector<Block>& blocks) {
    std::array<float, 8> out{};
    for (int q = 0; q < 8; ++q) {
        float maximum = -INFINITY, sum = 0;
        for (size_t tile = 0; tile < blocks.size(); tile += 16) {
            float scores[64], values[64];
            int n = 0;
            float next = maximum;
            for (size_t i = tile; i < std::min(tile + 16, blocks.size()); ++i) {
                const auto [id, mask] = blocks[i];
                for (int row = 0; row < 4; ++row) {
                    if (!(mask & (1u << (row * 8 + q)))) continue;
                    const unsigned token = unsigned(id) * 4 + row;
                    scores[n] = (q + 1) * float(int((token * 2654435761u) >> 25) - 64) / 64;
                    values[n] = float(int((token * 2246822519u) >> 24) - 128) / 64;
                    next = std::max(next, scores[n++]);
                }
            }
            if (!n) continue;
            const float scale = std::exp(maximum - next);
            sum *= scale;
            out[q] *= scale;
            maximum = next;
            for (int i = 0; i < n; ++i) {
                const float weight = std::exp(scores[i] - maximum);
                out[q] += weight * values[i];
                sum += weight;
            }
        }
        out[q] /= sum;
    }
    return out;
}
} // namespace

int main() {
    std::array<std::vector<Block>, 8> selections;
    std::map<int, unsigned> expected;
    for (int q = 0; q < 8; ++q) {
        const auto add = [&](int id, int rows) {
            unsigned mask = 0;
            for (int row = 0; row < rows; ++row) mask |= 1u << (8 * row + q);
            selections[q].push_back({id, mask});
            expected[id] |= mask;
        };
        for (int i = 0; i < 512; ++i) {
            const int x = (i + 80 * q) * 151;
            add(x ^ (x >> 7), 4);
        }
        if (q % 4) add(262140 + q / 4, q % 4);
    }
    std::vector<Block> ordered;
    for (const auto& [id, mask] : expected) ordered.push_back({id, mask});
    const auto reference = attention(ordered);
    std::mt19937 rng(166);
    std::array<int, 8> warps;
    std::iota(warps.begin(), warps.end(), 0);
    std::vector<int> first_layout;
    bool layout_changed = false, output_sensitive = false;
    for (int run = 0; run < 8; ++run) {
        int ids[slots];
        unsigned masks[slots]{};
        std::fill_n(ids, slots, -1);
        for (auto& row : selections) std::shuffle(row.begin(), row.begin() + 512, rng);
        int collisions = 0;
        for (int base = 0; base < 513; base += 32) {
            std::shuffle(warps.begin(), warps.end(), rng);
            for (int q : warps) {
                for (int i = base; i < base + 32 && i < int(selections[q].size()); ++i) {
                    const auto [id, mask] = selections[q][i];
                    unsigned slot = (unsigned(id) * 2654435761u) >> 21;
                    while (ids[slot] != -1 && ids[slot] != id) {
                        slot = (slot + 1) % slots;
                        ++collisions;
                    }
                    ids[slot] = id;
                    masks[slot] |= mask;
                }
            }
        }
        if (!run) first_layout.assign(ids, ids + slots);
        layout_changed |= !std::equal(first_layout.begin(), first_layout.end(), ids);
        std::vector<Block> physical;
        for (int i = 0; i < slots; ++i)
            if (ids[i] >= 0) physical.push_back({ids[i], masks[i]});
        output_sensitive |= attention(physical) != reference;
        const auto result = emit(ids, masks, int(expected.size()));
        if (!collisions || result != ordered || attention(result) != reference) {
            std::fprintf(stderr, "incorrect ordered sparse union at permutation %d\n", run);
            return 1;
        }
    }
    if (layout_changed && output_sensitive) return 0;
    std::fprintf(stderr, "insensitive fixture: hash layout changed=%d unordered output changed=%d\n",
                 layout_changed, output_sensitive);
    return 1;
}
