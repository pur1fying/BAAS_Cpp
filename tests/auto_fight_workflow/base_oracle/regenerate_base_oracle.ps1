[CmdletBinding()]
param(
    [string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path,
    [string]$HarnessExecutable = (Join-Path $RepositoryRoot "build\workflow-core-windows-msvc-debug\bin\BAAS_auto_fight_workflow_base_oracle_generator.exe")
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
$base = "386f4379dfd191c34b14af67c4c5e177dd7a96d2"
$oraclePath = Join-Path $PSScriptRoot "base-386f4379-action-oracle.json"
$provenancePath = Join-Path $PSScriptRoot "base-386f4379-action-oracle.provenance.json"
$baseFiles = @(
    "apps/BAAS/include/module/auto_fight/actions/auto_fight_act.h",
    "apps/BAAS/include/module/auto_fight/actions/base_handler.h",
    "apps/BAAS/include/module/auto_fight/actions/acc_handler.h",
    "apps/BAAS/include/module/auto_fight/actions/auto_handler.h",
    "apps/BAAS/include/module/auto_fight/actions/restart_handler.h",
    "apps/BAAS/include/module/auto_fight/actions/skip_ani_handler.h",
    "apps/BAAS/include/module/auto_fight/actions/skill_handler.h",
    "apps/BAAS/include/module/auto_fight/constants.h",
    "apps/BAAS/src/module/auto_fight/actions/auto_fight_act.cpp",
    "apps/BAAS/src/module/auto_fight/actions/base_handler.cpp",
    "apps/BAAS/src/module/auto_fight/actions/acc_handler.cpp",
    "apps/BAAS/src/module/auto_fight/actions/auto_handler.cpp",
    "apps/BAAS/src/module/auto_fight/actions/restart_handler.cpp",
    "apps/BAAS/src/module/auto_fight/actions/skip_ani_handler.cpp",
    "apps/BAAS/src/module/auto_fight/actions/skill_handler.cpp",
    "apps/BAAS/src/module/auto_fight/constants.cpp"
)

if (-not (Test-Path -LiteralPath $HarnessExecutable -PathType Leaf)) {
    throw "BASE harness executable not found: $HarnessExecutable"
}
$lines = & $HarnessExecutable $RepositoryRoot
if ($LASTEXITCODE -ne 0) { throw "BASE harness execution failed with exit code $LASTEXITCODE" }
[System.IO.File]::WriteAllText($oraclePath, (($lines -join "`n") + "`n"), [System.Text.UTF8Encoding]::new($false))
$oracle = Get-Content -Raw -LiteralPath $oraclePath | ConvertFrom-Json

$sourceBlobs = [ordered]@{}
foreach ($file in $baseFiles) {
    $blob = (& git -C $RepositoryRoot rev-parse "${base}:$file").Trim()
    if ($LASTEXITCODE -ne 0) { throw "Unable to resolve BASE blob: $file" }
    $sourceBlobs[$file] = $blob
}

$generatorFiles = @(
    Get-ChildItem -LiteralPath (Join-Path $PSScriptRoot "harness") -File -Recurse
    Get-Item -LiteralPath (Join-Path $PSScriptRoot "extract_base_oracle_sources.cmake")
    Get-Item -LiteralPath $PSCommandPath
) | Sort-Object FullName
$generatorHashes = [ordered]@{}
foreach ($file in $generatorFiles) {
    $relative = [System.IO.Path]::GetRelativePath($RepositoryRoot, $file.FullName).Replace('\', '/')
    $generatorHashes[$relative] = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
}

$provenance = [ordered]@{
    base_commit = $base
    base_source_blobs = $sourceBlobs
    generator_sources_sha256 = $generatorHashes
    output_sha256 = (Get-FileHash -LiteralPath $oraclePath -Algorithm SHA256).Hash.ToLowerInvariant()
    reproducible_gates = @(
        "base_commit",
        "base_source_blobs",
        "generator_sources_sha256",
        "compiler_runtime_identity",
        "output_sha256"
    )
    generation_time_executable_information = [ordered]@{
        policy = "informational_only_msvc_link_output_is_not_bit_reproducible"
        sha256 = (Get-FileHash -LiteralPath $HarnessExecutable -Algorithm SHA256).Hash.ToLowerInvariant()
    }
    compiler = $oracle.compiler
    nlohmann = $oracle.nlohmann
    platform = $oracle.platform
    generation_command = "cmake --build build/workflow-core-windows-msvc-debug --target BAAS_auto_fight_workflow_base_oracle_generator; pwsh -File tests/auto_fight_workflow/base_oracle/regenerate_base_oracle.ps1"
}
[System.IO.File]::WriteAllText(
    $provenancePath,
    (($provenance | ConvertTo-Json -Depth 20) + "`n"),
    [System.Text.UTF8Encoding]::new($false))
Write-Host "PASS regenerated_base_386f437_action_oracle $($provenance.output_sha256)"
