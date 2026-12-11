#!/usr/bin/env python3
"""Read accelerator and storage owner transitions through the public registry."""
import argparse
import subprocess
from pathlib import Path

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--output", required=True, type=Path)
out = parser.parse_args().output
out.mkdir(exist_ok=True, parents=True)
binary = out / "obs-accel"
sources = ["runtime/obs.c", "apps/os/obs-accel.c", "apps/os/obs-owner-stats.c", "checks/obs-accel.c"]
subprocess.run(["clang-21", "-std=c11", "-DSUNSTONE_SYSINFO", "-DSUNSTONE_COUNTER_MODEL",
                "-g", "-O1", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                "-Wall", "-Wextra", "-Werror", "-I", root / "include", *[root / s for s in sources],
                "-o", binary], check=True)
subprocess.run([binary], check=True)
