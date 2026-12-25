# Serialize tests per board while development proceeds in parallel

Workers build in separate worktrees, check images offline and submit frozen
jobs with `tools/board.py submit --wait`. The coordinator operates the daemon.
Use the [board runner](board-runner.md) for submission, execution and recovery.
The SQLite proposal tool is for inspecting or maintaining legacy records.

## Attached boards have independent ownership

Port `3-1` is reserved for direct multicore investigation. Port `3-3` can
run independent device tests after its own platform admission. Select a port
explicitly for tests tied to a board, accessory or recovery condition. Use
`--port any` when either board is eligible.

The active queue permits one running entry per port. The runner checks
identity and access under the physical port's lock. A USB enumeration number
can change during a run. A recovery result, DRAM training record or electrical
qualification from one board does not transfer to the other. Apply the [write and recovery rules](goal.md)
to the card identified on that port.

## Initialize once and submit immutable proposals

The active queue lives in `~/.cache/sunstoneos/board-queue/`. Follow the
[build and submit workflow](board-runner.md#build-package-submit-and-wait).
Start from the vendor sequence and a known-good control. Give the reference
heading, the changed variable and the observable prediction. Use
[`board.py check`](board-runner.md) to verify image preparation offline.

The separate `tools/board-test-queue.py` CLI stores proposals in SQLite. Its
default database is `~/.cache/sunstoneos/board-tests.sqlite3` for port `3-1`.
For the port `3-3` database, pass
`--database ~/.cache/sunstoneos/board-tests-3-3.sqlite3` before the subcommand.
Use `list` or `show SUBMISSION_ID` to recover an old proposal, its artifact
hashes and event history. If maintaining legacy records, use the existing
database and matching token. The coordinator operation syntax is available
from the tool's `--help`.

## Review prerequisites and claim one test

The active daemon claims the first eligible frozen entry for each available
port. It checks the input hashes again at claim and enforces launch admission.
Use `board.py status` to inspect eligible entries and per-port pauses. A job
eligible on either port can appear in both lists before it is claimed.

In a legacy database, review checks the evidence files named by the proposal
and claim repeats the hash checks. The persistent claim reserves the legacy
schedule only. It neither starts a runner nor grants USB or launch authority.
The actual admission rules apply to every image.

## Record results and retain ownership through failures

Use the active queue's [result and recovery
procedure](board-runner.md#interpret-the-result-and-recovery-state). An
interrupted wait leaves the job owned by the daemon. The coordinator may
withdraw a queued entry or stop a verified running session. Resolve any
transport failure before resuming that port.

A legacy claim persists after its process exits. Before closing that claim,
confirm that associated device processes have stopped and the port lock has
been released. A failed legacy result halts subsequent legacy claims until
the coordinator records a recovery review. Neither finishing the claim nor
resuming the SQLite schedule changes the active runner's pause or quarantine.

Commit the reviewed prediction and result through
[the evidence tool](evidence.md#recording-a-result). Keep raw logs and images
in the cache.

## Host evidence covers scheduling and state retention

[`checks/board-runner.py`](../checks/board-runner.py) exercises queue claims,
pause, frozen inputs and host process retirement with fake devices.
[`checks/board-test-queue.py`](../checks/board-test-queue.py) exercises the
legacy database with temporary files and host processes. The
[board runner records](evidence/board-runner.jsonl) identify the preparations
and return paths demonstrated on each physical port.

## Supervised recovery admission check

The legacy proposal check accepts a documented independent watchdog proof or
a supervised RAM recovery plan. The legacy metadata carries no authority for
a new fault test. Use the active runner's [watchdog
procedure](board-runner.md#wdt0-re-arm-expiry-test) and its specific approval
and recovery requirements when testing resets.
