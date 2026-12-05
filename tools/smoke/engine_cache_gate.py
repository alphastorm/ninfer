"""Bounded 32 GiB product-shape startup, C2 and idle-TTFT gate (stdlib only).

Run with a dedicated GPU and the candidate's Qwen4 TOML. Both arms start and stop an
owned server. Use a same-shape startup JSONL baseline if available; otherwise compare
with the keep-warm-off arm. Only allowlisted startup measurements enter the receipt.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import secrets
import statistics
import subprocess
import tempfile
import threading
import time
import urllib.request

if __package__:
    from . import qwen4, serve_process
else:
    import qwen4
    import serve_process

MIB = 1 << 20
SHAPE = {"max_context": 131072, "max_concurrency": 2, "context_capacity_mode": "auto",
         "speculative_backend": "dflash2", "speculative_draft_window": 7,
         "cuda_graph": True, "vision": True}
TUNING_FIELDS = ("kv_cache", "swa_kv_cache", "linear_state_dtype", "prefill_chunk", "proposal_head",
                 "speculative_length_policy")
GRAPH_FIELDS = ("rebuild_estimate_bytes", "calibration_increment_bytes",
                "calibration_peak_bytes", "rebuild_increment_bytes")
MINIMUM_HEADROOM_BYTES = 768 * MIB
MAXIMUM_HEADROOM_LOSS_BYTES = 32 * MIB
MAXIMUM_GRAPH_GROWTH_BYTES = 64 * MIB
BUDGET_FIELDS = ("limit_bytes", "minimum_runtime_reservation_bytes", "runtime_reservation_bytes",
                 "context_capacity_bytes", "minimum_context_capacity_bytes",
                 "available_after_startup_bytes", "retained_bytes")


class GateError(RuntimeError):
    """A stable, non-private failure reason safe to include in a receipt."""


def require(condition: bool, reason: str) -> None:
    if not condition:
        raise GateError(reason)


def startup_events(path: Path, *kinds: str) -> dict:
    events: dict[str, dict] = {}
    with path.open(encoding="utf-8") as log:
        for line in log:
            if not line.strip():
                continue
            record = json.loads(line)
            kind = record.get("event")
            if kind in kinds:
                require(kind not in events, "duplicate_" + kind)
                events[kind] = record
    for kind in kinds:
        require(kind in events, "missing_" + kind)
    return events


def startup_shape(record: dict) -> tuple[dict, dict]:
    engine = record["engine"]
    require(record["server"]["public_model_id"] == qwen4.MODEL_ID and
            record["artifact"]["size_bytes"] == qwen4.ARTIFACT["size_bytes"],
            "qwen4_startup_identity_missing")
    require(all(engine.get(key) == value for key, value in SHAPE.items()), "product_shape_changed")
    estimate = engine.get("context_token_capacity_estimate")
    require(type(estimate) is int and estimate >= SHAPE["max_context"], "logical_context_refused")
    ranks = record["resources"]["ranks"]
    require(len(ranks) == 1 and ranks[0]["rank"] == 0, "expected_one_device_rank")
    host_bytes = engine["context_cache"]["host_capacity_bytes"]
    require(type(host_bytes) is int and host_bytes >= 0, "host_pool_budget_missing")
    return ({key: engine[key] for key in (*SHAPE, *TUNING_FIELDS)} |
            {"host_cache_capacity_bytes": host_bytes}, ranks[0]["budget"])


def validate_startup(record: dict, baseline: dict, gpu_uuid: str) -> dict:
    shape, budget = startup_shape(record)
    baseline_shape, baseline_budget = startup_shape(baseline)
    require(shape == baseline_shape, "baseline_product_shape_changed")
    environment = record["environment"]
    require(environment.get("gpu_uuid", "").lower() == gpu_uuid.lower(), "selected_gpu_mismatch")
    total = environment.get("total_device_memory_bytes", 0)
    require(31 * 1024 * MIB <= total <= 32 * 1024 * MIB, "not_a_32_gib_device")
    # #385 consumes roughly 1.16 GiB per batch. A bounded 64 MiB margin admits the
    # ported routes' small retained footprint without admitting that failure class.
    graphs, baseline_graphs = budget.get("graph_calibration"), baseline_budget.get("graph_calibration")
    require(isinstance(graphs, dict) and isinstance(baseline_graphs, dict),
            "graph_calibration_metrics_missing")
    for field in GRAPH_FIELDS:
        value, ceiling = graphs.get(field), baseline_graphs.get(field)
        require(type(value) is int and type(ceiling) is int and ceiling >= 0,
                "graph_calibration_metrics_missing")
        require(0 <= value <= ceiling + MAXIMUM_GRAPH_GROWTH_BYTES,
                "cuda_graph_reservation_growth")
    require(any(baseline_graphs[field] > 0 for field in GRAPH_FIELDS),
            "baseline_graph_calibration_missing")
    require(0 < budget["limit_bytes"] <= total and
            0 < budget["runtime_reservation_bytes"] <= budget["limit_bytes"],
            "runtime_reservation_exceeds_device_budget")
    retained_delta = budget["retained_bytes"] - baseline_budget["retained_bytes"]
    require(retained_delta <= MAXIMUM_GRAPH_GROWTH_BYTES, "cuda_graph_reservation_growth")
    headroom = budget.get("available_after_startup_bytes")
    baseline_headroom = baseline_budget.get("available_after_startup_bytes")
    require(type(headroom) is int and type(baseline_headroom) is int,
            "startup_headroom_metrics_missing")
    require(headroom >= MINIMUM_HEADROOM_BYTES and
            headroom >= baseline_headroom - MAXIMUM_HEADROOM_LOSS_BYTES,
            "insufficient_startup_headroom")
    return {"engine": {**shape, "context_token_capacity_estimate":
                       record["engine"]["context_token_capacity_estimate"]},
            "budget": {key: budget[key] for key in BUDGET_FIELDS},
            "graph_calibration": {key: graphs[key] for key in GRAPH_FIELDS},
            "startup_gate": {
                "minimum_headroom_bytes": MINIMUM_HEADROOM_BYTES,
                "maximum_headroom_loss_bytes": MAXIMUM_HEADROOM_LOSS_BYTES,
                "maximum_graph_growth_bytes": MAXIMUM_GRAPH_GROWTH_BYTES,
                "baseline_headroom_bytes": baseline_headroom,
                "baseline_graph_bytes": {key: baseline_graphs[key] for key in GRAPH_FIELDS},
                "graph_deltas_bytes": {key: graphs[key] - baseline_graphs[key] for key in GRAPH_FIELDS},
                "retained_delta_bytes": retained_delta},
            "total_device_memory_bytes": total}


def metrics(base_url: str, key: str) -> dict[str, float]:
    request = urllib.request.Request(base_url + "/metrics", headers={"Authorization": "Bearer " + key})
    with urllib.request.urlopen(request, timeout=10) as response:
        text = response.read().decode()
    return {line.split()[0]: float(line.split()[1]) for line in text.splitlines()
            if line and not line.startswith("#") and "{" not in line}


def stream(base_url: str, key: str, label: str, *, outputs: int = 32, previous: str | None = None,
           store: bool = False, barrier: threading.Barrier | None = None) -> dict:
    # The first differing text precedes the long body, so repeated idle samples do not benchmark
    # an exact cached long prefix. Off/on arms use byte-identical inputs for each sample label.
    text = label + ": " + "Explain fair scheduling and independent cancellation. " * 256
    payload = {"model": qwen4.MODEL_ID, "input": text, "stream": True, "store": store,
               "reasoning": {"effort": qwen4.openai_effort("off")},
               "temperature": 0, "max_output_tokens": outputs,
               "prompt_cache_key": "engine-cache-gate-session"}
    if previous is not None:
        payload["previous_response_id"] = previous
    request = urllib.request.Request(base_url + "/v1/responses", data=json.dumps(payload).encode(),
                                     headers={"Authorization": "Bearer " + key,
                                              "Content-Type": "application/json"})
    if barrier is not None:
        barrier.wait(timeout=10)
    submitted = time.monotonic()
    first = None
    terminal = None
    hashes = {kind: hashlib.sha256() for kind in ("output_text", "reasoning_text")}
    with urllib.request.urlopen(request, timeout=180) as response:
        require(response.headers.get_content_type() == "text/event-stream", "not_an_sse_response")
        data = []
        for raw in response:
            line = raw.decode().rstrip("\r\n")
            if line.startswith("data:"):
                data.append(line[5:].lstrip())
            elif not line and data:
                encoded = "\n".join(data)
                data = []
                if encoded == "[DONE]":
                    break
                event = json.loads(encoded)
                kind = event.get("type", "")
                for channel, digest in hashes.items():
                    if kind == "response." + channel + ".delta" and event.get("delta"):
                        if first is None:
                            first = time.monotonic()
                        digest.update(event["delta"].encode())
                if kind in ("response.completed", "response.incomplete"):
                    terminal = event["response"]
                    break
                require(kind not in ("response.failed", "response.cancelled", "error"),
                        "generation_refused_or_failed")
    ended = time.monotonic()
    require(terminal is not None and first is not None, "stream_missing_output_or_terminal")
    usage = terminal.get("usage") or {}
    require(0 < usage.get("output_tokens", 0) <= outputs, "invalid_output_accounting")
    return {"label": label, "id": terminal["id"], "submitted_s": submitted, "first_output_s": first,
            "completed_s": ended, "ttft_s": first - submitted, "total_s": ended - submitted,
            "input_tokens": usage.get("input_tokens"), "output_tokens": usage["output_tokens"],
            "cached_tokens": (usage.get("input_tokens_details") or {}).get("cached_tokens", 0),
            **{channel + "_sha256": digest.hexdigest() for channel, digest in hashes.items()}}


def c2_siblings(base_url: str, key: str) -> dict:
    seed = stream(base_url, key, "fanout seed", store=True)
    before = metrics(base_url, key)
    barrier = threading.Barrier(2)
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        older = pool.submit(stream, base_url, key, "long sibling", outputs=192,
                            previous=seed["id"], store=True, barrier=barrier)
        younger = pool.submit(stream, base_url, key, "short sibling", outputs=48,
                              previous=seed["id"], store=True, barrier=barrier)
        short = younger.result()
        continued = stream(base_url, key, "continue short sibling", outputs=16,
                           previous=short["id"], store=True)
        long = older.result()
    after = metrics(base_url, key)
    rows = after["ninfer_decode_row_rounds_total"] - before["ninfer_decode_row_rounds_total"]
    rounds = after["ninfer_decode_rounds_total"] - before["ninfer_decode_rounds_total"]
    require(rows > rounds > 0, "no_multirow_decode")
    require(short["completed_s"] < long["completed_s"] and
            continued["submitted_s"] < long["completed_s"], "sibling_continuation_was_serialized")
    return {"decode_row_rounds": rows, "decode_rounds": rounds,
            "requests": [seed, long, short, continued]}


def run_arm(args: argparse.Namespace, baseline: dict | None, grace_ms: int, root: Path) -> tuple[dict, dict]:
    root.mkdir(mode=0o700)
    events = root / "requests.jsonl"
    key = secrets.token_urlsafe(24)
    base_url = "http://127.0.0.1:" + str(args.port)
    require("CUDA_VISIBLE_DEVICES" not in os.environ, "unexpected_cuda_device_mask")
    child_environment = dict(os.environ)
    child_environment["CUDA_DEVICE_ORDER"] = "PCI_BUS_ID"
    with tempfile.NamedTemporaryFile(mode="w", encoding="ascii", dir=root) as key_file, \
         (root / "server.log").open("wb") as log:
        key_file.write(key)
        key_file.flush()
        command = [str(args.binary), "--config", str(args.config), str(args.artifact),
                   "--host", "127.0.0.1", "--port", str(args.port),
                   "--api-key-file", key_file.name, "--model-id", qwen4.MODEL_ID,
                   "--device", str(args.device), "--preserve-thinking",
                   "--gpu-keep-warm-ms", str(grace_ms), "--request-log-jsonl", str(events)]
        process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT,
                                   start_new_session=True, env=child_environment)
        try:
            deadline = time.monotonic() + args.startup_timeout
            while time.monotonic() < deadline:
                require(process.poll() is None, "server_exited_during_startup")
                try:
                    with urllib.request.urlopen(base_url + "/health", timeout=1) as health:
                        if json.load(health) == {"status": "ok"}:
                            break
                except OSError:
                    pass
                time.sleep(0.25)
            else:
                raise GateError("startup_deadline_exceeded")
            observed = startup_events(events, "server_start", "startup_config")
            record = observed["server_start"]
            configuration = observed["startup_config"]["configuration"]
            require(configuration.get("engine.gpu_keep_warm") == grace_ms,
                    "keep_warm_configuration_not_attested")
            require(record["server"].get("default_preserve_thinking") is True,
                    "thinking_preservation_not_attested")
            startup = validate_startup(record, baseline if baseline is not None else record, args.gpu_uuid)
            stream(base_url, key, "prime clocks")
            samples = []
            for sample in range(args.samples):
                time.sleep(args.idle_seconds)
                samples.append(stream(base_url, key, "idle sample " + str(sample)))
            siblings = c2_siblings(base_url, key)
            require(metrics(base_url, key).get("ninfer_engine_ready") == 1, "engine_unavailable_after_c2")
            return {"gpu_keep_warm_ms": grace_ms, "startup": startup, "idle_ttft": samples,
                    "median_idle_ttft_s": statistics.median(item["ttft_s"] for item in samples),
                    "c2_siblings": siblings}, record
        finally:
            serve_process.stop(process, timeout=15)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--artifact", type=Path, required=True)
    parser.add_argument("--config", type=Path, required=True,
                        help="Qwen4 fit profile; probe supplies loopback binding and API key file")
    parser.add_argument("--baseline", type=Path, help="same-shape Serve request JSONL with one server_start")
    parser.add_argument("--gpu-uuid", required=True)
    parser.add_argument("--device", type=int, default=0)
    parser.add_argument("--port", type=int, default=18150)
    parser.add_argument("--idle-seconds", type=float, default=12)
    parser.add_argument("--samples", type=int, default=3)
    parser.add_argument("--startup-timeout", type=float, default=300)
    parser.add_argument("--work-dir", type=Path, required=True,
                        help="private scratch directory retaining server logs for diagnosis")
    parser.add_argument("--receipt", type=Path, required=True)
    args = parser.parse_args()
    require(1 <= args.port <= 65535, "invalid_loopback_port")
    require(args.samples > 0 and 9 <= args.idle_seconds < 60, "invalid_idle_measurement_bounds")
    receipt = {"artifact_type": "ninfer_engine_cache_gate", "schema_version": 2,
               "artifact": qwen4.ARTIFACT, "idle_seconds": args.idle_seconds, "arms": [], "passed": False}
    try:
        qwen4.verify_artifact(args.artifact)
        source, upstream = serve_process.binary_provenance(args.binary)
        receipt.update(source_commit=source, upstream_base_sha=upstream,
                       binary_sha256=qwen4.file_sha256(args.binary),
                       profile_file_sha256=qwen4.file_sha256(args.config))
        baseline = None
        if args.baseline is not None:
            baseline = startup_events(args.baseline, "server_start")["server_start"]
            receipt["baseline_sha256"] = qwen4.file_sha256(args.baseline)
        receipt["baseline"] = "recorded" if baseline is not None else "keep_warm_off_arm"
        args.work_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        for grace in (0, 60000):
            arm, record = run_arm(args, baseline, grace, args.work_dir / str(grace))
            receipt["arms"].append(arm)
            if baseline is None:
                baseline = record
        off, on = receipt["arms"]
        for cold, warm in zip(off["idle_ttft"], on["idle_ttft"], strict=True):
            require(all(cold[field] == warm[field] for field in
                        ("label", "input_tokens", "output_tokens",
                         "output_text_sha256", "reasoning_text_sha256")),
                    "keep_warm_changed_deterministic_outputs")
        receipt["median_idle_ttft_ratio_on_over_off"] = on["median_idle_ttft_s"] / off["median_idle_ttft_s"]
        receipt["passed"] = True
    except Exception as error:
        # Raw server/HTTP/OS diagnostics can contain paths, request text or credentials.
        receipt["failure"] = str(error) if isinstance(error, GateError) else type(error).__name__
    args.receipt.parent.mkdir(parents=True, exist_ok=True)
    args.receipt.write_text(json.dumps(receipt, indent=2) + "\n")
    print(json.dumps({"passed": receipt["passed"], "failure": receipt.get("failure"),
                      "median_idle_ttft_ratio_on_over_off": receipt.get("median_idle_ttft_ratio_on_over_off")}))
    return 0 if receipt["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
