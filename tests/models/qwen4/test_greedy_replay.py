"""Compare the same greedy requests across fresh process lifetimes, not across modes."""

import subprocess
import sys


def sample(binary, mode):
    run = subprocess.run([binary, mode], stdout=subprocess.PIPE, text=True)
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
    first, second = sample(binary, mode), sample(binary, mode)
    for prompt, (left, right) in enumerate(zip(first, second)):
        if left != right:
            raise SystemExit(f"{mode} prompt {prompt}: fresh processes emitted {left} vs {right}")
