# Evidence records and status files

Record each board run once, including failed and inconclusive runs. The
runner’s `outcome` describes how execution ended. The `verdict` says whether
the observations support the prediction. A normal return alone leaves the
prediction inconclusive.

## Recording a result

Before submitting a [board job](board-runner.md), put the predicted result
and its basis in `--hypothesis`. After the run, compare the observations with
that prediction. `tools/evidence.py add` copies the hypothesis and reference
from the queue entry. For example, if the prediction was a median round trip
under 110 µs, record the measured median and the comparison.

```sh
tools/evidence.py add ENTRY_ID --subsystem gpu \
  --measure rtt_p50=104.458µs --condition cpu_b=2002MHz \
  --verdict passed --conclusion 'The median round trip was below 110 µs.'
tools/evidence.py table gpu
tools/evidence.py validate
```

Use `--measure NAME=VALUE[UNIT]` for each measurement and
`--condition NAME=VALUE` for the setup. To change a verdict to `passed` or
`failed`, supply a measurement or describe a qualitative observation in
`--conclusion`. For example, name the device that enumerated or the expected
error that occurred. Use `--replace` only to correct the same record.

| Runner outcome | Default verdict |
| --- | --- |
| `returned` | `passed` or `failed` if the decoder reports a Boolean `decoded.passed`. Otherwise `inconclusive`. An empty `decoder_failures` list alone verifies no claim. |
| `left-running` | `passed` if both `boot_once.passed` and `boot_once.usb0_run.passed` are true. Otherwise `failed`. |
| `refused-before-launch`, `upload-fault` | Always `inconclusive` for the application. It did not run. |
| `not-run` | `inconclusive`. |
| Other outcomes | `failed`. |

A reported failure or quarantine takes precedence over a successful return
or boot. A `decode_error` leaves an otherwise successful result inconclusive.
Check that the decoder actually tests the prediction. For example, a correct
checksum alone cannot establish a latency target. Use `--verdict inconclusive`
when the required observation is missing.

The tool reads `run/result.json` and includes the duration as `run_total` in
seconds when available. If that file is missing, `add` and `validate` use the
completed result in `entry.json`. The archive can confirm the board, revision,
image hash and outcome. Recomputing a statistic still requires the original
samples.

## Records

`docs/evidence/NAME.jsonl` holds one JSON object per line. Use the stem of
the corresponding status or design file for `NAME`. The
[schema](evidence/schema.json) defines the fields.

| Field | Content |
| --- | --- |
| `id`, `entry_id`, `port` | The queue entry ID doubles as the record ID. The port identifies the assigned board. A result without a queue entry has a short lowercase slug as its `id` and no `entry_id`. |
| `date` | The date of the run. |
| `image_sha256`, `git_revision` | The image hash and source revision from the result. For an image without an embedded revision, the runner uses the host tree’s HEAD or the queue checkout’s HEAD. |
| `image` | The image name or build target for a run without a recorded hash. |
| `design` | The path of the design or status document that describes the feature. |
| `hypothesis` | The prediction from the queue entry. Historical records may also have a separate `prediction` field. |
| `reference` | The queue entry’s `docs/PATH#ANCHOR` for the hardware comparison or `none: REASON` for a coordinator exemption. Older entries may omit it. |
| `outcome`, `verdict` | The runner outcome and the conclusion about the claim. Host-only records use `not-run` for the outcome. |
| `measurements` | Named numbers with units, such as `{"name": "rtt_p50", "value": 104.458, "unit": "µs"}`. Names use lowercase snake case. |
| `conditions` | Clocks, voltages, inputs and other settings as named strings. The tool imports `kind` and `dram_mode` when available. |
| `conclusion` | What the result establishes. Required for records with a separate `prediction` field. |
| `narrative` | The run description and any figures outside the measurements. Required when a record has neither a queue entry nor measurements. |
| `evidence` | Paths to the run directory and other artifacts. |
| `note` | Optional context. |

If the queue refuses a job before assigning a board, `port` is null and the
conditions retain the requested port. If the runner leaves no result, the
queue records a host error. The record retains the assigned port, image
hash and `host_failure_site`. In both cases `git_revision` is unknown.
The conditions keep any frozen host revision (`session_revision`) separate
from the image revision.

## Records hold no device address

Records are public. Keep scan and association results in the local queue.
The [privacy checks](../checks/evidence-addresses.py) apply when writing and
validating records.

- Omit device MAC addresses and BSSID fields. The tool permits protocol
  constants listed in `PROTOCOL_ADDRESSES`. Radio records also exclude IPv4
  addresses, including leases, gateways and DNS servers.
- Omit a single access point’s channel frequency and signal strength together.
  The pair can identify which access point matched the user’s credentials.
  The tool checks sentences, measurements and conditions. Counts, ranges and
  signal strength without a channel frequency are allowed.

## Status files

Describe what a developer can use today, the limits and the outstanding work.
Distinguish source review, host tests, emulation and physical measurements.
Cite the record by file and ID for each board result. The validator checks
every queue entry ID on a status page against the full set of records.
