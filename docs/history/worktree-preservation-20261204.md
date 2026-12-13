# Worktree source preservation, 4 December 2026

This historical inventory records source saved before inactive checkouts are removed. Removing a checkout preserves its named Git branches. A preservation commit is a source checkpoint; it does not establish that its changes are integrated, reviewed or physically qualified.

All ten checkouts with uncommitted source have named preservation commits. Each changed file was hashed before and after the checkpoint. Original branch tips remain intact. Nine clean detached histories also have named references.

## Independent backup

The standalone Git bundle `/home/sunil/git/sunstoneos-preservation/20261204/all-branches.bundle` contains all 540 local branch heads present at its creation. `git bundle verify` passed, and every saved branch head was compared with `git bundle list-heads`. The bundle is outside the build cache.

SHA-256: `33d8b11f9c39caff9319c4a8c44ad446a86c59769194b2ffaa38fae6848282da`.

The preservation branches and bundle are local. Reviewed feature integrations are published through `bringup`. To recreate a source checkout, use `git worktree add PATH PRESERVED_REF` with a reference from the table below.

## Work that still needs implementation or qualification

| Work | Saved source | Tracking |
| --- | --- | --- |
| Precise waits on their owner CPU | `work/sched-stage7b-1115`, `c54c856686973fa55e7d024993c4daf01676f3a6` | [Scheduler completion](https://github.com/pedapudi/sunstoneos/issues/13) |
| Keyed notification timeout completion during expiry | `7b621e620e02420936d128b434a496a94205555b`; depends on owner-local precise waits | [Scheduler completion](https://github.com/pedapudi/sunstoneos/issues/13) |
| Dropped wakes, late-wait classification and resume-tail diagnostics | `ebb08fe2a79850767a875c0aa33de6a6e83d7413`, `2b6037a2fe2ad3118a9ac62704141f4c1c3a5cd4` | [Scheduler completion](https://github.com/pedapudi/sunstoneos/issues/13) |
| Native context and boot-affinity fixture | `preserve/20261204/scheduler-repro-tree` | [Scheduler completion](https://github.com/pedapudi/sunstoneos/issues/13) |
| Public UART service: software integration; physical qualification open | `work/serial-integration-1204`; source lineage `work/uart-loopback-1114` | [Serial I/O](https://github.com/pedapudi/sunstoneos/issues/14) |
| Joined NPU command sequences from EL0 | `npu-el0-next-1101`, `088d3144410c0780a609b3f52f1b999155c08cb9` | [NPU sequences](https://github.com/pedapudi/sunstoneos/issues/15) |
| Full tickless idle, deferred | `preserve/20261204/sched-tickless-1111` | [Tickless idle](https://github.com/pedapudi/sunstoneos/issues/16) |
| Larger read-only SD DMA transfers, deferred | `work/sd-dma-4mib-wip`, `9f7a06b7078eaad4ef04ad4d1d3e1131418af6d1` | [SD DMA reads](https://github.com/pedapudi/sunstoneos/issues/17) |

## Shutdown and scheduler changes already incorporated

An independent comparison against the integration baseline found the direct self-suspend implementation in `ssKernelSuspendCurrent`; the saved branch differs mainly in tracing and diagnostics. The boot-info correction and native interrupt-encoding check are separate reviewed integrations.

The current [Bluetooth owner](../../apps/bluetooth/bluetooth.c), headset service (`apps/os/headset.c`, retired 2026-12-13) and [protocol consumer](../../apps/bluetooth/headset.c) contain authenticated reset authority, bounded owner-side return, per-consumer progress and response deadlines. The protocol loop also drains voice/audio between consumers. The preserved shutdown branches remain available for any later reconciliation.

The current [SD owner](../../apps/os/sd_owner.c) tracks transaction consistency and retirement faults. The current [shutdown registry](../../apps/os/quiesce.c) revisits completed callbacks, retains late faults and reports faults despite pending earlier owners. These findings preserve the distinction between incorporated code and its still-limited hardware qualification.

## Source references

Each row identifies the exact source retained for an original checkout. A different patch history is not evidence that a feature is missing. Retained branches can be recreated without keeping all their checkouts active.

| Original checkout | Original branch | Preserved reference | Commit | State at capture |
| --- | --- | --- | --- | --- |
| `el0-next` | `npu-el0-next-1101` | `npu-el0-next-1101` | `088d3144410c0780a609b3f52f1b999155c08cb9` | committed source; original branch retained |
| `base-tree` | `detached` | `preserve/20261204/base-tree` | `f3af3069e4dc0bfdaee76a880e743ac0d3e104e2` | named detached history |
| `stress-tree` | `scheduler-round10-stress` | `scheduler-round10-stress` | `754c12388a21e56ad04e4dbe3a2efb6d03f2bb03` | committed source; original branch retained |
| `port-tree` | `work/scheduler-b-port11` | `preserve/20261204/scheduler-port-tree` | `ccfb87f68f0d6c2fbe73520eb30d3f33fb9d021c` | uncommitted source checkpoint |
| `repro-tree` | `work/scheduler-b-repro11` | `preserve/20261204/scheduler-repro-tree` | `addfb383146a60f6ceef4674fe1f2f4322d3034b` | uncommitted source checkpoint |
| `bringup-tree` | `detached` | `preserve/20261204/bringup-tree` | `d0dc7de7b351862983c87b51a5997b9aa6f30fdb` | named detached history |
| `vb1114-src-6fef74` | `detached` | `preserve/20261204/vb1114-src-6fef74` | `6fef74d189ea3a7eaa743759425cb911bb86ee0a` | named detached history |
| `src-6fef74d18` | `detached` | `preserve/20261204/src-6fef74d18` | `6fef74d189ea3a7eaa743759425cb911bb86ee0a` | named detached history |
| `full-gate-tree` | `detached` | `preserve/20261204/full-gate-tree` | `77bc8dc265a0aaaa0c6e7eb90a94101ec26cf2ef` | named detached history |
| `land-integration` | `detached` | `preserve/20261204/land-integration` | `081aa471c399837d93290c3ade38c74352ab915b` | named detached history |
| `accel-1b-model-1114` | `detached` | `preserve/20261204/accel-1b-model-1114` | `9b3fbd8eea916e33ab0c03dd9fd2d781a1777b90` | uncommitted source checkpoint |
| `bringup` | `bringup` | `bringup` | `80c595f2e14fc03ae454103380070c5daac938da` | committed source; original branch retained |
| `card-resident-runner-1111` | `work/card-resident-runner-1111` | `work/card-resident-runner-1111` | `af93f0ce6340e373af0417b513aeb1596dcc1c8b` | committed source; original branch retained |
| `ce-probe-body-1103` | `work/ce-probe-body-1103` | `work/ce-probe-body-1103` | `36be2ec3314c95ef29c11e90385fab4d3d64cbd0` | committed source; original branch retained |
| `cpu-options-docs-1105` | `work/cpu-options-docs-1105` | `work/cpu-options-docs-1105` | `1f78d9449a06b723be161fb5830df4bad6291131` | committed source; original branch retained |
| `dev-robust-1102` | `work/dev-robust-1102` | `work/dev-robust-1102` | `45004de8bb7a926bec5be67edcd3dc6a131cfa2b` | committed source; original branch retained |
| `dev-robust-fix` | `work/dev-robust-fix-1102` | `work/dev-robust-fix-1102` | `e20926b28c92ba4935f50297dcac04efb0f3afeb` | committed source; original branch retained |
| `dev-robust-timing-1102` | `work/dev-robust-timing-1102` | `work/dev-robust-timing-1102` | `d88ef7f44daa196e886184dd0bfad9bc3f24f359` | committed source; original branch retained |
| `digest-compare-1113` | `work/digest-compare-1113` | `work/digest-compare-1113` | `97d2b94e08ca36c27424e678606c68cd5881b097` | committed source; original branch retained |
| `event-dma-audio-1112` | `work/event-dma-audio-1112` | `work/event-dma-audio-1112` | `970b858adb840e39e5452fff8b9acf8feb25f01e` | committed source; original branch retained |
| `event-gpu-1112` | `work/event-gpu-1112` | `work/event-gpu-1112` | `8d9c61ed99a48aca61a6e8963a77c31622bd4351` | committed source; original branch retained |
| `event-misc-1112` | `work/event-misc-1112` | `work/event-misc-1112` | `6cf91f1f02ba09b1b089a44edf3b5d68dd30fd05` | committed source; original branch retained |
| `event-sd-1112` | `work/event-sd-1112` | `work/event-sd-1112` | `160d1839923f636a4cbdc369f70ff08dd09286af` | committed source; original branch retained |
| `event-thermal-1112` | `work/event-thermal-1112` | `work/event-thermal-1112` | `1b177ed9bd477fd4aca2d2e04e7067cd7a809a57` | committed source; original branch retained |
| `failure-audio-1111` | `work/failure-audio-1111` | `preserve/20261204/failure-audio-1111` | `bea541e7f0726ea5b9c14b266caf0508f5cabb41` | uncommitted source checkpoint |
| `failure-audio-complete-1111` | `work/failure-audio-complete-1111` | `work/failure-audio-complete-1111` | `d8b4c5d144d73afc3bd489d5f4510d9577fd1c04` | committed source; original branch retained |
| `failure-audio-dma-1111` | `work/failure-audio-dma-1111` | `work/failure-audio-dma-1111` | `f07a0c95a0d8711a5442e33d9fc3312779afa721` | committed source; original branch retained |
| `failure-bt-profiles-1111` | `work/failure-bt-profiles-1111` | `work/failure-bt-profiles-1111` | `a47549f0293ee235b3f9f76542e4ec5e087a90d2` | committed source; original branch retained |
| `failure-bt-protocol-1111` | `work/failure-bt-protocol-1111` | `work/failure-bt-protocol-1111` | `829b9f2247cd57fdf7a7b11d4024a04f6fed8eb6` | committed source; original branch retained |
| `failure-bt-upper-stop-1111` | `work/failure-bt-upper-stop-1111` | `work/failure-bt-upper-stop-1111` | `4a0a3eefba0a79c4644e09fc0334cceda2e76a36` | committed source; original branch retained |
| `failure-dma-1111` | `work/failure-dma-1111` | `preserve/20261204/failure-dma-1111` | `041b3fc10c2b127b6a12fb846abecb8b9b907f9c` | uncommitted source checkpoint |
| `failure-dma-check-1112` | `work/failure-dma-check-1112` | `work/failure-dma-check-1112` | `deb243d2e5f266a766d94f7200b381121204eaa6` | committed source; original branch retained |
| `failure-fixture-stubs-1111` | `work/failure-fixture-stubs-1111` | `work/failure-fixture-stubs-1111` | `36511c1c99f8883adeeb34bed37e38d702c1824b` | committed source; original branch retained |
| `failure-gate-image-mode-1111` | `work/failure-gate-image-mode-1111` | `work/failure-gate-image-mode-1111` | `c8da235281cc01f2f623cc3511c6aed71969d311` | committed source; original branch retained |
| `failure-gate-npu-1111` | `work/failure-gate-npu-1111` | `work/failure-gate-npu-1111` | `b3156c16e5b00ce2bab8ff1509b78db2691f854c` | committed source; original branch retained |
| `failure-gpu-1111` | `work/gpu-failure-probe-1111` | `work/gpu-failure-probe-1111` | `2d4bef659b77fd61058684a011c77a4ff80b9b91` | committed source; original branch retained |
| `failure-gpu-fixtures-1111` | `work/gpu-fixtures-failure-1111` | `work/gpu-fixtures-failure-1111` | `020e446e8df40e40df013325972a1f7e7281101e` | committed source; original branch retained |
| `failure-headset-complete-1111` | `work/failure-headset-complete-1111` | `work/failure-headset-complete-1111` | `b3e1c37fa4e49d47b84e4e77308f3b0582a3bcc8` | committed source; original branch retained |
| `failure-headset-land-1111` | `work/failure-headset-land-1111` | `work/failure-headset-land-1111` | `8144ff7c4cf3f45c761d76fd4d333d9ceba8f817` | committed source; original branch retained |
| `failure-keyboard-check-1112` | `work/failure-keyboard-check-1112` | `work/failure-keyboard-check-1112` | `233d9278a6c4839a610f1ea8a07f5964d51206da` | committed source; original branch retained |
| `failure-linked-1111` | `work/failure-linked-1111` | `work/failure-linked-1111` | `9c82256b2170b63007ad5cf6c8baf4f26de29174` | committed source; original branch retained |
| `failure-linked-image-1111` | `detached` | `preserve/20261204/failure-linked-image-1111` | `87259343da001ee30ae16cf753f206836cbf110c` | named detached history |
| `failure-model-1111` | `work/failure-model-1111` | `work/failure-model-1111` | `3da287481edf41d2e12713b31d5846e86cf87499` | committed source; original branch retained |
| `failure-npu-sdk-fixture-1111` | `work/failure-npu-sdk-fixture-1111` | `work/failure-npu-sdk-fixture-1111` | `6561feb3a3f5e7ec5a5777dcc88e40e36bcf042f` | committed source; original branch retained |
| `failure-privilege-clock-checks-1112` | `work/failure-privilege-clock-checks-1112` | `work/failure-privilege-clock-checks-1112` | `86bfb0e95c295d228cf02a50a5581e454ea68f13` | committed source; original branch retained |
| `failure-radio-complete-1111` | `work/failure-radio-complete-1111` | `work/failure-radio-complete-1111` | `abd32eda9c4af1111ca559d92a455f9bb01b2ffe` | committed source; original branch retained |
| `failure-session-grants-1111` | `work/failure-session-grants-1111` | `work/failure-session-grants-1111` | `f79cd0678c22fd693a486ea4d6775a37fe363347` | committed source; original branch retained |
| `failure-storage-1111` | `work/failure-storage-1111` | `preserve/20261204/failure-storage-1111` | `a839144bad7a18431ee98d968f8c46a15fbb1ecd` | uncommitted source checkpoint |
| `failure-storage-complete-1111` | `work/failure-storage-complete-1111` | `work/failure-storage-complete-1111` | `2d7021c047824e62eea9301f87638f3b5a8f1955` | committed source; original branch retained |
| `failure-storage-read-stage-1111` | `work/storage-read-failure-1111` | `work/storage-read-failure-1111` | `dc3e0ae4a2361988fa196c96f2c6ae1b8ffaf689` | committed source; original branch retained |
| `failure-thermal-cadence-1111` | `work/failure-thermal-cadence-1111` | `work/failure-thermal-cadence-1111` | `64dd7f748b28a652da853b7f09fd3b79a19afb71` | committed source; original branch retained |
| `failure-typec-stop-1111` | `work/failure-typec-stop-1111` | `work/failure-typec-stop-1111` | `069301533f5a402164577d16d006f3548b45801a` | committed source; original branch retained |
| `failure-usb-complete-1111` | `work/failure-usb-complete-1111` | `work/failure-usb-complete-1111` | `8e3e4310e7449e1fdf4f399db19c0d729975c31b` | committed source; original branch retained |
| `failure-usb-empty-stage-1111` | `work/usb-empty-failure-1111` | `work/usb-empty-failure-1111` | `cd35ede2fc1d645d0f29d0b9e2f8d23a9e9dbdc2` | committed source; original branch retained |
| `failure-usb-image-parts-1111` | `work/failure-usb-image-parts-1111` | `work/failure-usb-image-parts-1111` | `39d242d02f772d6af48e9fb426f1e71064b2a9de` | committed source; original branch retained |
| `failure-usb-radio-1111` | `work/failure-usb-radio-1111` | `preserve/20261204/failure-usb-radio-1111` | `8fc6da6e8317bc7b9a6c953e90522e1c718cc68a` | uncommitted source checkpoint |
| `failure-usb0-1112` | `work/failure-usb0-1112` | `work/failure-usb0-1112` | `ecd904951fa1640dff9634f73de6bdad1626f450` | committed source; original branch retained |
| `failure-xhci-stop-1111` | `work/failure-xhci-stop-1111` | `work/failure-xhci-stop-1111` | `00d176e7ebe788548e3862666346d910f704018f` | committed source; original branch retained |
| `false-share-1115` | `work/false-share-1115` | `work/false-share-1115` | `894f1d12e2284b9cfbeaeabf8d79cfb19a8126a2` | committed source; original branch retained |
| `g2d-open-wait-1115` | `work/g2d-open-wait-1115` | `work/g2d-open-wait-1115` | `a5b2ff171c276923a7a975af8e3d6d7f812879e9` | committed source; original branch retained |
| `g2d-rotate-host-1115` | `work/g2d-rotate-host-1115` | `work/g2d-rotate-host-1115` | `190288c9f64a488d5578f2a19aa9181644b2c1bd` | committed source; original branch retained |
| `gate-fast-1102` | `work/gate-fast-1102` | `work/gate-fast-1102` | `6499f66084fb913adaf79cb4ad7622e703d2a6c4` | committed source; original branch retained |
| `land-tiers-1102` | `work/land-tiers-1102` | `work/land-tiers-1102` | `abda4a86a294a2a34d8b8d1ab68fdc73aa5e88f5` | committed source; original branch retained |
| `ledger-nc-cases-1112` | `work/ledger-nc-cases-1112` | `work/ledger-nc-cases-1112` | `87175318fd6c8f5d4922413dd25fb2232b234d7b` | committed source; original branch retained |
| `ledger-nc-parser-1112` | `work/ledger-nc-parser-1112` | `work/ledger-nc-parser-1112` | `07c9b3cc69b28b54c043cad382aff9597fc7c041` | committed source; original branch retained |
| `ledger-nc-usb-1112` | `work/ledger-nc-usb-1112` | `work/ledger-nc-usb-1112` | `8316149643c5349e8fd916a95793283e4a3b70c9` | committed source; original branch retained |
| `ledger-nc-walk-model-1112` | `work/ledger-nc-walk-model-1112` | `work/ledger-nc-walk-model-1112` | `ed4dd45e3f510be1033c8ec858a938561ef88ae0` | committed source; original branch retained |
| `lost-wake-control-1102` | `work/lost-wake-control-1102` | `preserve/20261204/lost-wake-control-1102` | `101b413d88c804ba1a76a31aa1eabb1ced421f84` | uncommitted source checkpoint |
| `npu-mimus-1103` | `work/npu-mimus-1103` | `work/npu-mimus-1103` | `f872719438bd277ba1e573061a71874b36440ae7` | committed source; original branch retained |
| `npu-tile-1112` | `work/npu-tile-1112` | `work/npu-tile-1112` | `f054a56c213c3cc7ca0974c28f18659f8bc31e7e` | committed source; original branch retained |
| `one-os-image-parta-1103` | `work/one-os-image-parta-1103` | `work/one-os-image-parta-1103` | `266fab7e483a878fd9c48465076f52198559c64f` | committed source; original branch retained |
| `ptfix-land-1102` | `work/ptfix-land-1102` | `work/ptfix-land-1102` | `1f57589bfe7c266d5c8dfc2d98f6f087f4b008fd` | committed source; original branch retained |
| `sched-6c-img-1114` | `detached` | `preserve/20261204/sched-6c-img-1114` | `1da539c436eb2abf3b924bc607c3a955db310004` | named detached history |
| `sched-control-decoder-1111` | `work/sched-control-decoder-1111` | `work/sched-control-decoder-1111` | `3806b912dc732527345bb69e8eb41e4db65a4adc` | committed source; original branch retained |
| `sched-control-integration-1111` | `work/sched-control-integration-1111` | `work/sched-control-integration-1111` | `5e02de191037eb7365990c6387aefab5f56d3077` | committed source; original branch retained |
| `sched-fifo-trace-1111` | `work/sched-fifo-trace-1111` | `work/sched-fifo-trace-1111` | `5e3c2b7796221830a842e1b00ce710697eeef070` | committed source; original branch retained |
| `sched-hot-1114` | `work/sched-hot-1114` | `work/sched-hot-1114` | `fe0878270d84df2856fe8d320b6d73252a14c114` | committed source; original branch retained |
| `sched-latency-instrument-1111` | `work/sched-latency-instrument-1111` | `work/sched-latency-instrument-1111` | `3e807cb4703723cba37733001b461b776abeb4f6` | committed source; original branch retained |
| `sched-latency-review-1111` | `work/sched-latency-review-1111` | `work/sched-latency-review-1111` | `33e26011bab8a0167f21c0bbf4adaa9f2c2cf36f` | committed source; original branch retained |
| `sched-place-1114` | `work/sched-place-1114` | `work/sched-place-1114` | `e7bc68fbc91bb5671ba8ece1e3e7201cf1151dcc` | committed source; original branch retained |
| `sched-split-item1-1114` | `work/sched-split-item1-1114` | `work/sched-split-item1-1114` | `eec218a31e90a62f03fc1cc6cd2a28474a7b72a6` | committed source; original branch retained |
| `sched-stage6-1114` | `work/sched-stage6-1114` | `work/sched-stage6-1114` | `1fa3b60b2f8574606d216272f5b571434960448a` | committed source; original branch retained |
| `sched-stage7-1115` | `work/sched-stage7-1115` | `work/sched-stage7-1115` | `7b779f2e3e36113fc02839d260833bc2f7a05593` | committed source; original branch retained |
| `sched-stage7b-1115` | `work/sched-stage7b-1115` | `work/sched-stage7b-1115` | `6e38bd45ba820c836394d992ab2b59bbf4fe93ad` | committed source; original branch retained |
| `sched-stage7b-t-1115` | `work/sched-stage7b-t-1115` | `work/sched-stage7b-t-1115` | `b5191672c30822c55b567d9582afa370dd6eb2a1` | committed source; original branch retained |
| `sched-suspend-direct-1112` | `work/sched-suspend-direct-1112` | `preserve/20261204/sched-suspend-direct-1112` | `c0be2c2a42254d7f7c29c8adc79c7b6991abecd1` | uncommitted source checkpoint |
| `sched-tasklock-1102` | `work/sched-wake-path-1103` | `work/sched-wake-path-1103` | `5a18756bff32ec41ef555937291202ade029710b` | committed source; original branch retained |
| `sched-tasklock-1102-base` | `detached` | `preserve/20261204/sched-tasklock-1102-base` | `5276e8665f8b1ea309e9883a43c43f959e3c3d7f` | named detached history |
| `sched-tcb-lines-base-1113` | `work/sched-tcb-lines-base-1113` | `work/sched-tcb-lines-base-1113` | `a0ec9d0cc0b9abb628e8ebc22e8a0f10f72d9028` | committed source; original branch retained |
| `sched-tickless-1111` | `work/sched-tickless-1111` | `preserve/20261204/sched-tickless-1111` | `d11324f6f1f23283145e517b2b319c161549eca8` | uncommitted source checkpoint |
| `sched-tickrec-1114` | `work/sched-tickrec-1114` | `work/sched-tickrec-1114` | `07c5b5454cdf1ee450ad483e527203f60e8d6ea8` | committed source; original branch retained |
| `sched-tickrec6c-1114` | `work/sched-tickrec6c-1114` | `work/sched-tickrec6c-1114` | `e3098d6edb7359d8a5cfe9e847408d313ed7c86c` | committed source; original branch retained |
| `sched-trace-chain-1111` | `work/sched-trace-chain-1111` | `work/sched-trace-chain-1111` | `90ed46b187930ac9ab562790f7e880046202c2c4` | committed source; original branch retained |
| `sched-wake-history-1112` | `work/sched-wake-history-1112` | `work/sched-wake-history-1112` | `5cfefbf0cfd66798e23ccf65937b1585accd3200` | committed source; original branch retained |
| `scheduler-default-1102` | `work/scheduler-default-1102` | `work/scheduler-default-1102` | `4cad404e58629bdd7aa5e1fbbf252575536a473d` | committed source; original branch retained |
| `sd-backup-probe-1101` | `work/sd-backup-probe-1101` | `work/sd-backup-probe-1101` | `447d635c27a29c6b9a13ba11286a8df72c6e115c` | committed source; original branch retained |
| `sd-sessions-1102` | `work/sd-sessions-1102` | `work/sd-sessions-1102` | `ca38eda78e06e2332d30ed4c9cdc4efd02d2aeae` | committed source; original branch retained |
| `sd-sweep-audit-1102` | `work/sd-dma-4mib-wip` | `work/sd-dma-4mib-wip` | `9f7a06b7078eaad4ef04ad4d1d3e1131418af6d1` | committed source; original branch retained |
| `services-1105` | `work/services-1105` | `work/services-1105` | `a9581e6fb8628a7a9e72b2c4087859e324daa0a0` | committed source; original branch retained |
| `services-radio-1105` | `work/services-radio-1105` | `work/services-radio-1105` | `66631769cd5aa28c683fa0ea3f69427eec9fe526` | committed source; original branch retained |
| `table-walks-pmu-1111` | `work/table-walks-pmu-1111` | `work/table-walks-pmu-1111` | `f992e042f87019c088544438e8cc5d2e952b1d70` | committed source; original branch retained |
| `uart-loopback-1114` | `work/uart-loopback-1114` | `work/uart-loopback-1114` | `78162ebe9dde7ec0b0178a9c10b374c28a86f156` | committed source; original branch retained |
