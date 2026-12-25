# Retired concurrent NPU session runtime

This page originally documented the concurrent Neural Processing Unit (NPU)
session runtime (`drivers/npu/npu_session.c`), which was deleted on 2026-12-13
with no board consumer and retired on 2026-12-14. SunstoneOS now runs NPU jobs
through the integrated OS service and resident queue ([npu-service.md](npu-service.md)).
Worklogs and evidence records cite this path. The archived text is in Git
history at `docs/history/npu-session-runtime-20261214.md`.
