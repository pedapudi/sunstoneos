# Device services for the devices the standalone images drove

Some devices were driven only by standalone test images that ran under a board session. The OS now owns each of them
from reset and runs a service for it. Applications call these services directly, as they call every other service
([application guide](application-guide.md)). Each service is an optional row of `OS_SERVICE_ROWS`
([apps/os/os-services.h](../apps/os/os-services.h)). It starts on the application's first call, and each device has one
public header, `include/sunstone_<device>.h`.

## The owner pattern

Applications run at EL0, where device registers are not mapped. Every device service therefore has one owner task. The
owner runs at EL1 on the service core (core 0), where the services' interrupts are routed. The task is created at
boot and touches no hardware until the first call.

An application call does the following, implemented in
[apps/os/device-owner.c](../apps/os/device-owner.c):

1. It puts an operation and its arguments on the owner's queue and notifies the owner.
2. It sleeps in the OS wait until the operation has run.
3. It returns the operation's result.

Several application tasks may call one device; their calls run one at a time, in arrival order. A call that waits for
the hardware, such as a transfer or a first conversion, sleeps on the device's interrupt with a precise-timer bound.
There is no polling and no tick wait.

Each open brings the device up from whatever state it is in. It asserts the block's reset with the gate closed,
releases the reset, opens the gate and then initialises the block. This follows the A733 manual's sequence for the
block, or the vendor source's behaviour where the manual is silent. A close stops the device and holds it in reset,
then returns its clock and pin leases.

## Services

| Device | Header | Service | Host check | Application |
| --- | --- | --- | --- | --- |
| GPADC0 | [sunstone_adc.h](../include/sunstone_adc.h) | [apps/os/adc.c](../apps/os/adc.c) | `checks/adc-service.py` | `apps/adc-read` |
| SPI (SPI3 on the header) | [sunstone_spi.h](../include/sunstone_spi.h) | [apps/os/spi.c](../apps/os/spi.c) | `checks/spi-service.py` | `apps/spi-loopback` |

### GPADC0

GPADC0 has seven 12-bit channels on dedicated analog pads. On this board, channels 0 to 3 observe the selection
dividers, channel 4 reaches the display connector, and channels 5 and 6 are not connected
([adc-application.md](adc-application.md)).

An open does the following:

1. It brings the converter up in continuous mode on the channels it was given.
2. It enables the data interrupt until every selected channel has converted once.
3. It returns.

After the open, a read copies the data registers, and the converter raises no further interrupts.

The acquisition time is derived from the source resistance that the application passes. The manual requires it to be
more than 10 RC, with a 6.4 pF sampling capacitor. The sample period is the reset default (50 kHz) unless the
acquisition time needs a longer one. The manual requires the period to exceed TACQ + 13 + 3 cycles.

Auto-calibration, the reference selector and the sample-rate bypass all keep their reset values. These are the values
the old standalone driver required.

The 24 MHz clock GPADC0_24M is shared with the thermal sensor, which gates it on at boot. The service leases that
clock shared and never writes it.

The bound on the first conversions after enable (10 ms) is not derived, because the manual gives no calibration time.
`ss_adc_info().first_conversion_us` records what each open took, so the first board run can replace the bound with a
measured value.

### SPI

The board routes one SPI controller to the 40-pin header: SPI3, on PE0 to PE4 with function 5. The board manual V1.0
(section 3.16.3) gives the header positions, and the route is recorded in the board description as
`struct sunstone_spi_route`.

An open does the following:

1. It takes the clock lease: the 24 MHz oscillator, and the exclusive SPI3 lease.
2. It holds the controller in reset with its bus gate closed.
3. It writes the module clock word, using M and N from `a733_spi_plan`.
4. It releases the reset and opens the gate.
5. It runs the SPI engine's soft reset and configuration (`drivers/spi/a733_spi.c`).
6. It leases the pins and enables the interrupt (GIC SPI 27).

A transfer runs on the controller's interrupt. Both FIFO triggers sit at half of the 64-byte FIFOs. Each interrupt
steps the engine, which moves up to 32 bytes each way. The handler then re-enables only the sources that the transfer
still needs. When the engine leaves its active state, the handler masks the controller and wakes the owner, which
completes the chip-select hold.

At 24 MHz, 32 bytes take 10.7 us, so the handler must run within that time of its interrupt or the receive FIFO
overruns. An overrun is reported as a failed transfer, not lost data. Transfers longer than a few kilobytes at the top
rate belong on DMA, which this service does not use yet.

A transfer that outlives the caller's timeout resets the controller, and the port must then be opened again.

Pins that another class also routes go to whichever class opens first: I2C2 and I2C3 use PE1 to PE4, and UART6 uses
PE0 and PE1.
