# Requires PowerShell 7.3+ for $PSNativeCommandUseErrorActionPreference.
#requires -Version 7.3

$ErrorActionPreference = "Stop"
$PSNativeCommandUseErrorActionPreference = $true

$repoRoot = Resolve-Path -LiteralPath (Join-Path $PSScriptRoot "..")
$baselinePath = Join-Path $PSScriptRoot "core-benchmark-baseline.json"
$checkScript = Join-Path $PSScriptRoot "check-core-performance-regression.ps1"
$testDir = Join-Path $repoRoot "build\performance-regression-gate-test"

New-Item -ItemType Directory -Force -Path $testDir | Out-Null

function Assert-NativeExitCode {
  param(
    [string]$Step,
    [int]$Expected = 0
  )

  if ($LASTEXITCODE -ne $Expected) {
    Write-Host ""
    Write-Host "core_performance_regression_gate_test: FAIL ($Step exited with $LASTEXITCODE)"
    if ($null -eq $LASTEXITCODE) {
      exit 1
    }
    exit $LASTEXITCODE
  }
}

$baseline = Get-Content -Raw -LiteralPath $baselinePath | ConvertFrom-Json

function New-BenchmarkOutput {
  param(
    [string]$Path,
    [bool]$MakeSlow
  )

  $lines = @(
    "core_benchmark: synthetic_no_rom_no_bios",
    "benchmark,operations,elapsed_ms,ops_per_second,ns_per_operation,checksum"
  )

  $first = $true
  foreach ($row in $baseline.rows) {
    $ns = [double]$row.baseline_ns_per_operation
    if ($MakeSlow -and $first) {
      $ns = [double]$row.max_ns_per_operation * 1.5
      $first = $false
    }
    $operations = [UInt64]$row.expected_operations
    $elapsedMs = ($ns * [double]$operations) / 1000000.0
    $opsPerSecond = 1000000000.0 / $ns
    $lines += ("{0},{1},{2:F3},{3:F2},{4:F2},{5}" -f $row.benchmark,
      $operations, $elapsedMs, $opsPerSecond, $ns, $row.expected_checksum)
  }

  $lines += "core_benchmark: PASS"
  Set-Content -LiteralPath $Path -Value $lines
}

$goodOutput = Join-Path $testDir "good-benchmark-output.txt"
$badOutput = Join-Path $testDir "bad-benchmark-output.txt"
$goodReport = Join-Path $testDir "good-report.json"
$badReport = Join-Path $testDir "bad-report.json"

New-BenchmarkOutput -Path $goodOutput -MakeSlow $false
New-BenchmarkOutput -Path $badOutput -MakeSlow $true

& $checkScript -Runs 1 -BenchmarkOutputPath $goodOutput -ReportPath $goodReport | Out-Null
Assert-NativeExitCode -Step "check-core-performance-regression (good fixture)"

$badRejected = $false
try {
  & $checkScript -Runs 1 -BenchmarkOutputPath $badOutput -ReportPath $badReport | Out-Null
} catch {
  $badRejected = $true
}

if (!$badRejected) {
  throw "core_performance_regression_gate_test: bad benchmark fixture was accepted"
}

# Hosted runner speed varies. Only a valid slow sample is advisory.
& $checkScript -AdvisoryTiming -BenchmarkOutputPath $badOutput -ReportPath $badReport | Out-Null
Assert-NativeExitCode -Step "advisory slow fixture"
$lines = @(Get-Content -LiteralPath $badOutput)
foreach ($failure in @("checksum", "operations", "duplicate", "missing", "timing")) {
  $changed = @($lines)
  $fields = $lines[2].Split(',')
  switch ($failure) {
    "checksum"   { $fields[5] = "0" }
    "operations" { $fields[1] = "0" }
    "timing"     { $fields[4] = "NaN" }
    "duplicate"  { $changed = @($lines[2]) + $lines }
    "missing"    { $changed[2] = "absent" }
  }
  if ($failure -notin @("duplicate", "missing")) { $changed[2] = $fields -join "," }
  $fixture = Join-Path $testDir "$failure.txt"
  Set-Content -LiteralPath $fixture -Value $changed
  $rejected = $false
  try {
    & $checkScript -AdvisoryTiming -BenchmarkOutputPath $fixture -ReportPath $badReport | Out-Null
  } catch {
    if ($_.Exception.Message -ne "core_performance_regression: FAIL") { throw }
    $rejected = $true
  }
  if (!$rejected) { throw "advisory mode accepted $failure" }
}

"core_performance_regression_gate_test: PASS"
