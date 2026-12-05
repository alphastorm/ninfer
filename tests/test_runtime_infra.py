import dataclasses
import io
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tarfile
import tempfile
import unittest

from tools.lifecycle.ninfer_container import LifecycleError, load_config
from tools.release.package import ReleaseOptions, package_release
from tools.release.runtime_archive import PLATFORM, ReleaseError, unpack_runtime_archive


SOURCE = Path(__file__).resolve().parents[1]


class ReleaseSource(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)
        self.source = self.root / "source"
        self.source.mkdir()
        self.git("init", "-q")
        (self.source / "LICENSE").write_text("test license\n", encoding="utf-8")
        license_blob = self.git("hash-object", "-w", "LICENSE")
        self.tree = self.git("mktree", data=f"100644 blob {license_blob}\tLICENSE\n")
        self.git("read-tree", self.tree)
        self.head = self.git("commit-tree", self.tree, "-m", "release")
        self.git("update-ref", "HEAD", self.head)

    def git(self, *args, data=None):
        return subprocess.run(
            ["git", "-C", self.source, "-c", "user.name=Test", "-c", "user.email=test@example.invalid", *args],
            text=True, input=data, stdout=subprocess.PIPE, check=True,
        ).stdout.strip()

    def verify_source(self):
        return subprocess.run(
            ["cmake", f"-DNINFER_SOURCE_DIR={self.source}",
             f"-DNINFER_CONFIGURED_PATCH_STACK_SHA={self.head}", "-DNINFER_CONFIGURED_SOURCE_DIRTY=0",
             "-DNINFER_SOURCE_DIRTY_MODE=auto", f"-DNINFER_GIT_EXECUTABLE={shutil.which('git')}",
             "-P", SOURCE / "cmake/verify_build_source.cmake"],
            text=True, capture_output=True,
        )

    def test_incremental_build_refuses_stale_clean_provenance(self):
        initial = self.verify_source()
        self.assertEqual(initial.returncode, 0, initial.stderr)
        edited = self.source / "LICENSE"
        original = edited.read_bytes()
        edited.write_bytes(original + b"changed after configure")
        self.assertIn("source dirty state changed since configure", self.verify_source().stderr)
        edited.write_bytes(original)
        new_head = self.git("commit-tree", self.tree, "-p", self.head, "-m", "new head")
        self.git("update-ref", "HEAD", new_head)
        self.assertIn("source commit changed since configure", self.verify_source().stderr)

    def test_deterministic_package_and_shared_library_verification(self):
        apps = self.root / "build/apps"
        apps.mkdir(parents=True)
        libraries = apps.parent / "lib"
        libraries.mkdir()
        # A small offline package fixture; the archive consumer must preserve and
        # authenticate the loader's shared objects as well as both executables.
        for name in ("libninfer_core.so", "libninfer_cpu.so", "libninfer_cpu_executor.so", "libninfer_ops.so"):
            (libraries / name).write_bytes(name.encode("ascii"))
        cli = apps / "ninfer"
        cli.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        cli.chmod(0o755)
        serve = apps / "ninfer-serve"
        version = (
            f"ninfer-serve upstream_base_sha={self.head} patch_stack_sha={self.head} "
            "build_profile=rtx5090 build_type=Release cxx_compiler=GNU-13 cuda_compiler=NVIDIA-13.1 "
            "cuda_toolkit=13.1 cuda_architecture=120a source_dirty=false"
        )
        serve.write_text(f"#!/bin/sh\nprintf '%s\\n' {shlex.quote(version)}\n", encoding="utf-8")
        serve.chmod(0o755)
        options = ReleaseOptions(
            self.source, cli, serve, self.root / "first", "v1.2.3", PLATFORM,
            self.head, self.head, "rtx5090", source_date_epoch=123456,
        )
        second = dataclasses.replace(options, output_dir=self.root / "second")
        package_release(options)
        package_release(second)
        for first in options.output_dir.iterdir():
            self.assertEqual((second.output_dir / first.name).read_bytes(), first.read_bytes(), first.name)

        archive, = options.output_dir.glob("*.tar.gz")
        payload = unpack_runtime_archive(
            archive, self.root / "valid", source_commit=self.head, release_version="v1.2.3",
        )
        self.assertTrue(os.access(payload / "bin/ninfer-serve", os.X_OK))
        self.assertEqual((payload / "lib/libninfer_ops.so").read_bytes(), b"libninfer_ops.so")

        (self.root / "tampered").mkdir()
        changed = self.root / "tampered" / archive.name
        with tarfile.open(archive, "r:gz") as bundle, tarfile.open(changed, "w:gz") as tampered:
            for member in bundle:
                if member.name.endswith("/lib/libninfer_ops.so"):
                    tampered.addfile(member, io.BytesIO(b"x" * member.size))
                elif member.isfile():
                    with bundle.extractfile(member) as stream:
                        tampered.addfile(member, stream)
                else:
                    tampered.addfile(member)
        with self.assertRaisesRegex(ReleaseError, "recorded digest: libninfer_ops.so"):
            unpack_runtime_archive(
                changed, self.root / "invalid", source_commit=self.head, release_version="v1.2.3",
            )


class LifecycleConfig(unittest.TestCase):
    def test_tuning_argv_cannot_override_lifecycle_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "config.json"
            profile = {
                "image": "ninfer:test",
                "container": "test",
                "model_path": "/models/qwen4.ninfer",
                "model_id": "q4-ninfer",
                "deployment_profile": "rtx5090",
                "port": 8080,
                "request_log_dir": "/logs",
                "api_key_file": "/secrets/api-key",
            }
            tuning = ["--proposal-head", "optimized", "--host-cache-capacity", "8 GiB"]
            path.write_text(json.dumps({**profile, "args": tuning}), encoding="utf-8")
            self.assertEqual(load_config(path).args, tuple(tuning))
            for override in ("--config", "--host=0.0.0.0", "--binary-sha256=" + "a" * 64):
                with self.subTest(override=override):
                    path.write_text(json.dumps({**profile, "args": [*tuning, override]}), encoding="utf-8")
                    with self.assertRaisesRegex(LifecycleError, "lifecycle-owned option"):
                        load_config(path)
