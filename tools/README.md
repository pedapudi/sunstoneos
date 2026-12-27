# Host tools and USB recovery access

The `tools/` directory contains host scripts for configuring builds, managing
USB permissions, enforcing xHCI safety, inspecting Neural Processing Unit (NPU)
models and running boards through the queue.

For physical FEL pad wiring and the read-only `check-fel-input.py` diagnostic,
see [board wiring](../docs/board-wiring.md). For the coordinator-reviewed
watchdog-expiry diagnostic (`build-watchdog-expiry.sh`,
`check-watchdog-expiry.py`), see [the protected watchdog procedure](../docs/watchdog-expiry.md).

`usb-access.py` manages Linux Access Control Lists (ACLs) on the Allwinner FEL
USB recovery device (`1f3a:efe8`), discovering the current bus address on every
call and refusing ambiguous matches. It requires Python 3, `getfacl` and
`setfacl`.

`usb_guard.py` records intended board re-enumerations in the shared boot-local
state `/tmp/mimus-usb-churn.json` (locked by `/tmp/mimus-usb-churn.lock`, kept
at those historical names for compatibility with existing tools), pauses for
6 s on the same controller after an error, and refuses work after a failed xHCI
controller or port enumeration. Set `SUNSTONE_USB_BOARD_WINDOW_S` to adjust the
unexplained-connect window and `SUNSTONE_USB_HEALTH=warn` to warn instead of
refusing (each falls back to the matching `MIMUS_USB_*` variable). See
[USB safety](../docs/board-runner.md#usb-safety) for the full policy.

## Access across board resets

Install a per-port udev session rule so permissions persist across board resets
until the host reboots:

```sh
sudo python3 tools/usb-access.py enable-session --port 3-3
python3 tools/usb-access.py check-session --port 3-3
sudo python3 tools/usb-access.py disable-session --port 3-3
```

Omit `--port` only when a single board is attached. Runners accept `--port` or
`SUNSTONE_USB_PORT=3-1` (with `--port` taking precedence) and refuse multiple
matching devices when unselected. Keep each board on its assigned port because
FEL exposes no unique serial number.

The root-owned helper, ACL backups and udev rule live under `/run` and vanish on
host reboot. Re-run `enable-session` after editing `usb-access.py` to refresh
the installed helper. `disable-session` works with the board attached or
unplugged, removing the rule and restoring the saved ACL unless another process
modified it (in which case the rule is still removed and the backup is kept).

Before an intentional reset, run `check-session` to verify rule ownership,
port, user and node access. After a reset, discovery waits for udev permissions
before sending USB traffic. `checks/usb-session.py` tests ACL adoption,
reconnects, conflicts and undo with `udevadm verify`.

## Access to one device node

For a single USB device lifetime without a udev rule, use `grant` and `revoke`:

```sh
python3 tools/usb-access.py status
sudo python3 tools/usb-access.py grant
sudo python3 tools/usb-access.py revoke
```

Under `sudo`, the target user defaults to the caller (`--user NAME` overrides
it). `grant` saves the original ACL under `/run/sunstoneos-usb-access` (root
only), may widen the ACL mask for read/write access, and preserves the original
backup across repeated grants. `revoke` restores the original ACL and mask and
refuses a changed device identity or unexpected ACL edit. If a stale backup
collides with a reused bus address, reconnect the board to obtain a fresh
device node. To strip a manual `setfacl` entry without restoring the original
mask, run `sudo python3 tools/usb-access.py remove-user`.

## Native runtime access

The [native USB runtime](../docs/usb.md) shares USB ID `1f3a:efe8` with device
revision `0100`, whereas the boot ROM uses revision `02b3`. The session udev
rule covers both. FEL loaders reject revision `0100` on the host before
sending requests. Discovery treats transient `ENODEV` and missing sysfs entries
during disconnect as temporary absence within the reconnect deadline
(`checks/usb-disconnect.py`).

After a failed ROM return, loaders record the failed device instance in
`~/.cache/sunstoneos/recovery-required.json` and refuse it even if a cached ROM
descriptor remains visible. Independent hardware recovery must produce a fresh
instance passing ROM verification. `check-session` checks permissions only and
does not prove ROM execution. `usb-diagnostic.py` exercises the RAM-only USB
runtime and ROM return, while `read-returned-result.py` reads diagnostics only
from an independently returned ROM instance.

## NPU model inspection

`inspect-nbg.py MODEL` outputs JSON metadata for a compiled NBG `0x1001e`
binary without executing commands ([NPU documentation](../docs/npu.md)).
`npu-conv-fixture.py` generates a small ONNX convolution and exact reference,
and `npu-conv-pipeline.sh` runs the pinned host compiler and simulator
([NPU compiler setup](../docs/npu-compiler.md)). Inspection alone does not
establish board safety or compatibility.

## Build, package, submit and wait

- `configure.py SRC BUILD [cmake args]` invokes CMake with the AArch64
  toolchain and every dependency path derived from `sources.lock.json` via
  `checks/image_dependencies.py`. Missing dependencies fail with the fetch
  command, and explicit `-D` options override pinned defaults.
- Follow [the runner guide](../docs/board-runner.md#build-package-submit-and-wait)
  for offline preparation of changed packages and queued submission.
  `board.py submit` freezes inputs. The daemon runs the image with a FAT32
  bench volume (`fat32_image.py`). Choose `--no-wait` for independent work
  or `--wait` for the result.
  Keep ad hoc scripts out of the build cache.
- `clean-generated.py` previews and (with `--apply`) removes generated files
  under the build cache, trash and scratch directories while protecting
  sources, evidence, queue databases and referenced builds.
