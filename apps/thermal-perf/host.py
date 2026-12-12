"""Decode the returning CPU/DSU thermal qualification. No device access."""
import argparse
import json
from pathlib import Path
import struct

HEADER = struct.Struct("<8s4I6Q")
SAMPLE = struct.Struct("<Q6I5i7I")
PHASES = ("top_before", "passive", "middle", "cleared", "top_after")
SENSORS = ("cpub", "ddr", "npu", "cpul", "gpu")
RESULT_BYTES = HEADER.size + (len(PHASES) + 1) * SAMPLE.size
MASK = 0xbe
TOP = (1794, 2002, 1274, 1000, 1050)
MIDDLE = (1196, 1404, 910, 800, 800)
REASONS = ("complete", "clock record unavailable", "stale or critical sensor", "cool baseline timed out",
           "middle point timed out", "cool recovery timed out", "compute workers did not join",
           "compute result or affinity mismatch", "work time exhausted")


def require(ok, detail):
    if not ok:
        raise ValueError("thermal-perf: " + detail)


def decode(payload):
    require(len(payload) == RESULT_BYTES, "expected %d result bytes, got %d" % (RESULT_BYTES, len(payload)))
    magic, status, recorded, workers, joined, *iterations = HEADER.unpack_from(payload)
    require(magic == b"THRMPF01", "result identity mismatch")
    rows = {}
    for i, phase in enumerate((*PHASES, "last")):
        us, sequence, level, seen, passive, stale, cause, *fields = SAMPLE.unpack_from(payload, HEADER.size+i*SAMPLE.size)
        temp = fields[:5]
        little, big, little_mv, big_mv, transitions, dsu, _ = fields[5:]
        rows[phase] = dict(time_us=us, sequence=sequence, level=level, seen=seen, passive=passive,
                           stale=stale, cause=cause, temperature_mc=dict(zip(SENSORS,temp)),
                           point=(little,big,dsu,little_mv,big_mv), transitions=transitions)
    last = rows.pop("last")
    require(not status, "%s; mask %#x, last five temperatures %s m°C, point %s at %d µs" %
            (REASONS[status] if status < len(REASONS) else "unknown failure", recorded,
             list(last["temperature_mc"].values()), last["point"], last["time_us"]))
    require(recorded == 31 and workers == joined == MASK and all(iterations),
            "incomplete phases or missing compute worker")
    before, trip, mid, clear, top = [rows[k] for k in PHASES]
    times = [r["time_us"] for r in rows.values()]
    require(0 < times[0] < times[1] <= times[2] < times[3] <= times[4], "phase ordering")
    require(all(r["seen"] == 31 and not r["stale"] and not (r["cause"] & 6) for r in rows.values()),
            "incomplete or stale sensor set")
    require(all(r["level"] == 0 and not r["passive"] and not r["cause"] for r in (before,clear,top)),
            "normal level absent at startup or recovery")
    require(all(r["level"] == 1 and r["passive"] & 9 and r["cause"] == 1 for r in (trip,mid)),
            "CPU passive crossing absent")
    require(before["point"] == top["point"] == TOP and mid["point"] == MIDDLE,
            "CPU, DSU or PMIC readback differs")
    require(max(before["temperature_mc"][s] for s in ("cpub","cpul")) < 42000, "baseline is already warm")
    require(any(trip["passive"] & (1<<i) and trip["temperature_mc"][SENSORS[i]] >= 44000 for i in (0,3)),
            "no measured ambient-to-44 °C crossing")
    require(all(clear["temperature_mc"][SENSORS[i]] < 42000 for i in (0,3) if
                (trip["passive"] | mid["passive"]) & (1<<i)), "offending CPU did not clear 2 °C hysteresis")
    require(mid["transitions"] > before["transitions"] and top["transitions"] > mid["transitions"],
            "missing lowering or raising transactions")
    return dict(phases=rows, iterations_by_core=dict(zip((1,2,3,4,5,7),iterations)),
                heat_to_middle_us=mid["time_us"]-before["time_us"],
                cool_to_top_us=top["time_us"]-mid["time_us"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("result", type=Path, nargs="?")
    parser.add_argument("--result-bytes", action="store_true")
    args = parser.parse_args()
    if args.result_bytes:
        print(RESULT_BYTES)
    elif args.result:
        print(json.dumps(decode(args.result.read_bytes()), indent=2))
    else:
        parser.error("give a result file or --result-bytes")
