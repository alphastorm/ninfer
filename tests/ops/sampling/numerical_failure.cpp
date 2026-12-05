#include "core/decode_graph.h"
#include "ninfer/ops/candidate_selector.h"
#include "ninfer/ops/sampling.h"
#include "ops/op_tester.h"

#include <numeric>

namespace {
using namespace ninfer;
using namespace ninfer::test;

int vocabulary_failure(int width, bool checked = true) {
    constexpr int rows = 4096, batch = 3, ranks = 2, domain = ranks * rows - 1;
    constexpr int cap = 20, mask_words = (domain + 31) / 32;
    auto& device = cuda_environment().context;
    const auto cuda = device.execution_view();
    const auto format = width == 1 ? ops::CandidateFormat::KeysWithLse : ops::CandidateFormat::Keys;
    const int words = cap + (format == ops::CandidateFormat::KeysWithLse);
    const auto selected = [](int col) { return rows + 40 + col; };
    std::vector<std::uint16_t> scores(rows * width * batch * ranks, f32_to_bf16(-5));
    const auto offset = [&](int rank, int row, int col, int token) {
        return ((rank * batch + row) * width + col) * rows + token;
    };
    for (int b = 0; b < 2; ++b)
        for (int c = 0; c < width; ++c)
            scores[offset(1, b, c, selected(c) - rows)] = f32_to_bf16(100);

    // Replay with this nonwinning active lane both included and masked. Padding
    // and inactive columns never belong to the decision.
    const int fault = offset(0, 0, width - 1, rows - 1);
    scores[fault] = 0xff80; // -inf
    scores[offset(1, 1, 0, rows - 1)] = 0x7f80; // +inf in non-public padding
    scores[offset(0, 2, 0, 0)] = 0x7fc0; // NaN in inactive row
    std::vector<std::uint32_t> masks(width * mask_words, UINT32_MAX);
    const auto mask_index = (width - 1) * mask_words + (rows - 1) / 32;
    auto x = to_device(scores), mask = to_device(masks);
    const std::vector<ops::SamplingConfig> host_configs{
        {.temperature = checked ? 0x1.8p-26f : 0.0f, .top_k = 2, .presence_penalty = 0.25f,
         .mask = {static_cast<const std::uint32_t*>(mask.data()), mask_words},
         .check_numerics = checked},
        {}, {}};
    auto cfg = to_device(host_configs);
    const auto* configs = static_cast<const ops::SamplingConfig*>(cfg.data());
    auto n = to_device(std::vector<int>{width, width, 0});
    auto live = to_device(std::vector<int>{1, 1, 0});
    auto pos = to_device(std::vector<int>(batch, 32));
    Tensor valid(n.span(), DType::I32, {batch}), live_rows(live.span(), DType::I32, {batch}),
        positions(pos.span(), DType::I32, {batch});
    GuardedDeviceBuffer scratch(
        ops::vocabulary_candidates_workspace_capacity_bytes(rows, width * batch, cap, format));
    GuardedDeviceBuffer gathered(words * width * batch * ranks * 8);
    GuardedDeviceBuffer ids(width * batch * 4), counts(batch * 4), p(batch * 4);
    GuardedDeviceBuffer proposal_keys(2 * batch * ranks * 8), proposal_ids(batch * 4);
    GuardedDeviceBuffer confidence(batch * 4), sparse_ids(width * batch * 4), sparse_counts(batch * 4);
    MemoryArena workspace(scratch.span());
    Tensor keys(gathered.span(), DType::I64, {words, width, batch, ranks});
    Tensor out(ids.span(), DType::I32, {width, batch}), count(counts.span(), DType::I32, {batch});
    Tensor sparse(sparse_ids.span(), DType::I32, {width, batch});
    Tensor sparse_count(sparse_counts.span(), DType::I32, {batch});
    Tensor probs(p.span(), DType::FP32, {batch});
    Tensor draft_records(proposal_keys.span(), DType::I64, {2, 1, batch, ranks});
    Tensor proposal(proposal_ids.span(), DType::I32, {batch});
    Tensor conf(confidence.span(), DType::FP32, {batch});
    const int steps = std::max(1, width - 1);
    std::vector<int> drafts(steps * batch), choices(16 * steps * batch);
    std::vector<float> mass(choices.size());
    for (int i = 0; i < steps * batch; ++i) {
        drafts[i] = selected(i % steps);
        choices[16 * i] = drafts[i];
        mass[16 * i] = 1.0f;
    }
    auto d = to_device(drafts), c = to_device(choices), q = to_device(mass);
    auto e = to_device(std::vector<int>{width - 1, width - 1, 0});
    Tensor draft(d.span(), DType::I32, {steps, batch}), extents(e.span(), DType::I32, {batch});
    Tensor candidate(c.span(), DType::I32, {16, steps, batch});
    Tensor proposal_q(q.span(), DType::FP32, {16, steps, batch});

    DecodeGraphDefinition definition;
    definition.capture(cuda.stream(), [&] {
        for (int r = 0; r < ranks; ++r) {
            Tensor logits(x.span().subspan(r * rows * width * batch * 2), DType::BF16,
                          {rows, width, batch});
            auto target = keys.slice(3, r, 1);
            ops::vocabulary_candidates(logits, r * rows, domain, configs, valid,
                                       width == 1 ? Tensor{} : draft, format, target, workspace, cuda);
            if (width == 1) {
                auto source = draft_records.slice(3, r, 1);
                ops::vocabulary_candidates(logits, r * rows, domain, nullptr, valid, {}, format,
                                           source, workspace, cuda);
            }
        }
        if (width == 1) {
            auto y = out.view({batch});
            ops::sample_vocabulary_candidates(keys, configs, positions, ops::kSamplePurposePrefill,
                                              y, probs, live_rows, cuda);
            ops::propose_vocabulary_candidates(draft_records, proposal, conf, live_rows, cuda);
        } else {
            ops::accept_vocabulary_candidates(keys, configs, draft, extents, positions, out,
                                              count, live_rows, cuda);
            ops::accept_vocabulary_candidates_sparse(keys, configs, draft, candidate, proposal_q,
                                                     extents, positions, sparse, sparse_count,
                                                     live_rows, cuda);
        }
    });
    DecodeGraphExecutable executable;
    executable.instantiate(definition);
    int failures = 0;
    for (const auto [injected, masked] : std::array<std::pair<std::uint16_t, bool>, 6>{
             {{0xff80, true}, {0xff80, false}, {0x7fc0, true}, {0x7fc0, false},
              {0x7f80, false}, {f32_to_bf16(-5), false}}}) {
        const bool bad = injected == 0x7fc0 || injected == 0x7f80;
        const int terminal = !bad || masked ? selected(width - 1) : checked ? -1 : rows - 1;
        x.copy_from_host(&injected, sizeof(injected), fault * sizeof(injected));
        const auto word = masked ? ~(1U << ((rows - 1) % 32)) : UINT32_MAX;
        mask.copy_from_host(&word, sizeof(word), mask_index * sizeof(word));
        executable.launch(cuda.stream());
        device.synchronize();
        if (width == 1) {
            failures += verify_exact("target sample isolation", from_device<int>(ids.data(), batch),
                                     std::vector<int>{terminal, selected(0), 0});
            failures += verify_exact("MTP safe proposal",
                                     from_device<int>(proposal_ids.data(), batch),
                                     std::vector<int>{bad ? 0 : selected(0), selected(0), 0});
            const auto confidences = from_device<float>(confidence.data(), batch);
            failures += bad ? confidences[0] != -1.0f : !(confidences[0] > 0.0f);
            failures += !(confidences[1] > 0.0f);
        } else {
            std::vector<int> expected(width * batch);
            for (int col = 0; col < width; ++col) {
                expected[col] = terminal < 0 ? (col ? 0 : -1)
                                : col == width - 1 ? terminal : selected(col);
                expected[width + col] = selected(col);
            }
            for (const auto* result : {&ids, &sparse_ids})
                failures += verify_exact("speculative license isolation",
                                         from_device<int>(result->data(), width * batch), expected);
            for (const auto* result : {&counts, &sparse_counts})
                failures += verify_exact("speculative extent isolation",
                                         from_device<int>(result->data(), batch),
                                         std::vector<int>{terminal < 0 ? 1 : width, width, 0});
        }
    }
    return failures + ids.verify_guards("target IDs") + sparse_ids.verify_guards("sparse IDs") +
           proposal_ids.verify_guards("proposal IDs");
}

int selector_failure(int steps) {
    constexpr int batch = 2, domain = 32, candidates = 16, hidden = 256;
    auto& device = cuda_environment().context;
    const auto cuda = device.execution_view();
    std::vector<int> ids(candidates * steps * batch);
    std::vector<float> scores(ids.size(), -12.0f);
    for (int i = 0; i < steps * batch; ++i) {
        std::iota(ids.begin() + candidates * i, ids.begin() + candidates * (i + 1), 1);
        scores[candidates * i + 2] = 0.0f;
    }
    auto choices = to_device(ids), unary = to_device(scores);
    auto x = to_device(std::vector<std::uint16_t>(hidden * steps * batch));
    auto pred = to_device(std::vector<std::uint16_t>(hidden * domain));
    auto succ = to_device(std::vector<std::uint16_t>(hidden * domain));
    auto anchors = to_device(std::vector<int>(batch, 1));
    auto positions = to_device(std::vector<int>(batch, 40));
    auto cfg = to_device(std::vector<ops::SamplingConfig>(batch, {.check_numerics = true}));
    GuardedDeviceBuffer out(steps * batch * 4), prob(ids.size() * 4), conf(steps * batch * 4);
    const auto bytes = ops::candidate_selector_path_workspace_capacity_bytes(
        ops::CandidateSelectorInput::Candidates, steps, steps, batch, batch);
    GuardedDeviceBuffer scratch(std::max<std::size_t>(bytes, 256));
    MemoryArena workspace(scratch.span());
    Tensor draft(out.span(), DType::I32, {steps, batch});
    Tensor q(prob.span(), DType::FP32, {candidates, steps, batch});
    Tensor confidence(conf.span(), DType::FP32, {steps, batch});
    const auto input = [](DeviceBuffer& buf, DType type, std::initializer_list<int> shape) {
        return Tensor(buf.span(), type, shape);
    };
    DecodeGraphDefinition definition;
    definition.capture(cuda.stream(), [&] {
        ops::candidate_selector_path(input(choices, DType::I32, {candidates, steps, batch}),
            input(unary, DType::FP32, {candidates, steps, batch}),
            input(x, DType::BF16, {hidden, steps, batch}), input(anchors, DType::I32, {batch}),
            input(pred, DType::BF16, {hidden, domain}), input(succ, DType::BF16, {hidden, domain}),
            domain, input(positions, DType::I32, {batch}),
            static_cast<const ops::SamplingConfig*>(cfg.data()), draft, q, confidence, {},
            workspace, cuda);
    });
    DecodeGraphExecutable executable;
    executable.instantiate(definition);
    int failures = 0;
    const int fault = candidates + candidates - 1; // step 1, a non-winning candidate
    for (int phase = 0; phase < 4; ++phase) {
        const int token = phase == 0 ? domain + 123 : ids[fault];
        const float score = phase == 1 ? std::numeric_limits<float>::infinity()
                            : phase == 2 ? -std::numeric_limits<float>::infinity() : scores[fault];
        choices.copy_from_host(&token, sizeof(token), fault * sizeof(token));
        unary.copy_from_host(&score, sizeof(score), fault * sizeof(score));
        executable.launch(cuda.stream());
        device.synchronize();
        const auto drafts = from_device<int>(out.data(), steps * batch);
        const auto probabilities = from_device<float>(prob.data(), ids.size());
        const auto confidences = from_device<float>(conf.data(), steps * batch);
        failures += !std::ranges::all_of(drafts, [&](int id) { return id >= 0 && id < domain; });
        failures += !std::ranges::all_of(std::span(drafts).subspan(steps), [](int id) { return id == 3; });
        failures += !(confidences[steps + 1] > 0);
        if (phase < 2) {
            failures += drafts[1] != 0 || confidences[1] != -1.0f;
            failures += !std::ranges::all_of(std::span(probabilities).subspan(candidates, candidates),
                                             [](float p) { return p == 0.0f; });
        } else {
            failures += drafts[1] != 3 || !(confidences[1] > 0);
        }
    }
    return failures + out.verify_guards("selector draft IDs") +
           prob.verify_guards("selector proposal mass");
}
} // namespace

void add_numerical_failure_cases(ninfer::test::OpSuite& suite) {
    suite.add("numerical-failure/sample", [] { return vocabulary_failure(1) + vocabulary_failure(1, false); });
    suite.add("numerical-failure/verify", [] { return vocabulary_failure(3) + vocabulary_failure(3, false); });
    suite.add("numerical-failure/dflash2", [] { return selector_failure(3) + selector_failure(7); });
}
