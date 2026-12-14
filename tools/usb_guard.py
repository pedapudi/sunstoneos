"""USB safety for shared board work: churn budget and host health.

On 2026-10-14 the host's PCH xHCI controller (0000:80:14.0) hung
("xHCI host not responding to stop endpoint command", then "HC died") 5.5 s
after a keyboard-mode XIAO disconnected while a tool still had its port open;
every device on that controller was lost, the owner's keyboard, mouse and
Bluetooth adapter included, until a reboot. Earlier boots survived hundreds of
board disconnects, so the risk comes with each abrupt disconnect that finds
transfers in flight. The defect is in the controller; the tools limit how
often they provoke it (docs/developing.md §3.2, "USB safety"):

- Churn budget: every intentional re-enumeration (a flash, RESTART,
  BOOTLOADER, JTAG, a keyboard-mode change) is recorded per board in a state
  file shared by every process (STATE, under /tmp, so one per boot). A new
  one waits until the last one on any board ended SPACING_S ago, and until
  its board has had fewer than BOARD_CAP in the last BOARD_WINDOW_S.
- Health: board work is refused while the kernel log of this boot shows a USB
  host controller that died and was not reset since.
- Placement: a note naming the input devices or Bluetooth adapter a board
  shares its USB controller with (boards work on any port; no advice).

SunstoneOS's A733 boards (tools/board.py, tools/sunstone.py; docs/board-runner.md, "USB safety") add, per physical
port: the count the kernel log shows for each event, a loop guard for re-enumerations no event covers (a board that
resets by itself), and port health (a port whose last enumeration failed). On 2026-12-13 port 3-1 stopped enumerating
twice: after about 30 FEL disconnects 4-6 s apart a FEL ROM timed out its first request and the port then failed its
descriptor reads ("device descriptor read/64, error -110") until the controller was rebound; later the card's OS reset
every 103 s.
"""

from __future__ import annotations

import contextlib
import fcntl
import glob
import json
import os
import re
import subprocess
import sys
import time

# Historical names keep the budget and lock shared with existing worktrees.
# Mimus is the external application that originally supplied this guard.
STATE = "/tmp/mimus-usb-churn.json"
STATE_LOCK = "/tmp/mimus-usb-churn.lock"
SYSFS = "/sys"
BOOT_ID = "/proc/sys/kernel/random/boot_id"

# Defaults, each overridable by its environment variable:
# - 15 s between re-enumerations across all boards: the controller's
#   stop-endpoint timeout is 5 s, and a keyboard-mode boot moves the board
#   twice within about 12 s; one event at a time keeps the controller's
#   endpoint work from overlapping.
# - 12 per board per 10 minutes: six flash cycles of a keyboard-mode board
#   (two re-enumerations each). The incident evening had 18 disconnects in
#   its last 8 minutes.
SPACING_S = 15.0
BOARD_CAP = 12
BOARD_WINDOW_S = 600.0
# An event still open after this long (its process crashed) no longer blocks.
MAX_EVENT_S = 300.0
# Events older than this are dropped from the state file.
KEEP_S = 3600.0

FAILED = re.compile(r"xhci_hcd (\S+): (HC died|xHCI host not responding to "
                    r"stop endpoint command)")
REVIVED = re.compile(r"xhci_hcd (\S+): (new USB bus registered|xHCI Host "
                     r"Controller)")
PCI_ADDRESS = re.compile(r"^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]$")


def _log(message: str) -> None:
  print(message, file=sys.stderr, flush=True)


def _setting(name: str, default=None):
  """Prefer SUNSTONE_USB settings; accept the external application's old names."""
  return os.environ.get("SUNSTONE_USB_" + name,
                        os.environ.get("MIMUS_USB_" + name, default))


def settings() -> tuple[float, int, float]:
  """(spacing s, per-board cap, window s) from the environment."""
  return (float(_setting("SPACING_S", SPACING_S)),
          int(_setting("BOARD_CAP", BOARD_CAP)),
          float(_setting("BOARD_WINDOW_S", BOARD_WINDOW_S)))


# --- Churn budget -----------------------------------------------------------


def _boot_id() -> str:
  try:
    with open(BOOT_ID) as f:
      return f.read().strip()
  except OSError:
    return ""


def _alive(pid: int) -> bool:
  try:
    os.kill(pid, 0)
  except ProcessLookupError:
    return False
  except PermissionError:
    return True
  return True


@contextlib.contextmanager
def _state():
  """The shared state under its lock; saved when the block ends."""
  with open(STATE_LOCK, "a") as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    try:
      with open(STATE) as f:
        state = json.load(f)
    except (OSError, ValueError):
      state = {}
    if state.get("boot_id") != _boot_id():
      state = {"boot_id": _boot_id(), "events": []}
    yield state
    tmp = f"{STATE}.{os.getpid()}"
    with open(tmp, "w") as f:
      json.dump(state, f)
    os.replace(tmp, STATE)


def wait_needed(events: list[dict], board: str, count: int, now: float,
                pid: int | None = None, cap: int | None = None) -> tuple[float, str]:
  """Seconds to wait before `board` may re-enumerate `count` times, and why
  (0 and "" when it may go now). `cap` replaces the per-board cap for a board
  kind whose count per operation differs (BOARD_CAP counts XIAO flashes)."""
  spacing, default_cap, window = settings()
  cap = default_cap if cap is None else cap
  pid = os.getpid() if pid is None else pid
  for e in events:
    # An event that is not exclusive (an A733 image's launch, which lasts until
    # the image stops) holds the spacing from its start but not other boards' work.
    if (e.get("end") is None and e.get("exclusive", True) and e["pid"] != pid and
        _alive(e["pid"]) and now - e["start"] < MAX_EVENT_S):
      return 1.0, (f"board {e['board']} is re-enumerating ({e['what']}, "
                   f"pid {e['pid']})")
  ends = [e.get("end") or e["start"] for e in events if e["pid"] != pid or
          e.get("end") is not None]
  if ends and now - max(ends) < spacing:
    return spacing - (now - max(ends)), (
        f"{spacing:.0f} s between USB re-enumerations of any board "
        "(SUNSTONE_USB_SPACING_S)")
  recent = sorted((e for e in events
                   if e["board"] == board and now - e["start"] < window),
                  key=lambda e: e["start"])
  used = sum(e["count"] for e in recent)
  if used + count > cap:
    excess = used + count - cap
    for e in recent:
      excess -= e["count"]
      if excess <= 0:
        return e["start"] + window - now, (
            f"board {board} re-enumerated {used} times in the last "
            f"{window / 60:.0f} min (cap {cap}, SUNSTONE_USB_BOARD_CAP)")
  return 0.0, ""


@contextlib.contextmanager
def reenumeration(board: str | None, what: str, count: int, log=_log, cap: int | None = None,
                  exclusive: bool = True, sleep=time.sleep, clock=time.time):
  """Holds a place in the churn budget for `count` re-enumerations of
  `board` (its MAC) caused by `what`: waits (printing why) until the budget
  allows them, records the event, and records its end when the block ends.
  count 0 or no board (a UART bridge, which never re-enumerates) passes.
  Yields a dict whose "count" the block may correct to what happened, and
  whose "start" is the event's. `cap` and `exclusive`: see wait_needed."""
  if not board or count <= 0:
    yield {"count": count}
    return
  told = -1e9
  while True:
    with _state() as state:
      now = clock()
      events = [e for e in state["events"] if now - e["start"] < KEEP_S]
      wait, why = wait_needed(events, board, count, now, cap=cap)
      if wait <= 0:
        event = {"board": board, "what": what, "count": count, "start": now,
                 "end": None, "pid": os.getpid()}
        if not exclusive:
          event["exclusive"] = False
        events.append(event)
      state["events"] = events
    if wait <= 0:
      break
    if now - told >= 30:
      log(f"usb_guard: {what} on board {board} waits {wait:.0f} s: {why}")
      told = now
    sleep(min(max(wait, 0.1), 1.0))
  outcome = {"count": count, "start": event["start"]}
  try:
    yield outcome
  finally:
    with _state() as state:
      for e in state["events"]:
        if (e["pid"] == event["pid"] and e["start"] == event["start"] and
            e["board"] == board):
          e["end"] = clock()
          e["count"] = max(0, int(outcome["count"]))
          outcome["end"] = e["end"]


def expected_reenumerations(command: str, mode: str) -> int:
  """How many times a command re-enumerates an S3 board's USB connection.
  mode: the console's port now ("cdc" or "jtag"). The estimate assumes
  keyboard mode is enabled, so a flash or RESTART costs 2 from keyboard mode
  (off the CDC port, then the new boot's switch back to it) and 1 from
  USB-Serial-JTAG; a flash corrects it afterwards to what happened
  (board.flash_and_verify)."""
  words = command.split()
  word = words[0].upper() if words else ""
  leave = 1 if mode == "cdc" else 0  # the CDC device goes away
  if word == "RESTART" or word == "FLASH":
    return leave + 1  # and the new boot switches back
  if word in ("BOOTLOADER", "JTAG"):
    return leave
  return 0


# --- Host health ------------------------------------------------------------


def kernel_log() -> str | None:
  """This boot's kernel log, or None if it can't be read."""
  try:
    proc = subprocess.run(["journalctl", "-k", "-b", "--no-pager", "-q",
                           "-o", "short-precise"], capture_output=True,
                          text=True, timeout=30)
  except (OSError, subprocess.TimeoutExpired):
    return None
  return proc.stdout if proc.returncode == 0 else None


def failed_controllers(log_text: str) -> dict[str, str]:
  """USB host controllers (PCI address) whose last event in the log is a
  failure, with that log line. A controller registered again later (rebound
  by hand or by tools/host/xhci-watchdog) counts as recovered."""
  failed: dict[str, str] = {}
  for line in log_text.splitlines():
    if m := FAILED.search(line):
      failed[m[1]] = line.strip()
    elif m := REVIVED.search(line):
      failed.pop(m[1], None)
  return failed


def recovery_steps(pci: str, line: str, health_setting: str = "SUNSTONE_USB_HEALTH") -> str:
  return f"""usb_guard: USB host controller {pci} failed during this boot:
  {line}
Every device on it (boards, and any keyboard, mouse or Bluetooth adapter it
serves) stays disconnected until the controller is reset, so board work is
refused. Recovery, by the owner:
  1. Save work and reboot; or reset just that controller (needs sudo):
       echo {pci} | sudo tee /sys/bus/pci/drivers/xhci_hcd/unbind
       sleep 2; echo {pci} | sudo tee /sys/bus/pci/drivers/xhci_hcd/bind
     (tools/host/README.md describes an optional watchdog that does this).
  2. Check that the boards are back: ls -l /dev/serial/by-id/
{health_setting}=warn proceeds anyway."""


_health_checked = 0.0


def check_health(log=_log, read_log=None) -> None:
  """Refuses board work (SystemExit) while a USB host controller that died
  this boot has not been reset. Checked at most once a minute per process."""
  global _health_checked
  if time.monotonic() - _health_checked < 60:
    return
  text = (read_log or kernel_log)()
  if text is None:
    log("usb_guard: warning: cannot read the kernel log (journalctl -k -b); "
        "USB host health not checked")
    return
  failed = failed_controllers(text)
  if failed:
    health_setting = "SUNSTONE_USB_HEALTH" if "SUNSTONE_USB_HEALTH" in os.environ else (
        "MIMUS_USB_HEALTH" if "MIMUS_USB_HEALTH" in os.environ else "SUNSTONE_USB_HEALTH")
    message = "\n".join(recovery_steps(pci, line, health_setting)
                        for pci, line in failed.items())
    if _setting("HEALTH") == "warn":
      log(message + f"\nusb_guard: {health_setting}=warn: continuing")
    else:
      raise SystemExit(message)
  _health_checked = time.monotonic()


def pci_controller(sysfs_path: str) -> str | None:
  """The PCI address of the USB host controller above a sysfs device."""
  parts = os.path.realpath(sysfs_path).split("/")
  for i, part in enumerate(parts):
    if re.fullmatch(r"usb\d+", part) and i > 0 and PCI_ADDRESS.match(parts[i - 1]):
      return parts[i - 1]
  return None


def tty_controller(port: str) -> str | None:
  tty = os.path.basename(os.path.realpath(port))
  return pci_controller(os.path.join(SYSFS, "class", "tty", tty, "device"))


def neighbours(controller: str) -> list[str]:
  """Input devices (not development boards) and Bluetooth adapters on a USB host
  controller."""
  found = []
  for entry in sorted(glob.glob(os.path.join(SYSFS, "class", "input", "input*"))):
    device = os.path.realpath(os.path.join(entry, "device"))
    if ":303A:" in device.upper() or pci_controller(device) != controller:
      continue
    try:
      with open(os.path.join(entry, "name")) as f:
        name = f.read().strip()
    except OSError:
      name = os.path.basename(entry)
    if name not in found:
      found.append(name)
  for entry in sorted(glob.glob(os.path.join(SYSFS, "class", "bluetooth", "hci*"))):
    if not re.fullmatch(r"hci\d+", os.path.basename(entry)):
      continue  # hci0:50 and the like are connections, not adapters
    if pci_controller(os.path.join(entry, "device")) == controller:
      found.append(f"Bluetooth {os.path.basename(entry)}")
  return found


def placement_warning(port: str) -> str | None:
  """A note if the board on `port` shares its USB host controller with the
  host's input devices or Bluetooth adapter, else None: a failure of that
  controller takes them with it. Boards work on any port; this states the
  shared controller and recommends none."""
  controller = tty_controller(port)
  if controller is None:
    return None
  shared = neighbours(controller)
  if not shared:
    return None
  return (f"usb_guard: note: {port} is on USB controller {controller} with "
          f"{', '.join(shared)}; a failure of that controller also "
          "disconnects them.")


_warned: set[str] = set()


def warn_placement(port: str, log=_log) -> None:
  """warn once per process and controller."""
  try:
    message = placement_warning(port)
  except OSError:
    return
  controller = tty_controller(port)
  if message and controller not in _warned:
    _warned.add(controller)
    log(message)


# --- SunstoneOS A733 boards: per port --------------------------------------------------------------------------------

# Per board in BOARD_WINDOW_S, for an A733 board (BOARD_CAP counts XIAO flashes). A runner run of an image with the CPU
# entry guard re-enumerates the board 4 times: the reset to FEL, the pre-launch rail helper's return, the image's return
# and the post-return rail helper's return, one more when the image's OS enumerates USB0; a probe 2 (reset, return); a
# card boot 2 (its OS, then FEL). The DRAM helper returns within its FEL instance (tools/run-ddr.py records it, and the
# kernel's count corrects it to 0). 20 lets about five guarded runs through in 10 minutes, which the 15 s spacing alone
# bounds near that. A judgement, not a measured limit: 2026-12-13's failures followed about 30 re-enumerations in 25
# minutes 4-6 s apart, so the spacing is the measure the evidence supports; the cap bounds a flood.
A733_CAP = 20
# Re-enumerations of a port in BOARD_WINDOW_S that no recorded event covers, before the queue pauses it. A reset loop of
# 103 s gives six in 10 minutes; one is a replug or a single hang, two a replug and the boot after it.
LOOP_LIMIT = 2
# A connect this long before an event's start or after its end still belongs to it: the host stamps the event before the
# request that takes the board off the bus, and the board's next enumeration can come after the stage ended.
MARGIN_S = 5.0
UNRESPONSIVE = "board unresponsive on the USB bus; needs a power cycle"
PORT_FAILED = r"usb {port}: (device descriptor read/\S+, error|device not accepting address|unable to enumerate USB device)"
PORT_REVIVED = r"usb {port}: New USB device found"


def a733_board(port: str) -> str:
  """The churn-budget name of the A733 board on a physical port (tools/run-ddr.py uses the same)."""
  return "sunstoneos-a733-" + port


def kernel_log_unix() -> str | None:
  """This boot's kernel log with epoch timestamps, or None."""
  try:
    proc = subprocess.run(["journalctl", "-k", "-b", "--no-pager", "-q", "-o", "short-unix"],
                          capture_output=True, text=True, timeout=30)
  except (OSError, subprocess.TimeoutExpired):
    return None
  return proc.stdout if proc.returncode == 0 else None


def connects(log_text: str, port: str) -> list[float]:
  """Times (epoch, from a short-unix log) at which the kernel began enumerating a device on a physical port."""
  pattern = re.compile(rf"usb {re.escape(port)}: new \S+ USB device number")
  found = []
  for line in log_text.splitlines():
    if pattern.search(line):
      try:
        found.append(float(line.split(" ", 1)[0]))
      except ValueError:
        continue
  return found


def counted(port: str, start: float, end: float, read_log=None) -> int | None:
  """Connects on PORT between START less MARGIN_S and END plus MARGIN_S, or None when the log cannot be read: the
  number of re-enumerations an event caused."""
  text = (read_log or kernel_log_unix)()
  if text is None:
    return None
  return sum(1 for t in connects(text, port) if start - MARGIN_S <= t <= end + MARGIN_S)


def since(port: str) -> float:
  """Connects before this are not counted by the loop guard: those before this boot's record began were never
  recorded, and those before an operator resumed PORT were inspected then (acknowledge)."""
  with _state() as state:
    start = state.setdefault("since", time.time())
    return max(start, state.get("acknowledged", {}).get(port, 0.0))


def acknowledge(port: str, now: float | None = None) -> None:
  """The operator resumed PORT after inspecting it: its earlier unintended connects no longer count."""
  with _state() as state:
    state.setdefault("since", time.time())
    state.setdefault("acknowledged", {})[port] = time.time() if now is None else now


def unintended(log_text: str, port: str, events: list[dict], now: float) -> list[float]:
  """Connects on PORT in the last BOARD_WINDOW_S that no recorded event of its board covers."""
  window = settings()[2]
  board = a733_board(port)

  def end(e):
    if e.get("end") is not None:
      return e["end"]
    return min(now, e["start"] + MAX_EVENT_S) if _alive(e["pid"]) else e["start"]
  spans = [(e["start"] - MARGIN_S, end(e) + MARGIN_S) for e in events if e.get("board") == board]
  return [t for t in connects(log_text, port) if now - t < window and not any(a <= t <= b for a, b in spans)]


def loop_reason(port: str, now: float | None = None, read_log=None) -> str | None:
  """Why PORT must be paused, when it re-enumerated more than LOOP_LIMIT times in BOARD_WINDOW_S outside every recorded
  event since the record began or the port was resumed; else None."""
  now = time.time() if now is None else now
  text = (read_log or kernel_log_unix)()
  if text is None:
    return None
  start = since(port)
  with _state() as state:
    events = list(state["events"])
  stray = [t for t in unintended(text, port, events, now) if t >= start]
  if len(stray) <= LOOP_LIMIT:
    return None
  return (f"port {port} re-enumerated {len(stray)} times in the last {settings()[2] / 60:.0f} min outside any "
          "recorded board work (a board in a reset loop, a replug or a cable); inspect the board before resuming")


def failed_port(log_text: str, port: str) -> str | None:
  """The last enumeration failure on PORT when no device has enumerated there since and its controller has not
  registered again, else None. Each failure is a control transfer the controller retried; what follows is more."""
  failed = re.compile(PORT_FAILED.format(port=re.escape(port)))
  revived = re.compile(PORT_REVIVED.format(port=re.escape(port)))
  last = None
  for line in log_text.splitlines():
    if failed.search(line):
      last = line.strip()
    elif revived.search(line) or REVIVED.search(line):
      last = None
  return last


def port_steps(port: str, line: str) -> str:
  return f"""usb_guard: port {port} failed to enumerate its device and nothing has enumerated there since:
  {line}
The board does not answer control transfers, and each attempt is another failing transfer through the controller, so
board work on {port} is refused. Recovery, by the owner: power-cycle the board; if the port still fails, rebind its
controller (echo PCI | sudo tee /sys/bus/pci/drivers/xhci_hcd/unbind, then .../bind) or reboot."""


def port_refusal(port: str, read_log=None) -> str | None:
  """Why board work on PORT must not start (its controller died, or its last enumeration failed), or None. A log that
  cannot be read refuses nothing; SUNSTONE_USB_HEALTH=warn reports and proceeds."""
  text = (read_log or kernel_log)()
  if text is None:
    return None
  mine = pci_controller(os.path.join(SYSFS, "bus", "usb", "devices", "usb" + port.split("-")[0]))
  message = None
  for pci, line in failed_controllers(text).items():
    if mine is None or pci == mine:
      message = recovery_steps(pci, line)
      break
  if message is None:
    line = failed_port(text, port)
    message = port_steps(port, line) if line else None
  if message and _setting("HEALTH") == "warn":
    _log(message + "\nusb_guard: SUNSTONE_USB_HEALTH=warn: continuing")
    return None
  return message


def budget_left(port: str, now: float | None = None) -> int:
  """Re-enumerations the A733 board on PORT may still make in the current BOARD_WINDOW_S (A733_CAP less those
  recorded)."""
  now = time.time() if now is None else now
  board, window = a733_board(port), settings()[2]
  with _state() as state:
    used = sum(e["count"] for e in state["events"] if e.get("board") == board and now - e["start"] < window)
  return A733_CAP - used


@contextlib.contextmanager
def a733_reenumeration(port: str, what: str, count: int, log=_log, exclusive: bool = True, read_log=None):
  """reenumeration() for the A733 board on PORT, with its cap; when the block ends, the event's count becomes the
  connects the kernel log shows on PORT during it (counted), when the log can be read."""
  with reenumeration(a733_board(port), what, count, log=log, cap=A733_CAP, exclusive=exclusive) as event:
    try:
      yield event
    finally:
      seen = counted(port, event["start"], time.time(), read_log)
      if seen is not None:
        event["count"] = seen
