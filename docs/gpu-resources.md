# GPU resources require a verified inherited clock and rail configuration

The GPU resource manager
([drivers/gpu/a733_gpu_resources.c](../drivers/gpu/a733_gpu_resources.c),
[include/a733_gpu_resources.h](../include/a733_gpu_resources.h)) arbitrates
leases over shared clocks, bus gates, the power-controller clock, and the
DCDC4 supply rail for the GPU, NPU, and other Power Control Kit (PCK) users.
Its [native adapter](../drivers/gpu/a733_gpu_resources_native.c)
([header](../include/a733_gpu_resources_native.h)) performs the physical Clock
Control Unit (CCU), Real-Time Clock (RTC), and AXP8191 Power Management
Integrated Circuit (PMIC) I²C reads under shared platform locks. It runs in
every integrated OS image (`SUNSTONE_A733_OS`), where board runs have
exercised GPU power-on, NPU startup, live clock switching, and shutdown across
both boards. [GPU status](status/gpu.md),
[vendor operating point](designs/gpu-vendor-default.md)

The manager checks and leases hardware state without programming PLLs or
writing PMIC voltage registers itself. When a caller requests the `PARENT`
resource (used by the NPU and other `PERI0` consumers), the manager requires
an enabled, stable oscillator, a locked integer `PLL_REF` at 24 MHz, and an
integer `PERI0` chain producing 400 MHz without spread-spectrum modulation.
When a caller requests the `RAIL` resource, the manager requires DCDC4 enabled
at the GPU operating point (`A733_GPU_SUPPLY_UV`, 960 mV, seven-bit selector
`0x2e` in `include/a733_gpu_opp.h`), which the GPU platform establishes through
the PMIC consumer before calling `a733_gpu_resources_acquire`. The GPU itself
uses `A733_GPU_RESOURCE_GPU` (`A733_GPU_RESOURCE_ALL & ~A733_GPU_RESOURCE_PARENT`)
because its core runs from its dedicated `PLL_GPU0` (CCU `0x0e0`) under the
exclusive `LOCAL` lease instead of `PERI0`. Any unsupported baseline latches a
retained failure so the manager never reports a rate or rail as ready without
verifying its registers.

## Leases arbitrate shared settings and GPU ownership

One global manager tracks eight resource bits defined in
[include/a733_gpu_resources.h](../include/a733_gpu_resources.h).

| Resource bit | Stable lease guarantee |
| --- | --- |
| `A733_GPU_RESOURCE_OSC` (bit 0) | Enabled, stable detected oscillator protected against writers (no raw frequency promise) |
| `A733_GPU_RESOURCE_PARENT` (bit 1) | `PLL_REF`, `PERI0`, output gates, and dividers retain the verified 400 MHz configuration |
| `A733_GPU_RESOURCE_RAIL` (bit 2) | DCDC4 remains enabled at the verified 960 mV GPU operating-point selector (`0x2e`) |
| `A733_GPU_RESOURCE_PCK` (bit 3) | Shared PCK power-domain controller remains clocked |
| `A733_GPU_RESOURCE_AHB` (bit 4) | GPU Advanced High-performance Bus (AHB) master gate remains enabled |
| `A733_GPU_RESOURCE_MBUS` (bit 5) | GPU Memory Bus (MBUS) master gate remains enabled |
| `A733_GPU_RESOURCE_LOCAL` (bit 6) | Exclusive control over GPU local clock/reset, `PLL_GPU0` (CCU `0x0e0`), and `CORE6` policy/status (`0x07066000`), with `TOP5` driven through the shared power-domain owner |
| `A733_GPU_RESOURCE_NPU_FABRIC` (bit 7) | NPU AHB master gate (`0x5c0` bit 6) and MBUS master gate (`0x5e0` bit 18) enabled without disturbing GPU or other bits |

Privileged clients declare their numeric IDs and pinned lease storage once at
construction through `a733_gpu_resources_init_clients` (calling
`a733_gpu_resources_init` constructs a manager with zero ordinary clients).
Each issued lease token encodes its client slot in its low bits and increments
a monotonic counter in its upper bits, so `a733_gpu_resources_status` validates
a lease in constant time. `a733_gpu_resources_live` provides a lock-free atomic
check that returns `0` once any manager failure has latched.

Multiple clients may share stable leases over matching non-exclusive resources.
Requesting `PARENT`, `PCK`, `AHB`, `MBUS`, or `NPU_FABRIC` automatically adds
`OSC`. Requesting `LOCAL` requires either `A733_GPU_RESOURCE_ALL` (127) or
`A733_GPU_RESOURCE_GPU` (125) and excludes any second `LOCAL` owner.

A change guard (`a733_gpu_resources_change` / `a733_gpu_resources_change_end`)
exclusively reserves a resource mask when no overlapping lease is held so a
caller can perform a separately implemented hardware transition. Ending a
change guard with `success = 0` latches a retained failure and disables further
manager I/O.

An atomic `busy` flag serializes admission and hardware callbacks without
blocking. A competing caller receives `A733_GPU_RESOURCE_BUSY` with its output
arguments untouched and can retry later. Shared register updates also acquire
the platform register mutex so concurrent writers to unrelated bits in the same
register cannot clobber each other. Admission writes the token before issuing
hardware I/O. Any failure during acquisition or release marks the lease
`A733_GPU_RESOURCE_RETAINED` and sets `failed` permanently until independent
recovery.

## Acquisition verifies settings before enabling gates

When `OSC` is requested, the native adapter reads RTC oscillator status at
`0x07090160` and requires the enable and stability bits (`0x10000002`). When
`PARENT` is also requested, it reads `PLL_REF` (`0x02002000`), `PERI0`
(`0x020020a0`), spread-spectrum controls (`0x020020a8`, `0x020020ac`), and the
`PERI0` branch gate config and status registers (`0x02002000 + 0x1908` and
`+0x1988`).

The parent check verifies every required clock invariant.

- The `PERI0` 2X, 400M-all, and 400M branches (bits 11, 2, and 1) must be set
  to No-Auto and software-enabled in `+0x1908` and effectively enabled in
  `+0x1988` (A733 User Manual sections 4.1.6.249 and 4.1.6.258).
- `PLL_REF` and `PERI0` must have their enable, supply, lock, and output bits
  set, `PERI0` input-divider bit 1 must be zero (divide by 1, User Manual
  section 4.1.6.6), and both modulation registers must be disabled.
- `a733_clock_ref24_valid` ([clock leases](clock-leases.md#detected-oscillator-and-normalized-reference))
  must confirm an exact 24 MHz reference from the detected 19.2, 24, or 26 MHz
  oscillator, and the `PERI0` multiplier (`53..105`) and divisor must yield
  exact 400 MHz after the fixed divide-by-3 stage.

When `RAIL` is requested, the native adapter holds the shared PMIC I²C lock
while reading six registers from AXP8191 address `0x36` without performing any
PMIC write.

| Register | Required interpretation |
| --- | --- |
| `0xff` (before and after) | Normal register page `0x00` selected |
| `0x0e` | AXP8191 chip identity `0x03` |
| `0x0f` | Supported revision `0x00` |
| `0x10` | DCDC4 enable bit 3 set |
| `0x15` | Seven-bit selector `0x2e` (`A733_GPU_DCDC4_SELECTOR`, 960 mV) |

Before enabling gates under a `LOCAL` request, acquisition verifies that GPU
local clocks are disabled and external reset is asserted (`CCU + 0xb20` bit 31
clear and `CCU + 0xb24` bits 16 and 0 clear). Gate enablement then proceeds as
follows.

- `NPU_FABRIC` enables AHB bit 6 (`CCU + 0x5c0`) and MBUS bit 18 (`CCU + 0x5e0`)
  using exact-bit updates that preserve GPU and other device gates.
  [NPU startup](npu-startup.md#acquire-the-npu-master-gates-before-domain-access)
- `PCK` enables `RCCU + 0x1ac` bit 0 (`0x070101ac`).
- Under `LOCAL`, acquisition reads `GPU_TOP` (`TOP5`) status at `0x07065008`
  and requires it to be either `OFF` (`0`) or `ON` (`8`). Because hardware
  ignores writes to the GPU AHB gate while `TOP5` is `OFF`, acquisition enables
  the GPU AHB gate (`0x020025c0` bit 7, requiring unrelated bits in
  `0x010000ff` already set) and MBUS gate (`0x020025e0` bit 16, requiring
  unrelated bits in `0x41055800` already set) only when `TOP5` is already `ON`.
  When `TOP5` is `OFF`, the GPU power controller enables those two gates after
  turning `TOP5` on, while the lease still excludes other clients. Only a
  `LOCAL` owner may enable closed GPU bus gates, while shared leases may adopt
  already-enabled gates.

Releasing a lease preserves enabled shared gates, oscillators, PLLs, and the
DCDC4 supply. Releasing a `LOCAL` lease verifies that GPU local clocks are
disabled, external reset is asserted, `PLL_GPU0` (`CCU + 0xe0` bit 31) is
disabled, `TOP5` status (`PCK + 0x5008`) is `0`, and `CORE6` policy and status
(`PCK + 0x6000` and `0x6008`) are both `0`. Release does not prove that
external GPU DMA has drained or authorize buffer reuse.

## Native integration requires shared scheduling locks

The native adapter (`a733_gpu_resources_native.c`) initializes at EL1 with the
OS's scheduling-aware register and I²C mutexes, requires a 24 MHz architectural
counter (`CNTFRQ_EL0`), and checks Device mappings for its peripheral pages. A
PMIC transfer failure retains both the I²C lock and the resource lease without
retrying. After a clean snapshot, I²C close restores control fields, clears
START and STOP, and verifies an idle bus before releasing the I²C lock.

The [GPU power platform](gpu-platform.md) pairs this resource manager with the
[GPU power controller](gpu-power.md) and PMIC consumer, retrying `BUSY`
admission without blocking the GPU service worker.

## Verification scope

Board runs on ports 3-1 and 3-3 exercise this resource manager on every GPU
open/close cycle, live clock transition, and NPU startup in the integrated OS
image. See [GPU status](status/gpu.md) and [NPU status](status/npu.md).

Host models (`checks/gpu-performance.py`, `checks/event-gpu-nospin.py`, and
`gpu-power-service-model`) exercise the current resource and power-platform
paths. Historical standalone host check results covering shared leases, change
guards, `PERI0` input-divider and branch-gate checks, detected 19.2/24/26 MHz
oscillator profiles, and fault retention are recorded in
[evidence/gpu-resources.jsonl](evidence/gpu-resources.jsonl) and under
`~/.cache/sunstoneos/evidence/gpu-resources-20261016/`.

Reference register definitions come from the
[pinned board kernel](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f)
and the
[pinned bootloader](https://github.com/orangepi-xunlong/u-boot-orangepi/tree/b791be842935b27268ae3d00e943a9075495f30a)
AXP8191 register map and I²C definitions. The shared rail ledger bridge checks
and authenticates metadata only without calling the clock validator or reading
MMIO, so clock admission remains a snapshot at acquisition time and does not monitor
frequency continuously.
