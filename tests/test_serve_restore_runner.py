"""Exercise the restart driver's provenance and cleanup without starting Serve."""
from __future__ import annotations

import hashlib
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import test_serve_restore_real as runner
from tools.smoke import qwen4, serve_process


class RunnerContractTest(unittest.TestCase):
    version = (f"ninfer-serve upstream_base_sha={'a' * 40} "
               f"patch_stack_sha={'b' * 40} source_dirty=false")

    def test_complete_provenance(self):
        self.assertEqual(serve_process.build_provenance(self.version), ("b" * 40, "a" * 40))

    def test_unknown_missing_or_malformed_upstream_base(self):
        versions = [self.version.replace("a" * 40, value)
                    for value in ("unknown", "", "a" * 39, "a" * 41, "A" * 40)]
        versions.append(self.version.replace(f"upstream_base_sha={'a' * 40} ", ""))
        for version in versions:
            with self.subTest(version=version), self.assertRaisesRegex(
                RuntimeError, "valid upstream-base provenance missing"
            ):
                serve_process.build_provenance(version)

    def test_dirty_source_is_refused(self):
        version = self.version.replace("source_dirty=false", "source_dirty=true")
        with self.assertRaisesRegex(RuntimeError, "clean binary source provenance missing"):
            serve_process.build_provenance(version)

    def test_same_size_different_artifact_does_not_prove_restore(self):
        original = b"artifact"
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "artifact.ninfer"
            target.write_bytes(original)
            with patch.dict(qwen4.ARTIFACT, size_bytes=len(original),
                            sha256=hashlib.sha256(original).hexdigest()):
                qwen4.verify_artifact(target)
                target.write_bytes(b"tampered")
                with self.assertRaisesRegex(RuntimeError, "pinned Qwen4 fixture"):
                    qwen4.verify_artifact(target)

    def test_successful_cleanup_preserves_primary_error(self):
        primary = RuntimeError("startup failed")
        calls = []
        with self.assertRaises(RuntimeError) as caught:
            runner.reraise_after_stop(primary, lambda: calls.append("stop"))
        self.assertIs(caught.exception, primary)
        self.assertEqual(calls, ["stop"])

    def test_failed_cleanup_preserves_primary_and_cause(self):
        primary = RuntimeError("startup failed")
        cleanup = RuntimeError("stop failed")

        def stop():
            raise cleanup

        with self.assertRaises(RuntimeError) as caught:
            runner.reraise_after_stop(primary, stop)
        self.assertIs(caught.exception, primary)
        self.assertIs(caught.exception.__cause__, cleanup)


if __name__ == "__main__":
    unittest.main()
