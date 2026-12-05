"""Lifecycle helpers for smoke probes that start a dedicated Linux server."""
from __future__ import annotations

import re
import subprocess
from pathlib import Path


def build_provenance(version: str) -> tuple[str, str]:
    fields = dict(value.split("=", 1) for value in version.split() if "=" in value)
    source = fields.get("patch_stack_sha", "")
    if fields.get("source_dirty") != "false" or re.fullmatch(r"[0-9a-f]{40}", source) is None:
        raise RuntimeError("clean binary source provenance missing")
    upstream = fields.get("upstream_base_sha", "")
    if re.fullmatch(r"[0-9a-f]{40}", upstream) is None:
        raise RuntimeError("valid upstream-base provenance missing; configure NINFER_UPSTREAM_BASE_SHA")
    return source, upstream


def binary_provenance(binary: Path) -> tuple[str, str]:
    version = subprocess.run([str(binary), "--version"], check=True, capture_output=True,
                             text=True, timeout=20).stdout
    return build_provenance(version)


def stop(process: subprocess.Popen, timeout: float) -> int:
    if process.poll() is None:
        process.terminate()
    try:
        return process.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=10)
        raise RuntimeError("server stop deadline exceeded") from None
