# Address routing for external NPU neural accesses

The page-directory Memory Management Unit (MMU) confines external memory
accesses made by the Neural Processing Unit (NPU). Static inspection of the
pinned revision-9.2 host simulator connects neural descriptor, coefficient,
input, and output accesses to the translated neural-engine MMU client and shows
that the native page-directory register value excludes flat (untranslated)
addressing. On the boards, injected descriptor and command address faults have
since confirmed MMU exception reporting and recovery on hardware
([NPU status](status/npu.md)).

Instruction addresses in this document are Executable and Linkable Format (ELF)
virtual addresses inside the inspected host simulator library (`libEmulator.so`),
and they are separate from board hardware register addresses. The simulator is
a host development reference and does not run on FreeRTOS.

## Reference model and simulator identity

The inspected reference workload is the 12×12 convolution with four output
channels (model SHA-256
`d8de2e7a886741959d7806783e0a4bf96addc726f6c18804a420bbf4a250d3d9`). Its neural
descriptor occupies file bytes `1244..1436`, its coefficient section is 384
bytes, its input is 432 bytes, and its output is 400 bytes.

The inspected host simulator library is `libEmulator.so` (SHA-256
`2d102725286968ffa4b011dfb7f92ca9f4434a71fd19920beaf4045923bbac6a`) from the
pinned compiler package ([npu-compiler.md](npu-compiler.md)). The
[stride investigation](nbg-strides.md) establishes that the A733 target selects
the `cmoNeuralNetV92` decoder, so every address below comes from those
revision-9.2 overrides.

## External neural accesses select the translated client

The simulator's client-name table at `0x5577e0` assigns client 1 to `fe`
(command fetch), client 16 to `nn` (neural engine), and client 17 to `tp`
(tensor processor). The dispatch table at `0x1da3c0` routes all three clients
through `cmoMMU::cmoClient::Translate` at `0x1a2193`, bypassing the
untranslated-client return at `0x1a21ae`.

Every external-memory path in the neural engine passes client 16.

| Neural-engine path | External-memory call instructions |
| --- | --- |
| Descriptor fetch (`GetNnInst` / `ReadExtNNCommand`) | `0x15846a`, `0x14f35b` |
| Coefficient fetch (`ReadNext64BytesKernelData`) | `0x14beb1`, `0x14c283` |
| Input fill (`InputImageLocalReadBurst`) | `0x154e08`, `0x154f2b` |
| Output flush (`FlushOutputBuffer`) | `0x16c4c3`, `0x16c605`, `0x16c64f`, `0x16c6b9` |

The descriptor reader fetches 128 bytes initially and, for extended command mode,
another 128 bytes. Although 256 bytes exceeds the 192-byte descriptor, both
fetches stay inside the dedicated 4 KiB descriptor allocation and deterministic
padding.

Each read-burst call passes `0` for its final bypass argument, with `r9 = 1`
selecting ordinary per-word reads while keeping MMU translation active. The
burst path calls the `AQMEMORY::Read` virtual slot (`0x18796c`, relocated via
`0x410288` to `0x1860c0`), which invokes MMU translation at `0x186122` whenever
the client is nonzero and the bypass argument is zero. Output writes pass
client 16 and zero bypass to `AQMEMORY::Write` (`0x187ca4`, relocated via
`0x410290` to `0x186210`), invoking translation at `0x186262`. The host option
`StateParser::disable_mmu` (GOT relocation `0x4109d0`) is a simulator-wide
configuration flag, unrelated to hardware command descriptors.

## Native configuration excludes the flat-address route

The simulator decodes MMU control register `+0x388` at `0x1a152e`, where bit 0
enables MMU translation and bit 5 selects page-directory mode. The native
controller writes `0x21` at startup and checks the full word at open and close.

Directory register `+0x3b4` is decoded at `0x1a159c` and `0x1a114a`. Its low
two bits select the addressing mode, with value `2` selecting the simulator's
flat route (`0x1a2162` and `0x1a1cdc`). The native MMU builder encodes
`((physical_root >> 12) << 4) | 1`, excluding flat mode. The pinned board
driver's
[`vipdrv_hw_pdmode_setup_mmu`](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/npu/aw_nna_vip/vip2/vip_drv_hardware.c)
programs the same directory encoding and `0x21` control word, and
[`mmu_set_page`](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/npu/aw_nna_vip/vip2/memory/vip_drv_mmu.c)
provides the leaf permission encoding. Only writable tensor and scratch buffers
receive write permission in the NPU page tables. Code, stacks, MMIO, recovery
records, and the page-table arena itself stay unmapped.

Setting the exception-enable bit (bit 1) in every directory and leaf entry is
essential for confinement. The simulator provides safe-address fallbacks for
invalid directory or leaf entries (`0x1a1ecb`, `0x1a2055`) and denied writes
(`0x1a20b3`) when bit 1 is clear. Native absent entries hold `2`, present
read-only leaves hold low bits `3`, and present writable leaves hold low bits
`7`, so bit 1 is always set. At `0x1a1e33`, `0x1a1fb8`, and `0x1a208b`, the
simulator raises event 30 (`EVENT_MMU`) and halts on the exception. In the
native controller ([`a733_npu_controller.c`](../drivers/npu/a733_npu_controller.c)),
event 30 records MMU status (`+0x384`) and faulting device address (`+0x380`)
and faults with `A733_NPU_MMU`. The synchronous service can then run
`a733_npu_recover` (cancel handshake, hardware reset, and fresh bootstrap) to
restore a clean state while discarding the faulted job's output.

With translated routing and exception-enabled entries active, an out-of-bounds
coefficient read, prefetch, or output write faults instead of reaching
unmapped physical RAM. An overrun contained inside an already-mapped 4 KiB
writable buffer remains within that session's own allocation.

## Internal SRAM remains a separate owned route

In the inspected descriptor, both tensor circular rings are disabled (words 18
and 20 have zero low 26 bits, and words 19 and 21 hold the disabled-end
sentinel). Its kernel cache (`0x18200..0x18c00`) and image cache
(`0x18000..0x18200`) are offsets inside the 512 KiB internal Static RAM (SRAM),
distinct from translated external RAM addresses. The bootstrap stream programs
internal SRAM base `0x400000` and zero AXI SRAM base and end.

Because internal SRAM accesses bypass ordinary RAM page tables, the
[startup sequencer](designs/npu-sram-route.md) takes exclusive ownership of the
512 KiB SRAM by clearing SYSCTRL `0x03000008` bit 1 while the NPU runs and
keeps power domain 4 ON for the OS lifetime.

## Confinement boundaries and archived inspection records

External memory confinement rests on two guarantees together. Private
page-directory MMU translation with exception-enabled entries confines `fe`,
`nn`, and `tp` external accesses, while exclusive NPU SRAM routing confines
internal SRAM accesses while the NPU is active. Static inspection alone does
not prove silicon compliance, so board runs separately verify output
correctness and injected MMU fault handling ([NPU status](status/npu.md)).

Static inspection records and disassembly notes are archived under
`~/.cache/sunstoneos/evidence/npu-address-path-20261018/`.
