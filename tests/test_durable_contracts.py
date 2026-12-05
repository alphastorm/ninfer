"""Independent K1/K2 canonical JSON and HMAC oracle for production store bytes."""

import hashlib
import hmac
import json
import subprocess
import sys
import unittest


def canonical(value):
    if isinstance(value, dict):
        for key, item in value.items():
            if not key.isascii():
                raise ValueError("non-ASCII metadata key")
            canonical(item)
    elif isinstance(value, list):
        for item in value:
            canonical(item)
    elif isinstance(value, int):
        if not -(1 << 63) <= value < 1 << 64:
            raise ValueError("invalid integer")
    elif not (value is None or isinstance(value, str)):
        raise ValueError("noncanonical type")
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode("utf-8")


class DurableContracts(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.production = json.loads(subprocess.check_output([EXECUTABLE, "--contract-values"]))

    def test_canonical_known_answer(self):
        self.assertEqual(self.production["canonical"].encode(),
                         b'{"a":"\\t\\n\\u0000\xc3\xb1","z":[-9223372036854775808,null,18446744073709551615]}')

    def test_exact_manifest_mac_and_qwen4_projection(self):
        raw = b"public-fixture-only-not-a-production-credential"
        origin = hmac.digest(raw, b"ninfer-checkpoint-manifest-origin-v1", "sha256")
        self.assertEqual(origin.hex(), self.production["origin_key"])
        text = self.production["manifest"].encode("utf-8")
        manifest = json.loads(text)
        self.assertEqual(canonical(manifest), text)
        self.assertEqual(hmac.digest(origin, text, "sha256").hex(), self.production["mac"])
        self.assertNotEqual(hmac.digest(raw, text, "sha256").hex(), self.production["mac"])
        identity = manifest["runtime_fingerprint"]
        spec = identity["native_layout"]
        self.assertEqual(spec["continuation_codec"], "qwen4-checkpoint-set/1")
        self.assertEqual(identity["engine"]["context_capacity_bytes"], 1 << 30)
        self.assertEqual(identity["engine"]["linear_state_dtype"], "bf16")
        self.assertNotIn("kv_capacity", identity["engine"])
        projected = {name: identity[name] for name in ("engine", "frontend", "model", "native_layout", "responses")}
        self.assertEqual(identity["deployment"]["effective_config_sha256"],
                         hashlib.sha256(canonical(projected)).hexdigest())
        state = {name: spec[name] for name in ("state_alignment", "state_bytes", "state_fields", "draft_ring")}
        self.assertEqual(spec["state_layout_sha256"], hashlib.sha256(canonical(state)).hexdigest())
        for pool in spec["pools"]:
            expected = pool.pop("layout_sha256")
            self.assertEqual(expected, hashlib.sha256(canonical(pool)).hexdigest())


if __name__ == "__main__":
    EXECUTABLE = sys.argv.pop(1)
    unittest.main()
