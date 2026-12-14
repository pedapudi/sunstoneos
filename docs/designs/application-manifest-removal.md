# Retired: Making the application manifest optional, then removing it

This design described the migration that moved every run fact of an application from its manifest into the session. It was retired on 2026-12-13 with the session. An application now declares nothing: it calls the OS services and reads its inputs as files ([application guide](../application-guide.md), [application interface](app-abi.md)).

The design as it stood, which the runs in [docs/evidence/application.jsonl](../evidence/application.jsonl) cite by this path, is [docs/history/application-manifest-removal-20261213.md](../history/application-manifest-removal-20261213.md).

Sections the records cite:

- <a id="stage-1-an-application-without-a-manifest-builds-and-runs"></a>[stage-1-an-application-without-a-manifest-builds-and-runs](../history/application-manifest-removal-20261213.md#stage-1-an-application-without-a-manifest-builds-and-runs)
- <a id="stage-2-the-session-carries-its-lifetime"></a>[stage-2-the-session-carries-its-lifetime](../history/application-manifest-removal-20261213.md#stage-2-the-session-carries-its-lifetime)
- <a id="stage-5-memory-comes-from-the-ledger-at-run-time"></a>[stage-5-memory-comes-from-the-ledger-at-run-time](../history/application-manifest-removal-20261213.md#stage-5-memory-comes-from-the-ledger-at-run-time)
- <a id="stage-6-devices-take-their-parameters-at-open"></a>[stage-6-devices-take-their-parameters-at-open](../history/application-manifest-removal-20261213.md#stage-6-devices-take-their-parameters-at-open)
- <a id="stage-7-main-task-attributes-come-from-code-and-the-manifest-is-deleted"></a>[stage-7-main-task-attributes-come-from-code-and-the-manifest-is-deleted](../history/application-manifest-removal-20261213.md#stage-7-main-task-attributes-come-from-code-and-the-manifest-is-deleted)
