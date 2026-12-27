# Serialize tests per board while development proceeds in parallel

The coordinator operates [the runner](board-runner.md). Only the runner
opens USB. Workers [prepare and submit](board-runner.md#build-package-submit-and-wait)
approved jobs. Use `--no-wait` while independent work remains. `--wait`
reports the decoded result and exit status. Interrupting a wait leaves the
job with the daemon.

## Attached boards have independent ownership

Choose `--port 3-1` or `--port 3-3` for board-specific equipment, permissions
or recovery requirements. Use `--port any` only if both qualify. Identity,
training and recovery evidence stay with the board. Follow [write permissions](goal.md#preserve-recovery-and-storage)
for the identified card. Board history grants no new access.

The daemon claims the oldest eligible entry per idle port. It checks frozen
inputs and live admission under per-port ownership. Inspect `board.py status`
for queued work and pauses. Preserve the [first failure and quarantine](board-runner.md#interpret-the-result-and-recovery-state).
Follow the [watchdog procedure](board-runner.md#wdt0-re-arm-expiry-test) for
reset tests. Import the result with [the evidence tool](evidence.md#recording-a-result).
[Host checks](../checks/board-runner.py) cover scheduling and retirement.
[Physical records](evidence/board-runner.jsonl) record device observations.

## Legacy SQLite records

Use `tools/board-test-queue.py list` or `show SUBMISSION_ID` for older hashes
and events in `~/.cache/sunstoneos/board-tests.sqlite3`. For 3-3, put
`--database ~/.cache/sunstoneos/board-tests-3-3.sqlite3` before the command.
A legacy claim survives process exit. Failed claims need legacy recovery
review. No action in that database grants launch authority or clears a
runner pause. The [legacy fixture](../checks/board-test-queue.py) uses
temporary databases.
