#!/usr/bin/env python3
"""Check the DRAM training record format and its card update plans on an image file.

A 64 MiB zero image gets slots A and B and a training-record unit from
tools/boot-slots.py allocate. A record built by tools/training-record.py
must parse back unchanged and refuse a changed header or payload. Its plan
holds two writes inside the unit, payload before header; applying both to a
copy of the image yields the record, applying
only the payload leaves no valid header, and an invalidation plan clears it.
The allocation refuses a unit that overlaps a slot. No command opens a
device.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools/training-record.py"
SLOTS = ROOT / "tools/boot-slots.py"
SECTORS = 131072
UNIT = 57344


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    loaded = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(loaded)
    return loaded


def run(*argv):
    return subprocess.run([sys.executable, *map(str, argv)], capture_output=True, text=True)


def refused(action, text):
    try:
        action()
    except (ValueError, KeyError) as error:
        assert text in str(error), error
        return
    raise AssertionError("not refused: " + text)


def apply_plan(image, plan_dir, stop_after=None):
    """Write the plan's writes in order, as a card writer does, up to and including stop_after."""
    written = []
    with image.open("r+b") as handle:
        for write in json.loads((plan_dir / "plan.json").read_text())["writes"]:
            handle.seek(write["first_sector"] * 512)
            handle.write((plan_dir / write["file"]).read_bytes())
            written.append(write["name"])
            if write["name"] == stop_after:
                break
    return written


def read_record(image):
    data = image.read_bytes()
    header = data[UNIT * 512:UNIT * 512 + 128]
    return header + data[(UNIT + 1) * 512:(UNIT + 1) * 512 + 65536]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    out = args.output
    out.mkdir(parents=True, exist_ok=False)
    record_tool = module("training_record", TOOL)

    spec = {"generation": 3, "chip_id": [0x11, 0x22, 0x33, 0x44], "boot0_checksum": 0x2fce7bb3,
            "set_index": 5, "strap_crc": 0x1234abcd, "temperature_mc": 31500, "temperature_limit_mc": 15000,
            "step_value": 0x125f, "size_mib": 12288,
            "runs": [{"base": 0x0a920000, "values": list(range(300))},
                     {"base": 0x0a940010, "values": [7, 8, 9]}],
            "masks": [{"address": 0x0a920004, "mask": 0x007f}],
            "mode_registers": [{"channel": c, "rank": 0, "register": r, "value": v}
                               for c in (0, 1) for r, v in ((16, 5), (14, 0x2e), (15, 0x30))]}
    (out / "spec.json").write_text(json.dumps(spec))
    built = run(TOOL, "build", "--input", out / "spec.json", "--output", out / "record.bin")
    assert built.returncode == 0, built.stderr
    record = (out / "record.bin").read_bytes()
    parsed = record_tool.parse(record)
    assert {key: parsed[key] for key in spec} == spec
    changed = bytearray(record)
    changed[200] ^= 1
    refused(lambda: record_tool.parse(bytes(changed)), "Payload CRC mismatch")
    changed = bytearray(record)
    changed[40] ^= 1
    refused(lambda: record_tool.parse(bytes(changed)), "Header CRC mismatch")

    image = out / "card.img"
    with image.open("wb") as handle:
        handle.truncate(SECTORS * 512)
    overlap = run(SLOTS, "allocate", "--backup", image, "--slot-a", "40960:8192", "--slot-b", "49152:8192",
                  "--allocation-unit-sectors", "1024", "--training-record", "49152:8192",
                  "--output", out / "overlap.json")
    assert overlap.returncode != 0 and "overlaps a slot" in overlap.stderr
    plain = run(SLOTS, "allocate", "--backup", image, "--slot-a", "40960:8192", "--slot-b", "49152:8192",
                "--allocation-unit-sectors", "1024", "--output", out / "plain.json")
    allocated = run(SLOTS, "allocate", "--backup", image, "--slot-a", "40960:8192", "--slot-b", "49152:8192",
                    "--allocation-unit-sectors", "1024", "--training-record", f"{UNIT}:49",
                    "--output", out / "allocation.json")
    assert plain.returncode == 0 and allocated.returncode == 0, allocated.stderr

    planned = run(TOOL, "plan", "--record", out / "record.bin", "--allocation", out / "allocation.json",
                  "--card-image", image, "--output", out / "record-plan")
    assert planned.returncode == 0, planned.stderr
    plan = json.loads((out / "record-plan/plan.json").read_text())
    assert [w["name"] for w in plan["writes"]] == ["record-payload", "record-header"]
    assert plan["writes"][0]["first_sector"] == UNIT + 1 and plan["writes"][1]["first_sector"] == UNIT

    assert all(UNIT <= w["first_sector"] and w["first_sector"] + w["sectors"] <= UNIT + 49 for w in plan["writes"])

    interrupted = out / "interrupted.img"
    shutil.copyfile(image, interrupted)
    assert apply_plan(interrupted, out / "record-plan", stop_after="record-payload") == ["record-payload"]
    refused(lambda: record_tool.parse(read_record(interrupted)), "Header CRC mismatch")
    complete = out / "complete.img"
    shutil.copyfile(image, complete)
    assert apply_plan(complete, out / "record-plan") == ["record-payload", "record-header"]
    assert {key: record_tool.parse(read_record(complete))[key] for key in spec} == spec

    invalidated = run(TOOL, "invalidate", "--allocation", out / "allocation.json", "--card-image", complete,
                      "--output", out / "invalidate-plan")
    assert invalidated.returncode == 0, invalidated.stderr
    clear = json.loads((out / "invalidate-plan/plan.json").read_text())
    assert [w["name"] for w in clear["writes"]] == ["record-invalidate"]
    apply_plan(complete, out / "invalidate-plan")
    refused(lambda: record_tool.parse(read_record(complete)), "Header CRC mismatch")
    missing = run(TOOL, "plan", "--record", out / "record.bin", "--allocation", out / "plain.json",
                  "--card-image", image, "--output", out / "no-unit")
    assert missing.returncode != 0, "a record plan without a training-record unit was written"
    print("PASS: record round trip and CRC refusals; payload-then-header writes inside the unit; "
          "interrupted and invalidated records refuse; an overlapping or missing unit refused")


if __name__ == "__main__":
    main()
