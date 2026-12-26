param(
  [int]$Runs = 3,
  [string]$BaselinePath = "",
  [string]$BenchmarkOutputPath = "",
  [string]$ReportPath = "",
  [switch]$AdvisoryTiming
)

# Single-writer assumption: the default report path (build\core_benchmark_regression_latest.json)
# is a shared "latest" artifact. Concurrent runs of this script overwrite each
# other's report; serialize runs or pass a distinct -ReportPath per process.
# Requires PowerShell 7.3+ for $PSNativeCommandUseErrorActionPreference.
#requires -Version 7.3

$ErrorActionPreference = "Stop"
$PSNativeCommandUseErrorActionPreference = $true

$repoRoot = Resolve-Path -LiteralPath (Join-Path $PSScriptRoot "..")
if ([string]::IsNullOrWhiteSpace($BaselinePath)) {
  $BaselinePath = Join-Path $PSScriptRoot "core-benchmark-baseline.json"
}
if ([string]::IsNullOrWhiteSpace($ReportPath)) {
  $ReportPath = Join-Path $repoRoot "build\core_benchmark_regression_latest.json"
}

function Assert-NativeExitCode {
  param(
    [string]$Step,
    [int]$Expected = 0
  )

  if ($LASTEXITCODE -ne $Expected) {
    Write-Host ""
    Write-Host "core_performance_regression: FAIL ($Step exited with $LASTEXITCODE)"
    if ($null -eq $LASTEXITCODE) {
      exit 1
    }
    exit $LASTEXITCODE
  }
}

function Read-BenchmarkRows {
  param([string[]]$Lines)

  if ($Lines.Count -eq 0) {
    throw "core_performance_regression: benchmark output is empty"
  }
  if ($Lines[-1] -ne "core_benchmark: PASS") {
    throw "core_performance_regression: benchmark output did not end with PASS"
  }

  $csvLines = $Lines | Where-Object { $_ -match '^[a-zA-Z0-9_]+,[0-9]+,' }
  if ($csvLines.Count -eq 0) {
    throw "core_performance_regression: no benchmark CSV rows found"
  }

  return $csvLines | ConvertFrom-Csv -Header benchmark,operations,elapsed_ms,ops_per_second,ns_per_operation,checksum
}

function Median {
  param([double[]]$Values)

  if ($Values.Count -eq 0) {
    throw "core_performance_regression: cannot calculate median of empty set"
  }

  $sorted = @($Values | Sort-Object)
  $middle = [int][Math]::Floor($sorted.Count / 2)
  if (($sorted.Count % 2) -eq 1) {
    return [double]$sorted[$middle]
  }

  return ([double]$sorted[$middle - 1] + [double]$sorted[$middle]) / 2.0
}

if ($Runs -lt 1) {
  throw "core_performance_regression: Runs must be at least 1"
}

$baseline = Get-Content -Raw -LiteralPath $BaselinePath | ConvertFrom-Json
if ($baseline.schema_version -ne 1) {
  throw "core_performance_regression: unsupported baseline schema_version '$($baseline.schema_version)'"
}

$allRuns = @()
if (![string]::IsNullOrWhiteSpace($BenchmarkOutputPath)) {
  $allRuns += ,(Read-BenchmarkRows -Lines @(Get-Content -LiteralPath $BenchmarkOutputPath))
} else {
  $benchmarkScript = Join-Path $repoRoot "tools\run-core-benchmarks.ps1"
  for ($run = 1; $run -le $Runs; ++$run) {
    "core_performance_regression: run $run/$Runs"
    $output = & $benchmarkScript
    Assert-NativeExitCode -Step "run-core-benchmarks.ps1 (run $run/$Runs)"
    $output | ForEach-Object { $_ }
    $allRuns += ,(Read-BenchmarkRows -Lines @($output))
  }
}

$summary = @()
$failures = @()
foreach ($expected in $baseline.rows) {
  $samples = @()
  $checksumSamples = @()
  $operationSamples = @()

  foreach ($runRows in $allRuns) {
    $entries = @($runRows | Where-Object { $_.benchmark -ceq $expected.benchmark })
    if ($entries.Count -ne 1) {
      $failures += "expected one benchmark row '$($expected.benchmark)', found $($entries.Count)"
      continue
    }

    $row = $entries[0]
    $ns = [double]$row.ns_per_operation
    if (![double]::IsFinite($ns) -or $ns -le 0) {
      $failures += "invalid timing sample for '$($expected.benchmark)'"
    }
    $samples += $ns
    $checksumSamples += [string]$row.checksum
    $operationSamples += [UInt64]$row.operations
  }

  if ($samples.Count -eq 0) {
    continue
  }

  $medianNs = Median -Values $samples
  $bestNs = [double](@($samples | Sort-Object)[0])
  $worstNs = [double](@($samples | Sort-Object -Descending)[0])
  $maxNs = [double]$expected.max_ns_per_operation
  $status = "PASS"

  if (@($operationSamples | Where-Object { $_ -ne [UInt64]$expected.expected_operations }).Count -gt 0) {
    $status = "FAIL"
    $failures += "row '$($expected.benchmark)' operations changed; expected $($expected.expected_operations)"
  }
  if (@($checksumSamples | Where-Object { $_ -cne [string]$expected.expected_checksum }).Count -gt 0) {
    $status = "FAIL"
    $failures += "row '$($expected.benchmark)' checksum changed; expected $($expected.expected_checksum)"
  }
  if ($medianNs -gt $maxNs) {
    $message = "row '$($expected.benchmark)' median ns/op $medianNs exceeds threshold $maxNs"
    if ($AdvisoryTiming) {
      if ($status -eq "PASS") { $status = "SLOW" }
      Write-Warning $message
    } else {
      $status = "FAIL"
      $failures += $message
    }
  }

  $summary += [PSCustomObject]@{
    benchmark = [string]$expected.benchmark
    runs = $samples.Count
    baseline_ns_per_operation = [double]$expected.baseline_ns_per_operation
    median_ns_per_operation = [Math]::Round($medianNs, 3)
    best_ns_per_operation = [Math]::Round($bestNs, 3)
    worst_ns_per_operation = [Math]::Round($worstNs, 3)
    max_ns_per_operation = $maxNs
    checksum = [string]$checksumSamples[0]
    status = $status
  }
}

$report = [PSCustomObject]@{
  generated_at = (Get-Date -Format o)
  scope = [string]$baseline.scope
  metric = [string]$baseline.metric
  requested_runs = $Runs
  actual_runs = $allRuns.Count
  baseline_path = (Resolve-Path -LiteralPath $BaselinePath).Path
  summary = $summary
  failures = $failures
}

New-Item -ItemType Directory -Force -Path (Split-Path -Parent $ReportPath) | Out-Null
$report | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $ReportPath

$summary | ConvertTo-Csv -NoTypeInformation | ForEach-Object { $_ }
if ($failures.Count -gt 0) {
  $failures | ForEach-Object { "core_performance_regression: FAIL: $_" }
  throw "core_performance_regression: FAIL"
}

"core_performance_regression: PASS"
# Explicit terminal exit code so orchestrators can assert on $LASTEXITCODE
# even when this fixture mode never invokes a native command.
exit 0
