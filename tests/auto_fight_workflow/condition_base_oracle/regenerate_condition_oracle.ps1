[CmdletBinding()]
param(
    [string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path,
    [string]$HarnessExecutable = (Join-Path $RepositoryRoot "build\workflow-core-windows-msvc-debug\bin\BAAS_auto_fight_workflow_condition_base_oracle_generator.exe")
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
$base = "167c4e59b21d65cd480fa205d4f9fd124ca8d36c"
$oraclePath = Join-Path $PSScriptRoot "base-167c4e5-condition-oracle.json"
$provenancePath = Join-Path $PSScriptRoot "base-167c4e5-condition-oracle.provenance.json"
$baseFiles = @(
    "apps/BAAS/include/module/auto_fight/conditions/AndCombinedCondition.h",
    "apps/BAAS/include/module/auto_fight/conditions/BaseCondition.h",
    "apps/BAAS/include/module/auto_fight/conditions/BattleTimeCondition.h",
    "apps/BAAS/include/module/auto_fight/conditions/BossHealthCondition.h",
    "apps/BAAS/include/module/auto_fight/conditions/CostCondition.h",
    "apps/BAAS/include/module/auto_fight/conditions/OrCombinedCondition.h",
    "apps/BAAS/include/module/auto_fight/conditions/SkillNameCondition.h",
    "apps/BAAS/include/module/auto_fight/constants.h",
    "apps/BAAS/src/module/auto_fight/auto_fight.cpp",
    "apps/BAAS/src/module/auto_fight/conditions/AndCombinedCondition.cpp",
    "apps/BAAS/src/module/auto_fight/conditions/BaseCondition.cpp",
    "apps/BAAS/src/module/auto_fight/conditions/BattleTimeCondition.cpp",
    "apps/BAAS/src/module/auto_fight/conditions/BossHealthCondition.cpp",
    "apps/BAAS/src/module/auto_fight/conditions/CostCondition.cpp",
    "apps/BAAS/src/module/auto_fight/conditions/OrCombinedCondition.cpp",
    "apps/BAAS/src/module/auto_fight/conditions/SkillNameCondition.cpp",
    "apps/BAAS/src/module/auto_fight/constants.cpp"
)

if (-not (Test-Path -LiteralPath $HarnessExecutable -PathType Leaf)) {
    throw "BASE condition harness executable not found: $HarnessExecutable"
}
$lines = & $HarnessExecutable $RepositoryRoot
if ($LASTEXITCODE -ne 0) { throw "BASE condition harness failed with exit code $LASTEXITCODE" }
[System.IO.File]::WriteAllText($oraclePath, (($lines -join "`n") + "`n"), [System.Text.UTF8Encoding]::new($false))
$oracle = Get-Content -Raw -LiteralPath $oraclePath | ConvertFrom-Json

$sourceBlobs = [ordered]@{}
foreach ($file in $baseFiles) {
    $blob = (& git -C $RepositoryRoot rev-parse "${base}:$file").Trim()
    if ($LASTEXITCODE -ne 0) { throw "Unable to resolve condition BASE blob: $file" }
    $sourceBlobs[$file] = $blob
}

$generatorFiles = @(
    Get-ChildItem -LiteralPath (Join-Path $PSScriptRoot "harness") -File -Recurse
    Get-Item -LiteralPath (Join-Path $PSScriptRoot "extract_condition_oracle_sources.cmake")
    Get-Item -LiteralPath (Join-Path $RepositoryRoot "cmake\AutoFightWorkflow.cmake")
    Get-Item -LiteralPath (Join-Path $PSScriptRoot "regenerate_condition_oracle.ps1")
    Get-Item -LiteralPath (Join-Path $PSScriptRoot "verify_condition_oracle.ps1")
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
    reproducible_gates = @("base_commit", "base_source_blobs", "generator_sources_sha256", "compiler_runtime_identity", "output_sha256")
    generation_time_executable_information = [ordered]@{
        policy = "informational_only_msvc_link_output_is_not_bit_reproducible"
        sha256 = (Get-FileHash -LiteralPath $HarnessExecutable -Algorithm SHA256).Hash.ToLowerInvariant()
    }
    compiler = $oracle.compiler
    nlohmann = $oracle.nlohmann
    platform = $oracle.platform
    generation_command = "cmake --build --preset workflow-core-windows-msvc-debug --target BAAS_auto_fight_workflow_condition_base_oracle_generator; pwsh -File tests/auto_fight_workflow/condition_base_oracle/regenerate_condition_oracle.ps1"
}
[System.IO.File]::WriteAllText($provenancePath, (($provenance | ConvertTo-Json -Depth 20) + "`n"), [System.Text.UTF8Encoding]::new($false))
Write-Host "PASS regenerated_base_167c4e5_condition_oracle $($provenance.output_sha256)"
