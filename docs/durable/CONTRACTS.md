# Durable checkpoint contracts K1–K7: Qwen4

**Phase B requirements, not features of upstream or of a bring-up build.** This is the
single-rank Linux RTX 5090 contract. The [shipped contract at `ca4c3917`](https://github.com/alphastorm/ninfer/blob/ca4c39179921e85defa9141db5fff7c2b05d7136/docs/durable/CONTRACTS.md)
continues to govern the other engine line. [QWEN4-DESIGN.md](QWEN4-DESIGN.md) identifies the
upstream source for each implementation seam, ownership, proof and decisions to ratify.
Requirements below apply to the proposed Qwen4 encodings; never read the older line through
an alias or advertise `durable-checkpoint` before the release gates pass.

| Version domain | Value |
|---|---|
| Outer session manifest / native set format | `3` / `ninfer-durable-checkpoint-set/1` |
| Architecture / native codec | `qwen4` / `qwen4-checkpoint-set/1` |
| Runtime fingerprint / frontend codecs | `2` / `qwen4-parser/1`, `qwen4-identity/1` |
| Responses snapshot / operation receipt | `ninfer-responses-cbor/1` / `ninfer-durable-operation/1` |

These versions are independent. Use release-isolated roots; retain old roots untouched for
rollback. No discovery, migration, quarantine or in-place rewrite of an incompatible generation.
An incompatible parent requires resending its transcript, not an invented Responses or native hit.

## K1 — authenticated checkpoint set

**Published bytes.** A session's only pointer is `current`: one generation name matching
`[a-z0-9][a-z0-9_-]{0,127}` and one LF. A native generation contains `manifest.json`,
`manifest.mac`, `checksums.json`, `responses.cbor`, `engine/index.cbor`, `engine/state/<id>.bin`
and `engine/kv/<pool-id>.bin` for each present pool. IDs in paths are canonical unsigned decimal.
Only these relative ASCII paths are legal. Reject empty/dot/parent components, aliases, absolute
paths, backslash, colon and NUL. Validate counts, ranges, products, sums and alignment *before*
allocating or reading; maximum manifest 16 MiB, 4,096 files, 1–64 native points; smaller configured
bounds still apply. Refuse the whole set rather than dropping points or truncating payloads.

Required manifest fields (reject duplicate and unknown keys):

| Fields | Validation |
|---|---|
| `artifact_type`, `schema_version` | `ninfer_session_checkpoint`, integer 3 |
| `session_sha256`, `generation`, `created_at_unix_ms` | exact requested digest, actual selected generation, uint64 (not a revision) |
| `runtime_fingerprint`, `latest_response_id`, `response_records` | complete trusted K2 match, bounded nonempty exact endpoint ID, exact decoded uint64 record count |
| `frontier_tokens`, `restored_tokens` | checked uint32; native `0 < restored_tokens <= frontier_tokens`; agree with actual native endpoint/statistics |
| `engine_payload_bytes`, `payload_bytes`, `files` | checked uint64 sum of `engine/` files including index, sum of all descriptors, path-sorted unique descriptors |
| `mode` | absent for native; only explicit value `responses_only` |

A descriptor is `{alignment,bytes,path,sha256}`: positive power-of-two uint32 alignment
(metadata 1), uint64 size, canonical path, 64 lowercase hex digits. `files` excludes manifest
and MAC. `checksums.json` is the canonical descriptor array excluding itself and those two files;
its own descriptor is in `files`. Never hash a file in place of the bytes actually delivered.

**Origin comes before trust.** The only pre-auth interpretation is a bounded top-level schema
integer `< 3`: refuse `incompatible_schema` without mutation, even with a wrong MAC. For schema
3 or newer, authenticate the exact bounded manifest bytes before interpreting paths, identities,
statistics or codec versions. Unknown authenticated schema/codec/layout is not corruption.

```
origin_key   = HMAC-SHA256(raw_configured_api_key, ASCII("ninfer-checkpoint-manifest-origin-v1"))
manifest.mac = lowercase_hex(HMAC-SHA256(origin_key, exact_manifest_bytes))
```

No terminal NUL in this domain; no LF in the 64-byte MAC. Use constant-time comparison.
After verification, parse with duplicate detection and require exact canonical re-encoding.
Canonical JSON: UTF-8 scalar values, no BOM, LF or insignificant whitespace, byte-sorted
unique ASCII keys, array order preserved, minimal int64/uint64 decimal, booleans and nullable
fields only as specified. No floats, `-0`, Unicode normalization or escaped slash. Escape
quote/backslash, use `\b\f\n\r\t` for those controls and lowercase `\u00xx` for other controls.
Do not MAC a parsed-and-reserialized replacement. The MAC is not encryption. Disk contents,
including the directory/pointer, are not callers or credentials.

New production saves always authenticate. Missing MAC under strict origin → `origin_required`;
MAC but no local key → `origin_key_unavailable`; mismatch with available key →
`origin_mac_mismatch`. Only the shipped generic non-strict native reader may label an origin
unauthenticated; this is **not** an option for the release profile or for any replay-only save
or load. Derived keys stay in process outside the root.

**Native index.** Definite-length CBOR; shortest integers, booleans, UTF-8 text, maps with
unique ASCII keys in byte order, arrays; no tags, indefinite items or floats. Descriptors hash
exact encoded bytes. Top-level keys: `format`, `architecture`, `native_codec`, `state_layout_sha256`,
`endpoint`, `points`, `identities`, `histories`, `states`, `pools`, `payloads`. `endpoint` selects
the one `continuation` for `latest_response_id`; other private points are `input_replay` or
`long_anchor`, origin `semantic` or `intermediate`. Table references are dense array indices,
not native handles. Require complete reachable tables (at least one identity and state).

| Table | Qwen4 record |
|---|---|
| `points` | `role`, `origin`, `main_frontier`, `rope_delta`, `identity`, `state`, `histories` (one `{frontier,history}` per pool in order). `mtp_frontier` present iff MTP is loaded; `ple_raw_tail` (two int32 tokens) present iff PLE is loaded. These are codec-specific keys, not additions to the outer manifest. |
| `identities` | `ledger` (int32 prefix tokens), `token_types` (uint8), `positions` (three int32 arrays), `execution_frontiers` (required empty), `vision_items`, `shortlist_tag` (two uint64). Equal frontier lengths. Rebuild and check exact prefix via the loaded domain; the digest alone never establishes identity. |
| `histories` | `pool`, `pages` (logical order, may share an immutable prefix), `committed_tokens` |
| `states` | `layout_sha256`, `payload`, `offset`, `bytes` |
| `pools` | `layout` (exact K2 pool), `pages` (each `{bytes,committed_tokens,offset,payload}`) |
| `payloads` | Path-sorted state/KV descriptors; exact match to manifest descriptors. No self-reference to the index. |

`main_frontier` is the count of **consumed** tokens, not the count of sampled tokens in a response.
Main history and identity cover exactly this point. When present, MTP history has
`mtp_frontier = max(main_frontier - 1, 0)`; it may legitimately have zero pages.
Preserve `rope_delta`, the PLE token pair (including the EOS seed for a short prefix), and the
sample-hidden field. No invented `tail_hidden_valid`, extra execution splits, separately
advancing DFlash frontier or DFlash paged pool. See [native inventory](QWEN4-DESIGN.md#native-inventory).
Refuse a point not demonstrably committed or not checkpointable (including partial vision).

Each vision item includes `modality` (`image`/`video`), positive int32 grid `temporal`,
`height`, `width`, uint64 `patch_begin`, `patch_count`, `content_sha256`, finite binary64
`timestamps_bits` as 16-digit lowercase hex words, ordered uint32 `{begin,count}` `token_spans`,
and, **only when present in the source identity**, `preparation_sha256`. Validate grids/spans and
vocabulary bounds against the loaded model. No patch tensors. The Responses snapshot retains
encoded media needed for replay; no external path is replay authority. Never drop an unsupported
modality to make validation pass.

Deduplicate immutable images and the logical pages reachable from retained private points.
Serialize shared content once at maximum required committed coverage; a shorter history retains
its own frontier. Reuse a record only with proved identical content/coverage. No overlapping
records, uncovered areas of a declared file, uninitialized/padded bytes, mutable suffixes,
addresses, process IDs, leases, C++ object images, table rows, epochs, speculative scratch,
heat or unrelated shared-cache entries on disk. Defined padding and uncommitted cells are zero.

**Replay-only survivor.** After individual DELETE, if the remaining lineage has no exportable
native endpoint, publish exactly `responses.cbor` and `checksums.json` plus manifest/MAC with
`mode:"responses_only"` and authenticated snapshot `replay_only:true`. Cross-check both markers;
absent mode/flag means native. `latest_response_id` names a survivor, not a synthetic native tag;
both frontier counts and engine bytes are zero. No Engine Reader, reclaim pin or native-hit
statistics. Preserve exact remaining records, including disk-only ones (K4). A subsequent
completed, stored turn may publish a new native generation.

## K2 — exact effective runtime fingerprint

`artifact_type="ninfer_session_checkpoint_runtime"`, `schema_version=2`; all objects below
are mandatory. Compare complete validated values after origin verification. Older identity,
different effective value, missing identity field or unsupported codec → incompatible, no import
or quarantine. No reinterpretation of a Qwen3.5 payload with Qwen4 identifiers.

| Object | Mandatory fields |
|---|---|
| `build` | `upstream_base_sha`, `patch_stack_sha`, `source_dirty`, `build_profile`, `build_type`, `binary_sha256`, `platform`, `cxx_compiler`, `cuda_compiler`, `cuda_toolkit`, `cuda_architecture` |
| `model` | `artifact_sha256`, `architecture`, `model_id` (release alias `q4-ninfer`), `weights_id` (immutable loaded binding) |
| `frontend` | `template_sha256`, `tokenizer_sha256`, `resources_sha256`, `vision_preprocessing` (digest or `disabled`), `parser_codec`, `identity_codec` |
| `native_layout` | `continuation_codec`, `state_bytes`, `state_layout_sha256`, `state_alignment`, `state_fields`, `draft_ring`, `pools` |
| `engine` | `max_context`, `context_capacity_bytes` (resolved single-rank Device context pool), `kv_dtype`, **`linear_state_dtype`** (`fp32`/`bf16`), `max_concurrency`, `prefill_chunk`, `speculative_backend`, `draft_window`, `length_policy`, `proposal_head`, `enable_vision`, `use_cuda_graph`, `fp32_head_logits` (false on this line) |
| `responses` | `codec` (exact K4 snapshot codec; not the model parser) |
| `deployment` | `profile`, `effective_config_sha256` |

Qwen4 field projection (proposed freeze, decision D1 in the design):

- `state_fields`: ordered semantic field records `{role,dtype,shape,layers,offset,layer_stride,bytes,alignment}`;
  shape is the four tensor axes in native order, `bytes` the tensor byte size per layer. Use
  distinct stable main/MTP QSA, GDN, PLE, sample, conditioning and draft-plane role strings
  [from the layout table](QWEN4-DESIGN.md#native-inventory), never a pointer, enum ordinal or
  free-form diagnostic label. `draft_ring` is `[]` or a singleton object array recording
  `{capacity,padded_capacity,layers,kv_heads,head_dim,storage_type,offset,bytes}` of the group.
  `state_layout_sha256` hashes canonical JSON of `{state_alignment,state_bytes,state_fields,draft_ring}`.
- Each ordered pool has `pool_id`, `name`, `storage_type`, `layers`, `tokens_per_page`,
  `kv_heads`, `head_dim`, `page_bytes`, `host_serialization_stride`, `alignment`, `planes`,
  `layout_sha256`. Planes in native order record `{role,layer,dtype,leading_extent,head_extent,
  tokens_per_row,offset,row_stride,head_stride,alignment}`. Roles: `key`, `value`,
  `key_scale`, `value_scale`, `index_key`. `layout_sha256` hashes canonical JSON of the
  pool object without that digest. Use the actual identical record layout on Host and Device;
  the wire record stride is `page_bytes`. All extents/counts/offsets are checked integers,
  not strings; wire byte order is little-endian for typed payloads.
- Hash effective data once at startup: full 40-lowercase-hex commit IDs, lowercase SHA-256,
  stable enum names, actual resolved settings, clean known build, loaded template/tokenizer and
  artifact bytes, backend and pool inventory. Reject unknown/dirty/incomplete production inputs.
  Never reopen a template filename or rehash a model per save. Store compares all fields;
  Engine independently compares its native/engine/frontend subset to loaded state, never to a
  second manifest-supplied authority.
- `effective_config_sha256 = SHA256(canonical_json({engine,frontend,model,native_layout,responses}))`.
  The full config digest is separate startup provenance. Operational knobs (PLE weight
  placement, Host capacity and budgets, staging, quota, retries, timeouts, retention, keep-warm,
  paths, credentials, device UUID/ordinal) do not enter this projection. No disk input can relax
  admission. Do **not** rename the fork's `kv_capacity` token count to a byte quantity or use
  `context_token_capacity_estimate` as measured capacity (`src/runtime/engine/engine.cpp:253-275`).

## K3 — Engine, Session and publication

The internal `CheckpointEngineAccess` mediates; no public export/import API. The Session, not a
fork-style `Program`, owns checkpoint handles, source pins, frontiers and import reservations.
The rank program executes physical copies; ResourceManager decides which owner may be released.
Proposed method boundaries and worker scheduling are in [the design](QWEN4-DESIGN.md#transaction-boundaries).

1. **Name the last stored endpoint.** Capture an owning epoch token before restore I/O;
   submission advances epoch, not the committed tag. Capture publication order from the
   submitted handle. Native completion makes a candidate, then `response_stored` after HTTP
   storage (outside the Responses mutex) may promote it in monotonic order. A late older
   handler, cancel, abandonment, or `store:false` never consumes or supersedes the last
   acknowledged owner. Superseded owners lose durable names, not legitimate independent
   cache references. Retire gates only when no owner, request, operation or token needs them.
2. **Export** exact `(session_digest,expected_tag)` and capture its epoch. No native owner →
   `session_not_indexed`; different resident endpoint → stale `tag_mismatch`. At a safe worker
   boundary acquire an immutable lease over *all* selected points and covered replicas;
   preallocate retirement before pinning. Transfer/hash/write off the execution lock with bounded
   staging. `Writer.write_file(path,offset,total_bytes,bytes,alignment)` owns queued chunks
   before returning; contiguous ordered complete coverage, stable descriptor, actual written
   bytes hashed, `finish()` drains off-lock. Never re-resolve live handles off-worker.
   On success, failure or cancel retire accepted transfers before releasing pins once on the
   worker. Wake admission on retirement, not on a claim that the file was saved.
3. **Publish** only the final `current` replace+sync under the same per-session gate as epoch
   changes. Recheck tag and captured epoch under that gate. Never hold a catalog lock on
   entry or enqueue/wait for worker work while inside. A stale export cannot invoke the
   callback. Callback error is not success. Engine `exported` is not a save acknowledgement.
4. **Prepare import** only after bounded auth, complete fingerprint, target/endpoint and policy
   checks. Return move-only reservation or typed refusal. Restore to fresh **Host-only** state,
   inactive histories, pages, identity and checkpoint slots; no Device allocations until normal
   binding. Reader matches authenticated descriptors (including digest and alignment), hashes
   actual delivered bytes, verifies sizes and complete single-pass coverage/no in-flight writes.
   `failure_reason` distinguishes transient I/O from verified size/digest mismatch. A separate
   non-reserving `validate` reads all bytes, checks shape/frontiers, and publishes nothing.
   A new pass needs a fresh reader of the *same pinned generation*.
5. **Commit/abort.** Prepare all ResourceManager adoption/index/replacement capacity first.
   Under the gate recheck epoch, policy, no conflicting live or waiting binding. Commit adopts
   every native handle and publishes with fresh local publication order or adopts none.
   No fallible operation after native publication. Abort is idempotent, including destruction,
   waits for outstanding consumers and releases unpublished reservations. `cache_disabled`
   covers startup warm-up, disabled cache, request opting out of reuse; disk cannot override
   any of these. Only non-Responses callers may compose prepare+commit without K4's guard.
6. **Pressure and export-space discipline.** Use upstream demand, quotes and rights, not an
   independent victim scheduler. Protect named owners unless every victim has K7 settlement.
   `Settled(None)` means *claimed* coverage: a trusted store oracle must supply an authenticated
   native, same-tag reader, byte/shape validation of that **victim**, and a fresh check that its
   generation, index length/digest and tag are still current through the destructive worker
   turn. Keep pins during release; a missing oracle, replay-only reader, oracle error, obsolete
   proof or `covers()` alone grants no unrelated reclaim. Import requires byte proof for every
   unrelated named victim; it cannot invoke the pressure-abandon exception to fit itself.
   `Pending` defers. Neither it nor `Settled(non-None)` grants release. On a settled refusal,
   independently verified exact current coverage can still justify lossless release; without
   it, protect the endpoint rather than waiting for a save that is no longer pending.
   Only a receipted `Abandoned(non-None)` authorizes pressure-only loss. Every handler must
   implement the nonblocking `allows_pressure_loss()` check: the worker checks it at
   consumption before using any abandonment. The whole closure must settle before any release.
7. **Bounded space recovery.** Check limits before touching residency. Reserve all Host
   destinations before copying. Try lossless replicas, then only on explicit/final save allow
   proven, inactive, revocable unrelated owners, then ordinarily revocable cache against the
   residual measured Host deficit. Freeze candidate membership; run at most `2+V+C` Host
   prepares for `V` durable candidates and `C` ordinary cursor entries. Reprepare only after
   actual arena progress; contiguity-only miss allows lossless cleanup and at most one positive-
   progress reprepare, never destructive reclaim. Exclude selected/exported, active, pending
   binding/waiting, leased and paused sources. Keep proof readers through the **entire** enclosing
   store save, including quota work, so it cannot evict the generation which justified its own
   reclaim. Automatic/survivor saves cannot byte-prove unrelated owners; no recursion on an
   outer pressure plan. On exhausted Host deficit/fragmentation, use one immutable Device-staged
   export through the bounded pinned window; return identical index/payloads. Busy pins defer,
   they are not an eviction grant.
8. Final save latches no-loss **before** enumerating the session list, revoking even unused
   ready loss grants. It freezes that list, drains the asynchronous coordinator, saves synchronously
   and retries only capacity refusals once **if the first pass actually published a save**.
   Account each session by its final result, including exceptions; an unsaved turn fails Stop
   closed. A refusal may not move `current` or erase a DELETE survivor merely to meet quota.

## K4 — Responses restore and isolation

Extend the existing bounded `OpenAIResponsesStore`, not an independent durable conversation
database (`src/serve/openai_responses_store.h:21-74`). The snapshot is a parent-before-child
context DAG plus exact addressable records, authenticated target digest and explicit latest ID.
Bound IDs, nodes, turns, bytes, tool and media data. Reject cycles, dangling context references,
duplicate IDs and wrong session. Preserve shared parents, typed function/custom calls and raw
arguments, input items, response envelope, encoded media, instructions as stored and
`preserve_thinking` null/false/true. A previously deleted public ID need not remain addressable
to retain its descendants' context. Publication orders from different processes are incomparable.

**Namespace is supplied by the authenticated request, never by disk.** Named private scope
`http:<session_sha256>` must match exactly (absent matches absent). Authenticated shared scope
`principal:` + lowercase SHA256(`ASCII("ninfer:api_principal:v1") || NUL || raw_api_key`)
permits shared-stable/tool-prefix fanout within the principal, not private continuation reuse.
These immutable scopes are independent of mutable `session_key`. Authenticated unnamed requests
still have principal scope; anonymous requests do not. A raw `prompt_cache_key` is never a path
or authority: derived session digest is SHA256(`ASCII("ninfer:prompt_cache_key:v1") || NUL ||
UTF8(key)`), only in authenticated context, and conflicting explicit selectors are rejected.
Never log or persist raw selector/key material. `store:false` preserves matching scopes but
disables session-index updates and durable publication. Foreign get/delete/list/parent/restore
is indistinguishable from missing, including on a cache/disk miss.

**Atomic restore.** Capture per-session Responses revision guard, active-publication guard and
Engine epoch *before* I/O (publication tracking covers submission through store or abandonment).
Authenticate/read and prepare native import outside the Responses mutex. Under the mutex check
no active publication, unchanged revision, required ID present, compatible live endpoint, no
missing target live records or foreign collision. Fully build replacement records/DAG/LRU and
accounting; no unrelated Responses eviction for space. Commit prepared Engine transaction
under mutex; worker must never call back into Responses or wait on this mutex. Only no-throw
swaps follow success. Any precommit failure leaves the target's old DAG and native endpoint
authoritative. Free revision guards once nothing refers to them. Save/publication waits use
events, not guesses. An authenticated replay-only restore uses the same checks and replacement
but never imports native state; subsequent parent request replays the retained transcript.

**DELETE.** Prebuild the surviving lineage from RAM **and disk**, serialize with same-session
publication, durably publish the appropriate native or replay-only replacement *before* erasing
the selected RAM entry or acknowledging. Delete the whole session only when neither tier has
survivors. Preserve other leaves and descendants; authorized individual DELETE remains HTTP 200.
If durable publication fails, no success or loss of survivors. Do not recreate deleted public IDs
from retained context nodes.

## K5 — map settings by meaning, not spelling

The line's configuration reference is `docs/product/configuration.md` (phase A configuration
package); it owns parsing, CLI names, defaults and diagnostics. No new aliases here. Upstream
schema: `src/product/config/schema.cpp:13-67,99-120`. Examples of effective translations:

| Fork setting or unit | Qwen4 line |
|---|---|
| KV token capacity / device State slots | `engine.context_capacity` / `--context-capacity` = **bytes** shared by State + KV or `auto`; calibrate from native geometry. No token/slot alias. |
| Host State slots + Host KV MiB / `--host-context-mib` | `context_cache.host_capacity` / `--host-cache-capacity`: bytes shared by State/KV/in-flight. Convert quantities, don't relabel numbers. |
| Native admission floor / retention-slot limits | `engine.memory_headroom` / `--memory-headroom SIZE` is a planning allowance, **not** an equivalent admission floor (serve minimum 256 MiB, default 512 MiB). Upstream retention/admission policy; no slot flags. |
| Context, prefill, concurrency, graph, KV | `engine.max_context`, `.prefill_chunk`, `.max_concurrency`, `.cuda_graph`, `.kv_dtype`; also `.linear_state_dtype`, `.ple_placement` |
| Draft backend, K, optimized proposal | `speculative.backend`, `.draft_tokens`, `.proposal_head`, `.length_policy`; `--proposal-head optimized`, not a second fork flag |
| Prefix reuse/costs, template, vision | `context_cache.prefix_reuse`, `.cost_presets`; `model.chat_template`, `.vision` |
| Responses MiB; pending/log milliseconds | `server.responses.max_records`, `.max_size` (bytes); `engine.max_pending_requests`, `.pending_timeout`, `logging.stats_interval` (durations) |
| Session directory; quota/staging/write-buffer MiB | `[server.checkpoints] directory` (nonempty path), `quota`, `staging_capacity`, `write_buffer_capacity` (positive bytes, integer bytes or B/KiB/MiB/GiB). The three `--session-checkpoint-*-mib` flags still take **integer MiB**, not bytes. Fork defaults 64 GiB, 256 MiB, 6 GiB respectively are **budget inputs**, not a fit result. |
| Session checkpoint threshold and policies | `[server.checkpoints] min_tokens` (uint32, including zero; shipped threshold 32,768), `autosave`, `require_origin_auth`, `pressure_save` (booleans). No retry timing controls. |
| Full artifact/binary/config digest, profile, API key/file, keep-warm | `server.{artifact_sha256,binary_sha256,config_sha256,deployment_profile,api_key,api_key_file}` and `engine.gpu_keep_warm`; one effective key source. Full config receipt is not K2's effective projection. `server.shutdown_report` is the phase B report. |

Phase A refuses **any explicit phase B assignment**, even false or zero; omit the fields rather
than implying a working store. In phase B a configured root requires a key, known binary/artifact/
config digests, enabled cache and nonzero Host backing. Strict origin additionally requires root
and ≥32 key bytes. The released profile requires authenticated origin, pressure saves and final
save; missing prerequisites refuse startup, not silent degradation. A configured `server.stop_event`
is not watched on Linux; use SIGTERM for graceful shutdown. No Windows native admission override,
Qwen3.x tuning, rk4v4 port, or UUID-as-ordinal option.

## K6 — POSIX durable I/O

Treat the configured root as an anchored directory capability. Open components relative to
pinned parent fds, no symlink traversal, regular files only, exclusive staging, checked sizes,
complete short writes, handle EINTR/deferred close errors. Renames, quarantine and removal
must stay within those parents. Removal may unlink a final symlink itself, never follow it;
absent → missing, uncertain errors fail. Pin accepted reads until all writes to caller buffers
retire. Fail usage scans closed; never estimate a missing candidate size as zero.

1. Create a unique staging generation on the same filesystem. Stage and hash exact payloads,
   checksums, manifest and MAC; `finish()` off-lock. `fsync` every file and required nested
   directory bottom-up; rename completed generation, fsync parent.
2. Write/fsync temporary `current`. Only under K3 publication guard replace `current` atomically
   and fsync session directory and newly created ancestors. Only now acknowledge `dir_sync:"fsync"`.
   Before the pointer-rename attempt, failure means old pointer unchanged; remove temp and
   orphan staged generation. Once attempted, a rename/sync error is unacknowledged and may be
   ambiguous: keep candidate, reconcile actual pointer, never claim rollback. Post-ack GC is
   best-effort and cannot revoke an acknowledged save.
3. Protect pinned generations from quota/GC; perform no-follow, same-filesystem tombstone
   operations and parent sync for deletions. Quarantine **only** the corrupt generation with
   an identity recheck, never a concurrent newer current. POSIX `ENOSPC`/`EDQUOT` at create,
   write, close, fsync or rename → `capacity` (409); configured quota refusal → `quota`.
4. Use the selected Linux read queue anchored at configured root; unavailable backend →
   `io_unavailable`, no silent fallback or skipped verification. For io_uring preallocate the
   completion handle before visibility. On fatal failure retract unconsumed submissions
   (single submitter/no SQPOLL), cancel/drain every accepted original and its cancel CQE.
   Cancel completion or close alone is **not** retirement. Retain destinations until original
   completion; for unaccountable/undrainable I/O fail-stop rather than unwind live buffers
   (shipped drain deadline 30 s). This contract does not qualify another platform or a filesystem
   without directory-fsync semantics.

## K7 — outcomes, retries and truthful receipts

| Operation | States |
|---|---|
| Store load | `available`, `missing`, `incompatible`, `corrupt`, `unavailable` |
| Export | `exported`, `refused`, `stale` |
| Prepare / commit | `prepared` / `imported`, or `capacity_refused`, `corrupt`, `identity_mismatch`, `policy_disabled`, `unavailable` |
| Non-reserving validation | `validated`, `unavailable`, `corrupt`, `identity_mismatch` |

| Reasons (stable snake_case; `none` only on success) | Disposition |
|---|---|
| `store_disabled`, `cache_disabled`, `origin_required`, `unsupported_codec` | No mutation; policy/capability change. |
| `incompatible_schema`, `fingerprint_mismatch`, `tag_mismatch` | Incompatible/stale, not corruption; clean client replay. |
| `stale_publication`, `stale_revision`, `transaction_busy` | Preserve authority; no optimistic publication. |
| `no_session_records`, `empty_tag`, `session_not_indexed`, `required_response_missing` | Missing; no absence retry loop. |
| `origin_mac_mismatch`, `invalid_manifest`, `invalid_index`, `payload_size_mismatch`, `payload_digest_mismatch` | Abort; only established integrity failure can quarantine. |
| `metadata_limit`, `staging_limit`, `capacity`, `quota`, `foreign_session_collision` | Refuse; no partial import or unrelated DAG eviction. |
| `origin_key_unavailable`, `io_unavailable`, `durability_unsupported`, `cancelled` | Preserve generation; propagate the typed cause, never turn transient read failure into corruption. |

Bounded automatic/pressure retries: six retry rearms per completed turn, retry after matching
actual progress or 1 s from refusal, not every notification. Engine/admission or successful
storage changes can rearm `capacity`; Engine/HTTP publication rearms races/transaction busy,
successful storage changes rearm `io_unavailable` and cached `quota`. A quota wait behind
generation pins has no timer or loss budget: retry on an observed pin release or storage
change. An explicit native save that settles pending work wakes admission after updating
the matching answer. This wake buys no retry; release still requires exact proof.
External disk reclamation alone has no notification. A new completed turn resets budget.
Pressure busy (`transaction_busy` or `capacity` behind a leased image) has no budget/window,
attempts ≥100 ms apart; still-publishing
HTTP waits only for publication progress. Either resets the persistent window, not spent budget.
Other retryable pressure refusals use six rearms or 10 s of consecutive persistent refusal.
Automatic alone has no window; exhaustion waits for a new turn, promotion, or (for capacity)
a successful storage change. Promotion of a tagged automatic entry retains spent *persistent*
rearms, not automatic busy rearms; an untagged first run remains pending. At the
64-producer bound, a settled turn has no slot: retain its answer and spent-receipt veto
with the weak native turn, not with the producer. Retirement or supersession drops the
old turn; a same-turn installation change preserves only its receipt charge, never a grant.
If the table cannot admit a victim, or pressure saves are disabled, there is no pending
producer: require exact current coverage or protect the victim.
This includes a cached save whose proof fails verification: reserve its replacement slot
before returning pending, otherwise protect that victim until the next reusable-slot edge.
Classify it even when another victim in its closure is still pending. Stop
refuses new producer work (`cancelled`); it does not promise a future retry or permit loss.
Never synchronously invoke a save on the Engine worker. A completion wakeup cannot count as
observed progress or arm its own retry.

The handler’s optional terminal revision changes on facts that can supersede a terminal
refusal: a storage commit, erase or actual quota/space recovery; the first reusable slot
in a previously full producer table (including retirement); reconciliation confirming an
unacknowledged pointer after directory sync; or Responses publication (including LRU
eviction and restore). Each such transition advances the revision and wakes admission
directly, without waiting for a coordinator turn. Reconciliation in any operation, even
a refused restore or save, counts once per previously uncertain pointer; loss of verified
proof also changes the revision. Neither is a storage retry credit. Reclaiming pre-existing
bytes (including individual unlinks before a failed GC) is storage progress. A refused
writer can credit independent bytes freed beyond its retained output; it cannot pay for a
probe by recycling its own or another writer's unselected output. An independent collector
can return those bytes to the store. One transaction coalesces its disk changes.
Neither an ordinary reader pin nor a terminal failure itself changes the revision. A
settled capacity or I/O refusal gets one save probe per observed storage change, not per
Engine lease return, notification or producer-slot release. Without a revision, use the notification epoch.
Replacing the handler or oracle invalidates retained refusals regardless of revision.

At the budget or window limit, try an already-signalled recovery before granting loss; do not
reset the spent budget. If progress keeps arriving through that final attempt, protect the
endpoint instead of retrying indefinitely. Record **one** pressure abandonment receipt *before*
loss becomes visible. Invoke the callback outside the coordinator lock, then recheck the turn,
Stop and matching progress. A signal that overtakes the receipt withdraws it: never grant loss
on that stale receipt. A failed or unacknowledged delivery spends the turn's receipt but grants
no loss. Later matching storage progress buys a bounded save opportunity, never a second receipt.
An in-place same-tag native import inherits the turn, not a fresh receipt. An import with no
live native predecessor for that turn, and any consultation without a native witness,
can only save or provide exact proof; neither may issue or consume a loss receipt. Under persistent
`io_unavailable` it stays resident until exact proof exists or it is natively retired; an
admission needing its resources can return `Overloaded`. HTTP ordering is not a native promotion.
Retain the turn's terminal/abandoned answer; never report abandonment as a saved copy.
During drain, pressure consultation refuses `cancelled`; final save runs synchronously.
Successful coverage still requires K3 victim proof.

`ninfer-durable-operation/1`: required `operation` (`save`/`restore`/`pressure`), `state`, `reason`,
`committed`, `origin` (`authenticated`/`unauthenticated`/`not_checked`), unsigned `frontier_tokens`,
`restored_tokens`, `payload_bytes`, `points`, `states`, `pages`. `committed:true` means published
`exported` or `imported` with `none` and all applicable gates satisfied. Successful save requires
`dir_sync:"fsync"`; omit it on failure, restore or abandonment. Replay-only restore reports
`replay_only:true`, zero native statistics, no reclaim authority. Abandonment: `state:abandoned`,
non-`none` last reason, false, `not_checked`, zero statistics, unsigned `attempts`, `elapsed_ms`,
`abandoned_total`, `limit` = `budget`/`window`/`deferral_refused`. When reclaim was considered,
retain `prepare_attempts`, `reclaimed_owners`, `reclaim_declined`, `reclaimed_cache_steps`,
`reclaimed_host_bytes` even on refusal/fallback; bytes are **measured released arena bytes**, not
quoted page totals. No keys, raw IDs, transcripts, paths or host identifiers in receipts.
Status schema 2 and request log schema 35 remain separate; neither counter movement nor an
Engine export proves durable publication.
