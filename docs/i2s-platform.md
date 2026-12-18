# Retired: I2S0 platform binding

This page described the separate `a733_i2s_platform.c` and `a733_audio_leases.c` layers. `PLL_AUDIO1` cold start, `A733_CLOCK_I2S0`, and PB5/PB6/PB8 pin leases now live directly in the I2S0 owner ([i2s.md](i2s.md), `apps/os/audio.c`). Evidence records in [i2s-platform.jsonl](evidence/i2s-platform.jsonl) cite this path.
