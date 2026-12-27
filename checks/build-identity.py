#!/usr/bin/env python3
"""Check that the OS image's build identity follows contents, flags and options.

The check copies the repository into a scratch directory and only configures it;
nothing is compiled. Supply central-build cache options after "--" to override the defaults.
That the identities do not depend on the checkout or build path is
checks/build-id-checkout-path.py's subject.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

import image_dependencies

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--work', '{output}']]
IDENTITY = "os-image/build-id.txt"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True, help="scratch directory for source copies and builds")
    parser.add_argument("cmake_args", nargs="*", help="cache options such as -DFREERTOS_DIR=...")
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="build-identity-", dir=args.work))
    options = [x for x in args.cmake_args if not x.startswith("-DCMAKE_TOOLCHAIN_FILE=")]

    if not options:
        try:
            options = image_dependencies.cmake_arguments() + ["-DSUNSTONE_EXTERNAL_APPLICATIONS="]
        except image_dependencies.MissingDependency as error:
            parser.error(str(error))

    def copy(name):
        tree = work / name
        shutil.copytree(ROOT, tree, ignore=shutil.ignore_patterns(".git", "__pycache__"))
        return tree

    def configure(tree, build, *extra):
        result = subprocess.run(["cmake", "-S", str(tree), "-B", str(work / build),
                                 f"-DCMAKE_TOOLCHAIN_FILE={tree}/cmake/aarch64-clang.cmake",
                                 "-DSUNSTONE_A733_OS=ON", *options, *extra], capture_output=True, text=True)
        return result

    def identity(tree, build, *extra):
        result = configure(tree, build, *extra)
        assert result.returncode == 0, result.stdout + result.stderr
        return (work / build / IDENTITY).read_text().strip()

    first, second = copy("checkout-a"), copy("checkout-b")
    base = identity(first, "build-a")

    # A source that only the host models compile leaves the OS image's identity as it is; a header of the OS's network
    # stack changes it, and so does a command-line definition.
    model = second / "platform/qemu-smp/platform.c"
    model.write_text(model.read_text() + "\n/* identity check */\n")
    unrelated = identity(second, "build-model-source")
    assert unrelated == base, (base, unrelated)
    header = second / "network/include/FreeRTOSConfig.h"
    header.write_text(header.read_text() + "\n/* identity check */\n")
    changed = identity(second, "build-b")
    assert changed != base, (base, changed)
    flagged = identity(first, "build-flags", "-DCMAKE_C_FLAGS=-DSUNSTONE_IDENTITY_CHECK=1")
    assert flagged != base, (base, flagged)

    # Option-selected code is part of the OS image identity.
    option = identity(first, "build-option", "-DSUNSTONE_A733_OS_STACK_WATERMARK=ON")
    assert option != base, (base, option)

    # A FreeRTOS tree that differs from the lock is refused at configure time.
    freertos = next(x.split("=", 1)[1] for x in options if x.startswith("-DFREERTOS_DIR="))
    modified = work / "freertos"
    shutil.copytree(freertos, modified)
    tasks = modified / "tasks.c"
    tasks.write_bytes(tasks.read_bytes() + b"\n")
    result = configure(first, "build-freertos", f"-DFREERTOS_DIR={modified}")
    assert result.returncode != 0 and "does not match the freertos files" in " ".join(result.stderr.split()), result.stderr

    # The central build states that TinyUSB is required.
    result = configure(first, "build-no-tinyusb", "-DTINYUSB_DIR=")
    assert result.returncode != 0 and "Set TINYUSB_DIR" in " ".join(result.stderr.split()), result.stderr
    print(f"build identity checks passed in {work}")


if __name__ == "__main__":
    main()
