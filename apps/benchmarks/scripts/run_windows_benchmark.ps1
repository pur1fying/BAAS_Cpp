[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Executable,

    [int]$Repetitions = 10,

    [double]$MinWarmupTime = 0.5,

    [double]$MinTime = 0.0,

    [switch]$DisableRandomInterleaving,

    [string]$Filter = "",

    [long]$CoreMask = 1,

    [int]$PinCore = 0,

    [string]$OutDir = "",

    [string[]]$ExtraArgs = @()
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$guidRegex = '([0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12})'
$highPerfGuid = "8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c"
$perfBoostGuid = "be337238-0d82-4146-a960-4f3749d470c7"

function Get-ActivePowerSchemeGuid {
    $line = (powercfg /getactivescheme) -join " "
    if ($line -match $guidRegex) {
        return $Matches[1]
    }
    throw "Failed to parse active power scheme GUID from: $line"
}

function Get-EffectiveClockPercent {
    try {
        $sample = Get-Counter "\Processor Information(_Total)\% Processor Performance" -ErrorAction Stop
        return [math]::Round($sample.CounterSamples[0].CookedValue, 2)
    } catch {
        return $null
    }
}

$resolvedExe = (Resolve-Path $Executable).Path
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path

if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $stamp = Get-Date -Format "yyyyMMdd-HHmmss"
    $OutDir = Join-Path $repoRoot "build\benchmark_results\$stamp"
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$benchJsonPath = Join-Path $OutDir "benchmark.json"
$metaJsonPath = Join-Path $OutDir "env_metadata.json"
$stdoutPath = Join-Path $OutDir "console.txt"

$cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
$memList = @(Get-CimInstance Win32_PhysicalMemory | Select-Object Capacity, Speed, ConfiguredClockSpeed, BankLabel)
$os = Get-CimInstance Win32_OperatingSystem
$gitSha = (& git -C $repoRoot rev-parse HEAD 2>$null)
$gitDirty = [bool](& git -C $repoRoot status --porcelain 2>$null)

$origScheme = Get-ActivePowerSchemeGuid
$tempScheme = $null
$perfPctBeforeLock = Get-EffectiveClockPercent
$perfPctLocked = $null
$perfPctAfterRun = $null
$exitCode = -1

try {
    $dupOut = (powercfg /duplicatescheme $highPerfGuid) -join " "
    if ($dupOut -notmatch $guidRegex) {
        throw "Failed to duplicate power scheme: $dupOut"
    }
    $tempScheme = $Matches[1]
    powercfg /changename $tempScheme "BAAS-Benchmark-FixedFreq" "Temporary locked-frequency benchmark profile" | Out-Null

    # Disable Turbo/Precision Boost (0 = Disabled) and lock min/max processor state to 100% nominal base clock
    powercfg /setacvalueindex $tempScheme SUB_PROCESSOR $perfBoostGuid 0 | Out-Null
    powercfg /setacvalueindex $tempScheme SUB_PROCESSOR PROCTHROTTLEMIN 100 | Out-Null
    powercfg /setacvalueindex $tempScheme SUB_PROCESSOR PROCTHROTTLEMAX 100 | Out-Null
    powercfg /setactive $tempScheme | Out-Null
    Start-Sleep -Seconds 1

    $perfPctLocked = Get-EffectiveClockPercent
    Write-Host "[Power] Original scheme: $origScheme"
    Write-Host "[Power] Locked scheme:   $tempScheme (Boost=0, Min/Max=100%, Base=$($cpu.MaxClockSpeed) MHz)"
    Write-Host "[Power] Perf % of base:  before=$perfPctBeforeLock% -> locked=$perfPctLocked%"

    $argList = New-Object System.Collections.Generic.List[string]
    if ($PinCore -ge 0) {
        $argList.Add("--pin_core=$PinCore")
    }
    foreach ($extra in $ExtraArgs) {
        if (-not [string]::IsNullOrWhiteSpace($extra)) {
            $argList.Add($extra)
        }
    }
    $argList.Add("--benchmark_repetitions=$Repetitions")
    $argList.Add("--benchmark_min_warmup_time=$MinWarmupTime")
    if ($MinTime -gt 0.0) {
        $argList.Add("--benchmark_min_time=${MinTime}s")
    }
    if (-not $DisableRandomInterleaving) {
        $argList.Add("--benchmark_enable_random_interleaving=true")
    }
    if (-not [string]::IsNullOrWhiteSpace($Filter)) {
        $argList.Add("--benchmark_filter=$Filter")
    }
    $argList.Add("--benchmark_format=console")
    $argList.Add("--benchmark_out_format=json")
    $argList.Add("--benchmark_out=$benchJsonPath")

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $resolvedExe
    $psi.WorkingDirectory = Split-Path -Parent $resolvedExe
    $psi.Arguments = ($argList | ForEach-Object {
        if ($_ -match '\s') { '"' + $_ + '"' } else { $_ }
    }) -join " "
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true

    $proc = New-Object System.Diagnostics.Process
    $proc.StartInfo = $psi

    Write-Host "[Run] $resolvedExe $($psi.Arguments)"
    Write-Host "[Run] Affinity mask=0x$($CoreMask.ToString('X')), Priority=High"

    $null = $proc.Start()
    try {
        $proc.PriorityClass = [System.Diagnostics.ProcessPriorityClass]::High
        if ($CoreMask -gt 0) {
            $proc.ProcessorAffinity = [IntPtr]$CoreMask
        }
    } catch {
        Write-Warning "Failed to apply priority/affinity: $_"
    }

    $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
    $stderrTask = $proc.StandardError.ReadToEndAsync()
    $proc.WaitForExit()
    $exitCode = $proc.ExitCode
    $perfPctAfterRun = Get-EffectiveClockPercent

    $stdoutText = $stdoutTask.Result
    $stderrText = $stderrTask.Result
    ($stdoutText + "`r`n" + $stderrText) | Set-Content -Path $stdoutPath -Encoding UTF8

    if (-not [string]::IsNullOrWhiteSpace($stderrText)) {
        Write-Host $stderrText
    }
    Write-Host $stdoutText
} finally {
    if ($null -ne $origScheme) {
        powercfg /setactive $origScheme | Out-Null
    }
    if ($null -ne $tempScheme) {
        powercfg /delete $tempScheme | Out-Null
    }
    $restoredScheme = Get-ActivePowerSchemeGuid
    Write-Host "[Power] Restored active scheme: $restoredScheme (temp deleted: $tempScheme)"

    $meta = [ordered]@{
        timestamp_utc           = (Get-Date).ToUniversalTime().ToString("o")
        executable              = $resolvedExe
        git_sha                 = $gitSha
        git_dirty               = $gitDirty
        os_caption              = $os.Caption
        os_build                = $os.BuildNumber
        cpu_name                = $cpu.Name.Trim()
        cpu_physical_cores      = $cpu.NumberOfCores
        cpu_logical_processors  = $cpu.NumberOfLogicalProcessors
        cpu_nominal_base_mhz    = $cpu.MaxClockSpeed
        memory_dimms            = $memList
        original_power_scheme   = $origScheme
        restored_power_scheme   = $restoredScheme
        boost_disabled          = $true
        perf_pct_before_lock    = $perfPctBeforeLock
        perf_pct_locked         = $perfPctLocked
        perf_pct_after_run      = $perfPctAfterRun
        core_mask_hex           = "0x" + $CoreMask.ToString("X")
        pin_core                = $PinCore
        repetitions             = $Repetitions
        min_warmup_time_s       = $MinWarmupTime
        random_interleaving     = (-not $DisableRandomInterleaving)
        exit_code               = $exitCode
        benchmark_json          = $benchJsonPath
        console_log             = $stdoutPath
    }
    $meta | ConvertTo-Json -Depth 5 | Set-Content -Path $metaJsonPath -Encoding UTF8
    Write-Host "[Out] Results written to: $OutDir"
}

exit $exitCode
