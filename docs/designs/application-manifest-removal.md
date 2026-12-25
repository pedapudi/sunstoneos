# Retired: Making the application manifest optional, then removing it

This design recorded the migration that removed per-application manifests.
It was retired on 2026-12-13. An application now declares no manifest,
calling OS services directly in code and reading its inputs as files
([application guide](../application-guide.md),
[application interface](app-abi.md)).

The archived text cited by runs in
[docs/evidence/application.jsonl](../evidence/application.jsonl) remains in
Git history at `docs/history/application-manifest-removal-20261213.md`.

Evidence records link to the five section anchors preserved below.

- <a id="stage-1-an-application-without-a-manifest-builds-and-runs"></a>stage-1-an-application-without-a-manifest-builds-and-runs
- <a id="stage-2-the-session-carries-its-lifetime"></a>stage-2-the-session-carries-its-lifetime
- <a id="stage-5-memory-comes-from-the-ledger-at-run-time"></a>stage-5-memory-comes-from-the-ledger-at-run-time
- <a id="stage-6-devices-take-their-parameters-at-open"></a>stage-6-devices-take-their-parameters-at-open
- <a id="stage-7-main-task-attributes-come-from-code-and-the-manifest-is-deleted"></a>stage-7-main-task-attributes-come-from-code-and-the-manifest-is-deleted
