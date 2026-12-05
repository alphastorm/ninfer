#!/usr/bin/env python3
"""Package the RTX 5090 runtime binaries, shared libraries, checksums and SPDX SBOM."""

from __future__ import annotations

import argparse
import dataclasses
import datetime as dt
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
from typing import BinaryIO
import uuid

if __package__:
    from .runtime_archive import (
        BINARIES, CUDA_ARCHITECTURE, IDENTITY_TYPE, LIBRARIES, PLATFORM, ReleaseError,
    )
else:
    from runtime_archive import (
        BINARIES, CUDA_ARCHITECTURE, IDENTITY_TYPE, LIBRARIES, PLATFORM, ReleaseError,
    )


_SHA = re.compile(r"^[0-9a-f]{40}$")
_VERSION = re.compile(r"^v[0-9]+\.[0-9]+\.[0-9]+$")
_SAFE_NAME = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
_PRODUCT_PREFIX = "ninfer-qwen4-rtx5090"
_BUILD_KEYS = {
    "upstream_base_sha", "patch_stack_sha", "build_profile", "build_type",
    "cxx_compiler", "cuda_compiler", "cuda_toolkit", "cuda_architecture", "source_dirty",
}
_COPY_BUFFER = 8 * 1024 * 1024


@dataclasses.dataclass(frozen=True, slots=True)
class ReleaseOptions:
    source: Path
    ninfer: Path
    ninfer_serve: Path
    output_dir: Path
    release_version: str
    platform: str
    upstream_base_sha: str
    release_head_sha: str
    build_profile: str
    source_date_epoch: int | None = None
    product_prefix: str = _PRODUCT_PREFIX


@dataclasses.dataclass(frozen=True, slots=True)
class ReleaseFile:
    name: str
    mode: int
    sha256: str
    sha1: str
    size: int
    content: Path | bytes

    @classmethod
    def capture(cls, name: str, mode: int, content: Path | bytes) -> ReleaseFile:
        with content.open("rb") if isinstance(content, Path) else io.BytesIO(content) as stream:
            return cls(name, mode, *hashes(stream), content)


def hashes(stream: BinaryIO) -> tuple[str, str, int]:
    sha256 = hashlib.sha256()
    sha1 = hashlib.sha1(usedforsecurity=False)
    size = 0
    for block in iter(lambda: stream.read(_COPY_BUFFER), b""):
        sha256.update(block)
        sha1.update(block)
        size += len(block)
    return sha256.hexdigest(), sha1.hexdigest(), size


def git_output(source: Path, *args: str) -> bytes:
    return subprocess.run(
        ["git", "-C", os.fspath(source), *args], check=True, stdout=subprocess.PIPE
    ).stdout


def source_epoch(options: ReleaseOptions) -> int:
    if not _SHA.fullmatch(options.upstream_base_sha) or not _SHA.fullmatch(options.release_head_sha):
        raise ReleaseError("upstream and release commits must be full lowercase Git SHAs")
    if git_output(options.source, "rev-parse", "HEAD").decode("ascii").strip() != options.release_head_sha:
        raise ReleaseError("source HEAD differs from the expected release head")
    if git_output(options.source, "status", "--porcelain", "--untracked-files=all"):
        raise ReleaseError("source tree must be clean before packaging a release")
    try:
        git_output(options.source, "merge-base", "--is-ancestor",
                   options.upstream_base_sha, options.release_head_sha)
    except subprocess.CalledProcessError as error:
        raise ReleaseError("upstream base is unavailable or is not an ancestor of the release head") from error
    epoch = options.source_date_epoch
    if epoch is None:
        stamp = os.environ.get("SOURCE_DATE_EPOCH")
        if stamp is None:
            stamp = git_output(options.source, "show", "-s", "--format=%ct",
                               options.release_head_sha).decode("ascii").strip()
        epoch = int(stamp)
    if not 0 <= epoch < 1 << 32:
        raise ReleaseError("source date epoch must be in 0..4294967295")
    return epoch


def parse_build_info(binary: Path, expected_program: str, lib_dir: Path) -> dict[str, str]:
    env = os.environ.copy()
    original_path = env.get("LD_LIBRARY_PATH")
    env["LD_LIBRARY_PATH"] = os.fspath(lib_dir)
    if original_path:
        env["LD_LIBRARY_PATH"] += os.pathsep + original_path
    output = subprocess.run([os.fspath(binary), "--version"], env=env, check=True,
                            stdout=subprocess.PIPE, text=True).stdout
    lines = output.splitlines()
    if len(lines) != 1:
        raise ReleaseError(f"{expected_program} --version must emit exactly one line")
    tokens = shlex.split(lines[0])
    if not tokens or tokens[0] != expected_program:
        raise ReleaseError(f"{expected_program} emitted the wrong program identity")
    identity = {}
    for token in tokens[1:]:
        key, equals, value = token.partition("=")
        if not equals or not value or key in identity:
            raise ReleaseError(f"{expected_program} emitted malformed build identity")
        identity[key] = value
    if identity.keys() != _BUILD_KEYS:
        raise ReleaseError(f"{expected_program} emitted an unexpected build identity schema")
    return identity


def tar_info(name: str, mode: int, epoch: int) -> tarfile.TarInfo:
    info = tarfile.TarInfo(name)
    info.mode = mode
    info.mtime = epoch
    return info


def write_archive(path: Path, root: str, files: list[ReleaseFile], epoch: int) -> None:
    with path.open("wb") as raw:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=epoch) as zipped:
            with tarfile.open(fileobj=zipped, mode="w|", format=tarfile.USTAR_FORMAT) as archive:
                for directory in (root, f"{root}/bin", f"{root}/lib"):
                    info = tar_info(directory, 0o755, epoch)
                    info.type = tarfile.DIRTYPE
                    archive.addfile(info)
                for item in files:
                    info = tar_info(f"{root}/{item.name}", item.mode, epoch)
                    info.size = item.size
                    with item.content.open("rb") if isinstance(item.content, Path) else io.BytesIO(item.content) as stream:
                        archive.addfile(info, stream)

    expected = {f"{root}/{item.name}": item for item in files}
    with tarfile.open(path, mode="r|gz") as archive:
        for member in archive:
            if member.isfile():
                item = expected.pop(member.name)
                with archive.extractfile(member) as stream:
                    if hashes(stream) != (item.sha256, item.sha1, item.size):
                        raise ReleaseError(f"archive file changed during packaging: {item.name}")
    if expected:
        raise ReleaseError("archive is missing packaged files")


def json_bytes(value: object) -> bytes:
    return (json.dumps(value, sort_keys=True, separators=(",", ":")) + "\n").encode("utf-8")


def build_spdx(root: str, version: str, files: list[ReleaseFile], epoch: int) -> bytes:
    identity = next(item.sha256 for item in files if item.name == "build-identity.json")
    namespace = uuid.uuid5(uuid.NAMESPACE_URL, f"ninfer:{root}:{identity}")
    package_id = "SPDXRef-Package-NInfer"
    spdx_files = []
    relationships = [
        {"spdxElementId": "SPDXRef-DOCUMENT", "relationshipType": "DESCRIBES",
         "relatedSpdxElement": package_id}
    ]
    for item in files:
        file_id = "SPDXRef-File-" + re.sub(r"[^A-Za-z0-9.-]", "-", f"{root}/{item.name}")
        spdx_files.append({
            "SPDXID": file_id,
            "fileName": f"./{root}/{item.name}",
            "checksums": [
                {"algorithm": "SHA1", "checksumValue": item.sha1},
                {"algorithm": "SHA256", "checksumValue": item.sha256},
            ],
            "licenseConcluded": "NOASSERTION",
            "copyrightText": "NOASSERTION",
        })
        relationships.append({
            "spdxElementId": package_id, "relationshipType": "CONTAINS", "relatedSpdxElement": file_id,
        })
    verification_code = hashlib.sha1(
        "".join(sorted(item.sha1 for item in files)).encode("ascii"), usedforsecurity=False
    ).hexdigest()
    return json_bytes({
        "spdxVersion": "SPDX-2.3",
        "dataLicense": "CC0-1.0",
        "SPDXID": "SPDXRef-DOCUMENT",
        "name": f"{root}-sbom",
        "documentNamespace": f"https://github.com/alphastorm/ninfer/releases/{version}/sbom-{namespace}",
        "creationInfo": {
            "created": dt.datetime.fromtimestamp(epoch, dt.UTC).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "creators": ["Tool: ninfer-release-package"],
        },
        "packages": [{
            "name": "NInfer", "SPDXID": package_id, "versionInfo": version.removeprefix("v"),
            "downloadLocation": "NOASSERTION", "filesAnalyzed": True,
            "packageVerificationCode": {"packageVerificationCodeValue": verification_code},
            "licenseConcluded": "NOASSERTION", "licenseDeclared": "Apache-2.0",
            "copyrightText": "NOASSERTION", "hasFiles": [entry["SPDXID"] for entry in spdx_files],
        }],
        "files": spdx_files,
        "relationships": relationships,
    })


def package_release(options: ReleaseOptions) -> dict[str, object]:
    if not _VERSION.fullmatch(options.release_version):
        raise ReleaseError("release version must be vMAJOR.MINOR.PATCH")
    if options.platform != PLATFORM:
        raise ReleaseError(f"platform must be {PLATFORM}")
    if not _SAFE_NAME.fullmatch(options.build_profile):
        raise ReleaseError("build profile must contain only release-safe characters")
    if not re.fullmatch(r"ninfer-[A-Za-z0-9][A-Za-z0-9._-]{0,56}", options.product_prefix):
        raise ReleaseError("product prefix must start with ninfer- and contain only release-safe characters")
    epoch = source_epoch(options)
    ninfer, serve = options.ninfer.resolve(), options.ninfer_serve.resolve()
    if ninfer.parent != serve.parent or ninfer == serve:
        raise ReleaseError("ninfer and ninfer-serve must be distinct binaries from the same build")
    build_lib = serve.parent.parent / "lib"
    root = f"{options.product_prefix}-{options.release_version}-{PLATFORM}"
    archive_name, sbom_name, checksums_name = (f"{root}.{suffix}" for suffix in ("tar.gz", "spdx.json", "SHA256SUMS"))
    output = options.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    names = (archive_name, sbom_name, checksums_name)
    if any((output / name).exists() for name in names):
        raise ReleaseError("release outputs already exist")

    with tempfile.TemporaryDirectory(prefix=".ninfer-release-", dir=output) as directory:
        stage = Path(directory)
        (stage / "bin").mkdir()
        (stage / "lib").mkdir()
        binaries, libraries = {}, {}
        files = []
        for subdir, inputs, digests, mode in (
            ("bin", zip(BINARIES, (ninfer, serve)), binaries, 0o755),
            ("lib", ((name, build_lib / name) for name in LIBRARIES), libraries, 0o644),
        ):
            for name, source in inputs:
                relative = f"{subdir}/{name}"
                if not source.is_file() or (subdir == "bin" and not os.access(source, os.X_OK)):
                    raise ReleaseError(f"required runtime file missing or not executable: {relative}")
                destination = stage / relative
                shutil.copyfile(source, destination)
                destination.chmod(mode)
                item = ReleaseFile.capture(relative, mode, destination)
                files.append(item)
                digests[name] = item.sha256
        # The server probes the staged shared library closure, not the mutable build directory.
        identity = parse_build_info(stage / "bin/ninfer-serve", "ninfer-serve", stage / "lib")
        for key, expected in {
            "upstream_base_sha": options.upstream_base_sha,
            "patch_stack_sha": options.release_head_sha,
            "build_profile": options.build_profile,
            "build_type": "Release",
            "cuda_architecture": CUDA_ARCHITECTURE,
            "source_dirty": "false",
        }.items():
            if identity[key] != expected:
                raise ReleaseError(f"binary build identity mismatch for {key}")
        files.extend((
            ReleaseFile.capture("LICENSE", 0o644,
                                git_output(options.source, "show", f"{options.release_head_sha}:LICENSE")),
            ReleaseFile.capture("build-identity.json", 0o644, json_bytes({
                **identity,
                "artifact_type": IDENTITY_TYPE,
                "schema_version": 1,
                "release_version": options.release_version,
                "platform": PLATFORM,
                "source_dirty": False,
                "binaries": binaries,
                "shared_libraries": libraries,
            })),
        ))
        files.sort(key=lambda item: item.name)
        write_archive(stage / archive_name, root, files, epoch)
        sbom = build_spdx(root, options.release_version, files, epoch)
        (stage / sbom_name).write_bytes(sbom)
        with (stage / archive_name).open("rb") as stream:
            archive_sha256 = hashlib.file_digest(stream, "sha256").hexdigest()
        sbom_sha256 = hashlib.sha256(sbom).hexdigest()
        (stage / checksums_name).write_text(
            f"{archive_sha256}  {archive_name}\n{sbom_sha256}  {sbom_name}\n", encoding="ascii"
        )
        for name in names:
            os.replace(stage / name, output / name)

    return {
        "artifact_type": "ninfer_local_release_receipt",
        "schema_version": 1,
        "release_version": options.release_version,
        "platform": PLATFORM,
        "upstream_base_sha": options.upstream_base_sha,
        "patch_stack_sha": options.release_head_sha,
        "source_dirty": False,
        "build_profile": options.build_profile,
        "source_date_epoch": epoch,
        "asset": {"name": archive_name, "sha256": archive_sha256},
        "sbom": {"name": sbom_name, "sha256": sbom_sha256, "format": "SPDX-2.3"},
        "checksums": checksums_name,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=Path.cwd())
    parser.add_argument("--ninfer", type=Path, required=True)
    parser.add_argument("--ninfer-serve", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--release-version", required=True)
    parser.add_argument("--platform", default=PLATFORM)
    parser.add_argument("--upstream-base-sha", required=True)
    parser.add_argument("--release-head-sha", required=True)
    parser.add_argument("--build-profile", required=True)
    parser.add_argument("--source-date-epoch", type=int)
    parser.add_argument("--product-prefix", default=_PRODUCT_PREFIX)
    try:
        print(json.dumps(package_release(ReleaseOptions(**vars(parser.parse_args()))), sort_keys=True))
    except (ReleaseError, OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
