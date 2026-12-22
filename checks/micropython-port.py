#!/usr/bin/env python3
"""Run the pinned board interpreter against host streams, files and native registry objects."""
import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [["--cache", "{cache}", "--output", "{output}"]]
CHECK_INPUTS = ["checks/micropython", "cmake/micropython.cmake", "runtime/micropython",
                "runtime/obs.c", "runtime/obs-log.c", "apps/os/python-service.c",
                "apps/os/python-service.h", "include/sunstone_file_request.h", "include/sunstone_storage.h", "sources.lock.json"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    cache, output = args.cache.resolve(), args.output.resolve()
    subprocess.run([sys.executable, ROOT / "tools/fetch-sources.py", "micropython",
                    "--cache", cache / "sources"], check=True)
    subprocess.run(["cmake", "-S", ROOT / "checks/micropython", "-B", output,
                    f"-DSUNSTONE_SOURCE_CACHE={cache}/sources"], check=True)
    subprocess.run(["cmake", "--build", output, "--parallel", "4"], check=True)
    subprocess.run([sys.executable, ROOT / "checks/micropython/check.py", output / "python-host"], check=True)


if __name__ == "__main__":
    main()
