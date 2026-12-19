#!/usr/bin/env python3
"""Run the radio event timeline's host cases and decode the section they encode with the record decoder."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--evidence', '{output}']]
SOURCES = ["checks/radio-timeline.c"]
INPUTS = ["include/radio_timeline.h", "tools/radio_result.py"]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--evidence", required=True, type=Path)
    parser.add_argument("--cc", default="cc")
    args = parser.parse_args()
    evidence = args.evidence.resolve()
    if evidence == ROOT or ROOT in evidence.parents:
        parser.error("evidence must be outside the source tree")
    evidence.mkdir(parents=True, exist_ok=True)
    executable = evidence / "radio-timeline-check"
    command = [args.cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
               "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(ROOT / "include"),
               *(str(ROOT / p) for p in SOURCES), "-o", str(executable)]
    build = subprocess.run(command, text=True, capture_output=True)
    (evidence / "build.log").write_text(build.stdout + build.stderr)
    build.check_returncode()
    section = evidence / "timeline.bin"
    run = subprocess.run([str(executable), str(section)], text=True, capture_output=True)
    (evidence / "run.log").write_text(run.stdout + run.stderr)
    decoded = None
    if run.returncode == 0:
        spec = importlib.util.spec_from_file_location("radio_result", ROOT / "tools/radio_result.py")
        decoder = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(decoder)
        decoded = decoder.decode_timeline(section.read_bytes())
        # The host cases find 13 silences and keep the four longest, longest first; the 300 ms transmit silence was cut.
        silences = [g for g in decoded['gaps'] if g['direction'] in ('receive', 'transmit')]
        assert len(silences) == 4 and decoded['silences'] == 13 and decoded['stream_origin_us'] is None
        lengths = [g['silence_ms'] for g in silences]
        assert lengths == sorted(lengths, reverse=True) and min(lengths) >= 140, lengths
        assert any(g['direction'] == 'transmit' and g['cut'] is not None for g in silences)
        assert all(g['phase'] == 'up_reference' for g in silences)
        # The three longest echoes of four, and the list of every echo event in the current-flow uploads.
        echoes = sorted(g['silence_ms'] for g in decoded['gaps'] if g['direction'] == 'echo')
        assert echoes == [30, 40, 50] and all(g['phase'] == 'up_current' for g in decoded['gaps'] if g['direction'] == 'echo'), echoes
        listed = [g for g in decoded['gaps'] if g['direction'] == 'echo_list']
        assert len(listed) == 1 and [e[1] for e in listed[0]['events'][:5]] == [
            'echo_rx', 'echo_take', 'echo_reply', 'echo_write', 'echo_sent'], listed
        assert decoded['tail'] and decoded['tail'][-1][1] == 'phase'
        # The interrupt wakes listed at the end of the echo phase: 100 wakes, the median in the bucket of 100 us, the 99th
        # percentile in the bucket of 400 us, and the longest exactly.
        cost = decoded['interrupt_cost']['phases']['up_current']['owner_wake']
        assert cost['wakes'] == 100 and cost['max_us'] == 5000, cost
        for quantile, value in (('p50_us', 101), ('p99_us', 401)):
            low, high = cost[quantile]
            assert low <= value < high and high - low <= max(low // 4, 1), (quantile, cost)
    result = {"result": "passed" if run.returncode == 0 else "failed", "command": command,
              "exit_code": run.returncode,
              "compiler": subprocess.check_output([args.cc, "--version"], text=True).splitlines()[0],
              "sources": {p: digest(ROOT / p) for p in SOURCES + INPUTS},
              "runner_sha256": digest(Path(__file__).resolve()),
              "executable_sha256": digest(executable), "stdout": run.stdout, "stderr": run.stderr,
              "decoded_gaps": None if decoded is None else [(g['direction'], g['silence_ms'], len(g['events']), g['cut'])
                                                            for g in decoded['gaps']]}
    (evidence / "results.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps({"result": result["result"], "stdout": run.stdout, "evidence": str(evidence)}))
    run.check_returncode()


if __name__ == "__main__":
    main()
