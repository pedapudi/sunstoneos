#!/usr/bin/env python3
"""Run the MIPS firmware heap against the unified allocator and a host firmware page walker."""
import argparse
from pathlib import Path
import subprocess

GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    binary = args.output / "pvr-fw-heap"
    subprocess.run(["clang-21", "-std=c11", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I", str(ROOT / "include"),
                    str(ROOT / "checks/pvr-fw-heap.c"), str(ROOT / "drivers/gpu/pvr_fw_heap.c"),
                    str(ROOT / "kernel/umem/umem.c"), "-o", str(binary)], check=True)
    subprocess.run([str(binary.resolve())], check=True)


if __name__ == "__main__":
    main()
