"""Compare and round-trip both Device-staged and Host-first C2 checkpoints."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    if not os.environ.get("NINFER_TEST_QWEN4_DFLASH2_MODEL"):
        return 77
    with tempfile.TemporaryDirectory() as tmp:
        inventories = []
        host_bytes = os.environ["NINFER_TEST_QWEN4_HOST_BYTES"]
        for route, size in [("staged", "0"), ("host", host_bytes)]:
            out = Path(tmp) / route
            subprocess.run([sys.argv[1], out, size, host_bytes], check=True, timeout=600)
            inventories.append(json.loads((out / "inventory.json").read_bytes()))
        if inventories[0] != inventories[1]:
            raise ValueError("Host and Device-staged descriptors or delivered bytes differ")
        subprocess.run([sys.argv[1], "--fragment", os.environ["NINFER_TEST_QWEN4_FRAGMENT_BYTES"]],
                       check=True, timeout=600)
    return 0


if __name__ == "__main__":
    sys.exit(main())
