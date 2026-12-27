# Read the section needed for the current decision

This index maps recurring engineering questions to their authoritative
repository documents and cached primary manuals. Current support claims live in
the [hardware matrix](hardware.md) and [subsystem reports](handoff.md#subsystem-status).
[Evidence records](evidence.md) describe past runs. For a new run use the
[runner](board-runner.md) and [current authority](goal.md#preserve-recovery-and-storage).
For newly cached references record URL, revision, section and SHA-256.

## Repository references

| Decision | Read |
| --- | --- |
| Scope and working rules | [Goal](goal.md) and [working rules](../AGENTS.md) |
| Current board state and open items | [Recovery](handoff.md#board-state-and-recovery), [status](handoff.md#subsystem-status) and [follow-ups](handoff.md#development-follow-ups) |
| Device coverage | [Hardware matrix](hardware.md) |
| Physical access, boot prep and recovery | [Board skill](../.agents/skills/sunstone-a733-board/SKILL.md) |
| Boot-input admission and forced-FEL return | [Reset-path guard classification](watchdog.md#choose-the-boot-input-guard-from-the-reset-path) and [captured ROM proof](watchdog.md#captured-board-rom-and-reset-ownership) |
| Retained card-first-stage FEL request | [Recovery gate](designs/card-fel-recovery.md) and [source identities](vendor-firmware/data/card-fel-recovery.json) |
| Multicore bring-up and coherence | [Multicore skill](../.agents/skills/sunstone-a733-multicore/SKILL.md), [Arm/Linux audit](a733-multicore-reference-audit.md) and [CPU coherence](cpu-coherence.md) |
| Cold secondary CPU ownership | [Static OFF design](designs/cold-cpu-static-off.md) and [pinned sources](../boot/a733/stage2/cpu-sources.json) |
| Native peripheral integration | [Device skill](../.agents/skills/sunstone-a733-device/SKILL.md) |
| GPU reference selection and power sequencing | [GPU source audit](gpu-power.md#audit-of-the-nonreturning-identity-probe) |
| NPU vendor bring-up and local shutdown | [NPU reference backsolve](reference-backsolve-npu.md) and [NPU local stop](npu-startup.md#local-stop-after-close) |
| Non-cacheable ledger memory and USB backing | [Ledger conversion](designs/ledger-nc.md) |
| microSD UHS-I, PF bank voltage and SDR104 tuning | [SD card reference](sd-card.md) (cached SD spec 9.10 under `~/.cache/sunstoneos/sources/sd-uhs/sources.json`) |
| Cold-entry monitor header and cache cleanup | [Cold-entry recorder](cold-entry.md), [parser cache cleanup](cold-entry.md#the-parser-cleans-cpu-caches-before-returning), [boot evidence](boot.md) and [ordinary-file packaging](microsd-boot-package.md) |
| Vendor firmware and ROM behavior | [Vendor firmware index](vendor-firmware/README.md) (`tools/fetch-vendor-firmware.py --check --only NAME`), [boot ROM and boot0](vendor-firmware/boot-rom-and-boot0.md), [TF-A monitor](vendor-firmware/tf-a-monitor.md), [SCP firmware](vendor-firmware/scp-firmware.md), [GPU and NPU binaries](vendor-firmware/gpu-and-npu-binaries.md) and curated tables in [vendor-firmware/data](vendor-firmware/data/) |
| Non-Arm memory writers and A733 applicability | [Remote-writer inventory](remote-writers.md) (OR100 is inapplicable on A733) |
| PMIC voltage-table disagreement | [PMIC reference reconciliation](designs/pmic-reference-reconciliation.md) and [source record](../drivers/power/pmic-supply-sources.json) (DCDC8/DCDC9 code 100 undecoded) |
| Radio SDIO target rate and UHS gaps | [Radio SDIO reference](radio-sdio-reference.md) |
| Raw oscillator versus normalized clocks | [Provider clock reference](provider-clock-reference.md), [SPI](spi.md) and [DMA0](dma.md) |
| LRADC0 wiring and input limits | [Board wiring](board-wiring.md#pwm-outputs-and-analog-inputs-have-specific-board-uses) and [LRADC manifest](../drivers/adc/lradc-sources.json) |
| DMA0 and DMA1 applicability | [DMA1 request routing](dma.md#dma1-request-routing-remains-unresolved) |
| Crypto Engine capabilities and clocks | [Security inventory](security-engines.md), [apps/os/ce.c](../apps/os/ce.c) and [clock manifest](../drivers/crypto/clock-sources.json) |
| Evidence reuse and dependency provenance | [Reuse valid evidence](validation.md#reuse-valid-evidence) and [sources](sources.md) |
| USB host classes and recorded descriptors | [HID](usb-hid.md) ([sources](usb-hid-sources.json)), [serial](usb-serial.md) ([sources](usb-serial-sources.json)) and [UVC](usb-uvc.md) ([sources](usb-uvc-sources.json)) |

## Cached primary sources

Paths below are relative to `~/.cache/sunstoneos/sources/` and stay outside
Git. `cpu-audit/reference-cache.json` pins PDF and extracted-text hashes for
the four Arm documents. Search extracted text before opening PDFs, and record
the URL, revision, section and SHA-256 of any newly cached source.

| Reference | Local path | Frequent anchors |
| --- | --- | --- |
| Arm TrustZone for Armv8-A, version 1.0 | `cpu-audit/arm-trustzone-armv8-a.txt` | 3.2 register state, 3.4 physical addresses, 3.5 cache maintenance, 3.6 TLBs |
| Arm GIC architecture, IHI 0069G | `cpu-audit/arm-gic-architecture-ihi0069g.txt` | 11.1 interface ordering, 12.11.12 implemented group bits |
| Arm GIC software overview | `cpu-audit/arm-gic-software-overview.txt` | 4.2.1 CPU-interface initialization |
| Cortex-A55 technical reference manual | `cpu-continue/cortex-a55-trm.txt` | 2.4.8 powerdown, 2.6.2.3 disabled-cache behavior |
| Linux boot contract, pinned v6.17 | `cpu-audit/linux-e5f0a698b34ed76002dc5cff3804a61c80233a7a/Documentation/arch/arm64/booting.rst` | "Caches, MMUs" and "Coherency" |
| TF-A exception context | `cpu-coherence/lib/el3_runtime/aarch64/context.S` | `save_and_update_ptw_el1_sys_regs`, `restore_ptw_el1_sys_regs` |
| TF-A cache maintenance | `cpu-coherence/lib/aarch64/cache_helpers.S` | Range maintenance and set/way operations |
| Cortex-A76 r4p1 technical reference manual | `cpu-table-walks/cortex-a76.txt` | A5.5.1 cacheable table walks ([source record](cpu-table-walks-sources.json)) |
