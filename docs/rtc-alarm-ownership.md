# RTC alarm notifications require a live operation

The Real-Time Clock (RTC) driver accepts a deferred interrupt notification (`a733_rtc_irq`) only while an alarm operation is armed, owned, unacknowledged, and free of earlier interrupt failures. A successful `a733_rtc_finish` restores and verifies the saved disabled alarm target before clearing alarm ownership. Any failed operation retains its reservations and rejects subsequent interrupt calls before invoking any hardware callback.

One serialized owner task (`apps/os/rtc.c`, [RTC design](designs/rtc-rc-alarm.md)) drives the controller. Before each operation it masks GIC interrupt ID 228 and confirms the interrupt is inactive, satisfying the driver contract without requiring ISR concurrency inside the driver.

The pinned vendor handler (`rtc-sunxi.c:sunxi_rtc_alarm0_isr`) relies on Linux interrupt registration to bound its lifetime. The FreeRTOS adaptation checks finite operation ownership before touching alarm registers. [`drivers/rtc/sources.json`](../drivers/rtc/sources.json) records the GPL reference source and SHA-256 hash. The Linux file is a development reference only, and the adapted driver runs natively on the CPU.

Run the sanitized host check from the repository root.

```sh
~/.cache/sunstoneos/venv/bin/python3 -B checks/rtc-alarm-ownership.py \
  --output ~/.cache/sunstoneos/build/buses-rtc-1031/rtc-ownership-check
```

The test compiles the production driver with AddressSanitizer and UndefinedBehaviorSanitizer against a register and monotonic-clock model, verifies freestanding AArch64 compilation, and exercises stale notifications after firing or cancellation, duplicate notifications before finish, and injected failures in every arm, IRQ, and finish callback. Refused notifications must leave callback counts, alarm enable, IRQ enable, and pending state unchanged.
