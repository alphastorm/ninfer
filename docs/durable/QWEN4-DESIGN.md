# Restoring a Qwen4 Responses session after restart

**Design for phase B; no support or fit is claimed by this document.** Success is a new
server process answering `previous_response_id` from the authenticated DAG **and** adopting
its matching native continuation. A transcript replay, a `/status` field, or a file that
exists does not prove this. [K1–K7](CONTRACTS.md) specify the wire and failure contracts.
Scope and rulings R1, R5–R8 are in [INTEGRATION.md](../../INTEGRATION.md). Only the local
single-rank Qwen4 generation engine is in scope; no distributed or scoring codec.

Source coordinates below refer to [upstream `7475be95`](https://github.com/Neroued/ninfer/tree/7475be956c7e6e59875a955f49117318944a9d96),
not to line numbers after porting. Code in the *Proposed* interfaces is a contract, not an
existing API. Fork test and fix references refer to [the predecessor](https://github.com/alphastorm/ninfer/tree/ca4c39179921e85defa9141db5fff7c2b05d7136).

## Native inventory

Start from the **selected execution plan**, not the component directory. The artifact carries
both draft families; `src/models/qwen4/config.cpp:194-224` selects one by `LoadOptions`.
`src/models/qwen4/program/planning.cpp:16-28` builds State and main QSA, then a second QSA
only for MTP. `src/models/qwen4/session/planning.cpp:22-55` converts that exact layout into
rank records and numbered pools; `src/models/qwen4/session/session.cpp:35-42` names the pools.

| Active backend | State additions | Paged pools / committed frontier |
|---|---|---|
| None | No draft state | `0 main` / `F` |
| MTP | Conditioning + MTP QSA tail and coordinates | `0 main` / `F`; `1 mtp` / `max(F−1,0)` |
| DFlash2 (release: K=7) | Draft sliding-window cyclic KV in State | `0 main` / `F`; **no** MTP history, and no DFlash paged pool |

One StateImage per retained image, not one per field or per point. Stable semantic names
below are K2 `role` values; preserve builder order (including absent groups), actual shapes,
layers, dtype, byte offset, field extent, layer stride and alignment. Builder layout and
validation: `src/core/state_image.cpp:26-56,63-84`. Persist only initialized committed cells;
generate zero padding in the stream, not by dumping unused backing.

| K2 role | Per-image contents | Source |
|---|---|---|
| `gdn_conv`, `gdn_recurrent` | BF16 convolution `[conv_channels, conv_width−1]` and recurrence `[key_dim,value_dim,value_heads]` per GDN layer. Only recurrence uses resolved `linear_state_dtype`. | `src/models/qwen4/state/state_image.cpp:4-12`; `src/core/linear_attention_state.cpp:7-22` |
| `main_qsa_raw`, `main_qsa_coordinates` | BF16 `[index_key_width,compression−1]` and three int32 block/RoPE coordinates per main QSA layer. This live tail is **not** the compressed index page. | `src/models/qwen4/state/state_image.cpp:13-20,46-54` |
| `ple_history` | When PLE is loaded, one BF16 `[residual_width,history_columns]` convolution history. The two raw token IDs are separate point metadata. | `src/models/qwen4/state/state_image.cpp:21-25`; `src/models/qwen4/state/continuation.h:9-14`; `src/models/qwen4/session/session.cpp:281-299` |
| `sample_hidden` | BF16 main hidden vector; capture committed sampling state, not the pending output buffer. | `src/models/qwen4/state/state_image.cpp:25,65-71`; `src/models/qwen4/program/execution.cpp:424-456`; `src/models/qwen4/program/commit.cpp:204-212` |
| `mtp_conditioning`, `mtp_qsa_raw`, `mtp_qsa_coordinates` | Only with MTP: one BF16 residual-width conditioning vector; one layer of raw QSA and int32 coordinates at MTP coverage. Do not serialize row-local speculative repair buffers. | `src/models/qwen4/state/state_image.cpp:26-30,56-59`; `src/models/qwen4/program/commit.cpp:39-48,81-88,108-122` |
| `draft_key`, `draft_value` (and `draft_key_scale`, `draft_value_scale` **only if planned**) | DFlash2's actual cyclic field group: layer/head/width, capacity vs padded capacity and storage, retained in physical ring order. Take only the valid suffix of consumed positions `[max(0,F−capacity),F)` at its ring slots. Never serialize graph scratch, padded lanes, or replaced suffix guesses. | `src/models/qwen4/state/state_image.cpp:31-38`; `src/core/cyclic_kv_cache.cpp:44-72`; `src/models/qwen4/program/dflash.cpp:130-148,150-199`; `src/models/qwen4/program/commit.cpp:181-186,202-212` |

**Pages are not a rectangular K/V tensor.** For each QSA layer the ordered planes are K, V,
optional K/V scale planes, then BF16 compressed index K. This is true for the one-layer MTP
pool too (`src/models/qwen4/state/kv_cache.cpp:4-29,36-47`). Each 64-token page plane is
`[feature,row,head]`; strides and padding are planned per plane. A prefix of `c` columns exposes
`floor(c/tokens_per_row)` rows **per head**, not `ceil`, including when `c` is the maximum of
several retained prefix lengths (`src/core/paged_kv_geometry.h:11-54`;
`src/core/paged_kv_geometry.cpp:25-49`). Stream the initialized runs with zero fill elsewhere.
A writer appending to the same page must not race a bulk copy of its mutable suffix.

**What is a point?** `ContextSnapshot<ContinuationMetadata>` owns a checkpoint reference
to the StateImage, ordered `HistoryPrefix` references and the exact `PrefixRef`
(`src/models/common/context/snapshot.h:29-52,80-100`). Qwen4 reserves identity/record before
detaching, retains each pool to its own frontier, freezes the image, and publishes the record
(`src/models/qwen4/session/checkpoints.cpp:9-48`). Semantic/intermediate captures, shared
references and field-group copy also exist (`src/models/qwen4/session/checkpoints.cpp:69-104,
205-244,269-309`); a shared prefix in the cache is not permission to export unrelated sessions.
Walk the named owner's endpoint, retained input/rewrite and long-anchor points, not every
directory handle or every ancestor in the shared prefix index.

`F = metadata.main_frontier`, not response length. `ContinuationMetadata` contains **only**
`main_frontier`, `rope_delta`, optional `ple_raw_tail[2]`, optional `mtp_frontier`
(`src/models/qwen4/state/continuation.h:9-18`). Root begins with `{eos,eos}` when PLE is
enabled; a binding can replace the snapshot's `rope_delta` with its **new** prompt's delta
(`src/models/qwen4/session/context_execution.cpp:39-60`). Export the captured value, let normal
binding apply the new one. Main consumes the previous sample anchor and accepted draft prefix,
not the correction/bonus it has just sampled (`src/models/qwen4/session/commit.cpp:226-252`).
`prepare_commit` updates the two raw IDs from **consumed** inputs and commits per-pool coverage;
Session adopts only after ordered commit (`src/models/qwen4/session/session.cpp:281-307`;
`src/models/qwen4/session/commit.cpp:114-132,249-259`). Validate PLE pair against consumed IDs
and seed, not just its length. DFlash2 append uses accepted counts; there is no independent
Qwen3.5-style `dflash_context_frontier` to save or repair.

**Exact identity without a surviving request.** A checkpoint does not own a `RequestLedger`;
that ledger borrows input and accumulates accepted output (`src/models/common/context/request_ledger.h:12-34,50-63`).
`PrefixRef` pins the semantic endpoint; existing public operations match/intern it, not a
general export of the original sequence (`src/models/common/context/prefix.h:69-94,117-151`).
Add a bounded root-to-endpoint visitor in PrefixStore for tokens, three coordinates, types and
ordered media events. Import rebuilds an unpublished prefix under the trusted loaded identity
domain, recomputes shortlist and checks exact content. Qwen4 supplies that domain, vocabulary
and vision checkpoint boundaries (`src/models/qwen4/session/request.cpp:7-22,49-81,94-109`).
Include grid, patch range, content digest, finite timestamp bits, spans and optional preparation
digest exactly as in `src/models/common/frontend/media.h:27-53` and
`src/models/common/context/prefix.cpp:32-60,69-79`. Prefix domain is a representation key,
**not** an authenticated principal. The Responses snapshot, not PrefixStore, provides replay
media. Refuse incomplete identities rather than reconstructing them from rendered text.

## Transaction boundaries

The service owns disk, auth, Responses and the final acknowledgement. Engine owns admission,
durable owner/tag and publication order; Session owns semantic checkpoint records and their
directory transactions; the local rank owns backing. In upstream, `Engine::Impl` selects typed
generation/scoring cores (`src/runtime/engine/engine.cpp:180-226`); Session is constructed
beside the executor which owns the rank worker (`src/runtime/engine/prepared_startup.inl:206-218`).
Qwen4 rank `Resources` allocates Device context, pinned Host context, views/tables, and the two
migration paths (`src/models/qwen4/program/resources.cpp:19-51`). Giving the store a Program
pointer or a range into a live row would break this boundary.

**Proposed calls** (names describe minimum internal interfaces; types containing pins or
reservations are owning and move-only unless a shared immutable pin is explicitly stated):

| Boundary | Caller → provider and result |
|---|---|
| Startup | Service → Engine `checkpoint_layout()` / `frontend_identity()` → immutable K2 values from the finalized Session plan / phase A `qwen::Frontend::loaded_identity()` (`const LoadedFrontendIdentity&`). Do not use the existing `frontend.identity()` owner token (`src/runtime/engine/engine.cpp:201-210`). Cache once. Engine exposes these through internal friendship only. No public persistence dispatcher; other architectures return unsupported. |
| Generations | Service → Engine `session_epoch(digest)` → token retaining that digest's gate. Engine `export_session(digest,expected_tag,writer,limits)` → staged stats, captured epoch, any victim proof pins; `publish_export(digest,tag,epoch,replace_sync)` → saved/stale/unavailable. `response_stored(digest,tag)` finalizes an eligible candidate. |
| Native export | Engine worker → Session `prepare_checkpoint_export(points,limits,route)` → refusal or lease (frozen index plan + immutable sources); `write(writer)` streams from that lease. `route` selects Host-first or one permitted Device-staged fallback, not an independent codec. |
| Validation/import | Engine → Session `validate_checkpoint_import(set,reader,limits)` (non-reserving); `prepare_checkpoint_import(set,reader,limits)` → unpublished reservation; `commit_import(reservation)` → preallocated native handles, or abort. `CheckpointEngineAccess::prepare_import(target,reader,active_fingerprint,stats,limits)` wraps this in an epoch-bound Engine transaction for K4; non-Responses convenience path still requires authenticated full identity. |
| Generic native codec | Session → common context: describe `DurableNativeLayout`, enumerate retained snapshots with encoded model metadata, prepare pinned read spans or reserved Host write spans; validate/decode K1 tables and identity; verify every descriptor before publishing. Qwen4 owns metadata validation/field visibility; common codec owns IDs, dedup, range ordering, plane coverage and initialized representation. Neither chooses eviction victims or receives HTTP names. |
| Physical transfers | At successful local startup, bind a rank-owned transfer capability to Session before moving the worker into LocalExecutor (`src/runtime/engine/prepared_startup.inl:119-134,206-218`). Per operation it produces a scoped transfer object from checked record bindings, with bounded copy window, dedicated transfer stream/fence and pinned staging. It can read only leased ranges or fill only unpublished destinations. No `ContextRange` from disk; no pointer in a distributed work packet. Tear it down after all lease retirements, before backing. |
| Pressure | Engine installs `PressureCheckpointHandler` (enqueue/consult settled answers), separately `ReclaimableSessionOracle::pin_recoverable(digest,tag)` → pinned authenticated native reader or absent. Reader offers `file_descriptor`, exact-delivery `verify_complete`, typed `failure_reason`, and `fresh_reader` of same generation. `checkpoint_progress` counts real progress; `notify_checkpoint_progress` only wakes the worker. |

**Save sequence.** A request submission/finish/import increments a process-local capture epoch
under the same per-session gate. Keep the old durable name until *both* native completion and
that response's successful HTTP publication, then promote monotonically. This is additional to
upstream's `finish` updating its newest session hint (`src/runtime/engine/context_cache/resource_manager.h:584-605`)
and Engine publishing native finish (`src/runtime/engine/engine_requests.inl:553-561,585-608`).
Never let a newer pending turn move the old acknowledged source destructively. A writer acquires
the exact `(digest,tag,epoch)` plus checkpoint leases, immutable image reads and per-pool
coverage-qualified page reads under worker serialization. Pinned identities/copy descriptors
are all it receives; no future consultation of mutable Session, directory, or rank scratch.
`src/models/common/context/directory/state.cpp:50-59` enforces immutable images;
`src/models/common/context/directory/pages.cpp:198-220` distinguishes a covered Host replica
from a protected Device prefix. Widen protection only for the cells actually serialized.

Result-ready is **not** transfer retirement: upstream separates ordered commit, result-ready and
device-retired (`src/runtime/executor/local_executor.h:87-103,158-181`); Qwen4 stores the result
then completes context only at retirement (`src/models/qwen4/session/session.cpp:487-527`).
Order copy after last producer; retain ownership through last consumer on **all** exits. Prepare
the retirement command/node before taking a lease. Hash/finish writes off-worker. Worker retires
once and advances actual progress; catalog thread stages/fsyncs prior to taking the gate. The
only disk work inside the gate is replacing/syncing `current`. A stale result never changes
`current`; partial fsync failures follow K6, not an assumed rollback.

**Restore sequence.** Capture K4 revision + epoch before disk lookup. Outside the Responses
mutex, check K1/K2, required ID, DAG and native set, then bound demand against actual context
metadata/Host record capacity. Reserve all IDs, **Host-only** records, histories, checkpoint
slots, prefix references, accounting and eventual index capacity. Import cannot simply call an
upstream Device-destination allocator: the existing State API distinguishes logical destinations,
initialized content and Host binding, while the page API distinguishes reserved destinations,
published transfers and actual column coverage (`src/models/common/context/directory/state.h:188-235`;
`src/models/common/context/directory/pages.h:209-240`). Add a bulk private Host-initialization path
in these owners; reserved readers/writers and initialized-but-unindexed records must not become
admission candidates. Prepare a complete replacement/undo owner before fill. Read checked
segments into the true destination, retire I/O, verify the same bytes, then build every snapshot.

In K4's guarded native commit, recheck epoch, scopes, committed tag/freshness and nonconflicting
bindings. Install all new private points under an already reserved ResourceManager owner with
fresh monotonic order; publish no partial prefixes/handles on refusal. Normal binding later
builds histories and restores Host state (`src/models/qwen4/session/context_execution.cpp:75-106`;
`src/models/qwen4/session/context.cpp:348-385,399-408`). Use an explicit prepared adoption,
not an assumption that upstream `adopt/publish/finish` is allocation-free. No throw after native
publish, only a no-throw Responses swap. Abort/destruction drains outstanding I/O even on stop.

## Pressure: add a save gate, not another scheduler

R7 keeps the upstream sequence: evaluate demand, reclaim weighted groups with revocation
rights, demote if useful, revoke/replay a paused snapshot or pause a resident if needed.
`src/runtime/engine/engine_schedule.inl:320-382,393-505` and
`src/runtime/engine/context_cache/resource_manager.h:703-723,1038-1096,1173-1215` are the
decision points. Qwen4 computes **physical** closures/footprints, not a sum of handle sizes
(`src/models/qwen4/session/reclaim.cpp:201-251,404-451`). KeepDevice, HostSnapshot and
ReleaseAndReplay are real and different (`src/models/qwen4/session/checkpoints.cpp:312-388`).

1. Within each already selected **whole** destructive plan, identify named durable owners of
   affected handles (including host victims of demotion). Enforce the gate before *first*
   mutation: regular release (`src/runtime/engine/context_cache/resource_manager.h:1184-1215,2051-2067`), capture preparation erasing victims
   (`src/models/qwen4/session/checkpoints.cpp:112-136`), pause (`src/runtime/engine/engine_schedule.inl:446-488`),
   transferable bindings/retired points (`src/runtime/engine/engine_schedule.inl:756-795,817-825`),
   and any new import/export reclaim. Preserve already committed named points rather than
   letting a same-session Move consume them before HTTP acknowledgement. Lossless demotion of
   a still-recoverable RAM replica is not disappearance of its owner.
2. `Pending` returns **deferred**, not blocked/impossible, no partial consumption and no
   worker-side wait on HTTP or a disk writer. Replan against live rights/cursor after wake.
   Never hit the isolated-request fatal path just because an export is in flight
   (`src/runtime/engine/engine_schedule.inl:622-653,854-870`). An unfinished paused request
   can replay; native finish awaiting HTTP is a publication wait; an abandoned HTTP turn
   never licenses replacing its predecessor.
3. For `Settled(None)` obtain the *victim's* same-tag native generation, compare active K2,
   byte-validate all payloads/metadata, then re-pin/recheck current generation + index
   length/hash. Carry generation/reader pins through the eviction. A generation pin prevents
   GC but does **not** mean current: use a scoped current-generation guard that excludes a
   concurrent pointer replace/delete during the short destructive turn; acquire multiple
   guards in stable digest order, nonblocking on worker, replan on contention. Refused proof
   leaves victim resident, no success or import claimed. Replay-only is never proof. A
   terminal `Settled(reason)` in the *pressure* path is an acknowledged loss under K7, not
   the import/export reclaim oracle. No oracle → no cross-session durable reclaim.
4. Store proof/queue inspection and payload hashing run outside worker/Responses mutex.
   Re-enter worker with immutable proof result and recheck native rights and physical quote;
   stale/no-positive closure declines. Keep protected export points, active and binding
   owners and waiting sources out. Preserve upstream `may_revoke` constraints
   (`src/runtime/engine/context_cache/resource_manager.h:1290-1303`). No nested pressure
   reclaim from saving an outer victim. Lossless Host replica cleanup already has exclusions
   (`src/models/qwen4/session/reclaim.cpp:620-660`); measure actual released bytes. If Host
   cannot fit/contiguity fails, **one** Device-staged prepare leases the original immutable
   images/pages; do not require a duplicate Host image. Same output bytes, no in-place move
   or demotion of pinned data, safe COW forks. Distinguish this temporary pin from real
   persistent capacity failure.
5. Preserve cause-specific retries, coalescing, multi-victim answers, pre-settlement loss
   receipt and synchronous final-save drain exactly as K3/K7. Never self-trigger a retry by
   notifying the worker about a refusal. Quota retirement during the enclosing store operation
   may not revoke pins used to make its space.

**Boundary admission.** Upstream polls first, advances a service owner, considers restoration,
reserves resident units, then admits fresh work from pending scan
(`src/runtime/engine/engine_schedule.inl:1186-1259,1358-1413`); a poll can itself submit
pending maintenance/releases (`src/models/qwen4/session/session.cpp:460-473`).
Proposed worker command queue makes a held FIFO prepare eligible at the **next conflict-free
poll/retirement boundary**. Before the next conflicting capture/bind/pause/reclaim/maintenance
starts, serve it or return a typed real refusal. Gate starts at the actual admission sites,
including work initiated by polling, not only at the top of `begin_cycle`. Allow existing
transactions, their required follow-on batches, published-response notifications, retirement,
finish and cancellation to progress. Impossible/failed/stopping commands fail and release
their waits. A full queue may not starve the work that would retire its first lease. No global
barrier for an entire disk write; resident work with independent coverage may run.

After a genuine lease retirement or context boundary, wake the same upstream scan so an
eligible waiting fresh request is reconsidered. A logical `Pending` answer blocks conflicting
destruction, **not** an already-prepared capture or urgent restore needed to make progress.
The fork fixes `5bb218003`, `e18ea68c0`, `bdc665a33`, `9dd6091c9`, `611e4821a`, `9c6394077`,
`3b576af88`, `cff77cd96`, `6602c9fa7`, `8b3f498f9` are regression inputs: retain fairness,
empty-resume replay, exact publication/retirement, no-spin and bounded loss; do **not** copy
their rotated-window counters, old ownership scheduler, standby-pin retry or Program transactions.

## Responses and origin

Upstream's mutex protects bounded records/LRU/shared context refcounts, not native resources
(`src/serve/openai_responses_store.h:21-74`; `src/serve/openai_responses_store.cpp:89-159,164-249`).
Parent lookup/flatten and `preserve_thinking` inheritance are in
`src/serve/openai_responses_state.cpp:145-192`; both streaming and non-streaming completion
store records, and get/delete/input-items/cancel address IDs
(`src/serve/openai_responses_http.cpp:94,241-252,348,492,564-615`). The pre-routing credential
check (`src/serve/http_server.cpp:358-369`) authenticates the caller, not checkpoint contents.

Use the existing scoped phase A store for *all* those operations and the same principal/private
scope when attaching restored native points. No shadow session table. A failed RAM lookup may
restore only the caller's namespace, never perform a global search for a parent ID. Hold a
per-session publication guard from before submission through either no-store/abandon or store
commit. Both HTTP paths call `response_stored` only after store `put` and unlocking. Save snapshots
retain the exact records, latest ID, context DAG, revision and submitted handle's publication
order, not just flattened text. Disk verifies K1 domain-separated MAC before trusting a single
payload descriptor and K2 before exposing a reader. Scopes and revision/epoch/proofs are runtime
authority, not authenticated manifest fields that grant access.

Use K4's guard/prebuild/Engine commit/swap for native restore, guard/prebuild/swap only for
authenticated replay-only. Keep revisions only while a record, active publication or operation
needs one. During DELETE perform bulk survivor staging outside the mutex, then recheck the same
revision and generation under the publication guard before final pointer replace; only erase
the old record/ack after durable publication. Across a post-rename fsync failure do not acknowledge
or destructively “undo” the observed pointer. Never enter the store catalog with an Engine gate
held if the catalog can enter that gate; no catalog lock while waiting on worker and no callbacks
into Responses from that worker (including proof, statistics or pressure). Verify with a barrier
between native commit and no-throw DAG swap, not a sleep.

## Package ownership and landing

Proposed **exclusive edit sets**, after phase A owners land. Names of new files below are
reservations, not claims about upstream. Each package registers only its own targets in the
shared manifests under the integration rule. Provider interfaces stay disabled in service until
the complete path is enabled; never fake a working callback to land an intermediate branch.

| Package | Files and tests | Provides / consumes |
|---|---|---|
| **WP7 Generic native codec** | `src/models/common/context/**`; new value/stream headers `src/runtime/contract/{durable_checkpoint_set,continuation_checkpoint,runtime_fingerprint}.h`; new `tests/models/common/context/test_durable_*` | K1 table/metadata codec, bounded stream/reader/writer contract, pinned immutable export plans, typed Host-only provisional fill/abort/validation, exact prefix visit/rebuild. Consumes existing directory/record storage and the phase A hash primitive; no Qwen4 geometry decisions. |
| **WP8 Qwen4 adapter** | `src/models/qwen4/**` after frontend hook lands; `tests/models/qwen4/test_durable_*`, `tests/models/qwen4/run_durable_restart.py` | Loaded `DurableNativeLayout`, model metadata/visibility validation, Session export/prepare/validate/commit/abort, scoped rank transfer for actual records; consumes WP7. Owns selection of Main/MTP/ring semantics, not byte hashing or store I/O. |
| **WP6b EngineCheckpoint** | `src/runtime/engine/**` after stats land; `include/ninfer/engine.h` (friendship only); new `src/runtime/contract/durable_engine_api.h`; `tests/runtime/test_durable_*` | Per-session epochs/ownership, adapter, scheduling boundary, resource proof and admission gates, oracle/pressure interfaces; consumes WP8. Wire local Session/rank transfer binding at construction, without changing distributed protocol or leaking raw rank resources. No other package edits these files. |
| **WP5 DurableStore + final integration** | `src/serve/session_checkpoint_*`, `automatic_checkpoint_queue.*`, `checkpoint_identity.*`, `checkpoint_policy.h` (all under `src/serve/`); new `src/runtime/contract/checkpoint_io.*`, `src/runtime/platform/linux/*checkpoint*`, `src/core/io/durable_file*`; `tests/{fixtures/durable/**,io/test_durable_file*,test_*checkpoint*,test_durable_contracts.py,test_durable_responses*}` excluding other packages' directories | Schema 3, K2 assembly, Responses-CBOR, auth, anchored POSIX reader/writer, quota/GC, pressure coordination, receipts, final save/drain. Consumes WP6b; actual registration, K4 guards and phase B configuration enablement are part of this same integration PR, **not** a fifth unowned step. |

Final integration PR has **distinct path owners**: existing Serve owner supplies changes to
`src/serve/{http_server.*,generation_service.*,openai_responses_*}` and its other phase A route/
status files; Config owner supplies `src/product/config/**`, `apps/serve/main.cpp` and
`docs/product/configuration.md`; Harness owner supplies `tools/smoke/**` and its smoke tests.
They contribute those changes to WP5; the store implementer does not edit their files.
Keep the phase A loaded frontend identity and common hash primitive single-source (no second
SHA-256 in the codec). If the chosen binding needs a new executor method or any file outside
this map, return to the owner/lead before editing. The startup attach/stop integration points
are `apps/serve/main.cpp:60-89,92-106`; `src/serve/http_server.cpp:195-199,454-477`.

**Merge order:** phase A host gates → real stock-client phase A tracer on target hardware →
WP7 (synthetic directory→bytes→fresh Host directory tracer) → WP8 (actual Session/rank
restart) → WP6b (gated native owner under contention) → WP5 (actual HTTP+disk+Engine).
Development can overlap against the agreed interfaces. A package's synthetic check does
not discharge a later real transfer, publication, or hardware gate. Only the lead lands;
no public durability capability on the strength of a docs PR.

## Budget before enabling the store

Use measured peaks for the **same** image/artifact/placement and concurrent paths. The PLE
weight table is immutable, bound by model identity, never per-session payload. The upstream
example estimates ~10.7 GiB Host for it (`examples/configs/rtx5090-qwen4-35b-a3b.toml:3-5,13-19`);
use `Table::memory_bytes(rows*packed_row_bytes + metadata)` and actual selected placement
(`src/models/qwen4/ple/host/table.cpp:14-31,39-53`; `src/models/qwen4/startup.cpp:26-39,59-96`).
Auto first tries Device for resident weights, then Host, then Disk. Explicit Host is not permission
to fall back. The upstream Host PLE admission reserve is 8 GiB, deducted **once**
(`src/models/qwen4/ple/placement.h:9-19`; `src/models/qwen4/ple/placement.cpp:8-16`).

| Resource | Count/measurable input |
|---|---|
| Non-store Host plan | Resident/Host weights and pending PLE table, Host or Disk lookup buffers, double upload/prepare slots, optional Host expert work, Media live payloads and Vision staging, pinned ingress/egress/mappings, metadata and interpreter/serve RSS. Separate already materialized bytes from future charges (`src/models/qwen4/program/planning.cpp:118-152,196-222`; `src/product/config/schema.cpp:69-76`). |
| Host context | Pinned arena shared by State, KV and in-flight records, **not** separate caches. Explicit bytes or upstream default `8 GiB + 8*image_bytes` on this target (`src/models/common/context/storage.cpp:57-71`; `src/models/qwen4/program/resources.cpp:19-46`). Re-use it for imported state; do not double charge used records *and* the whole arena. Track live, reserved, releasable contiguous space and blocked pins separately. |
| Incremental store | Bound simultaneous pinned D2H/H2D staging windows, pending writes up to write-buffer cap, index/manifest/Responses encoding, old + prebuilt new DAG, verifier/read queue bounce buffers, protected/pending metadata and overlap with C2 inference/final save. Count queue-owned bytes until retired even after producer returns; cap shared staging rather than multiplying a per-save limit by unbounded jobs. Disk quota is **not RAM**. |
| Device | Weights by actual placement, fixed buffers/graphs, workspace/vision, resolved context bytes (= K2), shared main/optional MTP pages, live/COW StateImages incl. ring, residency prolonged by export. `src/models/qwen4/program/planning.cpp:190-203,225-245`; stream chunks, never reserve another full image solely to export. |

For startup, reserve the *additional* simultaneous checkpoint peak before selecting capacities/
PLE placement; if over the actual process/container or pinned-memory offer, refuse the profile.
For qualification record cgroup limit/high-water, ordinary and pinned Host peaks, available
system RAM/reserve, Device high-water, actual layout bytes and largest successful import/export
at pressure. Distinguish startup from 2-turn steady-state, forced Device-staged save and Stop.
An example TOML, artifact size, arithmetic or another lane's Host MiB cannot prove fit.

## Verification contracts (planned, not results)

**Host-free of model/GPU.** Run these cases with bounded real file I/O and deterministic
directory/worker schedules. Names in the first column are predecessor tests to port by
observable behaviour, not instructions to reinstate their fake `Program` types.

| Predecessor tests under `tests/` | Red condition / acceptance on this line |
|---|---|
| `test_durable_contracts.py`, `test_durable_contract_headers.cpp`, `models/common/context/test_checkpoint_codec.cpp` | Independent canonical JSON/HMAC known answers; only `<3` schema-refusal bypasses MAC; malformed index, preallocation bounds/overflow, digest vs typed I/O; authenticated different dtype/plane/codec refuses before any native allocation. |
| `io/test_durable_file.cpp`, `test_io_uring_checkpoint_{backend,read_queue}.cpp`, `test_session_checkpoint_{store,export}.cpp` | Real POSIX staging root, partial write/close/sync faults, before/after pointer replacement, quota/full filesystem, confined path swap, pinned GC, changed delivered bytes, delayed original CQE/cancel. Kill/reopen at publication barriers: only old/new **complete** generation, no false ack. A skipped io_uring facility test is not a pass. |
| `test_engine_checkpoint_{control,adapter}.cpp`, `runtime/test_export_state.cpp`, `runtime/test_engine_core.cpp`, `runtime/test_scheduler.cpp`, `test_recovery_loss.cpp` | Simulate release while a reader borrows, fork vs move, D2H/Host equivalence, busy prepare under repeated capture/bind/maintenance, fresh admission after retirement, replay from empty snapshot, isolated invalid proof/no spin, cancellation/drain. Cover every destructive entry, not only `commit_release`. |
| `test_automatic_checkpoint_queue.cpp`, `test_checkpoint_policy.cpp`, `test_session_checkpoint_service.cpp` | Driven clock: cause-specific retries, no self-wake, persistent→busy→persistent budget/window, partial multi-victim settlement, saved proof becomes stale, wrong victim, loss receipt before visibility, full table, stop during callback. |
| `test_openai_responses_store.cpp`, `test_session_checkpoint_service.cpp` | Authenticated same/cross session and principal (including siblings/shared fanout), store:false, raw custom tool, tri-state thinking, encoded media, DELETE native endpoint with disk-only survivors; pause between guard and commit, collide IDs or replace live endpoint. Every refusal leaves authoritative DAG/target native state unchanged. |
| New common codec + model metadata fixtures | Actually round-trip a multi-point shared page and different-length prefixes in fresh directory storage; `c=1,3,4,63,64,65` across page boundaries, optional scale/index planes and nonzero old suffix, short EOS-seeded PLE, one-token MTP, ring wrap. Staging smaller than payload, equal Host/Device logical transcripts, allocation failure at every prepare step, no leaked reservations. Hardware-free fixtures cannot prove DMA. |

**Dedicated GPU gates, in order.** Use the exact Qwen4 artifact identified in INTEGRATION.md.
Run under isolated release roots and strict origin; keep receipt hashes/counts, no transcript or
secret in public evidence.

1. **WP8 two processes, native G1/G2.** Adapt `tests/models/qwen3_5/{run_checkpoint_restart.py,
   test_checkpoint_restart.cpp}` (in particular export→different PID→restore parity and leak
   checks at `test_checkpoint_restart.cpp:438-445,488-526,549-560`). Freeze a deterministic
   greedy workload/backend, geometry and batch path. Compare actual endpoint identity, per-field
   committed bytes/coverage, selected frontier and next generated IDs/bytes with uninterrupted
   reference at the same boundary. Exercise text and image, tool rewrite/input anchor, forks
   sharing a page, partial QSA blocks, PLE split, DFlash2 K=7 across ring wrap/partially
   accepted draft, separate MTP one-token/long histories, no-spec baseline. Wrong backend,
   dtype or layout must refuse, not run a parity comparison between different math paths.
2. **WP6b under C2 contention.** Port `tests/models/qwen3_5/{test_checkpoint_reclaim_real.cpp,
   test_engine_durable_pressure_real.cpp,test_engine_preemption_real.cpp}` alongside upstream
   `tests/models/qwen4/{test_reclaim_real.cpp,test_dflash2_real.cpp}`. Fill/fragment Host
   arena, hold export while sibling appends/forks; exercise non-full/fully covered replicas,
   measured deficit, exactly one staged fallback, stale-current oracle, pause/replay,
   competing fresh request/expiry, cancellation and terminal stop. Require either actual later
   successful decode/admission or explicit classified refusal, never “not hung yet”.
3. **WP5 full product restore.** Port `tests/test_serve_restore_real.py`,
   `tests/test_serve_shutdown_capacity_real.py` and `tests/test_session_checkpoint_service_real.cpp`.
   Send real stock-client image/tool turns; save, stop/restart and continue by ID with verified
   native hit. Check wrong key/session, failed restore, stored siblings, replay-only DELETE
   restart, pointer/receipt agreement, staleness race, pressure-success-and-proof vs intentional
   loss/abandonment and Stop. Exercise 131,072 context and two requests in flight, DFlash2 K=7,
   under the actual chosen Host/staging budget. Capture status schema 2, log schema 35,
   fsync receipt and memory peaks alongside the on-disk fingerprint. Test blocked `io_uring`
   policy as refusal; do not silently change filesystem/read mode for a green run.

## Decisions for the release lead

| Decision | Alternatives | Recommendation and consequence |
|---|---|---|
| **D1 — Qwen4 identity freeze** | Derive a token capacity estimate or bind resolved Device context bytes; hash-only geometry or include descriptors and digest. | Use K1/K2 as written: new Qwen4 native/parser/identity IDs, explicit typed State fields/ring/planes/PLE metadata, actual byte capacity and resolved length policy. Pin measured Device bytes in the released profile if auto varies across restart. Retain outer schema 3/fingerprint 2 with exact comparison and isolated roots; do not migrate old generations. Freeze descriptor keys/roles with a golden vector before WP7 lands. |
| **D2 — byte-transfer ownership** | Route every chunk as an executor frame, or prepare a local lease-scoped transfer object at startup. | Use the latter on single rank: dedicated bounded staging/fence owned with rank backing, no generic distributed work ABI. WP8 must prove lifetime through cancel/teardown and same bytes on both routes; if it cannot, choose executor-submitted copies **before** accepting the adapter, not a raw pointer escape. |
| **D3 — current-generation proof** | Byte-validate under Engine serialization (simpler but stalls decode), or validate off-worker and re-attest the exact pinned current generation/rights at destructive commit. | Use the latter. Require barrier tests for replace/DELETE vs reclaim and catalog/Responses lock inversion; if freshness cannot be attested, preserve victim and return capacity/deferred. Never turn a cached success flag into proof. |
| **D4 — final integration ownership and budget** | Transfer existing Serve/Config/Harness paths outright to WP5 or retain their owners as contributors to its PR; guess static memory caps or freeze them from fit evidence. | Retain phase A owners for the named paths, WP5 owns integration and readiness. Decide actual Host PLE placement/arena/staging/write caps from the GPU gates, not the prior lane. Keep bring-up builds without durability out of public release until they pass. |
