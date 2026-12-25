# SPI storage depends on an identified board connection

Board manual V1.0, section 3.16.3, describes a Serial Peripheral Interface
(SPI) header loopback test on SPI3. Section 5.10.3 demonstrates a W25Q64 flash
module that the reader connects externally to SPI3. Neither example establishes
that SPI flash is populated onboard.

The pinned board device tree disables SPI0 even though it declares a SPI NOR
flash child node under SPI0. It also disables SPI3 and lists two generic
userspace children. Device-tree controller and child status describe a software
configuration without proving physical component population. No board
observation has identified fitted SPI storage, its supply voltage, its
capacity, or its electrical compatibility.

The SPI3 40-pin header route uses pins PE0 through PE3 for chip select 0
(`CS0`), clock, Master Out Slave In (`MOSI`), and Master In Slave Out (`MISO`),
with PE4 providing the alternate chip select 1 (`CS1`). The PE bank operates at
3.3 V ([header logic level](board-wiring.md#the-40-pin-header-uses-33-v-logic)),
so a 3.3 V peripheral connects directly and a 5 V peripheral requires a level
translator. UART6 shares PE0 and PE1, and I2C controllers TWI2 and TWI3 share
PE1 through PE4. Any electrical test requires an actual connected peer (or a
passive wire loopback between header pins 19 and 21) along with an exclusive
pin lease.

The board device tree gives SPI3 a 100 MHz controller ceiling and caps each
generic child at 500 kHz. The vendor Linux driver selects each transfer's rate
in `sunxi_spi_bus_setup` and retunes the module clock through
`sunxi_spi_set_clk`. In SunstoneOS, the SPI driver
([drivers/spi/a733_spi.c](../drivers/spi/a733_spi.c)) and the OS SPI service
([apps/os/spi.c](../apps/os/spi.c),
[include/sunstone_spi.h](../include/sunstone_spi.h)) bind SPI3 on the header
using interrupt-driven CPU FIFO transfers. The native clock planner
(`a733_spi_plan`) uses the 24 MHz oscillator parent with divisors from 1 to
1,024 (`M * N` with `M` and `N` in 1 through 32), covering 24,194 Hz to 24 MHz.
Supporting a faster identified storage peer above 24 MHz requires a
source-backed parent-clock extension and coordinator clock-point review before
a physical run.

The low-level SPI driver also supports dual-lane, quad-lane, and DMA0 transfers
(using DMA request lines 23 through 26 for SPI0 through SPI3 and 53 for S_SPI),
but the OS SPI service leaves DMA integration and cache visibility open, and no
SPI storage protocol driver is built. Qualifying DMA-backed storage reads for a
future attached flash chip requires real SPI interrupt delivery, wire
completion, clean request shutdown, both DMA channel drains, receive cache
synchronization, and read data verified against an independent peer reference.
A passive jumper connecting MOSI to MISO tests full-duplex wire integrity,
whereas qualifying a flash protocol requires a real peer that implements
command-response semantics.

Before adding any SPI storage protocol, the coordinator must establish an
attached device or exposed board route, its exact part identity, its supply
voltage, its command semantics, and its failure-recovery boundary. A Joint
Electron Device Engineering Council (JEDEC) identification opcode applies only
to a compatible flash peer and grants no general authority to probe an
unidentified device. Any physical storage write requires the accepted
storage-preservation policy and explicit session authority.

The board references are `board-manual`, `board-schematic`, and
`board-gpu-power-sun60i-a733-orangepi-zero3w-dts` in
[the source lock](../sources.lock.json). The manual sections and device-tree
nodes match the cached files with their recorded SHA-256 digests, and the
vendor clock sequence comes from the lock's `a733-spi-ng-c` entry. These
documents and the dual-licensed GPL/MIT device tree are host-side development
references. Physical SPI population and printed circuit board (PCB) revision
remain unconfirmed on each board.
