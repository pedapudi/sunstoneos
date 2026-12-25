# Bound shared USB transition ownership to native execution

Status is **open**. [`tools/usb_guard.py`](../../tools/usb_guard.py) enforces per-board re-enumeration event tracking, error pauses (`ERROR_PAUSE_S`), host xHCI controller health, and the ban on `USBDEVFS_RESET` (used by DDR restore, watchdog checks, native USB diagnostic, and DMA observer). A planned re-enumeration of a healthy board no longer blocks on other boards. Meanwhile, the queue runner `tools/board.py` owns returning launches and replaces the guard with a no-op in its DDR path. This design specifies the scoping rule for any launch path that uses `usb_guard.reenumeration`.

## Scoping the re-enumeration guard

A returning transport holds its per-port lock across admission, RAM backup, upload, native execution, report capture, and restoration. `usb_guard.reenumeration` must wrap only the launch interval that can replace the USB ROM instance (executing the SRAM launcher at `0x52000` through discovering the successor ROM instance with host permissions on the original physical port). RAM backup, upload, report reads, and restoration stay outside the guard so bulk transfers are never classified as bus transitions.

The transport exposes one `launch()` callback guarded by a single-use latch (refusing direct execution outside it).

- Acquire `usb_guard.reenumeration`, re-verify entry admission after any wait, record the native attempt, run the launcher once, and wait for the permitted successor.
- On pre-launch admission failure, unwind the re-enumeration event and retain dirty state under the physical port lock.
- On uncertain launch or successor timeout, record the error pause inside `usb_guard.reenumeration`.
- On post-successor report or restore failure, retain the physical port outside the re-enumeration event.
- Verify device instance identity on every transfer and stop at the first transport error.

The guard's 300-second stale-event limit (`MAX_EVENT_S`) prevents a crashed process from blocking a board indefinitely.

## Source basis and open work

In pinned `sunxi-tools` (`b92f4ed3115a520e3ec406697d268239e3f29488`, `fel_lib.c` and `fel.c`), normal RAM commands perform synchronous bulk transfers and close libusb cleanly at exit without triggering re-enumeration. Recorded host xHCI controller lockups (2026-10-14 and 2026-12-13) stemmed from continued transfers to a disconnected device and `USBDEVFS_RESET` on an unresponsive port, which is why identity checks, first-failure stop, and the reset ban remain mandatory. Scoping adds zero native work and only one pre-launch admission recheck.

Open work is deciding whether `tools/board.py` adopts this launch-interval guard or documents why queue port serialization supersedes it, and adding host fixtures verifying that backup/upload/report/restore stay outside the guard while launch/successor stay inside it.
