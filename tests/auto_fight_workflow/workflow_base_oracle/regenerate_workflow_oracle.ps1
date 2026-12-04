param(
    [Parameter(Mandatory = $true)][string]$RepositoryRoot,
    [Parameter(Mandatory = $true)][string]$HarnessExecutable
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $RepositoryRoot).Path
$dir = Join-Path $root 'tests/auto_fight_workflow/workflow_base_oracle'
$outputPath = Join-Path $dir 'base-14070d5-workflow-oracle.json'
$provenancePath = Join-Path $dir 'base-14070d5-workflow-oracle.provenance.json'
$output = & $HarnessExecutable $root
if ($LASTEXITCODE -ne 0) { throw "Workflow BASE harness failed: $LASTEXITCODE" }
[IO.File]::WriteAllText($outputPath, ($output -join "`n") + "`n", [Text.UTF8Encoding]::new($false))
$support = @(
    'cmake/AutoFightWorkflow.cmake',
    'tests/auto_fight_workflow/workflow_base_oracle/extract_workflow_oracle_sources.cmake',
    'tests/auto_fight_workflow/workflow_base_oracle/harness/workflow_dispatch_shim.h',
    'tests/auto_fight_workflow/workflow_base_oracle/harness/workflow_harness_prelude.h',
    'tests/auto_fight_workflow/workflow_base_oracle/harness/workflow_harness_main.cpp',
    'tests/auto_fight_workflow/workflow_base_oracle/regenerate_workflow_oracle.ps1',
    'tests/auto_fight_workflow/workflow_base_oracle/verify_workflow_oracle.ps1',
    'tests/auto_fight_workflow/real_corpus_catalog.json',
    'apps/BAAS/resource/image/CN/zh-cn/image_info/skill_active.json'
)
$supportHashes = [ordered]@{}
foreach ($relative in $support) {
    $supportHashes[$relative] = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $root $relative)).Hash.ToLowerInvariant()
}
$baseCommit = '14070d5a79b82fb6fd8ec6a6539fef371e9b6aed'
$blob = (& git -C $root rev-parse "$baseCommit`:apps/BAAS/src/module/auto_fight/auto_fight.cpp").Trim()
if ($LASTEXITCODE -ne 0) { throw 'Unable to resolve BASE workflow blob' }
$json = Get-Content -Raw -LiteralPath $outputPath | ConvertFrom-Json
$upstreamPaths = [ordered]@{
    action_output = 'tests/auto_fight_workflow/base_oracle/base-386f4379-action-oracle.json'
    action_provenance = 'tests/auto_fight_workflow/base_oracle/base-386f4379-action-oracle.provenance.json'
    condition_output = 'tests/auto_fight_workflow/condition_base_oracle/base-167c4e5-condition-oracle.json'
    condition_provenance = 'tests/auto_fight_workflow/condition_base_oracle/base-167c4e5-condition-oracle.provenance.json'
}
$upstreamHashes = [ordered]@{}
foreach ($name in $upstreamPaths.Keys) {
    $relative = $upstreamPaths[$name]
    $upstreamHashes[$name] = [ordered]@{
        path = $relative
        sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $root $relative)).Hash.ToLowerInvariant()
    }
}
$catalogPath = 'tests/auto_fight_workflow/real_corpus_catalog.json'
$catalog = Get-Content -Raw -LiteralPath (Join-Path $root $catalogPath) | ConvertFrom-Json
$provenance = [ordered]@{
    base_commit = $baseCommit
    output_sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $outputPath).Hash.ToLowerInvariant()
    exact_base_blobs = [ordered]@{'apps/BAAS/src/module/auto_fight/auto_fight.cpp' = $blob}
    support_sha256 = $supportHashes
    section_ids = [ordered]@{
        state_cases = @($json.state_cases | ForEach-Object id)
        transition_cases = @($json.transition_cases | ForEach-Object id)
        axis_cases = @($json.axis_cases | ForEach-Object path)
    }
    upstream_oracles = $upstreamHashes
    resource_catalog = [ordered]@{
        identity = $catalog.identity
        snapshot_path = $catalogPath
        snapshot_sha256 = $supportHashes[$catalogPath]
        skill_template_path = $catalog.skill_template
        skill_template_sha256 = $supportHashes[$catalog.skill_template]
    }
    generation_time_executable_information = [ordered]@{
        sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $HarnessExecutable).Hash.ToLowerInvariant()
        reproducible = $false
    }
}
[IO.File]::WriteAllText($provenancePath, ($provenance | ConvertTo-Json -Depth 20) + "`n", [Text.UTF8Encoding]::new($false))
Write-Output "PASS regenerate workflow oracle $($provenance.output_sha256)"
