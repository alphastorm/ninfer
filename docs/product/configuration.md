# RTX 5090 server configuration

Launch the Linux RTX 5090 server with `ninfer-serve [--config FILE] [model.ninfer] [options]`.
An all-CLI launch needs no TOML file. CLI values override [TOML](../../ninfer.example.toml).
Relative paths in TOML resolve from that file; relative CLI paths resolve from the working
directory. Upstream spellings are canonical; replaced fork spellings are not aliases. The
native RTX 4090 and RTX 3090 releases still use their shipped fork's configuration.

The tables cover the shipped RTX 5090 product arguments, the arguments added by the launchers,
and the remaining fork server options in the configuration union. **Phase A is for bring-up**:
leave out every Phase B setting, including explicit `false` and `0`. A valid Phase B assignment
from either source fails startup with `<key>: not available in this build`, before the artifact
or key file is opened. The public deployment requires Phase B.

## Process, listener and identity

| Product argv | Canonical argv | TOML key | Owner / phase |
| --- | --- | --- | --- |
| Positional `.ninfer` artifact | Same | `model.path` | Upstream / A |
| `--config FILE` | Same | — | Upstream / A |
| `--help`, `-h` | Same | — | Upstream / A |
| `--version` | Same, standalone; prints compiled build identity without startup | — | WP1/WP2 / A |
| `--host`, `--port` | Same | `server.host`, `server.port` | Upstream / A |
| `--model-id` | Same; use `q4-ninfer` for the product route | `server.model_id` | Upstream / A |
| `--api-key KEY` | Same | `server.api_key` | Upstream / A |
| `--api-key-file FILE` | Same | `server.api_key_file` | WP2 / A |
| `--binary-sha256`, `--artifact-sha256`, `--config-sha256` | Same; 64 lowercase hex digits each | `server.binary_sha256`, `server.artifact_sha256`, `server.config_sha256` | WP1 measures, WP2 parses, WP3 reports / A |
| `--deployment-profile NAME` | Same; `[A-Za-z0-9._-]{1,64}` | `server.deployment_profile` | WP2/WP3 / A |
| `--stop-event NAME` | Same; a valid named Windows event is accepted but not watched on Linux. Use `SIGTERM` for graceful shutdown. | `server.stop_event` | WP2 / A |
| `--cors` | Same (`--no-cors` disables) | `server.cors` | Upstream / A |
| `--max-request-mib N` | `--max-request-size SIZE` (for example, `384MiB`) | `server.max_request_size` | Upstream / A |
| `--response-store-max-records N` | Same | `server.responses.max_records` | Upstream / A |
| `--response-store-max-mib N` | `--response-store-max-size SIZE` | `server.responses.max_size` | Upstream / A |
| `--request-log-jsonl FILE` | Same | `logging.request_jsonl` | Upstream and WP3 / A |
| `--log-stats-interval-ms N` | `--stats-interval DURATION` (`0ms` disables) | `logging.stats_interval` | Upstream / A |
| `--log-level LEVEL` | Same | `logging.level` | Upstream / A |

Select only one key source per layer. The CLI can replace either TOML key source. Use
`--api-key-file` for deployments: a file of at most 4,096 bytes with one nonempty line and an
optional LF or CRLF terminator. The key and the key file's argument value are redacted from
startup output. The launcher measures the identities it supplies; setting a SHA flag is not an
independent server-side content check. The config digest covers the deployment configuration,
not necessarily a TOML file.

## Engine and generation

| Product argv | Canonical argv | TOML key | Owner / phase |
| --- | --- | --- | --- |
| `--device N` | Same; ordinal, not a GPU UUID | `engine.device` | Upstream / A |
| `--max-context N`, `--max-concurrency N` | Same | `engine.max_context`, `engine.max_concurrency` | Upstream / A |
| `--kv-capacity auto` | `--context-capacity auto` | `engine.context_capacity` | Upstream / A |
| `--kv-capacity N`, `--device-state-slots N` | `--context-capacity SIZE` is one shared Device State/KV budget, **not** a numeric rename or an independent slot count | `engine.context_capacity` | Upstream / A |
| `--admission-headroom-mib N` | `--memory-headroom SIZE` (for example, `768MiB`); serve minimum `256MiB`, upstream default `512MiB` | `engine.memory_headroom` | Upstream planning budget, WP2 serve floor / A |
| `--host-context-mib N` | `--host-cache-capacity SIZE`, preserving exact bytes (for example, `20867.734375MiB`) | `context_cache.host_capacity` | Upstream / A |
| `--no-prefix-reuse`, `--context-cost-presets FILE` | Same | `context_cache.prefix_reuse = false`, `context_cache.cost_presets` | Upstream / A |
| `--prefill-chunk N` | Same | `engine.prefill_chunk` | Upstream / A |
| `--kv-dtype TYPE` | Same; only upstream-supported representations | `engine.kv_dtype` | Upstream / A |
| `--max-pending-requests N`, `--pending-timeout-ms N` | `--max-pending-requests N`, `--pending-timeout DURATION` (for example, `180s`) | `engine.max_pending_requests`, `engine.pending_timeout` | Upstream / A |
| `--gpu-keep-warm-ms N` | Same; `0` disables (default) | `engine.gpu_keep_warm` (integer milliseconds or `ms`/`s` duration string) | WP2/WP6a / A |
| `--spec`, `--draft-tokens` | Same; Qwen4 profile selects `--spec dflash2 --draft-tokens 7` | `speculative.backend`, `speculative.draft_tokens` | Upstream / A |
| `--lm-head-draft` | `--proposal-head optimized` | `speculative.proposal_head = "optimized"` | Upstream / A |
| `--no-cuda-graph`, `--vision`, `--chat-template FILE` | Same | `engine.cuda_graph = false`, `model.vision`, `model.chat_template` | Upstream / A |
| `--media-cache-mib N`, `--media-live-mib N` | `--media-cache-capacity SIZE`, `--media-live-capacity SIZE` | `media.cache_capacity`, `media.live_capacity` | Upstream / A |
| `--media-preprocess-threads N` | Same for positive counts; `--media-preprocess-threads auto` replaces `0` | `media.preprocess_threads` | Upstream / A |
| `--default-max-tokens`, `--default-thinking-budget` | `--max-tokens`, `--thinking-budget` | `generation.max_tokens`, `generation.thinking_budget` | Upstream / A |
| `--no-thinking`, `--preserve-thinking` | Same | `generation.thinking = false`, `generation.preserve_thinking` | Upstream / A |
| `--temperature`, `--top-p`, `--top-k`, `--min-p`, `--presence-penalty`, `--frequency-penalty`, `--seed` | Same | `generation.sampling.{temperature,top_p,top_k,min_p,presence_penalty,frequency_penalty,seed}` | Upstream / A |
| `--greedy` | `--temperature 0` sets the startup default to greedy | `generation.sampling.temperature = 0` | Upstream / A |
| `--host-state-slots`, `--host-kv-mib` (older profiles) | No aliases; remeasure a shared `--host-cache-capacity SIZE` | `context_cache.host_capacity` | Upstream / A |
| `--max-private-continuations`, `--max-shared-prefixes`, `--max-long-anchors-per-continuation`, `--max-cache-markers-per-request` (older profiles) | No replacements; upstream owns resource retention | — | Not carried |
| `--fp32-head-logits`, `--prefill-stall-budget-ms`, `--decode-rounds-per-prefill`, `--kv-dtype rk4v4` | No replacements on this line | — | Not carried |

Where the CLI takes `SIZE`, use bytes or B/KiB/MiB/GiB. A TOML integer is bytes. Decimal sizes must
resolve to whole bytes; they are never rounded. Durations use integer milliseconds or `ms`/`s`
suffixes. Requalify Device and Host capacity for the Qwen4 artifact, including PLE placement;
the old model's KV and State allocations do not establish a valid new capacity.

## Durable session settings

| Product argv | Canonical argv | TOML key | Owner / phase |
| --- | --- | --- | --- |
| `--session-checkpoint-dir DIR` | Same; nonempty path | `server.checkpoints.directory` | Durable store / B |
| `--session-checkpoint-quota-mib N` | Same; positive integer MiB | `server.checkpoints.quota` | Durable store / B |
| `--session-checkpoint-staging-mib N` | Same; positive integer MiB | `server.checkpoints.staging_capacity` | Durable store / B |
| `--session-checkpoint-write-buffer-mib N` | Same; positive integer MiB | `server.checkpoints.write_buffer_capacity` | Durable store / B |
| `--session-checkpoint-min-tokens N` | Same; nonnegative token count | `server.checkpoints.min_tokens` | Autosave policy / B |
| Implicit automatic saves in the fork | `--session-checkpoint-autosave` or `--no-session-checkpoint-autosave` | `server.checkpoints.autosave` | Autosave policy / B |
| `--session-checkpoint-require-origin-auth` | Same (`--no-session-checkpoint-require-origin-auth` disables the requirement) | `server.checkpoints.require_origin_auth` | Origin authentication / B |
| Implicit pressure saves in the fork | `--session-checkpoint-pressure-save` or `--no-session-checkpoint-pressure-save` | `server.checkpoints.pressure_save` | Durable pressure policy / B |
| `--shutdown-report FILE` | Same | `server.shutdown_report` | Durable shutdown / B |

The checkpoint capacity keys in TOML use the standard byte quantities, not MiB integers.
For example, `--session-checkpoint-quota-mib 24576` is `server.checkpoints.quota = "24GiB"`.
The store requires an API key, all three measured SHA-256 identities, and enabled Host
context backing. Required origin authentication additionally needs a configured store and
a key of at least 32 bytes. Do not remove these controls to get a Phase A build into service.
