param(
    [Parameter(Mandatory = $true)][string]$RepositoryRoot,
    [string]$HarnessExecutable
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $RepositoryRoot).Path
$dir = Join-Path $root 'tests/auto_fight_workflow/workflow_base_oracle'
$outputPath = Join-Path $dir 'base-14070d5-workflow-oracle.json'
$provenancePath = Join-Path $dir 'base-14070d5-workflow-oracle.provenance.json'
$expectedBase = '14070d5a79b82fb6fd8ec6a6539fef371e9b6aed'
$expectedOutput = '34aead64078c7cfd0284eb763371bec0da18a650efdf4e3a9037824ec6d4de0c'
$expectedAction = '59ceaa593c8f59bed590b7d54eb1a62dc415298ac6c309ae01b6e56eecfd6321'
$expectedActionProvenance = 'f6f5cb3d9c48b24232b8661f8cae00db5f5cce32b3487fc1fb869f0843fa1dc6'
$expectedCondition = '5dd842bbed22227b60f970c6503d1db51b5d60e332f86d1e4161dc79f7170dce'
$expectedConditionProvenance = '023d155ca82d4c124ca169796b446256f94233e0a5fa23daa2b84ce8fb3d6131'
$expectedCatalog = '9fda5252ff992dc8251bd627b221ae5f86265d1f5da908f6927f4510f66baf04'
$expectedSkillTemplate = '70e874c32af59b53d603679755f0dabc3d0d5afcca3f9b2d4f466ab21ecf2c7e'
$expectedStates = @('minimal_terminal','ordered_all_ports','missing_states','states_wrong_kind','state_wrong_kind',
    'missing_start_precedes_bad_state','undefined_start_precedes_bad_state','action_fail_validated_but_unassigned',
    'undefined_action_fail','transition_condition_first_error','transition_next_after_condition','default_after_transitions')
$expectedTransitions = @('first_satisfied_transition_wins','all_dissatisfied_then_default')
$expectedAxes = @('apps/BAAS/resource/auto_fight_workflow/2025_5_15_ins_k_k_m_e_h_f_p1.json',
    'apps/BAAS/resource/auto_fight_workflow/Special-Task-L_Aris_Maid.json','apps/BAAS/resource/auto_fight_workflow/test.json')
$expectedSupport = @('cmake/AutoFightWorkflow.cmake',
    'tests/auto_fight_workflow/workflow_base_oracle/extract_workflow_oracle_sources.cmake',
    'tests/auto_fight_workflow/workflow_base_oracle/harness/workflow_dispatch_shim.h',
    'tests/auto_fight_workflow/workflow_base_oracle/harness/workflow_harness_prelude.h',
    'tests/auto_fight_workflow/workflow_base_oracle/harness/workflow_harness_main.cpp',
    'tests/auto_fight_workflow/workflow_base_oracle/regenerate_workflow_oracle.ps1',
    'tests/auto_fight_workflow/workflow_base_oracle/verify_workflow_oracle.ps1',
    'tests/auto_fight_workflow/real_corpus_catalog.json',
    'apps/BAAS/resource/image/CN/zh-cn/image_info/skill_active.json')
$provenance = Get-Content -Raw -LiteralPath $provenancePath | ConvertFrom-Json -AsHashtable
$oracle = Get-Content -Raw -LiteralPath $outputPath | ConvertFrom-Json
if ($provenance.base_commit -ne $expectedBase -or $oracle.base_commit -ne $expectedBase) { throw 'BASE identity mismatch' }
$actualOutput = (Get-FileHash -Algorithm SHA256 -LiteralPath $outputPath).Hash.ToLowerInvariant()
if ($actualOutput -ne $expectedOutput -or $provenance.output_sha256 -ne $expectedOutput) { throw "Output digest mismatch: $actualOutput" }
$blob = (& git -C $root rev-parse "$expectedBase`:apps/BAAS/src/module/auto_fight/auto_fight.cpp").Trim()
if ($provenance.exact_base_blobs['apps/BAAS/src/module/auto_fight/auto_fight.cpp'] -ne $blob) { throw 'BASE blob mismatch' }
if ((@($provenance.support_sha256.Keys) -join '|') -ne ($expectedSupport -join '|')) { throw 'Support source set mismatch' }
foreach ($relative in $expectedSupport) {
    $hash = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $root $relative)).Hash.ToLowerInvariant()
    if ($provenance.support_sha256[$relative] -ne $hash) { throw "Support digest mismatch: $relative" }
}
$actualStates = @($oracle.state_cases | ForEach-Object id)
$actualTransitions = @($oracle.transition_cases | ForEach-Object id)
$actualAxes = @($oracle.axis_cases | ForEach-Object path)
if (($actualStates -join '|') -ne ($expectedStates -join '|')) { throw 'State section mismatch' }
if (($actualTransitions -join '|') -ne ($expectedTransitions -join '|')) { throw 'Transition section mismatch' }
if (($actualAxes -join '|') -ne ($expectedAxes -join '|')) { throw 'Axis section mismatch' }
if ((@($provenance.section_ids.state_cases) -join '|') -ne ($actualStates -join '|')) { throw 'Provenance state section mismatch' }
if ((@($provenance.section_ids.transition_cases) -join '|') -ne ($actualTransitions -join '|')) { throw 'Provenance transition section mismatch' }
if ((@($provenance.section_ids.axis_cases) -join '|') -ne ($actualAxes -join '|')) { throw 'Provenance axis section mismatch' }
if ($oracle.upstream_oracles.action_output_sha256 -ne $expectedAction -or
    $oracle.upstream_oracles.condition_output_sha256 -ne $expectedCondition) { throw 'Upstream oracle digest mismatch' }
$expectedUpstream = [ordered]@{
    action_output = @('tests/auto_fight_workflow/base_oracle/base-386f4379-action-oracle.json', $expectedAction)
    action_provenance = @('tests/auto_fight_workflow/base_oracle/base-386f4379-action-oracle.provenance.json', $expectedActionProvenance)
    condition_output = @('tests/auto_fight_workflow/condition_base_oracle/base-167c4e5-condition-oracle.json', $expectedCondition)
    condition_provenance = @('tests/auto_fight_workflow/condition_base_oracle/base-167c4e5-condition-oracle.provenance.json', $expectedConditionProvenance)
}
if ((@($provenance.upstream_oracles.Keys) -join '|') -ne (@($expectedUpstream.Keys) -join '|')) { throw 'Upstream source identity set mismatch' }
foreach ($name in $expectedUpstream.Keys) {
    $relative = $expectedUpstream[$name][0]
    $digest = $expectedUpstream[$name][1]
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $root $relative)).Hash.ToLowerInvariant()
    if ($actual -ne $digest -or $provenance.upstream_oracles[$name].path -ne $relative -or
        $provenance.upstream_oracles[$name].sha256 -ne $digest) { throw "Upstream source mismatch: $name" }
}
$actionOracle = Get-Content -Raw -LiteralPath (Join-Path $root $expectedUpstream.action_output[0]) | ConvertFrom-Json
$conditionOracle = Get-Content -Raw -LiteralPath (Join-Path $root $expectedUpstream.condition_output[0]) | ConvertFrom-Json
foreach ($axis in $expectedAxes) {
    if (@($actionOracle.axis_cases | Where-Object path -eq $axis).Count -ne 1) { throw "Action upstream axis mismatch: $axis" }
    if (@($conditionOracle.axis_cases | Where-Object path -eq $axis).Count -ne 1) { throw "Condition upstream axis mismatch: $axis" }
}
if ($provenance.resource_catalog.identity -ne 'base-bootstrap-catalog-v1' -or
    $provenance.resource_catalog.snapshot_sha256 -ne $expectedCatalog -or
    $provenance.resource_catalog.skill_template_sha256 -ne $expectedSkillTemplate) { throw 'Resource catalog identity mismatch' }
if ($HarnessExecutable) {
    $temporary = Join-Path ([IO.Path]::GetTempPath()) ("baas-workflow-oracle-" + [guid]::NewGuid() + '.json')
    try {
        $output = & $HarnessExecutable $root
        if ($LASTEXITCODE -ne 0) { throw "Workflow BASE harness failed: $LASTEXITCODE" }
        [IO.File]::WriteAllText($temporary, ($output -join "`n") + "`n", [Text.UTF8Encoding]::new($false))
        $rerun = (Get-FileHash -Algorithm SHA256 -LiteralPath $temporary).Hash.ToLowerInvariant()
        if ($rerun -ne $expectedOutput) { throw "Executable replay mismatch: $rerun" }
    } finally { if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary -Force } }
}
Write-Output "PASS base-14070d5-workflow-oracle $expectedOutput"
