[CmdletBinding()]
param(
    [string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path,
    [string]$HarnessExecutable = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
$base = "167c4e59b21d65cd480fa205d4f9fd124ca8d36c"
$oraclePath = Join-Path $PSScriptRoot "base-167c4e5-condition-oracle.json"
$provenancePath = Join-Path $PSScriptRoot "base-167c4e5-condition-oracle.provenance.json"
$oracle = Get-Content -Raw -LiteralPath $oraclePath | ConvertFrom-Json
$provenance = Get-Content -Raw -LiteralPath $provenancePath | ConvertFrom-Json
$expectedOutputSha256 = "5dd842bbed22227b60f970c6503d1db51b5d60e332f86d1e4161dc79f7170dce"
$expectedOracleProperties = @(
    "base_commit", "platform", "compiler", "nlohmann", "parse_cases",
    "precheck_cases", "runtime_cases", "axis_cases", "unsupported_registry_names"
)
$expectedParseIds = @(
    "and_snapshot", "or_snapshot",
    "cost_over", "cost_below", "cost_in_range", "cost_increase", "cost_decrease",
    "skill_appear", "skill_at", "skill_appear_ready", "skill_at_ready",
    "boss_C_over", "boss_C_below", "boss_C_in_range", "boss_C_increase", "boss_C_decrease", "boss_M_equal",
    "battle_over", "battle_below", "battle_in_range", "battle_increase", "battle_decrease",
    "common_wrong_kind_fallback", "missing_op", "wrong_op_kind", "unknown_op", "missing_value",
    "wrong_value_kind", "bad_range_size", "bad_range_element", "skill_p_first_failure", "skill_p_range",
    "skill_missing_resource", "skill_zero_slots_unsigned_underflow", "skill_zero_slots_resource_first_failure",
    "battle_uint64_narrow", "timeout_uint64_narrow",
    "battle_float_int32_max", "battle_float_int32_min", "battle_float_int32_positive_oob",
    "battle_float_int32_negative_oob", "battle_float_int32_large_oob",
    "timeout_float_int64_inside", "timeout_float_int64_min", "timeout_float_int64_positive_oob",
    "timeout_float_int64_negative_oob", "timeout_float_int64_large_oob"
)
$expectedBaseFiles = @(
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
$expectedGeneratorFiles = @(
    "cmake/AutoFightWorkflow.cmake",
    "tests/auto_fight_workflow/condition_base_oracle/extract_condition_oracle_sources.cmake",
    "tests/auto_fight_workflow/condition_base_oracle/harness/condition_dispatch_shim.h",
    "tests/auto_fight_workflow/condition_base_oracle/harness/condition_harness_main.cpp",
    "tests/auto_fight_workflow/condition_base_oracle/harness/condition_harness_prelude.h",
    "tests/auto_fight_workflow/condition_base_oracle/harness/include/BAAS.h",
    "tests/auto_fight_workflow/condition_base_oracle/harness/include/BAASLogger.h",
    "tests/auto_fight_workflow/condition_base_oracle/harness/include/config/BAASConfig.h",
    "tests/auto_fight_workflow/condition_base_oracle/harness/include/core_defines.h",
    "tests/auto_fight_workflow/condition_base_oracle/harness/include/module/auto_fight/auto_fight_d.h",
    "tests/auto_fight_workflow/condition_base_oracle/harness/include/module/auto_fight/screenshot_data/BattleTimeUpdater.h",
    "tests/auto_fight_workflow/condition_base_oracle/regenerate_condition_oracle.ps1",
    "tests/auto_fight_workflow/condition_base_oracle/verify_condition_oracle.ps1"
)

function Assert-ExactSet([object[]]$Actual, [object[]]$Expected, [string]$Label) {
    $actualSorted = @($Actual | ForEach-Object { [string]$_ } | Sort-Object)
    $expectedSorted = @($Expected | ForEach-Object { [string]$_ } | Sort-Object)
    if (($actualSorted -join "|") -ne ($expectedSorted -join "|")) {
        throw "$Label set drifted: expected $($expectedSorted.Count), actual $($actualSorted.Count)"
    }
}

Assert-ExactSet $oracle.psobject.Properties.Name $expectedOracleProperties "Condition oracle property"
Assert-ExactSet @($oracle.parse_cases | ForEach-Object { $_.id }) $expectedParseIds "Condition parse case"
Assert-ExactSet $provenance.base_source_blobs.psobject.Properties.Name $expectedBaseFiles "Condition BASE blob"
Assert-ExactSet $provenance.generator_sources_sha256.psobject.Properties.Name $expectedGeneratorFiles "Condition generator source"
Assert-ExactSet $provenance.psobject.Properties.Name @(
    "base_commit", "base_source_blobs", "generator_sources_sha256", "output_sha256", "reproducible_gates",
    "generation_time_executable_information", "compiler", "nlohmann", "platform", "generation_command"
) "Condition provenance property"
if ($oracle.precheck_cases.Count -ne 2 -or $oracle.runtime_cases.Count -ne 4 -or
    $oracle.axis_cases.Count -ne 3 -or $oracle.unsupported_registry_names.Count -ne 3) {
    throw "Condition oracle section cardinality drifted"
}
foreach ($case in $oracle.parse_cases) {
    $caseProperties = @("id", "input", "accepted")
    if ($case.accepted) { $caseProperties += "snapshot" } else { $caseProperties += "first_failure" }
    if ($case.psobject.Properties.Name -contains "skills") { $caseProperties += "skills" }
    if ($case.psobject.Properties.Name -contains "slot_count") { $caseProperties += "slot_count" }
    if ($case.psobject.Properties.Name -contains "siblings") { $caseProperties += "siblings" }
    Assert-ExactSet $case.psobject.Properties.Name $caseProperties "Condition parse case $($case.id) property"
    if (($case.id -eq "or_snapshot") -ne ($case.psobject.Properties.Name -contains "siblings")) {
        throw "Condition parse sibling fixture drifted: $($case.id)"
    }
    if (-not $case.accepted) {
        Assert-ExactSet $case.first_failure.psobject.Properties.Name @(
            "code", "field", "legacy_exception", "legacy_logs"
        ) "Condition parse failure $($case.id) property"
        continue
    }
    $common = @("type", "timeout", "and_indices", "or_indices", "desc")
    $specific = switch ($case.snapshot.type) {
        "cost" { if ($case.snapshot.op -eq "in_range") { @("op", "range") } else { @("op", "value") } }
        "battle_time" { if ($case.snapshot.op -eq "in_range") { @("op", "range") } else { @("op", "value") } }
        "boss_health" { if ($case.snapshot.op -eq "C_in_range") { @("op", "range") } else { @("op", "value") } }
        "skill_name" {
            if ($case.snapshot.op -eq "at" -or $case.snapshot.op -eq "at_ready") {
                @("op", "name", "skill_index", "p")
            } else {
                @("op", "name", "skill_index")
            }
        }
        default { @() }
    }
    Assert-ExactSet $case.snapshot.psobject.Properties.Name ($common + $specific) "Condition snapshot $($case.id) property"
}
Assert-ExactSet @($oracle.precheck_cases | ForEach-Object { $_.id }) @(
    "all_object_shape_before_definition", "named_order"
) "Condition precheck case"
Assert-ExactSet $oracle.precheck_cases[0].psobject.Properties.Name @(
    "id", "input", "accepted", "first_failure"
) "Condition precheck failure property"
Assert-ExactSet $oracle.precheck_cases[1].psobject.Properties.Name @(
    "id", "input", "members", "accepted", "named_order"
) "Condition precheck success property"
if (($oracle.precheck_cases[1].members | ForEach-Object { $_.name }) -join "|" -ne "z|a") {
    throw "Condition precheck insertion sequence drifted"
}
foreach ($member in $oracle.precheck_cases[1].members) {
    Assert-ExactSet $member.psobject.Properties.Name @("name", "value") "Condition precheck member property"
}
if (($oracle.precheck_cases[1].named_order | ForEach-Object { $_[0] }) -join "|" -ne "a|z") {
    throw "Condition BASE named order drifted"
}

$runtimeProperties = @{
    recursive_and_short_circuit = @("id", "first", "second", "checked")
    skill_try_match_and_update = @("id", "inactive", "active", "mask", "stop", "templates")
    boss_try_match_reset_update = @("id", "match", "mask", "health_flag")
    battle_time_first_frame_and_update = @("id", "first", "second", "mask")
}
Assert-ExactSet @($oracle.runtime_cases | ForEach-Object { $_.id }) @($runtimeProperties.Keys | ForEach-Object { $_ }) "Condition runtime case"
foreach ($case in $oracle.runtime_cases) {
    Assert-ExactSet $case.psobject.Properties.Name $runtimeProperties[$case.id] "Condition runtime case $($case.id) property"
}

$expectedAxisPaths = @(
    "apps/BAAS/resource/auto_fight_workflow/2025_5_15_ins_k_k_m_e_h_f_p1.json",
    "apps/BAAS/resource/auto_fight_workflow/Special-Task-L_Aris_Maid.json",
    "apps/BAAS/resource/auto_fight_workflow/test.json"
)
Assert-ExactSet @($oracle.axis_cases | ForEach-Object { $_.path }) $expectedAxisPaths "Condition axis case"
foreach ($case in $oracle.axis_cases) {
    Assert-ExactSet $case.psobject.Properties.Name @(
        "path", "accepted", "conditions", "named_order", "snapshots"
    ) "Condition axis case $($case.path) property"
    if ($case.conditions -ne $case.named_order.Count -or $case.conditions -ne $case.snapshots.Count) {
        throw "Condition axis case $($case.path) snapshot cardinality drifted"
    }
}
Assert-ExactSet $oracle.unsupported_registry_names @("skill_cost", "acc_phase", "auto_state") "Unsupported condition registry name"
$expectedGates = @("base_commit", "base_source_blobs", "generator_sources_sha256", "compiler_runtime_identity", "output_sha256")
if (($provenance.reproducible_gates -join "|") -ne ($expectedGates -join "|")) { throw "Condition BASE provenance gate policy drifted" }
if ($provenance.psobject.Properties.Name -contains "executable_sha256") { throw "Executable digest must remain informational" }
$executableInformation = $provenance.generation_time_executable_information
if ($executableInformation.policy -ne "informational_only_msvc_link_output_is_not_bit_reproducible" -or
    $executableInformation.sha256 -notmatch '^[0-9a-f]{64}$') { throw "Condition executable information policy drifted" }
if ($oracle.base_commit -ne $base -or $provenance.base_commit -ne $base) { throw "Condition BASE identity drifted" }
$outputHash = (Get-FileHash -LiteralPath $oraclePath -Algorithm SHA256).Hash.ToLowerInvariant()
if ($outputHash -ne $provenance.output_sha256) { throw "Frozen condition BASE output digest mismatch" }
if ($outputHash -ne $expectedOutputSha256) { throw "Condition BASE output is not the independently pinned digest" }
if ($oracle.compiler -ne $provenance.compiler -or $oracle.platform -ne $provenance.platform -or
    $oracle.nlohmann.major -ne $provenance.nlohmann.major -or $oracle.nlohmann.minor -ne $provenance.nlohmann.minor -or
    $oracle.nlohmann.patch -ne $provenance.nlohmann.patch) { throw "Condition compiler/runtime identity mismatch" }
foreach ($property in $provenance.base_source_blobs.psobject.Properties) {
    $actual = (& git -C $RepositoryRoot rev-parse "${base}:$($property.Name)").Trim()
    if ($LASTEXITCODE -ne 0 -or $actual -ne $property.Value) { throw "Condition BASE blob mismatch: $($property.Name)" }
}
foreach ($property in $provenance.generator_sources_sha256.psobject.Properties) {
    $path = Join-Path $RepositoryRoot $property.Name
    $actual = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actual -ne $property.Value) { throw "Condition harness source digest mismatch: $($property.Name)" }
}
if ($HarnessExecutable) {
    $temporary = Join-Path ([System.IO.Path]::GetTempPath()) ("baas-condition-oracle-" + [guid]::NewGuid().ToString("N") + ".json")
    try {
        $lines = & $HarnessExecutable $RepositoryRoot
        if ($LASTEXITCODE -ne 0) { throw "Condition BASE harness verification run failed" }
        [System.IO.File]::WriteAllText($temporary, (($lines -join "`n") + "`n"), [System.Text.UTF8Encoding]::new($false))
        $actual = (Get-FileHash -LiteralPath $temporary -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actual -ne $provenance.output_sha256) { throw "Rebuilt condition BASE output does not match frozen output" }
    } finally {
        Remove-Item -LiteralPath $temporary -Force -ErrorAction SilentlyContinue
    }
}
Write-Host "PASS base_167c4e5_condition_oracle_provenance $outputHash"
