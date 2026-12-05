"""Exercise startup checks on server_start records shaped like request log schema 34."""
from __future__ import annotations

import copy
import json
from pathlib import Path
import tempfile
import unittest

from tools.smoke import engine_cache_gate as gate


MIB = 1 << 20
UUID = "GPU-00112233-4455-6677-8899-aabbccddeeff"


def startup() -> dict:
    return {
        "schema_version": 34,
        "event": "server_start",
        "server": {"public_model_id": "q4-ninfer"},
        "artifact": {"size_bytes": 34_205_682_944, "path": "/example/model.ninfer"},
        "engine": {"max_context": 131072, "max_concurrency": 2, "cuda_graph": True, "vision": True,
                   "speculative_backend": "dflash2", "speculative_draft_window": 7,
                   "speculative_length_policy": "adaptive", "proposal_head": "full",
                   "context_capacity_mode": "auto", "context_token_capacity_estimate": 240000,
                   "prefill_chunk": 4096, "kv_cache": "fp8", "swa_kv_cache": "bf16",
                   "linear_state_dtype": "fp32", "context_cache": {"host_capacity_bytes": 8 << 30}},
        "environment": {"gpu_uuid": UUID, "total_device_memory_bytes": 32607 * MIB},
        "resources": {"ranks": [{"rank": 0, "budget": {
            "limit_bytes": 32000 * MIB, "runtime_reservation_bytes": 12000 * MIB,
            "minimum_runtime_reservation_bytes": 4096 * MIB, "context_capacity_bytes": 4096 * MIB,
            "minimum_context_capacity_bytes": 128 * MIB, "available_after_startup_bytes": 1024 * MIB,
            "retained_bytes": 30 * MIB + 4096, "graph_calibration": {
                "rebuild_estimate_bytes": 1024 * MIB, "calibration_increment_bytes": 30 * MIB,
                "calibration_peak_bytes": 34 * MIB, "rebuild_increment_bytes": 24 * MIB,
            },
        }}]},
    }


def budget(record: dict) -> dict:
    return record["resources"]["ranks"][0]["budget"]


class StartupGateTests(unittest.TestCase):
    def test_measured_fit_does_not_export_paths_or_device_identity(self):
        source = startup()
        summary = gate.validate_startup(source, source, UUID)
        self.assertEqual(summary["engine"]["context_token_capacity_estimate"], 240000)
        self.assertEqual(summary["engine"]["host_cache_capacity_bytes"], 8 << 30)
        self.assertEqual(summary["budget"]["context_capacity_bytes"], 4 << 30)
        encoded = json.dumps(summary)
        self.assertNotIn("/example/", encoded)
        self.assertNotIn(UUID, encoded)

    def test_calibration_growth_is_measured_against_same_shape_baseline(self):
        baseline = startup()
        current = copy.deepcopy(baseline)
        graph = budget(current)["graph_calibration"]
        graph["calibration_increment_bytes"] += 2 * MIB
        summary = gate.validate_startup(current, baseline, UUID)
        self.assertEqual(summary["startup_gate"]["graph_deltas_bytes"]["calibration_increment_bytes"], 2 * MIB)
        for field in graph:
            with self.subTest(field=field):
                inflated = copy.deepcopy(current)
                budget(inflated)["graph_calibration"][field] += 1024 * MIB
                with self.assertRaisesRegex(gate.GateError, "cuda_graph_reservation_growth"):
                    gate.validate_startup(inflated, baseline, UUID)
        budget(current)["retained_bytes"] += 1024 * MIB
        with self.assertRaisesRegex(gate.GateError, "cuda_graph_reservation_growth"):
            gate.validate_startup(current, baseline, UUID)

    def test_absolute_and_baseline_headroom_limits(self):
        for prior, headroom in ((800, 767), (1024, 991)):
            baseline = startup()
            current = copy.deepcopy(baseline)
            budget(baseline)["available_after_startup_bytes"] = prior * MIB
            budget(current)["available_after_startup_bytes"] = headroom * MIB
            with self.subTest(prior=prior), self.assertRaisesRegex(gate.GateError, "insufficient_startup_headroom"):
                gate.validate_startup(current, baseline, UUID)

    def test_uncalibrated_or_absent_graph_metrics_cannot_pass(self):
        baseline = startup()
        graph = budget(baseline)["graph_calibration"]
        graph["rebuild_estimate_bytes"] = 0
        summary = gate.validate_startup(baseline, baseline, UUID)
        self.assertEqual(summary["graph_calibration"]["calibration_increment_bytes"], 30 * MIB)
        for field in graph:
            graph[field] = 0
        with self.assertRaisesRegex(gate.GateError, "baseline_graph_calibration_missing"):
            gate.validate_startup(baseline, baseline, UUID)
        budget(baseline)["graph_calibration"] = None
        with self.assertRaisesRegex(gate.GateError, "graph_calibration_metrics_missing"):
            gate.validate_startup(baseline, baseline, UUID)

    def test_refused_context_or_different_tuning_cannot_pass(self):
        baseline = startup()
        for field, value, message in (
            ("max_concurrency", 1, "product_shape_changed"),
            ("speculative_draft_window", 3, "product_shape_changed"),
            ("context_capacity_mode", "fixed", "product_shape_changed"),
            ("context_token_capacity_estimate", 65536, "logical_context_refused"),
            ("kv_cache", "bf16", "baseline_product_shape_changed"),
            ("prefill_chunk", 1024, "baseline_product_shape_changed"),
        ):
            with self.subTest(field=field), self.assertRaisesRegex(gate.GateError, message):
                current = copy.deepcopy(baseline)
                current["engine"][field] = value
                gate.validate_startup(current, baseline, UUID)

    def test_wrong_device_model_or_budget_cannot_pass(self):
        baseline = startup()
        for group, field, value, message in (
            ("environment", "gpu_uuid", "other", "selected_gpu_mismatch"),
            ("environment", "total_device_memory_bytes", 48 << 30, "not_a_32_gib_device"),
            ("server", "public_model_id", "other", "qwen4_startup_identity_missing"),
            ("artifact", "size_bytes", 1, "qwen4_startup_identity_missing"),
        ):
            with self.subTest(field=field), self.assertRaisesRegex(gate.GateError, message):
                current = copy.deepcopy(baseline)
                current[group][field] = value
                gate.validate_startup(current, baseline, UUID)
        current = copy.deepcopy(baseline)
        budget(current)["runtime_reservation_bytes"] = 33 << 30
        with self.assertRaisesRegex(gate.GateError, "runtime_reservation_exceeds_device_budget"):
            gate.validate_startup(current, baseline, UUID)

    def test_missing_or_ambiguous_startup_log_cannot_be_used(self):
        start = json.dumps(startup()) + "\n"
        config = json.dumps({"event": "startup_config", "configuration": {"engine.gpu_keep_warm": 60000}}) + "\n"
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "requests.jsonl"
            for body, message in ((config, "missing_server_start"),
                                  (start + config + start, "duplicate_server_start"),
                                  (start + config + config, "duplicate_startup_config")):
                path.write_text(body, encoding="utf-8")
                with self.subTest(message=message), self.assertRaisesRegex(gate.GateError, message):
                    gate.startup_events(path, "server_start", "startup_config")
            path.write_text(config + start, encoding="utf-8")
            events = gate.startup_events(path, "server_start", "startup_config")
            self.assertEqual(events["startup_config"]["configuration"]["engine.gpu_keep_warm"], 60000)


if __name__ == "__main__":
    unittest.main()
