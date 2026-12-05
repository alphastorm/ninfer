"""Compare the same greedy requests across fresh process lifetimes, not across modes."""

import subprocess
import sys
import tempfile
from pathlib import Path


def sample(binary, mode, *args):
    run = subprocess.run([binary, mode, *args], stdout=subprocess.PIPE, text=True)
    if run.returncode == 77:
        print(run.stdout, end="")
        sys.exit(77)
    run.check_returncode()
    rows = [[int(x) for x in line.split()[1:]] for line in run.stdout.splitlines()
            if line.startswith("ids:")]
    if len(rows) != 2 or any(len(ids) != 16 for ids in rows):
        raise ValueError(f"incomplete {mode} token observations: {rows}")
    return rows


if __name__ == "__main__":
    binary, mode = sys.argv[1:]
    if mode == "replay-none":
        runs = [sample(binary, mode) for _ in range(2)]
    elif mode == "replay-pinned":
        with tempfile.TemporaryDirectory() as directory:
            table = Path(directory) / "costs.json"
            runs = [sample(binary, "replay-save", table),
                    sample(binary, mode, table), sample(binary, mode, table)]
    else:
        raise ValueError(f"unknown replay mode: {mode}")
    for trial in runs[1:]:
        for prompt, (left, right) in enumerate(zip(runs[0], trial)):
            if left != right:
                raise SystemExit(f"{mode} prompt {prompt}: fresh processes emitted {left} vs {right}")
