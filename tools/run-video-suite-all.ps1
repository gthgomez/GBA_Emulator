param(
    [uint32]$MaxSteps = 20000000,
    [switch]$FailOnRed
)

# Requires PowerShell 7.3+ for $PSNativeCommandUseErrorActionPreference.
#requires -Version 7.3

$ErrorActionPreference = "Stop"
$PSNativeCommandUseErrorActionPreference = $true
. (Join-Path $PSScriptRoot "video-oracle-gate.ps1")

$repoRoot = Resolve-Path -LiteralPath (Join-Path $PSScriptRoot "..")
$resultsDir = Join-Path $repoRoot "build\test-results"
if ($MaxSteps -eq 0) { $MaxSteps = 20000000 }
$runDirectory = Join-Path $resultsDir "video-$([guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Path $runDirectory | Out-Null

$actualProbes = @(
    "basic-mode-3-actual"
    "basic-mode-4-actual"
    "degenerate-obj-actual"
    "layer-toggle-actual"
    "layer-toggle-2-actual"
    "oam-update-delay-actual"
    "window-offscreen-reset-actual"
)

$runScript = Join-Path $PSScriptRoot "run-mgba-suite.ps1"
$failures = @()
$passes = 0
$evidence = [ordered]@{}

foreach ($probe in $actualProbes) {
    Write-Output "run-video-suite-all: probe=$probe"
    $childOutput = @()
    $childError = $null
    try {
        $childOutput = @(& $runScript -Suite video -VideoProbe $probe -MaxSteps $MaxSteps -TraceSteps 0 -ResultsDirectory $runDirectory 2>&1)
    } catch {
        $childError = $_.Exception.Message
    }
    $jsonResultPath = Get-MgbaJsonResultPath -OutputLines $childOutput
    $evidence[$probe] = $jsonResultPath

    $probeFailures = @()
    if ($childError) {
        $probeFailures += "runner error: $childError"
    }
    if ($null -ne $LASTEXITCODE -and [int]$LASTEXITCODE -ne 0) {
        $probeFailures += "runner exit code: $LASTEXITCODE"
    }
    if ([string]::IsNullOrWhiteSpace($jsonResultPath)) {
        $probeFailures += "runner did not report a JSON result path"
    } elseif ([IO.Path]::GetDirectoryName($jsonResultPath) -ne $runDirectory) {
        $probeFailures += "runner reported evidence outside the current run"
    } elseif (-not (Test-Path -LiteralPath $jsonResultPath -PathType Leaf)) {
        $probeFailures += "JSON result file is missing: $jsonResultPath"
    } else {
        try {
            $childResult = Get-Content -Raw -LiteralPath $jsonResultPath | ConvertFrom-Json
            $oracleFailure = Get-VideoOracleRunFailure -SuiteResult $childResult -Probe $probe `
                -ResultPath $jsonResultPath -RunDirectory $runDirectory -MaxSteps $MaxSteps
            if ($oracleFailure) {
                $probeFailures += $oracleFailure
            }
        } catch {
            $probeFailures += "could not validate JSON result: $($_.Exception.Message)"
        }
    }

    if ($probeFailures.Count -gt 0) {
        $failures += $probe
        Write-Output "run-video-suite-all: $probe RED ($($probeFailures -join '; '))"
        continue
    }
    Write-Output "run-video-suite-all: $probe GREEN (paired frame oracle validated)"
    ++$passes
}

$summary = [PSCustomObject]@{
    generated_at = (Get-Date -Format o)
    pass = $passes
    total = $actualProbes.Count
    failures = $failures
    max_steps = $MaxSteps
    evidence = $evidence
    status = if ($failures.Count -eq 0) { "GREEN" } else { "RED" }
}
$summaryPath = Join-Path $runDirectory "summary.json"
$summary | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $summaryPath
Write-Output "run-video-suite-all: $($summary.status) ($passes/$($actualProbes.Count))"
Write-Output "artifact: $summaryPath"
Write-Output "suite_test: json_result_path=$summaryPath"

if ($FailOnRed -and $failures.Count -gt 0) {
    exit 1
}
if ($failures.Count -gt 0) {
    exit 1
}
exit 0
