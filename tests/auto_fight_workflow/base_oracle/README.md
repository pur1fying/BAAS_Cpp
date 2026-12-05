# BASE 386f437 action oracle

This directory freezes the supported Windows/MSVC action behavior before the
Task 5 runtime parser cutover. The authoritative source identity is commit
`386f4379dfd191c34b14af67c4c5e177dd7a96d2`.

The excluded `BAAS_auto_fight_workflow_base_oracle_generator` target does not
compile the HEAD action implementation. Its build first extracts 16 exact Git
blobs from BASE into the build tree and then compiles the BASE dispatcher,
five handler implementations, constants and defaults against narrow,
device-free harness shims. The harness runs the actual BASE structural
precheck, action initialization, handler constructors, skill release-check
path and legacy nlohmann/MSVC numeric conversions. Its complete stdout is the
frozen oracle, including acceptance, first failure, action order, resource
indices and the five final handler-construction snapshots.

From an x64 MSVC developer prompt, rebuild and regenerate it with:

```powershell
cmake --build --preset workflow-core-windows-msvc-debug --target BAAS_auto_fight_workflow_base_oracle_generator
pwsh -NoProfile -File tests/auto_fight_workflow/base_oracle/regenerate_base_oracle.ps1 -RepositoryRoot . -HarnessExecutable build/workflow-core-windows-msvc-debug/Debug/BAAS_auto_fight_workflow_base_oracle_generator.exe
pwsh -NoProfile -File tests/auto_fight_workflow/base_oracle/verify_base_oracle.ps1 -RepositoryRoot . -HarnessExecutable build/workflow-core-windows-msvc-debug/Debug/BAAS_auto_fight_workflow_base_oracle_generator.exe
```

The sidecar provenance gates on every BASE blob ID, each harness/generator
source digest, the compiler/runtime identity and complete output digest. MSVC
link output is not bit-reproducible in this configuration, so the executable
SHA-256 is explicitly generation-time informational data and is never a
verification gate. Rebuilding the harness is instead verified by rerunning it
and comparing the complete output digest. The frozen output SHA-256 is
`59ceaa593c8f59bed590b7d54eb1a62dc415298ac6c309ae01b6e56eecfd6321`.
HEAD parity tests only consume the frozen output; they never regenerate
expectations from HEAD.
