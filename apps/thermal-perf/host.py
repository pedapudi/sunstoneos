"""Decode the returning CPU/DSU thermal qualification. No device access.

Two outcomes pass. A step: the policy's CPU passive trip was crossed under the heat, the owners lowered the clusters
to the intermediate point, and natural cooling restored the top point. A soak (status SOAKED): the heat ran until the
length that /input/heat-us gives had passed, no trip acted, and the clocks stayed at the top point; the
temperature series is in the run's thermal report."""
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
           "compute result or affinity mismatch", "work time exhausted", "soaked")
SOAKED = REASONS.index("soaked")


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
    if status == SOAKED:
        before = rows["top_before"]
        require(recorded == 1 and workers == joined == MASK and all(iterations),
                "soak without its baseline or a compute worker")
        require(all(r["seen"] == 31 and not r["stale"] and not (r["cause"] & 6) for r in (before, last)),
                "incomplete or stale sensor set")
        require(all(r["level"] == 0 and not r["passive"] for r in (before, last)), "a trip acted during the soak")
        require(before["point"] == last["point"] == TOP, "CPU, DSU or PMIC readback left the top point")
        require(0 < before["time_us"] < last["time_us"], "soak ordering")
        return dict(outcome="soak", start=before, end=last, iterations_by_core=dict(zip((1,2,3,4,5,7),iterations)),
                    soak_us=last["time_us"]-before["time_us"])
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
    # The policy sets a channel's passive bit only at or above its trip and clears it only below the trip less the
    # hysteresis (drivers/thermal/a733_thermal.c), so the bits are the measured crossing and clearing.
    require(any(trip["passive"] & (1<<i) for i in (0,3)), "no measured CPU passive crossing")
    require(not clear["passive"] & 9, "offending CPU did not clear the hysteresis")
    require(mid["transitions"] > before["transitions"] and top["transitions"] > mid["transitions"],
            "missing lowering or raising transactions")
    return dict(outcome="step", phases=rows, iterations_by_core=dict(zip((1,2,3,4,5,7),iterations)),
                heat_to_middle_us=mid["time_us"]-before["time_us"],
                cool_to_top_us=top["time_us"]-mid["time_us"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("result", type=Path, nargs="?")
    parser.add_argument("--result-bytes", action="store_true")
    parser.add_argument("--heat-input", nargs=2, metavar=("SECONDS", "FILE"),
                        help="write the input /input/heat-us: the heat's length, the longest the run heats without a trip")
    args = parser.parse_args()
    if args.heat_input:
        Path(args.heat_input[1]).write_bytes(struct.pack("<Q", round(float(args.heat_input[0]) * 1e6)))
    elif args.result_bytes:
        print(RESULT_BYTES)
    elif args.result:
        print(json.dumps(decode(args.result.read_bytes()), indent=2))
    else:
        parser.error("give a result file or --result-bytes")
