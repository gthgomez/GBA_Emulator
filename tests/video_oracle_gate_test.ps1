#requires -Version 7.3

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "..\tools\video-oracle-gate.ps1")

# Exercise the actual entrypoints' source loading as well as the gate helper.
foreach ($name in @("run-mgba-suite.ps1", "run-video-suite-all.ps1", "run-credibility-matrix.ps1")) {
    $path = Join-Path $PSScriptRoot "../tools/$name"
    $source = [IO.File]::ReadAllText($path, [Text.UTF8Encoding]::new($false, $true))
    if ($source.Contains([char]0)) { throw "${name}: unexpected NUL in source" }
    $tokens = $null
    $errors = $null
    [void][System.Management.Automation.Language.Parser]::ParseInput(
        $source, $path, [ref]$tokens, [ref]$errors
    )
    if ($errors.Count -ne 0) { throw "${name}: $($errors -join ', ')" }
}

function Assert-GatePass {
    param([object]$Result, [string]$Probe, [string]$Name)
    $failure = Get-VideoOracleFailure -SuiteResult $Result -Probe $Probe
    if ($null -ne $failure) { throw "${Name}: expected pass, got $failure" }
}

function Assert-GateFails {
    param([object]$Result, [string]$Probe, [string]$Name)
    $failure = Get-VideoOracleFailure -SuiteResult $Result -Probe $Probe
    if ([string]::IsNullOrWhiteSpace($failure)) { throw "${Name}: expected a gate failure" }
}

function New-Snapshot {
    param([string]$Hash, [string]$Probe, [string]$TestName)
    return [pscustomobject]@{
        probe = $Probe
        test_name = $TestName
        view = if ($Probe.EndsWith("-actual")) { "actual" } else { "expected" }
        status = "probe_reached"
        runner_exit_code = 0
        runner_stop_reason = "video_probe"
        until_output_matched = "true"
        unsupported_steps = 0
        fetch_failures = 0
        frame_hash = $Hash
        entry_pc = if ($Probe.EndsWith("-actual")) { "0x800a624" } else { "0x800a594" }
        view_tile = if ($Probe.EndsWith("-actual")) { 0x220 } else { 0x200 }
        scanline_capture_active = "true"
        scanline_capture_complete = "true"
        scanline_frame_hash = $Hash
        scanline_captured_scanlines = 160
        scanline_supported_scanlines = 160
        scanline_unsupported_scanlines = 0
        scanline_forced_blank_scanlines = 0
        scanline_first_captured = 0
        scanline_last_captured = 159
        scanline_bg_pixels = 19200
        scanline_bitmap_pixels = 38400
        scanline_obj_pixels = 45
    }
}

function New-Result {
    param([string]$Probe = "basic-mode-3-actual")
    $probeBase = [regex]::Replace($Probe, '-(?:actual|expected)$', '')
    $testName = if ($probeBase -eq "layer-toggle") { "Layer toggle" } else { "Basic Mode 3" }
    $actual = New-Snapshot -Hash "1234" -Probe "$probeBase-actual" -TestName $testName
    $expected = New-Snapshot -Hash "1234" -Probe "$probeBase-expected" -TestName $testName
    $oracleField = if ($Probe.StartsWith("basic-mode-3")) { "basic_mode_3_oracle" } else { "layer_toggle_oracle" }
    $oracle = [pscustomobject]@{
        frame_hash_comparison = "match"
        scanline_frame_hash_comparison = "match"
        actual = $actual
        expected = $expected
    }
    $diagnostics = [pscustomobject]@{
        visual_interactive_evidence = [pscustomobject]@{
            reached = $true
            active_suite_name = "video"
            runner_stop_reason = "video_probe"
            frame_hash = "1234"
            view = if ($Probe.EndsWith("-actual")) { "actual" } else { "expected" }
            video_test = $testName
        }
    }
    $diagnostics | Add-Member -NotePropertyName $oracleField -NotePropertyValue $oracle
    return [pscustomobject]@{
        suite_request = "video"
        video_probe = $Probe
        parsed = [pscustomobject]@{ failure_count = 0 }
        runner = [pscustomobject]@{
            runner_exit_code = 0
            runner_stop_reason = "video_probe"
            unsupported_steps = 0
            fetch_failures = 0
        }
        diagnostics = $diagnostics
    }
}

$good = New-Result
Assert-GatePass $good "basic-mode-3-actual" "matching frame pair"
$runDirectory = Join-Path ([IO.Path]::GetTempPath()) "current-run"
$resultPath = Join-Path $runDirectory "probe.json"
$good | Add-Member -NotePropertyName json_result_path -NotePropertyValue $resultPath
$good | Add-Member -NotePropertyName max_steps -NotePropertyValue 100
if (Get-VideoOracleRunFailure $good "basic-mode-3-actual" $resultPath $runDirectory 100) {
    throw "current run's matching pair should pass"
}
$stalePath = Join-Path ([IO.Path]::GetTempPath()) "old-run/probe.json"
if (-not (Get-VideoOracleRunFailure $good "basic-mode-3-actual" $stalePath $runDirectory 100)) {
    throw "result path from an earlier directory should fail"
}
if (-not (Get-VideoOracleRunFailure $good "basic-mode-3-actual" $resultPath $runDirectory 1)) {
    throw "result with a different step budget should fail"
}
$expectedView = New-Result "basic-mode-3-expected"
Assert-GatePass $expectedView "basic-mode-3-expected" "matching expected view"

$mismatchedPair = New-Result
$mismatchedPair.diagnostics.basic_mode_3_oracle.frame_hash_comparison = "mismatch"
$mismatchedPair.diagnostics.basic_mode_3_oracle.expected.frame_hash = "5678"
Assert-GateFails $mismatchedPair "basic-mode-3-actual" "mismatched frame pair"

$DivergentHashes = New-Result
$DivergentHashes.diagnostics.basic_mode_3_oracle.expected.frame_hash = "5678"
Assert-GateFails $DivergentHashes "basic-mode-3-actual" "divergent hashes despite match label"

$missingFrame = New-Result
$missingFrame.diagnostics.basic_mode_3_oracle.expected.frame_hash = ""
Assert-GateFails $missingFrame "basic-mode-3-actual" "missing frame hash"

$notReached = New-Result
$notReached.runner.runner_stop_reason = "max_steps"
Assert-GateFails $notReached "basic-mode-3-actual" "probe not reached"

$notVisuallyReached = New-Result
$notVisuallyReached.diagnostics.visual_interactive_evidence.reached = $false
Assert-GateFails $notVisuallyReached "basic-mode-3-actual" "visual probe not reached"

$parsedFailure = New-Result
$parsedFailure.parsed.failure_count = 1
Assert-GateFails $parsedFailure "basic-mode-3-actual" "parsed runner failure"

$scanlineMismatch = New-Result "layer-toggle-actual"
$scanlineMismatch.diagnostics.layer_toggle_oracle.scanline_frame_hash_comparison = "mismatch"
Assert-GateFails $scanlineMismatch "layer-toggle-actual" "scanline hash mismatch"

$incompleteScanlines = New-Result "layer-toggle-actual"
$incompleteScanlines.diagnostics.layer_toggle_oracle.expected.scanline_capture_complete = "false"
Assert-GateFails $incompleteScanlines "layer-toggle-actual" "incomplete scanline capture"

$sameView = New-Result
$sameView.diagnostics.basic_mode_3_oracle.expected.view_tile = 0x220
Assert-GateFails $sameView "basic-mode-3-actual" "same guest view twice"
$sameRoutine = New-Result
$sameRoutine.diagnostics.basic_mode_3_oracle.expected.entry_pc = "0x800a624"
Assert-GateFails $sameRoutine "basic-mode-3-actual" "same guest routine twice"
$blank = New-Result
$blank.diagnostics.basic_mode_3_oracle.actual.scanline_bitmap_pixels = 0
$blank.diagnostics.basic_mode_3_oracle.expected.scanline_bg_pixels = 0
Assert-GateFails $blank "basic-mode-3-actual" "matching backdrop without test pixels"

try {
    & (Join-Path $PSScriptRoot "../tools/run-mgba-suite.ps1") -Suite video `
        -VideoProbe basic-mode-3-actual -UntilOutput VIDEO:BASIC_MODE3_EXPECTED -FailOnRed
    throw "opposing view override was accepted"
} catch {
    if ($_.Exception.Message -notlike "*requires the selected probe's canonical input and stop marker*") { throw }
}

Write-Output "video_oracle_gate_test: PASS (valid pairs accepted; stale, mismatched and incomplete evidence rejected)"
