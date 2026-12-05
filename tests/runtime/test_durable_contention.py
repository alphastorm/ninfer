"""Compare and round-trip both Device-staged and Host-first C2 checkpoints."""
import os
import subprocess
import sys
import tempfile


def main():
    if not os.environ.get("NINFER_TEST_QWEN4_DFLASH2_MODEL"):
        return 77
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([sys.argv[1], tmp, os.environ["NINFER_TEST_QWEN4_HOST_BYTES"],
                        os.environ["NINFER_TEST_QWEN4_FRAGMENT_BYTES"]], check=True, timeout=600)
    return 0


if __name__ == "__main__":
    sys.exit(main())
