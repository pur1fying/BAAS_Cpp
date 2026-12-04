[CmdletBinding()]
param(
    [string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path,
    [string]$HarnessExecutable = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
$base = "386f4379dfd191c34b14af67c4c5e177dd7a96d2"
$oraclePath = Join-Path $PSScriptRoot "base-386f4379-action-oracle.json"
$provenancePath = Join-Path $PSScriptRoot "base-386f4379-action-oracle.provenance.json"
$oracle = Get-Content -Raw -LiteralPath $oraclePath | ConvertFrom-Json
$provenance = Get-Content -Raw -LiteralPath $provenancePath | ConvertFrom-Json
$expectedGates = @(
    "base_commit",
    "base_source_blobs",
    "generator_sources_sha256",
    "compiler_runtime_identity",
    "output_sha256"
)
if (($provenance.reproducible_gates -join "|") -ne ($expectedGates -join "|")) {
    throw "BASE provenance reproducible-gate policy drifted"
}
if ($provenance.psobject.Properties.Name -contains "executable_sha256") {
    throw "Non-reproducible executable digest must not be represented as a gate"
}
$executableInformation = $provenance.generation_time_executable_information
if ($executableInformation.policy -ne "informational_only_msvc_link_output_is_not_bit_reproducible" -or
    $executableInformation.sha256 -notmatch '^[0-9a-f]{64}$') {
    throw "Generation-time executable information policy drifted"
}
if ($oracle.base_commit -ne $base -or $provenance.base_commit -ne $base) { throw "BASE commit identity drifted" }
$outputHash = (Get-FileHash -LiteralPath $oraclePath -Algorithm SHA256).Hash.ToLowerInvariant()
if ($outputHash -ne $provenance.output_sha256) { throw "Frozen BASE output digest mismatch" }
if ($oracle.compiler -ne $provenance.compiler -or $oracle.platform -ne $provenance.platform -or
    $oracle.nlohmann.major -ne $provenance.nlohmann.major -or
    $oracle.nlohmann.minor -ne $provenance.nlohmann.minor -or
    $oracle.nlohmann.patch -ne $provenance.nlohmann.patch) {
    throw "Frozen BASE compiler/runtime identity mismatch"
}
foreach ($property in $provenance.base_source_blobs.psobject.Properties) {
    $actual = (& git -C $RepositoryRoot rev-parse "${base}:$($property.Name)").Trim()
    if ($LASTEXITCODE -ne 0 -or $actual -ne $property.Value) {
        throw "BASE source identity mismatch for $($property.Name): expected $($property.Value), got $actual"
    }
}
foreach ($property in $provenance.generator_sources_sha256.psobject.Properties) {
    $path = Join-Path $RepositoryRoot $property.Name
    $actual = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actual -ne $property.Value) { throw "BASE harness source digest mismatch for $($property.Name)" }
}
if ($HarnessExecutable) {
    $temporary = Join-Path ([System.IO.Path]::GetTempPath()) ("baas-base-oracle-" + [guid]::NewGuid().ToString("N") + ".json")
    try {
        $lines = & $HarnessExecutable $RepositoryRoot
        if ($LASTEXITCODE -ne 0) { throw "BASE harness verification run failed" }
        [System.IO.File]::WriteAllText($temporary, (($lines -join "`n") + "`n"), [System.Text.UTF8Encoding]::new($false))
        $actual = (Get-FileHash -LiteralPath $temporary -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actual -ne $provenance.output_sha256) { throw "Rebuilt BASE harness output does not match frozen output" }
    } finally {
        Remove-Item -LiteralPath $temporary -Force -ErrorAction SilentlyContinue
    }
}
Write-Host "PASS base_386f437_action_oracle_provenance $outputHash"
