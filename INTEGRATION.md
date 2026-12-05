# Upstream integration: the RTX 5090 Qwen4 engine line

Base: upstream `Neroued/ninfer` master `8c115d92dbb1b11701acc0073e265142281f4227` (2026-12-05).
Integration branch: `rebase/upstream-7475be95` in `alphastorm/ninfer`. The release lead owns merges and rulings.
The integration branch keeps its original name after this upstream merge.

Founder decision (2026-12-05): the RTX 5090 lane moves to Qwen4-35B-A3B on this line. The RTX 4090 and
RTX 3090 native lanes stay on the shipped fork line `ca4c39179921e85defa9141db5fff7c2b05d7136`
(Qwen3.8-27B). The public release keeps the durability contract: durable checkpoints, origin
authentication and pressure saves. Phase A builds (no durability) are for bring-up windows only.

## Scope

- Target `rtx5090` only (Linux x86_64, `sm_120a`). No `sm_86`/`sm_89`, no Windows, no MSVC.
- No `qwen3_5` product work: upstream's `qwen3_5` code stays as upstream has it.
- Model: Qwen4-35B-A3B, artifact `neroued/Qwen4-35B-A3B-NInfer` revision
  `9d2d7d030a6266a15daec5eb447374420c244a95`, file `qwen4_35b_a3b.ninfer`, 34,205,682,944 bytes.
  Its header lists components `text`, `vision`, `mtp` (1 layer) and `dflash2` (5 layers, block 8).
- Product contract to reach by the end of phase B: capabilities `tools`, `reasoning`,
  `thinking-history`, `stateful-responses`, `vision`, `durable-checkpoint`; the session checkpoint
  store (schema 3 container, new codec identifiers for Qwen4); origin authentication required;
  `/v1/ninfer/status` schema 2 and `/v1/ninfer/checkpoints`; request log schema 35; DFlash2 with
  7 draft tokens; two requests in flight; 131,072-token context. Fit, KV format and host budget are
  measured on hardware, not assumed from the Qwen3.8 profile.
- Reference sources: the shipped fork line is `alphastorm/ninfer` `main` (`ca4c3917`). Its
  `docs/durable/CONTRACTS.md` (K1–K7) and `INTEGRATION.md` record the contracts and the v0.13.0
  re-port that this program repeats on a newer base.

## Rulings

Cite these by number; they are not reopened inside a work package. A conflict a ruling does not
cover goes to the lead with the command output that shows it.

- **R1 Upstream ownership wins.** Keep upstream's scheduler, executor, session/context ownership,
  DFlash2/MTP, grammar and TOML configuration architecture. Re-express fork behaviour on top of
  them. Never resurrect a seam upstream deleted (for example `serve_options`, `program/transactions`,
  `prefix_identity`, the fork's `host_kv_store`/`state_store`).
- **R2 Custom tools.** Accept the `custom` tool kind with raw replay, as the fork does; stock Oh My
  Pi depends on it. Upstream's rejection is replaced.
- **R3 Lenient tool history.** Malformed historical function-call arguments stay lenient, as on
  the fork: ordered object arguments unchanged, empty raw text becomes `{}`, malformed or non-object
  raw text becomes `{"input": raw}`. Upstream `4461c9683`'s rejection is replaced; its vectors
  become lenient assertions.
- **R4 Request log schema 35** = upstream schema 33 fields plus provenance and structured request errors.
- **R5 Status endpoints.** `/v1/ninfer/status` schema 2 and `/v1/ninfer/checkpoints` stay; the
  product and its kits read them. Upstream's `/monitor/*` routes stay as they are.
- **R6 Configuration.** Upstream's TOML and CLI are the surface. The fork's K5 union maps onto it;
  product-only keys are added to upstream's schema; upstream spellings win where both exist.
- **R7 Pressure.** Upstream's pressure recovery stays. The fork's durable pressure-save contract is
  re-expressed on top of it in phase B, following the phase B design (WP-D).
- **R8 Internal contracts follow upstream `AGENTS.md`**: no compatibility aliases for replaced
  internal contracts. External contracts are the OpenAI/Anthropic protocols and the product
  contract above.
- **R9 Prefix-cache isolation.** Retained prefixes are never reused across principals: reuse is
  keyed by (scope, prefix identity). WP4 owns the scope fields and their propagation into prepared
  keys, WP3 sets them from principal and session, and WP6a enforces them where the runtime selects
  reuse.

## Work packages

One owner per file. Shared build manifests (`CMakeLists.txt`, any `*/CMakeLists.txt`,
`*sources.cmake`, `tests/**/*.cmake`) may be edited by any package only to register its own
files; the lead resolves overlaps at merge. A package that needs a change in another package's
files asks that owner or the lead, it does not edit them.

| WP | Phase | Exclusive files |
| --- | --- | --- |
| WP1 Infra | A | `Dockerfile`, `.dockerignore`, `.github/workflows/**`, `cmake/{BuildIdentity,verify_build_source,CudaDeterminism}.cmake`, `cmake/ninfer_build_info_config.h.in`, `include/ninfer/build_info.h`, `src/core/build_info.cpp`, `tools/{env,release,lifecycle}/**` (including the seccomp profile) |
| WP2 Config | A | `src/product/config/**`, `apps/serve/main.cpp` (sole editor), `src/serve/stop_event.*` |
| WP3 Serve | A | `src/serve/**` except WP2's and the phase B durable files (`session_checkpoint_*`, `automatic_checkpoint_queue.*`, `checkpoint_policy.h`, `checkpoint_identity.*`); `src/product/{logging,observations.cpp,statistics.*}` |
| WP4 Frontend | A | `src/models/common/qwen/frontend/**`, `src/models/common/frontend/**`, `src/text/**`, `third_party/xgrammar/**` |
| WP6a Engine stats | A | `src/runtime/engine/**`, `src/runtime/executor/**` (runtime statistics for status schema 2, GPU keep-warm, R9 enforcement in the runtime prefix index) |
| WP9 Harness | A | `tools/smoke/**`, `tools/bench/**` and their tests |
| WP-D Durability design | B design | `docs/durable/**` |
| WP5, WP6b, WP7, WP8 | B | assigned from the WP-D design; WP6b inherits `src/runtime/engine/**` after WP6a merges, WP8 inherits `src/models/qwen4/**`. Until WP6b starts, WP5 drafts `src/runtime/contract/durable_engine_api.h` and provides the store-owned current-generation guard and pinned reader (D3); WP6b inherits the header |
| WP3 (moved) | A | `src/core/sha256.*` (byte-identical fork port; phase B consumes it) |

Public headers under `include/ninfer/**` are lead-owned. Approved additive edits: WP4 adds
`ToolKind {Function, Custom}` with a `kind` member on the tool-call types,
`ContextCacheHints::{reuse_scope, shared_reuse_scope}`, and the fork's
`ToolCallParseFallbackReason::{SchemaMismatch, DuplicateParameter}` with the
`empty_arguments_omitted` counter in `types.h`; WP2 adds `EngineOptions::gpu_keep_warm_ms`; WP6a
adds `RuntimeStats::last_selected_reuse_path` to `observability/snapshot.h` and the `PrefixReusePath`
values `PrivateEndpoint`, `PrivateInputReplay`, `PrivateLongAnchor`, `SharedStablePrefix` to
`observability/execution.h` (status schema 2 serializes them with the fork's exact strings).
Anything else needs the lead. Upstream's model-level prefix store shares identity metadata only
(state and history are borrowed from the candidate checkpoint the runtime passes), so R9
enforcement in the runtime index is sufficient.

Grammar-failure isolation (F6) uses the existing zero-token terminal cancelled row at the execution
boundary, surfaced as `RequestError` `ConstraintDeadEnd`, for every model session; session and work
validators stay intact and no model's commit path gets a hook. WP4 no longer edits
`src/models/qwen4/**`.

Phase B design (#140) decisions D1–D4 are accepted as recommended. D2's condition: if WP8 cannot
prove the local transfer object's lifetime through cancel and teardown with the same bytes on both
routes, executor-submitted copies are chosen before the adapter lands.

Tests: a package owns the tests it adds or changes for its own files.

## Merge order and gates

- Branches are `rebase/qwen4-<wp>-<topic>`; each opens one pull request against
  `rebase/upstream-7475be95`, Conventional Commits title, squash-merged by the lead.
- Provider first: WP1 → WP2 → WP4 → WP6a → WP3 → WP9. A later package rebases onto the
  integration branch after each merge it depends on.
- **Tracer before parts.** Phase B parts are developed on branches but land only after the phase A
  tracer passes: an image built from this branch serves a stock Oh My Pi turn with Qwen4 through the
  product launcher on an `sm_120` GPU. Until hardware is free, the host-free tracer (CI image build,
  host tests, configuration check) gates phase A merges.
- **Two fix batches per pull request** after its first complete return. A third stops: ship the
  conservative behaviour at the last safe head and file the rest as an issue.

## Verification

Local, without a GPU: a linux/amd64 container from `nvidia/cuda:13.1.2-devel-ubuntu24.04` with
upstream's build dependencies plus ccache, git and the Python test packages, the worktree mounted at
`/src` and a build directory at `/build`:

```bash
cmake --preset rtx5090-dev -B /build/dev -DPython3_EXECUTABLE=/usr/bin/python3 \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_CUDA_COMPILER_LAUNCHER=ccache
cmake --build /build/dev -j3 --target <targets>
ctest --test-dir /build/dev -R <regex> --output-on-failure
```

Build only the targets your change needs and run host tests only; GPU tests need hardware. CI on
pushes to `rebase/**` arrives with WP1.
