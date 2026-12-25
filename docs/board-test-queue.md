# Serialize tests per board while development proceeds in parallel

Workers build in separate worktrees, validate images offline with `tools/board.py check`
and submit frozen jobs with `tools/board.py submit --wait`. The coordinator
operates the queue daemon. Use [the board runner](board-runner.md) for active
submission, execution and recovery. The older SQLite proposal CLI
(`tools/board-test-queue.py`) remains only for inspecting or maintaining legacy
records.

## Attached boards have independent ownership

Port `3-1` is reserved for direct multicore work and port `3-3` runs
independent device tests after its own platform admission. Name `--port`
explicitly when a test depends on a specific board, attached accessory or
recovery state, and use `--port any` when either board qualifies.

The active queue runs at most one job per port under that port's `board_lock`.
Because USB bus addresses change on every reset, recovery results, DRAM
training records and electrical qualifications never transfer between boards.
Apply the [write and recovery rules](goal.md) to the specific microSD card
identified on the target port.

## Initialize once and submit immutable proposals

The active queue stores frozen entries under `~/.cache/sunstoneos/board-queue/`.
Follow [build, package, submit and wait](board-runner.md#build-package-submit-and-wait)
for active jobs.

The legacy `tools/board-test-queue.py` CLI stores immutable proposals in SQLite
(`~/.cache/sunstoneos/board-tests.sqlite3` for port `3-1`, or pass
`--database ~/.cache/sunstoneos/board-tests-3-3.sqlite3` before the subcommand
for port `3-3`). Use `list` or `show SUBMISSION_ID` to inspect old artifact
hashes and events, and `--help` for coordinator commands.

## Review prerequisites and claim one test

The active daemon claims the oldest eligible entry for each idle port, rechecks
all input hashes and enforces launch admission. Inspect queued entries and
per-port pauses with `board.py status`.

In a legacy SQLite database, claiming reserves only the SQLite schedule. It
starts no runner and grants no USB or launch authority.

## Record results and retain ownership through failures

Use [the runner's result and recovery procedure](board-runner.md#interpret-the-result-and-recovery-state)
for active jobs. Interrupting `--wait` leaves the entry owned by the daemon.
Resolve any transport failure before resuming the port.

In a legacy database, a claim persists after its process exits and a failed
result halts later legacy claims until the coordinator records a recovery
review. Legacy schedule actions never clear an active runner pause or
quarantine. Record every reviewed board run with
[the evidence tool](evidence.md#recording-a-result) while keeping raw logs in
the cache.

## Host evidence covers scheduling and state retention

[`checks/board-runner.py`](../checks/board-runner.py) tests active queue
claims, pauses, frozen inputs and process retirement against fake devices.
[`checks/board-test-queue.py`](../checks/board-test-queue.py) tests the legacy
SQLite database on temporary files. Physical port records are stored in
[board-runner.jsonl](evidence/board-runner.jsonl).

## Supervised recovery admission check

Legacy proposal metadata grants no authority for a new fault test. For reset
tests, follow the active runner's [watchdog expiry procedure](board-runner.md#wdt0-re-arm-expiry-test)
and its coordinator approval and recovery rules.
