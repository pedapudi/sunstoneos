#!/usr/bin/env python3
"""Check shared USB budget paths and environment compatibility without devices, and the A733 per-port parts (the kernel's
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
    for suffix, value, replacement, index in (
        ("SPACING_S", "21.5", "32.5", 0),
        ("BOARD_CAP", "17", "23", 1),
        ("BOARD_WINDOW_S", "450.5", "850.5", 2)):
      old, new = "MIMUS_USB_" + suffix, "SUNSTONE_USB_" + suffix
      for environment, expected in (({old: value}, value),
                                    ({new: replacement}, replacement),
                                    ({old: value, new: replacement}, replacement)):
        with self.subTest(environment=environment), mock.patch.dict(os.environ, environment, clear=True):
          self.assertEqual(usb_guard.settings()[index], float(expected))
    with mock.patch.dict(os.environ, {}, clear=True):
      self.assertEqual(usb_guard.settings(), (15.0, 12, 600.0))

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

  def test_cap_and_exclusive(self):
    board = usb_guard.a733_board("3-1")
    events = [{"board": board, "what": "x", "count": 5, "start": T - 500 + 20 * i, "end": T - 499 + 20 * i, "pid": 1}
              for i in range(4)]
    wait, why = usb_guard.wait_needed(events, board, 1, T, cap=usb_guard.A733_CAP)
    self.assertAlmostEqual(wait, 100)
    self.assertIn("re-enumerated 20 times", why)
    self.assertEqual(usb_guard.wait_needed(events, board, 1, T, cap=21)[0], 0)
    launch = [{"board": usb_guard.a733_board("3-3"), "what": "launch", "count": 1, "start": T - 16, "end": None,
               "pid": os.getpid() + 1, "exclusive": False}]
    with mock.patch.object(usb_guard, "_alive", return_value=True):
      self.assertEqual(usb_guard.wait_needed(launch, board, 1, T, pid=os.getpid())[0], 0)
      launch[0].pop("exclusive")
      self.assertGreater(usb_guard.wait_needed(launch, board, 1, T, pid=os.getpid())[0], 0)

  def test_kernel_count_and_budget(self):
    log = "\n".join([connect(T + 2, "3-1", 9), connect(T + 3, "3-3", 4), connect(T + 9, "3-1", 10)])
    with mock.patch.object(usb_guard.time, "time", return_value=T + 6):
      with usb_guard.a733_reenumeration("3-1", "launch", 1, read_log=lambda: log) as event:
        event["start"] = T
    self.assertEqual(event["count"], 2)       # the image's OS enumerated USB0 within MARGIN_S of the end
    with usb_guard._state() as state:
      self.assertEqual([e["count"] for e in state["events"]], [2])
    self.assertEqual(usb_guard.budget_left("3-1", now=T + 10), usb_guard.A733_CAP - 2)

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


if __name__ == '__main__':
  unittest.main()
