# Retired: I2S0 platform binding

The separate `a733_i2s_platform.c` and `a733_audio_leases.c` layers have been removed. Cold start of the audio phase-locked loops (`PLL_AUDIO0` and `PLL_AUDIO1`), the `A733_CLOCK_I2S0` and `A733_CLOCK_I2S3` clock leases, and the PB5, PB6, PB7, and PB8 pin leases live directly in the Inter-IC Sound (I2S) owner ([i2s.md](i2s.md), [apps/os/audio.c](../apps/os/audio.c)). Board records in [i2s-platform.jsonl](evidence/i2s-platform.jsonl) cite this document path.
