#!/usr/bin/env python3
"""Runs a command while other processes keep every logical processor busy.

    python tools/run_under_load.py [--per-cpu 2] -- <command> [arguments]

Tests have to pass on a computer that does something else at the same time. This makes a test that depends on being
scheduled promptly fail here and not in a release. The load ends with the command, also when this process is killed.
"""

import argparse
import os
import subprocess
import sys
from typing import List

# Ends as soon as the pipe to its parent closes, however the parent ended.
BURNER = """
import os, sys, threading
threading.Thread(target=lambda: (sys.stdin.buffer.read(), os._exit(0)), daemon=True).start()
while True:
    pass
"""


def run_under_load(command: List[str], burners: int) -> int:
    processes = [subprocess.Popen([sys.executable, "-c", BURNER], stdin=subprocess.PIPE) for _ in range(burners)]
    try:
        return subprocess.run(command, check=False).returncode
    finally:
        for process in processes:
            if process.stdin:
                process.stdin.close()
        for process in processes:
            process.wait()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--per-cpu", type=int, default=2, help="busy processes per logical processor")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    arguments = parser.parse_args()
    command = arguments.command[1:] if arguments.command[:1] == ["--"] else arguments.command
    if not command:
        parser.error("no command given")
    burners = arguments.per_cpu * (os.cpu_count() or 1)
    print(f"[load] {burners} busy processes while this runs: {subprocess.list2cmdline(command)}", flush=True)
    return run_under_load(command, burners)


if __name__ == "__main__":
    sys.exit(main())
