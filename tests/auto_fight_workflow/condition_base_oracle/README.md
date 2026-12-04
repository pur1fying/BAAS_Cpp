# BASE 167c4e5 condition oracle

This directory freezes Windows/MSVC condition parsing, construction and runtime
behavior at authority commit `167c4e59b21d65cd480fa205d4f9fd124ca8d36c`.
The excluded generator extracts exact Git blobs for the condition dispatcher,
six executable handlers and shared constants, then compiles them against narrow
device-free shims. It records accepted and rejected inputs, first failures,
effective numeric fields, dependency order, constructor snapshots, reset/update
behavior and the three real root axis resources.

From the configured MSVC developer environment:

```powershell
cmake --build --preset workflow-core-windows-msvc-debug --target BAAS_auto_fight_workflow_condition_base_oracle_generator
pwsh -NoProfile -File tests/auto_fight_workflow/condition_base_oracle/regenerate_condition_oracle.ps1
pwsh -NoProfile -File tests/auto_fight_workflow/condition_base_oracle/verify_condition_oracle.ps1 -HarnessExecutable build/workflow-core-windows-msvc-debug/bin/BAAS_auto_fight_workflow_condition_base_oracle_generator.exe
```

The provenance sidecar gates every BASE blob, all extractor/harness/shim source
digests, compiler and nlohmann identity, and the complete output digest. The
MSVC executable digest is generation-time information only. HEAD tests read the
immutable oracle through real condition definitions and BAAS snapshot adapters;
they never regenerate parity expectations from HEAD.
