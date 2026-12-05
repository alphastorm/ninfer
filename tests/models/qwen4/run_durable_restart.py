"""Exercise both sides of a native checkpoint in independent processes on the target GPU."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib


def png():
    def chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data
                + struct.pack(">I", zlib.crc32(kind + data)))
    rows = b"".join(b"\0" + bytes((x + y) % 256 for x in range(64 * 3)) for y in range(64))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 64, 64, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("binary", type=Path)
    p.add_argument("backend", choices=("none", "mtp", "dflash2"))
    args = p.parse_args()
    artifact = os.environ.get("NINFER_QWEN4_TEST_ARTIFACT")
    if not artifact:
        return 77
    if Path(artifact).stat().st_size != 34_205_682_944:
        p.error("gate requires the pinned Qwen4-35B-A3B artifact from INTEGRATION.md")
    with tempfile.TemporaryDirectory(prefix="qwen4-native-") as d:
        Path(d, "image.png").write_bytes(png())
        binary = args.binary.resolve()
        for stage in ("export", "import", "different-backend", "different-dtype"):
            result = subprocess.run([binary, stage, d, args.backend], check=False)
            if result.returncode:
                return result.returncode
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
