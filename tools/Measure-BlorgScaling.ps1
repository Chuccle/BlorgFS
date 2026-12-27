<#
.SYNOPSIS
    Multi-stream scaling sweep against a mounted BlorgFS volume, from the host.

.DESCRIPTION
    Answers the question a single-stream number cannot: what happens to
    throughput, fairness and the latency tail as concurrent streams increase.
    That is the workload this driver exists for -- a video and its subtitle
    track, a game streaming assets while its own data file is open, a library
    browse overlapping playback.

    Runs PerfHarness's `streams` workload at each stream count in turn, each
    against a freshly rebooted guest so the Windows cache starts empty. That
    reboot is not hygiene, it is the measurement: a second run against the
    same files is served from RAM at thousands of MB/s with no paging reads at
    all, so a sweep without it measures the previous run's leftovers rather
    than the configuration under test.

    Emits one row per stream count and a scaling-efficiency column, plus
    the path-cache hit/miss counts so a throughput change can be attributed
    rather than guessed at.

.PARAMETER StreamCounts
    Concurrency levels to sweep. Default 1,2,4,8,12 -- spanning below, at, and
    above the default ring budget, which is where the interesting behaviour is.

.PARAMETER Seconds
    Duration of each run. Short runs are dominated by pipeline spin-up.

.PARAMETER MediaDirectory
    Directory on the volume to draw stream files from.

.PARAMETER OutputPath
    Where to write the results table for later comparison.

.EXAMPLE
    .\Measure-BlorgScaling.ps1 -OutputPath baseline.txt
    .\Measure-BlorgScaling.ps1 -OutputPath after.txt
    Compare-Object (Get-Content baseline.txt) (Get-Content after.txt)
#>
[CmdletBinding()]
param(
    [int[]]$StreamCounts = @(1, 2, 4, 8, 12),
    [int]$Seconds = 30,
    [string]$MediaDirectory = 'B:\',
    [string]$OutputPath,
    [string]$GuestDeployDir = 'C:\BlorgFS-Deploy'
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
$blorgEnv = & (Join-Path $repoRoot 'deploy\Get-BlorgEnv.ps1')

foreach ($required in 'VmxPath', 'GuestUser', 'GuestPassword') {
    if (-not $blorgEnv.ContainsKey($required)) {
        throw "$required missing from blorgfs.env -- see deploy\blorgfs.env.example."
    }
}

$vmrun = @(
    'C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe',
    'C:\Program Files\VMware\VMware Workstation\vmrun.exe'
) | Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $vmrun) { throw 'vmrun.exe not found.' }

$vmx = $blorgEnv['VmxPath']
$auth = @('-T', 'ws', '-gu', $blorgEnv['GuestUser'], '-gp', $blorgEnv['GuestPassword'])
if ($blorgEnv['VmPassword']) { $auth += @('-vp', $blorgEnv['VmPassword']) }

function Invoke-Guest([string[]]$CommandArgs) {
    & $vmrun @auth @CommandArgs 2>&1
}

function Invoke-GuestStrict([string[]]$CommandArgs) {
    $out = Invoke-Guest $CommandArgs

    if ($LASTEXITCODE -ne 0) {
        throw "vmrun $($CommandArgs[0]) failed (exit $LASTEXITCODE): $out"
    }

    return $out
}

function Invoke-GuestPowerShell([string]$Command) {
    Invoke-GuestStrict @('runProgramInGuest', $vmx, '-activeWindow',
        'C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe',
        '-NoProfile', '-Command', $Command) | Out-Null
}

function Reset-Driver {
    Invoke-GuestPowerShell 'shutdown /r /t 0'

    Start-Sleep -Seconds 20

    $ready = $false

    for ($i = 0; $i -lt 30; $i++) {
        Start-Sleep -Seconds 5
        $probe = Invoke-Guest @('directoryExistsInGuest', $vmx, $GuestDeployDir)
        if ($probe -match 'exists') { $ready = $true; break }
    }

    if (-not $ready) {
        throw "guest did not become reachable within the reboot window -- refusing to measure against a VM that may be down"
    }

    Invoke-GuestPowerShell 'sc.exe start BlorgFS *> $null; Start-Sleep -Seconds 4'
}

$rows = @()

foreach ($count in $StreamCounts) {
    Write-Host "==> $count stream(s), $Seconds s" -ForegroundColor Cyan

    Reset-Driver

    $guestOut = "$GuestDeployDir\scaling-$count.txt"
    $harness = "$GuestDeployDir\PerfHarness.exe"

    # A backslash before the closing quote would escape it.
    $mediaArg = $MediaDirectory.TrimEnd('\')
    if ($mediaArg -match '^[A-Za-z]:$') { $mediaArg = "$mediaArg\." }

    Invoke-GuestPowerShell "& '$harness' streams '$mediaArg' $count $Seconds *> '$guestOut'"

    $localOut = Join-Path $env:TEMP "blorg-scaling-$count.txt"
    Remove-Item $localOut -ErrorAction SilentlyContinue
    Invoke-GuestStrict @('copyFileFromGuestToHost', $vmx, $guestOut, $localOut) | Out-Null

    if (-not (Test-Path $localOut)) {
        throw "guest reported success but no result file arrived for $count stream(s)"
    }

    $text = Get-Content $localOut -Raw

    function Field([string]$pattern) {
        $m = [regex]::Match($text, $pattern)
        if ($m.Success) { return [double]$m.Groups[1].Value }
        return [double]::NaN
    }

    $row = [pscustomobject]@{
        Streams   = $count
        Aggregate = Field 'aggregate\s+([\d.]+) MB/s'
        Fairness  = Field 'fairness ([\d.]+)'
        P50ms     = Field 'latency p50\s+([\d.]+) ms'
        P95ms     = Field 'latency p95\s+([\d.]+) ms'
        P99ms     = Field 'latency p99\s+([\d.]+) ms'
        MaxMs     = Field 'latency max\s+([\d.]+) ms'
        Hits      = Field 'hit\s+(\d+)'
        Misses    = Field 'miss\s+(\d+)'
    }

    foreach ($field in 'Aggregate', 'Fairness', 'P50ms', 'P95ms', 'P99ms', 'MaxMs') {
        if ([double]::IsNaN($row.$field)) {
            throw "PerfHarness output for $count stream(s) is missing '$field' (saved at $localOut)"
        }
    }

    $rows += $row
}

if (-not $rows) { throw 'no runs produced results.' }

$singleRow = $rows | Where-Object { $_.Streams -eq 1 } | Select-Object -First 1

if (-not $singleRow) {
    throw 'no 1-stream row: scaling efficiency needs it as its anchor -- include 1 in -StreamCounts'
}

$table = $rows | ForEach-Object {
    $ideal = $singleRow.Aggregate * $_.Streams
    $_ | Add-Member -NotePropertyName Efficiency -NotePropertyValue ([math]::Round($_.Aggregate / $ideal, 3)) -PassThru
}

$rendered = $table | Format-Table Streams, Aggregate, Efficiency, Fairness, P50ms, P95ms, P99ms, MaxMs, Hits, Misses -AutoSize | Out-String

Write-Host $rendered

if ($OutputPath) {
    $rendered | Out-File -Encoding ascii $OutputPath
    Write-Host "written to $OutputPath"
}
