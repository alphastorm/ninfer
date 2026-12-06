import dataclasses
import errno
import hashlib
import io
import json
import os
from pathlib import Path
import shlex
import shutil
import stat
import subprocess
import tarfile
import tempfile
import unittest
from contextlib import redirect_stdout
from unittest import mock

from tools.lifecycle import ninfer_container as lifecycle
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
            for override in (
                "--config", "--host=0.0.0.0", "--binary-sha256=" + "a" * 64,
                "--spec-cost-table", "--spec-cost-table=/tmp/prices.json",
                "--spec-cost-table-sha256=" + "a" * 64, "--spec-cost-table-on-refusal=adaptive",
                "--save-spec-cost-table=/tmp/would-overwrite.json",
            ):
                with self.subTest(override=override):
                    path.write_text(json.dumps({**profile, "args": [*tuning, override]}), encoding="utf-8")
                    with self.assertRaisesRegex(LifecycleError, "lifecycle-owned option"):
                        load_config(path)

    def test_absent_pin_keeps_pre_change_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "config.json"
            path.write_text(json.dumps({
                "image": "ninfer:test", "container": "test", "model_path": "/models/qwen4.ninfer",
                "model_id": "q4-ninfer", "deployment_profile": "rtx5090", "port": 8080,
                "request_log_dir": "/logs", "api_key_file": "/secrets/api-key",
                "args": ["--proposal-head", "optimized"],
            }))
            config = load_config(path)
            self.assertEqual(lifecycle.canonical_config_sha256(config),
                             "a3bcf0b2bd8ca3062ba6695ca3b845f6420e3c2271fa1f65b341449033386b78")


class LifecycleCostTable(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(dir=SOURCE)
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.path = self.root / "runtime.json"
        self.model = self.root / "model.ninfer"
        self.model.write_bytes(b"model fixture")
        self.key = self.root / "key"
        self.key.write_text("test-only-key\n")
        self.key.chmod(0o600)
        self.logs = self.root / "logs"
        self.logs.mkdir()
        self.bytes = json.dumps({
            "format": "ninfer.speculative-cost.v4", "key": "a" * 64, "weights": [1.0] * 16,
        }).encode()
        self.digest = hashlib.sha256(self.bytes).hexdigest()
        self.table = self.root / "prices" / self.digest / "table.json"
        self.entrypoint = ["/opt/vendor/entrypoint.sh"]
        self.log = "requests-20260203T040506.000001Z.jsonl"

    def config(self, *, adaptive=False):
        pin = {"path": str(self.table), "sha256": self.digest}
        if adaptive:
            pin["on_refusal"] = "adaptive"
        self.path.write_text(json.dumps({
            "image": "ninfer:test", "container": "test", "model_path": str(self.model),
            "model_id": "q4-ninfer", "deployment_profile": "rtx5090", "port": 8080,
            "request_log_dir": str(self.logs), "api_key_file": str(self.key),
            "restart_policy": "unless-stopped", "args": ["--spec", "dflash2", "--draft-tokens", "7"],
            "spec_cost_table": pin,
        }))
        return load_config(self.path)

    def stage(self):
        self.table.parent.mkdir(parents=True, exist_ok=True)
        self.table.write_bytes(self.bytes)

    def identity(self, config):
        return lifecycle.RuntimeIdentity(
            "sha256:" + "1" * 64, "2" * 64, lifecycle.sha256_file(self.model),
            lifecycle.canonical_config_sha256(config),
        )

    def inspection(self, config, identity, log_name=None):
        return {
            "Image": identity.image_id,
            "Config": {
                "User": f"{os.geteuid()}:{os.getegid()}",
                "Entrypoint": self.entrypoint,
                "Labels": {
                    "org.ninfer.lifecycle": "tools.lifecycle.ninfer_container",
                    "org.ninfer.binary-sha256": identity.binary_sha256,
                    "org.ninfer.model-artifact-sha256": identity.model_artifact_sha256,
                    "org.ninfer.config-sha256": identity.config_sha256,
                },
                "Cmd": [
                    "/usr/local/bin/ninfer-serve", "/models/model.ninfer",
                    "--host", "0.0.0.0", "--port", "8080", "--model-id", "q4-ninfer",
                    "--binary-sha256", identity.binary_sha256,
                    "--artifact-sha256", identity.model_artifact_sha256,
                    "--config-sha256", identity.config_sha256,
                    "--deployment-profile", "rtx5090",
                    "--request-log-jsonl", f"/logs/{log_name or self.log}",
                    "--api-key-file", "/run/secrets/ninfer_api_key",
                    "--spec-cost-table", "/run/ninfer/spec-cost/table.json",
                    "--spec-cost-table-sha256", self.digest,
                    "--spec-cost-table-on-refusal", config.spec_cost_table.on_refusal,
                    "--spec", "dflash2", "--draft-tokens", "7",
                ],
            },
            "HostConfig": {
                "RestartPolicy": {"Name": "unless-stopped"}, "CapDrop": ["ALL"],
                "IpcMode": "host", "SecurityOpt": ["no-new-privileges=true"], "Privileged": False,
            },
            "Mounts": [
                {"Type": "bind", "Source": str(source), "Destination": destination, "RW": writable}
                for source, destination, writable in (
                    (self.model, "/models/model.ninfer", False),
                    (self.logs, "/logs", True),
                    (self.key, "/run/secrets/ninfer_api_key", False),
                    (self.table.parent, "/run/ninfer/spec-cost", False),
                )
            ],
        }

    def status(self, config, identity, *, reason=None):
        return {
            "artifact_type": "ninfer_server_status", "schema_version": 2, "status": "ok",
            "identity": {"binary_sha256": identity.binary_sha256,
                         "model_artifact_sha256": identity.model_artifact_sha256,
                         "config_sha256": identity.config_sha256, "deployment_profile": "rtx5090"},
            "runtime": {"public_model_id": "q4-ninfer"},
            "speculative": {
                "state": "degraded" if reason else "loaded",
                "on_refusal": config.spec_cost_table.on_refusal,
                "expected_sha256": self.digest, "loaded_sha256": None if reason else self.digest,
                "costs_pinned": reason is None, "refusal_reason": reason,
            },
        }

    def test_strict_start_and_status_measure_the_same_pin(self):
        self.stage()
        config = self.config()
        identity = self.identity(config)
        live = self.status(config, identity)
        expected = [part for key, value in dataclasses.asdict(identity).items()
                    for part in ("--expect-" + key.replace("_", "-"), value)]
        parser = lifecycle.create_parser()
        launch = parser.parse_args(["start", "--config", str(self.path), *expected])
        query = parser.parse_args(["status", "--config", str(self.path), *expected])
        inspected = None

        def docker(args):
            nonlocal inspected
            if args[0] == "run":
                bind = args[args.index("--mount") + 1]
                self.assertEqual(bind, f"type=bind,source={self.table.parent},"
                                       "target=/run/ninfer/spec-cost,readonly")
                command = args[args.index(identity.image_id) + 1:]
                log = command[command.index("--request-log-jsonl") + 1].removeprefix("/logs/")
                inspected = self.inspection(config, identity, log)
                self.assertEqual(command, inspected["Config"]["Cmd"])
                return subprocess.CompletedProcess(args, 0, stdout="container-id\n")
            self.assertEqual(args, [
                "image", "inspect", "--format", "{{json .Config.Entrypoint}}", identity.image_id,
            ])
            return subprocess.CompletedProcess(args, 0, stdout=json.dumps(self.entrypoint))

        launched, reported = io.StringIO(), io.StringIO()
        with (
            mock.patch.object(lifecycle.shutil, "which", return_value="docker"),
            mock.patch.multiple(
                lifecycle, docker=docker, inspect_container=lambda _: inspected,
                require_gpu_idle=lambda: None, port_is_open=lambda _: False,
                image_id=lambda _: identity.image_id, image_binary_sha256=lambda _: identity.binary_sha256,
                wait_for_health=lambda *_: None, fetch_status=lambda _: live,
            ),
        ):
            with redirect_stdout(launched):
                launch.handler(launch)
            with redirect_stdout(reported):
                query.handler(query)
            self.table.write_bytes(self.bytes + b"\n")
            with self.assertRaisesRegex(LifecycleError, "digest_mismatch"):
                query.handler(query)
        self.assertEqual(json.loads(launched.getvalue())["spec_cost_table"], live["speculative"])
        self.assertEqual(json.loads(reported.getvalue())["speculative"], live["speculative"])
        self.assertNotIn(str(self.root), launched.getvalue() + reported.getvalue())

    def test_inspected_mounts_entrypoint_and_argv_cannot_drift(self):
        self.stage()
        config = self.config()
        identity = self.identity(config)
        with mock.patch.object(lifecycle, "image_entrypoint", return_value=self.entrypoint):
            for reason, corrupt in (
                ("mount configuration", lambda row: row["Mounts"][-1].update(RW=True)),
                ("mount configuration", lambda row: row["Mounts"][-1].update(Type="volume")),
                ("mount source", lambda row: row["Mounts"][-1].update(Source=str(self.root))),
                ("unexpected mounts", lambda row: row["Mounts"][-1].update(Destination="/wrong")),
                ("unexpected mounts", lambda row: row["Mounts"].append(
                    dict(row["Mounts"][0], Destination="/extra"))),
                ("unexpected mounts", lambda row: row["HostConfig"].update(Tmpfs={"/extra": ""})),
                ("unexpected mounts", lambda row: row["Mounts"].append(row["Mounts"][0])),
                ("entrypoint", lambda row: row["Config"].update(Entrypoint=["/bin/sh", "-c"])),
                ("command", lambda row: row["Config"]["Cmd"].__setitem__(0, "/bin/true")),
                ("command", lambda row: row["Config"]["Cmd"].append("--spec-cost-table-on-refusal=adaptive")),
                ("command", lambda row: row["Config"]["Cmd"].append("--host=127.0.0.1")),
            ):
                with self.subTest(reason=reason, case=corrupt.__code__.co_firstlineno):
                    row = self.inspection(config, identity)
                    corrupt(row)
                    with self.assertRaisesRegex(LifecycleError, reason):
                        lifecycle.verify_container_configuration(config, row)

    def test_start_refuses_aliased_writable_pin_mount(self):
        self.stage()
        directory = self.table.parent
        self.table = Path(f"/{self.table}")
        self.config()
        raw = json.loads(self.path.read_text())
        for field, source in (("request_log_dir", directory), ("checkpoint_dir", directory.parent)):
            with self.subTest(field=field):
                self.path.write_text(json.dumps({**raw, field: str(source)}))
                identity = self.identity(load_config(self.path))
                expected = [part for key, value in dataclasses.asdict(identity).items()
                            for part in ("--expect-" + key.replace("_", "-"), value)]
                launch = lifecycle.create_parser().parse_args(["start", "--config", str(self.path), *expected])
                with (
                    mock.patch.object(lifecycle.shutil, "which", return_value="docker"),
                    mock.patch.multiple(
                        lifecycle, inspect_container=lambda _: None,
                        require_gpu_idle=lambda: None, port_is_open=lambda _: False,
                        image_id=lambda _: identity.image_id,
                        image_binary_sha256=lambda _: identity.binary_sha256,
                    ),
                    mock.patch.object(lifecycle, "docker", side_effect=AssertionError(
                        "docker run reached with overlapping writable and read-only mounts"
                    )) as docker,
                    self.assertRaisesRegex(LifecycleError, "separate from writable mounts"),
                ):
                    launch.handler(launch)
                docker.assert_not_called()

    def test_adaptive_first_install_and_restart_do_not_substitute_bytes(self):
        strict = self.config()
        config = self.config(adaptive=True)
        identity = self.identity(config)
        self.assertEqual(identity, self.identity(strict))
        previous_umask = os.umask(0o002)
        try:
            lifecycle.verify_spec_cost_table(config, prepare=True)
        finally:
            os.umask(previous_umask)
        for directory in (self.table.parent.parent, self.table.parent):
            self.assertEqual(stat.S_IMODE(directory.stat().st_mode), 0o700)
        directory = self.table.parent.stat().st_ino
        self.assertEqual(list(self.table.parent.iterdir()), [])
        with self.assertRaisesRegex(LifecycleError, "table_unavailable"):
            lifecycle.verify_spec_cost_table(strict)
        for content, reason in ((None, "table_unavailable"), (self.bytes + b" ", "digest_mismatch"),
                                (self.bytes, None)):
            with self.subTest(reason=reason):
                if content is not None:
                    self.table.write_bytes(content)
                lifecycle.verify_spec_cost_table(config)
                outcome = lifecycle.verify_status(config, identity, self.status(config, identity, reason=reason))
                self.assertEqual(outcome["state"], "degraded" if reason else "loaded")
                self.assertEqual(outcome["loaded_sha256"], None if reason else self.digest)
                self.assertEqual(self.table.parent.stat().st_ino, directory)
                if content is not None:
                    self.assertEqual(self.table.read_bytes(), content)
                    self.table.unlink()
        self.table.symlink_to(self.key)
        lifecycle.verify_spec_cost_table(config)
        with self.assertRaisesRegex(LifecycleError, "table_unavailable"):
            lifecycle.verify_spec_cost_table(strict)
        self.table.unlink()
        (self.table.parent / "unexpected-file").touch()
        with self.assertRaisesRegex(LifecycleError, "must contain only the table"):
            lifecycle.verify_spec_cost_table(config)

    def test_adaptive_pin_rejects_an_existing_writable_ancestor(self):
        config = self.config(adaptive=True)
        ancestor = self.table.parent.parent
        ancestor.mkdir()
        ancestor.chmod(0o770)
        with self.assertRaisesRegex(LifecycleError, "externally writable"):
            lifecycle.verify_spec_cost_table(config, prepare=True)
        self.assertFalse(self.table.parent.exists())
        self.assertEqual(stat.S_IMODE(ancestor.stat().st_mode), 0o770)

    def test_adaptive_pin_validates_concurrent_directory_creation(self):
        mkdir = Path.mkdir
        for leaf in (False, True):
            for mode in (0o750, 0o770):
                with self.subTest(leaf=leaf, mode=oct(mode)):
                    self.table = self.root / f"prices-{leaf}-{mode:o}" / self.digest / "table.json"
                    config = self.config(adaptive=True)
                    directory = self.table.parent
                    winner = directory if leaf else directory.parent

                    def interleave(path, *args, **kwargs):
                        if path == winner:
                            mkdir(path)
                            path.chmod(mode)
                        return mkdir(path, *args, **kwargs)

                    with mock.patch.object(Path, "mkdir", interleave):
                        if mode == 0o770:
                            with self.assertRaisesRegex(LifecycleError, "externally writable"):
                                lifecycle.verify_spec_cost_table(config, prepare=True)
                        else:
                            lifecycle.verify_spec_cost_table(config, prepare=True)
                            self.assertTrue(directory.is_dir())
                    self.assertEqual(stat.S_IMODE(winner.stat().st_mode), mode)
                    if not leaf and mode == 0o770:
                        self.assertFalse(directory.exists())

    def test_adaptive_pin_does_not_mask_host_io_failure(self):
        self.stage()
        config = self.config(adaptive=True)
        for code in (errno.ENOMEM, errno.ENFILE, errno.EMFILE, errno.ENOBUFS, errno.EIO):
            with self.subTest(code=code):
                with (
                    mock.patch.object(lifecycle.os, "open", side_effect=OSError(code, os.strerror(code))),
                    self.assertRaises(LifecycleError) as failure,
                ):
                    lifecycle.verify_spec_cost_table(config)
                self.assertEqual(failure.exception.__cause__.errno, code)

    def test_status_never_qualifies_degraded_or_unrequested_prices_as_strict(self):
        config = self.config()
        identity = self.identity(config)
        for mutated in (
            dict(state="degraded", costs_pinned=False, loaded_sha256=None, refusal_reason="profile_mismatch"),
            dict(loaded_sha256="0" * 64), dict(expected_sha256="0" * 64),
            dict(on_refusal="adaptive"), dict(costs_pinned=False),
        ):
            status = self.status(config, identity)
            status["speculative"].update(mutated)
            with self.subTest(mutated=mutated), self.assertRaisesRegex(LifecycleError, "speculative cost table"):
                lifecycle.verify_status(config, identity, status)
