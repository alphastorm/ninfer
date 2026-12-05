"""Fixture identity and OpenAI wire spelling for the RTX 5090 Qwen4 probes."""
from __future__ import annotations

import hashlib
from pathlib import Path


MODEL_ID = "q4-ninfer"
EFFORTS = ("off", "low", "high", "xhigh")
ARTIFACT = {
    "repo": "neroued/Qwen4-35B-A3B-NInfer",
    "revision": "9d2d7d030a6266a15daec5eb447374420c244a95",
    "filename": "qwen4_35b_a3b.ninfer",
    "size_bytes": 34_205_682_944,
    "sha256": "e9a56be3a40a0976a3cb1a6fe9d9bffcd8da44afcf72d96daeed51f5e1854d85",
}


def openai_effort(effort: str) -> str:
    # Off is the Qwen4 template level; both OpenAI adapters spell it "none".
    return "none" if effort == "off" else effort


def file_sha256(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def verify_artifact(path: Path) -> None:
    if path.stat().st_size != ARTIFACT["size_bytes"] or file_sha256(path) != ARTIFACT["sha256"]:
        raise RuntimeError("model artifact differs from the pinned Qwen4 fixture")
