<#
.SYNOPSIS
    One command that answers "did I break anything?" for BlorgFS.

.DESCRIPTION
    The regression gate for an iterative (agentic or human) edit loop.
    Everything is tiered by what it costs and what it needs, because a
    check that is too slow or needs a mounted volume will not get run
    after every edit, and a check that does not get run is not a gate.

      Build  Compile and link everything, PREfast on. Catches compile
             breaks, PREfast findings, and the CHECK_PADDING static
             asserts. Cheap enough to run unattended after every batch of
             edits, which is what the Stop hook in .claude\settings.json
             does.

      Proof  Build, plus what Fast leaves out: the exhaustive interleaving
             explorations and the full fuzz corpus. Runs the kernel-behaviour
             suite again too, built to check every access the driver makes.
             Run before landing lifetime, dispatch or parser changes.

      Fast   Build, plus every usermode test: the crypto vector suite,
             the TLS fuzz corpus, the HTTP client logic sandbox (scenarios
             and fuzzer), and the kernel-behaviour suite -- the real
             Socket.c run against a rule-enforcing IRQL/lock/DPC/timer
             model, covering watchdog timeouts, the DPC/completion race,
             reentrancy, and quiescence. No driver load, no volume, no
             backend. The gate to run by hand before considering a change
             done.

      Perf   PerfHarness workloads against a mounted BlorgFS volume,
             compared to a stored baseline by Compare-BlorgMetrics.ps1.
             Builds nothing. Needs PerfHarness built, the driver loaded and a
             backend reachable -- so it runs where the driver runs, which
             in this project usually means inside the VM (deploy it with
             deploy\Deploy-ToVM.ps1 first).

      All    Every tier, in that order.

    Exit code is 0 only if every check in the selected tier passed, so it
    can gate a hook, a CI step, or an agent's next action without parsing
    output.

.PARAMETER Tier
    Build, Fast (default), Proof, Perf, or All.

.PARAMETER SkipBuild
    Run the tier's tests against the binaries already built. For CI, whose
    solution build has just produced them.

.PARAMETER Backtrack
    Search the interleaving proofs with PLAIT_BACKTRACK=1 instead, then
    check that the search kept the rules Plait's own proofs assume of it.
    Leaves out the fuzz corpus. Requires -Tier Proof, and Rust.

.PARAMETER CoverageOnly
    Run the Fast test set under OpenCppCoverage against the Debug x64
    binaries already built, together with the socket and dispatch
    scheduling tests and 2,000 client-fuzz iterations. Does not build.
    Requires -Tier Fast, -Configuration Debug and an empty
    CoverageDirectory.

.PARAMETER CoverageDirectory
    Where each suite's coverage, the merged Cobertura and HTML reports and
    a manifest naming the head, the pins and the test profile are written.

.PARAMETER Configuration
    Debug (default) or Release.

.PARAMETER PerfDrive
    Drive letter of the mounted BlorgFS volume for the Perf tier.

.PARAMETER PerfFile
    A file on that volume large enough for a sequential read to be
    meaningful -- comfortably larger than Cc's read-ahead window so the
    read reaches steady state rather than measuring only its spin-up.

.PARAMETER BaselineDirectory
    Where accepted baselines live. Defaults to tools\baselines.

.PARAMETER UpdateBaseline
    Write this run's metrics as the new baseline instead of comparing.
    Use after an intentional change, once the numbers have been eyeballed.

.EXAMPLE
    .\Invoke-BlorgChecks.ps1
    Fast tier. What to run after editing driver source.

.EXAMPLE
    .\Invoke-BlorgChecks.ps1 -Tier Perf -PerfFile B:\media\big.mkv
    Measures against the stored baseline and fails on regression.

.EXAMPLE
    .\Invoke-BlorgChecks.ps1 -Tier Perf -PerfFile B:\media\big.mkv -UpdateBaseline
    Accepts the current numbers as the new baseline.
#>
[CmdletBinding()]
param(
    [ValidateSet('Build', 'Fast', 'Proof', 'Perf', 'All')][string]$Tier = 'Fast',
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Debug',
    [string]$PerfDrive = 'B',
    [string]$PerfFile,
    [string]$BaselineDirectory,
    [switch]$UpdateBaseline,
    [switch]$SkipBuild,
    [switch]$Backtrack,
    [switch]$CoverageOnly,
    [string]$CoverageDirectory
)

$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
if (-not $BaselineDirectory) { $BaselineDirectory = Join-Path $PSScriptRoot 'baselines' }

if ($Backtrack -and $Tier -ne 'Proof') {
    throw '-Backtrack requires -Tier Proof'
}

if ($CoverageOnly) {
    if ($Tier -ne 'Fast' -or $Configuration -ne 'Debug' -or -not $CoverageDirectory) {
        throw '-CoverageOnly requires -Tier Fast -Configuration Debug -CoverageDirectory <empty directory>'
    }
    $coverageTool = (Get-Command OpenCppCoverage.exe -ErrorAction Stop).Source
    $CoverageDirectory = [IO.Path]::GetFullPath($CoverageDirectory)
    if ((Test-Path $CoverageDirectory) -and (Get-ChildItem $CoverageDirectory -Force)) {
        throw 'CoverageDirectory must be empty; never merge coverage from an earlier head'
    }
    New-Item -ItemType Directory -Force $CoverageDirectory | Out-Null
}

$results = New-Object System.Collections.Generic.List[object]

function Add-Result {
    param([string]$Name, [string]$Status, [string]$Detail = '')
    $results.Add([pscustomobject]@{ Name = $Name; Status = $Status; Detail = $Detail })
}

$msbuild = & (Join-Path $PSScriptRoot "Get-BlorgMSBuild.ps1")

function Invoke-Build {
    param([string]$Project, [string]$Label, [string[]]$Properties = @())

    $path = Join-Path $repoRoot $Project
    $output = & $msbuild $path "/p:Configuration=$Configuration" '/p:Platform=x64' $Properties '/v:minimal' '/nologo' 2>&1
    $exit = $LASTEXITCODE

    $errors = $output | Select-String -Pattern ': error' | ForEach-Object { $_.Line.Trim() }
    $warnings = $output | Select-String -Pattern ': warning' | ForEach-Object { $_.Line.Trim() }

    # stampinf dates by local time and inf2cat checks against UTC, so this
    # fails for a while after local midnight.
    $postdated = $output | Select-String -Pattern 'postdated DriverVer'

    if ($postdated) {
        $realErrors = $errors | Where-Object { $_ -notmatch 'inf2cat' }

        if (-not $realErrors) {
            Add-Result $Label 'CLOCK' 'compiled and linked; catalog step blocked by stampinf/inf2cat UTC date skew'
            return $true
        }
    }

    if ($exit -ne 0 -or $errors) {
        $detail = if ($errors) { ($errors | Select-Object -First 3) -join '; ' } else { "exit $exit" }
        Add-Result $Label 'FAIL' $detail
        $script:FailedBuilds[$Label] = $true
        return $false
    }

    if ($warnings) {
        Add-Result $Label 'WARN' (($warnings | Select-Object -First 3) -join '; ')
        return $true
    }

    Add-Result $Label 'PASS'
    return $true
}

$script:FailedBuilds = @{}

function Invoke-TestExe {
    param([string]$Pattern, [string]$Label, [int]$TimeoutSeconds = 300, [string]$Arguments = '', [string]$RequiresBuild = '')

    if ($RequiresBuild -and $script:FailedBuilds.ContainsKey($RequiresBuild)) {
        Add-Result $Label 'SKIP' "$RequiresBuild failed to build; not running a stale binary"
        return $true
    }

    # The newest of both: a solution build and a project build write to
    # different roots.
    $exe = Get-ChildItem $repoRoot -Filter $Pattern -Recurse -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match [regex]::Escape("x64\$Configuration") } |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1

    if (-not $exe) {
        Add-Result $Label 'FAIL' "$Pattern not found under any x64\$Configuration root despite a successful build"
        return $false
    }

    # Not Start-Process: its ExitCode stays empty.
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $exe.FullName
    if ($Arguments) { $psi.Arguments = $Arguments }
    if ($CoverageOnly) {
        $coveragePath = Join-Path $CoverageDirectory "$($Label -replace ':', '-').cov"
        Write-Host "==> $Label ($Pattern $Arguments)"
        $psi.FileName = $coverageTool
        $psi.Arguments = "--quiet --sources `"$repoRoot\src`" --export_type=binary:`"$coveragePath`" -- `"$($exe.FullName)`" $Arguments"
    }
    $psi.WorkingDirectory = Split-Path -Parent $exe.FullName
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true

    $proc = [System.Diagnostics.Process]::Start($psi)

    $stdout = $proc.StandardOutput.ReadToEndAsync()
    $stderr = $proc.StandardError.ReadToEndAsync()

    if (-not $proc.WaitForExit($TimeoutSeconds * 1000)) {
        try { $proc.Kill() } catch {}
        Add-Result $Label 'FAIL' "timed out after ${TimeoutSeconds}s"
        return $false
    }

    $output = $stdout.Result
    $errorOutput = $stderr.Result

    Set-Content -Encoding utf8 -Path (Join-Path $env:TEMP "$($Label -replace ':', '-').out") -Value $output
    if ($CoverageOnly) {
        Set-Content -Encoding utf8 -Path (Join-Path $CoverageDirectory "$($Label -replace ':', '-').out") -Value $output
        Set-Content -Encoding utf8 -Path (Join-Path $CoverageDirectory "$($Label -replace ':', '-').err") -Value $errorOutput
    }

    if ($proc.ExitCode -ne 0) {
        $tail = ($output -split "`n" | Where-Object { $_.Trim() } | Select-Object -Last 3) -join ' | '
        Write-Host "--- $Label failed; its output:`n$output`n$errorOutput"
        $errorTail = ($errorOutput -split "`n" | Where-Object { $_.Trim() } | Select-Object -Last 3) -join ' | '
        if ($errorTail) { $tail = "$tail | $errorTail" }
        Add-Result $Label 'FAIL' "exit $($proc.ExitCode): $tail"
        return $false
    }

    # gtest passes a filter that matches nothing.
    if ($Arguments -match '--gtest_filter' -and $output -notmatch '(?m)^\[       OK \]') {
        Add-Result $Label 'FAIL' "no test matched $Arguments"
        return $false
    }

    Add-Result $Label 'PASS'
    return $true
}

$ok = $true

$runsBuild = -not $CoverageOnly -and $Tier -in @('Build', 'Fast', 'Proof', 'All')
$runsTests = -not $CoverageOnly -and $Tier -in @('Fast', 'All')

$runsProofs = -not $CoverageOnly -and $Tier -in @('Proof', 'All')

$FastFilter = '--gtest_filter=-*SchedTest.*'

if ($runsBuild -and -not $SkipBuild) {
    Write-Host "==> Build tier ($Configuration)" -ForegroundColor Cyan

    $ok = (Invoke-Build 'src\BlorgFS.vcxproj' 'build:driver') -and $ok

    foreach ($p in @(
        @('tests\TlsTest\TlsTest.vcxproj', 'build:TlsTest'),
        @('tests\TlsFuzzTest\TlsFuzzTest.vcxproj', 'build:TlsFuzzTest'),
        @('tests\TlsHandshakeTest\TlsHandshakeTest.vcxproj', 'build:TlsHandshakeTest'),
        @('tests\PerfHarness\PerfHarness.vcxproj', 'build:PerfHarness'),
        @('tests\sandbox\ClientSandbox.vcxproj', 'build:ClientSandbox'),
        @('tests\sandbox\ClientFuzz.vcxproj', 'build:ClientFuzz'),
        @('tests\sandbox\SocketSandbox.vcxproj', 'build:SocketSandbox'),
        @('tests\sandbox\NodeTableSandbox.vcxproj', 'build:NodeTableSandbox'),
        @('tests\sandbox\DispatchSandbox.vcxproj', 'build:DispatchSandbox'),
        @('tests\sandbox\TlsHandshakeSandbox.vcxproj', 'build:TlsHandshakeSandbox'))) {
        $ok = (Invoke-Build $p[0] $p[1]) -and $ok
    }

    if ($runsProofs) {
        foreach ($p in 'SocketSandbox', 'NodeTableSandbox', 'DispatchSandbox') {
            $ok = (Invoke-Build "tests\sandbox\$p.vcxproj" "build:${p}Traced" '/p:TraceAccesses=true') -and $ok
        }
    }
}

if ($runsTests) {
    $ok = (Invoke-TestExe 'TlsTest.exe' 'test:rfc8448' 300 '' 'build:TlsTest') -and $ok
    $ok = (Invoke-TestExe 'TlsFuzzTest.exe' 'test:tlsfuzz' 300 '' 'build:TlsFuzzTest') -and $ok

    $ok = (Invoke-TestExe 'ClientSandbox.exe' 'test:client-scenarios' 300 '' 'build:ClientSandbox') -and $ok
    $ok = (Invoke-TestExe 'ClientFuzz.exe' 'test:client-fuzz' 60 '200' 'build:ClientFuzz') -and $ok

    $ok = (Invoke-TestExe 'SocketSandbox.exe' 'test:kernel-socket' 120 $FastFilter 'build:SocketSandbox') -and $ok

    $ok = (Invoke-TestExe 'NodeTableSandbox.exe' 'test:kernel-nodetable' 120 $FastFilter 'build:NodeTableSandbox') -and $ok

    $ok = (Invoke-TestExe 'DispatchSandbox.exe' 'test:kernel-dispatch' 120 $FastFilter 'build:DispatchSandbox') -and $ok

    $ok = (Invoke-TestExe 'TlsHandshakeSandbox.exe' 'test:kernel-tlshandshake' 300 '' 'build:TlsHandshakeSandbox') -and $ok
}

if ($runsProofs -and $Backtrack) {
    Write-Host "==> Proof tier (backtracking)" -ForegroundColor Cyan

    # Every program adds to the one file, so they run one at a time.
    $tree = Join-Path $repoRoot "x64\$Configuration\search-tree.txt"
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $tree) | Out-Null
    if (Test-Path $tree) { Remove-Item $tree }

    $env:PLAIT_BACKTRACK = '1'
    $env:PLAIT_TREE = $tree
    $proved = $true

    try {
        foreach ($p in 'Socket', 'Dispatch', 'NodeTable') {
            $proved = (Invoke-TestExe "${p}SandboxTraced.exe" "backtrack:$($p.ToLower())" 600 '--gtest_filter=*SchedTest.*' "build:${p}SandboxTraced") -and $proved
        }
    } finally {
        Remove-Item Env:PLAIT_BACKTRACK, Env:PLAIT_TREE
    }

    if ($ok -and $proved) {
        # It shares no code with the explorer whose runs it reads.
        $manifest = Join-Path $repoRoot 'third_party\plait\tools\check_tree\Cargo.toml'
        & cargo run --quiet --release --locked --manifest-path $manifest -- $tree | Out-Host

        if ($LASTEXITCODE -eq 0) {
            Add-Result 'backtrack:search-rules' 'PASS'
        } else {
            Add-Result 'backtrack:search-rules' 'FAIL' "exit ${LASTEXITCODE}; the runs are in $tree"
            $ok = $false
        }
    } else {
        Add-Result 'backtrack:search-rules' 'SKIP' 'a proof or a build failed'
        $ok = $false
    }
}

if ($runsProofs -and -not $Backtrack) {
    Write-Host "==> Proof tier (exhaustive)" -ForegroundColor Cyan

    $ok = (Invoke-TestExe 'SocketSandboxTraced.exe'   'proof:socket'    300  '' 'build:SocketSandboxTraced') -and $ok
    $ok = (Invoke-TestExe 'DispatchSandboxTraced.exe' 'proof:dispatch'  600  '' 'build:DispatchSandboxTraced') -and $ok

    $ok = (Invoke-TestExe 'NodeTableSandboxTraced.exe' 'proof:nodetable' 300 '' 'build:NodeTableSandboxTraced') -and $ok

    $ok = (Invoke-TestExe 'ClientFuzz.exe' 'proof:client-fuzz' 900 '50000' 'build:ClientFuzz') -and $ok
}

if ($CoverageOnly) {
    # Untraced, so the pair-of-reads proof cannot pass here.
    foreach ($test in @(
        @('TlsTest.exe', 'coverage:tls', 300, ''),
        @('TlsFuzzTest.exe', 'coverage:tls-fuzz', 300, ''),
        @('ClientSandbox.exe', 'coverage:client', 600, $FastFilter),
        @('ClientFuzz.exe', 'coverage:client-fuzz', 600, '2000'),
        @('SocketSandbox.exe', 'coverage:socket', 900, $FastFilter),
        @('NodeTableSandbox.exe', 'coverage:nodes', 600, $FastFilter),
        @('DispatchSandbox.exe', 'coverage:dispatch', 900, $FastFilter),
        @('SocketSandbox.exe', 'coverage:socket-proofs', 900, '--gtest_filter=*SchedTest.*'),
        @('DispatchSandbox.exe', 'coverage:dispatch-proofs', 1800, '--gtest_filter=*SchedTest.*-*FromAPairOfReads'),
        @('TlsHandshakeSandbox.exe', 'coverage:handshake', 600, ''))) {
        $ok = (Invoke-TestExe $test[0] $test[1] $test[2] $test[3]) -and $ok
    }
    if ($ok) {
        $mergeArguments = @(Get-ChildItem $CoverageDirectory -Filter '*.cov' |
            ForEach-Object { "--input_coverage=$($_.FullName)" })
        $mergeArguments += @("--export_type=cobertura:$(Join-Path $CoverageDirectory 'coverage.xml')",
            "--export_type=html:$(Join-Path $CoverageDirectory 'html')")
        & $coverageTool @mergeArguments
        if ($LASTEXITCODE -ne 0) {
            Add-Result 'coverage:merge' 'FAIL' "OpenCppCoverage exited $LASTEXITCODE"
            $ok = $false
        }
        $manifest = @{
            Head = (& git -C $repoRoot rev-parse HEAD)
            Configuration = $Configuration
            CoverageToolVersion = [Diagnostics.FileVersionInfo]::GetVersionInfo($coverageTool).FileVersion
            Scope = 'src files linked into sandbox and TLS binaries'
            Profile = 'Fast plus dispatch/socket Sched; ClientFuzz 2000; node-table Sched excluded'
            Pins = @(& git -C $repoRoot submodule status)
        }
        $manifest | ConvertTo-Json | Set-Content -Encoding utf8 (Join-Path $CoverageDirectory 'manifest.json')
    }
}

if ($Tier -eq 'Perf' -or $Tier -eq 'All') {
    Write-Host "==> Perf tier (drive ${PerfDrive}:)" -ForegroundColor Cyan

    $harness = Get-ChildItem $repoRoot -Filter 'PerfHarness.exe' -Recurse -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match [regex]::Escape("x64\$Configuration") } |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1

    if (-not $harness) {
        Add-Result 'perf' 'FAIL' 'PerfHarness.exe not built'
        $ok = $false
    }
    elseif (-not (Test-Path "${PerfDrive}:\")) {
        Add-Result 'perf' 'SKIP' "drive ${PerfDrive}: not mounted (load the driver, or run this inside the VM)"
    }
    elseif (-not $PerfFile) {
        Add-Result 'perf' 'SKIP' '-PerfFile not given'
    }
    else {
        New-Item -ItemType Directory -Force $BaselineDirectory | Out-Null
        $runDirectory = Join-Path $env:TEMP 'blorgfs-perf'
        New-Item -ItemType Directory -Force $runDirectory | Out-Null

        $workloads = @(
            @{ Name = 'seq'; Args = @('seq', $PerfFile) },
            @{ Name = 'rand'; Args = @('rand', $PerfFile, '64', '200') }
        )

        foreach ($w in $workloads) {
            $reportPath = Join-Path $runDirectory "$($w.Name).txt"

            Remove-Item $reportPath -Force -ErrorAction SilentlyContinue

            $harnessArgs = $w.Args + @('--report', $reportPath)

            & $harness.FullName @harnessArgs | Out-Null

            if ($LASTEXITCODE -ne 0) {
                Add-Result "perf:$($w.Name)" 'FAIL' "PerfHarness exited $LASTEXITCODE"
                $ok = $false
                continue
            }

            if (-not (Test-Path $reportPath)) {
                Add-Result "perf:$($w.Name)" 'FAIL' 'harness exited 0 but wrote no report'
                $ok = $false
                continue
            }

            $baselinePath = Join-Path $BaselineDirectory "$($w.Name).txt"

            if ($UpdateBaseline) {
                & (Join-Path $PSScriptRoot 'Compare-BlorgMetrics.ps1') -Current $reportPath

                if ($LASTEXITCODE -ne 0) {
                    Add-Result "perf:$($w.Name)" 'FAIL' 'baseline rejected -- current run failed the invariant checks'
                    $ok = $false
                    continue
                }

                Copy-Item $reportPath $baselinePath -Force
                Add-Result "perf:$($w.Name)" 'BASELINE' "written to $baselinePath"
                continue
            }

            $compareArgs = @('-Current', $reportPath)
            if (Test-Path $baselinePath) { $compareArgs += @('-Baseline', $baselinePath) }

            & (Join-Path $PSScriptRoot 'Compare-BlorgMetrics.ps1') @compareArgs

            if ($LASTEXITCODE -ne 0) {
                Add-Result "perf:$($w.Name)" 'FAIL' 'see comparison output above'
                $ok = $false
            }
            else {
                $detail = if (Test-Path $baselinePath) { '' } else { 'no baseline yet -- invariants only' }
                Add-Result "perf:$($w.Name)" 'PASS' $detail
            }
        }
    }
}

Write-Host "`n===== BlorgFS checks =====" -ForegroundColor Cyan

foreach ($r in $results) {
    $colour = switch ($r.Status) {
        'PASS' { 'Green' }
        'BASELINE' { 'Green' }
        'CLOCK' { 'Yellow' }
        'WARN' { 'Yellow' }
        'SKIP' { 'DarkGray' }
        default { 'Red' }
    }

    $line = "  {0,-9} {1}" -f $r.Status, $r.Name
    if ($r.Detail) { $line += "  --  $($r.Detail)" }

    Write-Host $line -ForegroundColor $colour
    if ($env:GITHUB_ACTIONS -and $r.Status -eq 'FAIL') { Write-Host "::error::$($r.Name): $($r.Detail)" }
}

if (-not $ok) {
    Write-Host "`nFAILED" -ForegroundColor Red
    exit 1
}

Write-Host "`nOK" -ForegroundColor Green
exit 0
