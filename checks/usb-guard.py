#!/usr/bin/env python3
"""Check shared USB state paths and environment compatibility without devices, and the A733 per-port parts (the kernel's
count for an event, the loop guard, port health, the runner's classification of a failed FEL request) against fixture
kernel logs and a fixture churn state."""
import importlib.util
import os
import tempfile
import types
from pathlib import Path
import sys
import unittest
from unittest import mock

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import usb_guard


class CompatibilityTest(unittest.TestCase):
  def test_shared_paths(self):
    self.assertEqual(usb_guard.STATE, "/tmp/mimus-usb-churn.json")
    self.assertEqual(usb_guard.STATE_LOCK, "/tmp/mimus-usb-churn.lock")

  def test_settings(self):
    old, new = "MIMUS_USB_BOARD_WINDOW_S", "SUNSTONE_USB_BOARD_WINDOW_S"
    for environment, expected in (({old: "450.5"}, 450.5), ({new: "850.5"}, 850.5),
                                  ({old: "450.5", new: "850.5"}, 850.5), ({}, 600.0)):
      with self.subTest(environment=environment), mock.patch.dict(os.environ, environment, clear=True):
        self.assertEqual(usb_guard.window_s(), expected)
    for gone in ("SPACING_S", "BOARD_CAP", "A733_CAP", "budget_left", "settings"):
      self.assertFalse(hasattr(usb_guard, gone), gone)

  def test_health_settings(self):
    failed = "xhci_hcd 0000:80:14.0: HC died"
    for environment, warns in (({}, False),
                              ({"MIMUS_USB_HEALTH": "warn"}, True),
                              ({"SUNSTONE_USB_HEALTH": "warn"}, True),
                              ({"MIMUS_USB_HEALTH": "warn", "SUNSTONE_USB_HEALTH": "refuse"}, False),
                              ({"MIMUS_USB_HEALTH": "refuse", "SUNSTONE_USB_HEALTH": "warn"}, True)):
      with self.subTest(environment=environment), mock.patch.dict(os.environ, environment, clear=True), \
           mock.patch.object(usb_guard, "_health_checked", 0), \
           mock.patch.object(usb_guard.time, "monotonic", return_value=100):
        messages = []
        if warns:
          usb_guard.check_health(log=messages.append, read_log=lambda: failed)
          setting = "SUNSTONE_USB_HEALTH" if "SUNSTONE_USB_HEALTH" in environment else "MIMUS_USB_HEALTH"
          self.assertIn(f"usb_guard: {setting}=warn: continuing", messages[-1])
          self.assertIn(f"{setting}=warn proceeds anyway.", messages[-1])
          other = "MIMUS_USB_HEALTH" if setting == "SUNSTONE_USB_HEALTH" else "SUNSTONE_USB_HEALTH"
          self.assertNotIn(other, messages[-1])
        else:
          with self.assertRaises(SystemExit):
            usb_guard.check_health(log=messages.append, read_log=lambda: failed)


T = 1_000_000.0


def connect(t, port, number):
  return f"{t:.6f} host kernel: usb {port}: new high-speed USB device number {number} using xhci_hcd"


class A733Test(unittest.TestCase):
  def setUp(self):
    self.directory = tempfile.TemporaryDirectory()
    self.paths = mock.patch.multiple(usb_guard, STATE=os.path.join(self.directory.name, "churn.json"),
                                     STATE_LOCK=os.path.join(self.directory.name, "churn.lock"))
    self.paths.start()
    self.environment = mock.patch.dict(os.environ, {}, clear=True)
    self.environment.start()

  def tearDown(self):
    self.environment.stop()
    self.paths.stop()
    self.directory.cleanup()

  def test_healthy_events_do_not_wait(self):
    # Back-to-back planned events on two boards, and on one board, all ended cleanly a moment ago.
    one, two = usb_guard.a733_board("3-1"), usb_guard.a733_board("3-3")
    events = [{"board": one, "what": "reset", "count": 1, "start": T - 3, "end": T - 1, "pid": 1,
               "controller": "0000:80:14.0"},
              {"board": two, "what": "launch", "count": 1, "start": T - 2, "end": T - 0.5, "pid": 1,
               "controller": "0000:80:14.0"}]
    for board in (one, two):
      self.assertEqual(usb_guard.wait_needed(events, board, "0000:80:14.0", T), (0.0, ""))
    # Many planned events in the window do not limit a board either.
    many = [{"board": one, "what": "x", "count": 4, "start": T - 500 + 5 * i, "end": T - 499 + 5 * i, "pid": 1,
             "controller": "0000:80:14.0"} for i in range(60)]
    self.assertEqual(usb_guard.wait_needed(many, one, "0000:80:14.0", T), (0.0, ""))

  def test_events_in_order_without_waiting(self):
    sleeps = []
    with mock.patch.object(usb_guard, "port_controller", return_value="0000:80:14.0"):
      with usb_guard.a733_reenumeration("3-1", "reset", 1, read_log=lambda: None):
        pass
      with usb_guard.a733_reenumeration("3-3", "reset", 1, read_log=lambda: None):
        pass
      with usb_guard.reenumeration(usb_guard.a733_board("3-1"), "launch", 1, sleep=sleeps.append,
                                   controller="0000:80:14.0"):
        pass
    self.assertEqual(sleeps, [])

  def test_open_event_holds_only_its_board(self):
    one, two = usb_guard.a733_board("3-1"), usb_guard.a733_board("3-3")
    events = [{"board": one, "what": "reset", "count": 1, "start": T - 2, "end": None, "pid": os.getpid() + 1}]
    with mock.patch.object(usb_guard, "_alive", return_value=True):
      self.assertGreater(usb_guard.wait_needed(events, one, None, T, pid=os.getpid())[0], 0)
      self.assertEqual(usb_guard.wait_needed(events, two, None, T, pid=os.getpid())[0], 0)
      events[0]["exclusive"] = False          # a launch, which lasts until the image stops
      self.assertEqual(usb_guard.wait_needed(events, one, None, T, pid=os.getpid())[0], 0)

  def test_error_pauses_its_controller(self):
    one, two = usb_guard.a733_board("3-1"), usb_guard.a733_board("3-3")
    failed = [{"board": one, "what": "launch", "count": 1, "start": T - 20, "end": T - 2, "pid": 1,
               "controller": "0000:80:14.0", "unclean": "unanswered transfer"}]
    wait, why = usb_guard.wait_needed(failed, two, "0000:80:14.0", T)
    self.assertAlmostEqual(wait, usb_guard.ERROR_PAUSE_S - 2)
    self.assertIn("ended in an error", why)
    self.assertEqual(usb_guard.wait_needed(failed, two, "0000:80:14.0", T + usb_guard.ERROR_PAUSE_S)[0], 0)
    self.assertEqual(usb_guard.wait_needed(failed, two, "0000:00:14.0", T)[0], 0)      # another controller
    self.assertGreater(usb_guard.wait_needed(failed, two, None, T)[0], 0)                # unknown: assume the same

  def test_recorded_error(self):
    # A block that raises, or reports "unclean", is recorded as an error and the next event on the controller waits.
    clock = [T]
    sleeps = []
    def tick(seconds):
      sleeps.append(seconds)
      clock[0] += seconds
    controller = "0000:80:14.0"
    with self.assertRaises(RuntimeError):
      with usb_guard.reenumeration("a", "reset", 1, controller=controller, clock=lambda: clock[0]):
        clock[0] += 1
        raise RuntimeError("no return")
    with usb_guard._state() as state:
      self.assertEqual(state["events"][0]["unclean"], "RuntimeError")
    with usb_guard.reenumeration("b", "reset", 1, controller=controller, sleep=tick, clock=lambda: clock[0],
                                 log=lambda line: None) as event:
      event["unclean"] = "unanswered transfer"
    self.assertGreaterEqual(sum(sleeps), usb_guard.ERROR_PAUSE_S - 1 - 1e-6)
    with usb_guard._state() as state:
      self.assertEqual(state["events"][1]["unclean"], "unanswered transfer")
    sleeps.clear()
    with usb_guard.reenumeration("c", "reset", 1, controller="0000:00:14.0", sleep=tick, clock=lambda: clock[0]):
      pass
    self.assertEqual(sleeps, [])

  def test_kernel_count(self):
    log = "\n".join([connect(T + 2, "3-1", 9), connect(T + 3, "3-3", 4), connect(T + 9, "3-1", 10)])
    with mock.patch.object(usb_guard.time, "time", return_value=T + 6):
      with usb_guard.a733_reenumeration("3-1", "launch", 1, read_log=lambda: log) as event:
        event["start"] = T
    self.assertEqual(event["count"], 2)       # the image's OS enumerated USB0 within MARGIN_S of the end
    with usb_guard._state() as state:
      self.assertEqual([e["count"] for e in state["events"]], [2])

  def test_loop_guard(self):
    stray = "\n".join(connect(T + 100 + 103 * i, "3-1", 20 + i) for i in range(4))
    board = usb_guard.a733_board("3-1")
    covered = [{"board": board, "what": "boot-once", "count": 2, "start": T + 99, "end": T + 250, "pid": 1}]
    self.assertEqual(len(usb_guard.unintended(stray, "3-1", [], T + 500)), 4)
    self.assertEqual(len(usb_guard.unintended(stray, "3-1", covered, T + 500)), 2)
    self.assertEqual(usb_guard.unintended(stray, "3-3", [], T + 500), [])
    with usb_guard._state() as state:
      state["since"] = T
    reason = usb_guard.loop_reason("3-1", now=T + 500, read_log=lambda: stray)
    self.assertIn("outside any recorded board work", reason)
    usb_guard.acknowledge("3-1", now=T + 300)
    self.assertIsNone(usb_guard.loop_reason("3-1", now=T + 500, read_log=lambda: stray))

  def test_port_health(self):
    died = "\n".join(["1.0 host kernel: xhci_hcd 0000:80:14.0: xHCI host not responding to stop endpoint command",
                      "2.0 host kernel: xhci_hcd 0000:80:14.0: HC died; cleaning up"])
    wedged = "\n".join([connect(1, "3-1", 66), "2.0 host kernel: usb 3-1: device descriptor read/64, error -110",
                        "3.0 host kernel: usb 3-3: New USB device found, idVendor=1f3a"])
    self.assertIn("error -110", usb_guard.failed_port(wedged, "3-1"))
    self.assertIsNone(usb_guard.failed_port(wedged, "3-3"))
    self.assertIsNone(usb_guard.failed_port(wedged + "\n4.0 host kernel: usb 3-1: New USB device found, x", "3-1"))
    self.assertIsNone(usb_guard.failed_port(wedged + "\n4.0 host kernel: xhci_hcd 0000:80:14.0: xHCI Host Controller",
                                            "3-1"))
    with mock.patch.object(usb_guard, "pci_controller", return_value="0000:80:14.0"):
      self.assertIn("power-cycle the board", usb_guard.port_refusal("3-1", read_log=lambda: wedged))
      self.assertIn("unbind", usb_guard.port_refusal("3-1", read_log=lambda: died))
      self.assertIsNone(usb_guard.port_refusal("3-1", read_log=lambda: died.replace("80:14.0", "00:14.0")))
      self.assertIsNone(usb_guard.port_refusal("3-1", read_log=lambda: None))
    with mock.patch.dict(os.environ, {"SUNSTONE_USB_HEALTH": "warn"}), mock.patch.object(usb_guard, "_log"):
      self.assertIsNone(usb_guard.port_refusal("3-1", read_log=lambda: wedged))

  def test_runner_classification(self):
    spec = importlib.util.spec_from_file_location("guard_board", Path(__file__).resolve().parents[1] / "tools/board.py")
    board = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(board)
    for text, final in (("usb_bulk_recv() ERROR -7: Operation timed out", True),
                        ("usb_bulk_send() ERROR -1: Input/Output Error", True),
                        ("usb_bulk_recv() ERROR -9: Pipe error", True),
                        ("usb_bulk_send() ERROR -4: No such device (it may have been disconnected)", False),
                        ("", False)):
      self.assertIs(board.unresponsive(text), final, text)
    owner = types.SimpleNamespace(record={}, journal=lambda: None)
    board.Live.mark_unresponsive(owner, "FEL request writel: usb_bulk_recv() ERROR -7")
    board.Live.mark_unresponsive(owner, "a later failure")
    self.assertEqual(owner.record, {"usb_unresponsive": "FEL request writel: usb_bulk_recv() ERROR -7"})
    self.assertIsNone(board.Live(types.SimpleNamespace(port="3-1"), Path(self.directory.name), {}).guard)
    # A step during which the board stopped answering ends its event as an error; one that did not, does not.
    for answered in (True, False):
      live = board.Live(types.SimpleNamespace(port="3-1"), Path(self.directory.name), {}, guard=usb_guard)
      with mock.patch.object(usb_guard, "counted", return_value=None), mock.patch.object(live, "journal"):
        with live.churn("launch", 1):
          if not answered:
            live.record["usb_unresponsive"] = "FEL request writel: usb_bulk_recv() ERROR -7"
      with usb_guard._state() as state:
        self.assertEqual(bool(state["events"][-1].get("unclean")), not answered)


if __name__ == '__main__':
  unittest.main()
