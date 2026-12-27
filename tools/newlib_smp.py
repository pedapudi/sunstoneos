"""Inputs shared by the Newlib builder and image configuration."""
import hashlib
import json
from pathlib import Path

root = Path(__file__).resolve().parents[1]


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


flags = "-O2 -g -march=armv8-a -mstrict-align -ffunction-sections -fdata-sections -D__DYNAMIC_REENT__ -DREENTRANT_SYSCALLS_PROVIDED"
patch = root / "patches/newlib-reclaim.patch"
options = ["--target=aarch64-none-elf", "--disable-multilib", "--disable-libgloss",
           "--disable-newlib-supplied-syscalls", "--enable-newlib-multithread",
           "--enable-newlib-retargetable-locking", "--enable-newlib-reent-check-verify",
           "--enable-newlib-io-long-long", "--enable-newlib-io-c99-formats",
           "--enable-newlib-register-fini", "--enable-newlib-mb"]


def distribution(cache, source, toolchain):
    """Return the installation and build paths and the build identity."""
    if not source.is_dir():
        raise FileNotFoundError(source)
    identity = {
        "source": {str(p.relative_to(source)): digest(p) for p in sorted(source.rglob("*")) if p.is_file()},
        "tools": {name: digest(toolchain / "bin" / ("aarch64-none-elf-" + name))
                  for name in ("gcc", "as", "ar", "ranlib")},
        "cc1": digest(toolchain / "libexec/gcc/aarch64-none-elf/14.3.1/cc1"),
        "flags": flags, "options": options, "builder": digest(root / "tools/build-newlib-smp.py"),
        "patch": digest(patch),
    }
    key = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()[:16]
    return cache / "host" / ("newlib-smp-" + key), cache / "build/newlib-smp" / key, identity
