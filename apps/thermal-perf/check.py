"""Exercise the returning thermal fixture and its evidence decoder on host threads."""
import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.dont_write_bytecode = True
from host import decode, RESULT_BYTES


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True,exist_ok=True)
    app = Path(__file__).resolve().parent
    shim = ROOT/"apps/dram-bandwidth/shim"
    cc = ["clang-21","-std=gnu11","-O2","-g","-pthread","-Wall","-Wextra","-Werror",
          "-ffunction-sections","-fdata-sections",f"-I{shim}",f"-I{ROOT/'include'}"]
    # Link the existing pthread FreeRTOS shim, using this model's grant, clock and sensor inputs.
    subprocess.run([*cc,"-Dmain=bandwidth_check_main","-c",shim/"shim.c","-o",out/"shim.o"],check=True)
    exe = out/"thermal-perf"
    # A 34 s run window from the model's 1 s start keeps the heat phase to 480 modeled samples.
    subprocess.run([*cc,"-DTHERMAL_PERF_RUN_US=34000000u",app/"main.c",app/"model.c",out/"shim.o","-Wl,--gc-sections",
                    "-Wl,--wrap=ss_grant,--wrap=ss_clock_info,--wrap=ss_thermal_status,--wrap=ss_activity_begin","-o",exe],check=True)
    for scenario, refusal in [("nominal",None),("stale","stale or critical"),("rail","middle point timed out"),
                              ("soak",None)]:
        completed = subprocess.run([exe,scenario],capture_output=True,timeout=15,check=True)
        raw = completed.stdout
        assert len(raw)==RESULT_BYTES,(scenario,len(raw))
        (out/(scenario+".bin")).write_bytes(raw)
        if refusal is None:
            result=decode(raw)
            if scenario=="soak":
                # No trip in the whole run window: the heat runs until 22 s before its end.
                assert result["outcome"]=="soak" and result["soak_us"]>0,result
            else:
                assert result["outcome"]=="step" and result["heat_to_middle_us"]>0 and result["cool_to_top_us"]>0
        else:
            try: decode(raw)
            except ValueError as exc:
                assert refusal in str(exc), exc
            else: raise AssertionError(scenario+" was accepted")
        print(scenario, "passed")
if __name__ == "__main__":
    main()
