#!/usr/bin/env python3
"""Validate and unpack a published RTX 5090 binary archive for the runtime image."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import tarfile


IDENTITY_TYPE = "ninfer_release_build_identity"
PLATFORM = "linux-x86_64-cuda13.1"
CUDA_ARCHITECTURE = "120a"
BINARIES = ("ninfer", "ninfer-serve")
LIBRARIES = ("libninfer_core.so", "libninfer_cpu.so", "libninfer_cpu_executor.so", "libninfer_ops.so")


class ReleaseError(RuntimeError):
    """A release input does not prove the requested immutable identity."""


def unpack_runtime_archive(
    archive_path: Path, destination: Path, *, source_commit: str, release_version: str
) -> Path:
    root = archive_path.name.removesuffix(".tar.gz")
    if archive_path.name == root or not re.fullmatch(r"ninfer-[A-Za-z0-9][A-Za-z0-9._-]*", root):
        raise ReleaseError("unsafe binary archive name")
    directories = {root, f"{root}/bin", f"{root}/lib"}
    files = {
        f"{root}/LICENSE",
        f"{root}/build-identity.json",
        *(f"{root}/bin/{name}" for name in BINARIES),
        *(f"{root}/lib/{name}" for name in LIBRARIES),
    }
    payload = destination / root
    if payload.exists() or payload.is_symlink():
        raise ReleaseError("binary archive destination already exists")

    with tarfile.open(archive_path, "r:gz") as bundle:
        members = {}
        for member in bundle:
            name = member.name.rstrip("/") if member.isdir() else member.name
            if name in members or not (
                (member.isdir() and name in directories) or (member.isfile() and name in files)
            ):
                raise ReleaseError(f"unexpected binary archive member: {member.name!r}")
            members[name] = member
        if members.keys() != directories | files:
            raise ReleaseError("binary archive is missing required runtime files")
        bundle.extractall(destination, members=members.values(), filter="data")

    identity = json.loads((payload / "build-identity.json").read_text(encoding="utf-8"))
    if (
        not isinstance(identity, dict)
        or identity.get("artifact_type") != IDENTITY_TYPE
        or type(identity.get("schema_version")) is not int
        or identity["schema_version"] != 1
        or identity.get("patch_stack_sha") != source_commit
        or identity.get("source_dirty") is not False
        or identity.get("release_version") != release_version
        or identity.get("platform") != PLATFORM
        or identity.get("cuda_architecture") != CUDA_ARCHITECTURE
        or identity.get("build_type") != "Release"
    ):
        raise ReleaseError("archive build identity differs from the requested release")
    for key, subdir, names in (
        ("binaries", "bin", BINARIES),
        ("shared_libraries", "lib", LIBRARIES),
    ):
        expected = identity.get(key)
        if not isinstance(expected, dict) or expected.keys() != set(names):
            raise ReleaseError(f"archive build identity has an unexpected {key} inventory")
        for name in names:
            path = payload / subdir / name
            if subdir == "bin" and not os.access(path, os.X_OK):
                raise ReleaseError(f"archive executable has no execute permission: {name}")
            with path.open("rb") as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != expected[name]:
                    raise ReleaseError(f"archive file differs from its recorded digest: {name}")
    return payload


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--source-commit", required=True)
    parser.add_argument("--release-version", required=True)
    args = parser.parse_args()
    try:
        unpack_runtime_archive(
            args.archive, args.destination,
            source_commit=args.source_commit, release_version=args.release_version,
        )
    except (ReleaseError, OSError, tarfile.TarError, EOFError, ValueError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
