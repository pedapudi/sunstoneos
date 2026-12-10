# Static PowerVR Vulkan SDK

The build uses Mesa revision `86c7176d2dd0065555521bf8c61f208bf53c75d6`.
`cross.py` checks the source archive against the SHA-256 in
`tools/gpu-conformance.py`. Mesa's license notices stay with the extracted
sources. The OpenCL-to-SPIR-V compiler and the PCO and PDS precompilers run on
the build host. The application calls the static ICD and runs Mesa's Vulkan
runtime, SPIR-V front end, NIR and PCO on the A733. The PowerVR firmware
interprets the commands that the OS submits.

Run these commands with the SDK Clang and newlib pair supplied to
`tools/configure.py`. Use a directory under the SunstoneOS build cache.

```sh
"$P" -B sdk/mesa/cross.py --output "$B/driver" \
    --newlib "$SUNSTONE_GNU_ARM" --smp-newlib "$SUNSTONE_SMP_NEWLIB"

"$P" -B tools/configure.py . "$B/os" \
    -DSUNSTONE_A733_OS=ON -DSUNSTONE_A733_OS_GPU=ON -DSUNSTONE_GPU_RENDER=ON \
    -DSUNSTONE_APPLICATION=vulkan-cube -DSUNSTONE_MESA_ARTIFACTS="$B/driver/artifacts.json"
cmake --build "$B/os" --target sunstone-a733-os-vulkan-cube
```

The SDK writes an AArch64 archive and a manifest. Its relocatable link resolves
Mesa's weak dispatch references before collecting unused sections. The size
report sums allocated text, read-only data, initialized writable data and
zeroed data. The application link adds the test and the SDK runtime shim.
Inspect the final ELF load segments and its link map to measure the occupied
application image area, which includes alignment between permission domains.
The Mesa core relies on per-task TLS for both the driver and the C11 shim.

For the reference scene, exact pixel comparison and return layout, see
[the cube fixture](../../apps/vulkan-cube/README.md). The device's off-screen
render, display, compute and transfer requirements are listed in
[the Vulkan design](../../docs/designs/gpu-vulkan-on-board.md).
