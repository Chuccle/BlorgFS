<#
.SYNOPSIS
    Runs the CBMC proof harnesses against the real driver sources.

.DESCRIPTION
    Bounded model checking, not testing. Each harness in tests\sandbox\verification
    includes a driver .c directly, so what is proved is a property of the
    shipping translation unit rather than of a transcription of it. Within the
    stated bound CBMC explores every input -- all byte values, all lengths --
    so a SUCCESS here is a proof over that whole space, not a sample of it.

    The bound is the honest limit. `-unwind` and the harness's buffer size
    cap what is covered; `--unwinding-assertions` is always on, so if a loop
    needed more iterations than the bound allows the run FAILS rather than
    silently proving a truncated program.

    A proof that cannot fail is worth nothing, so each harness runs three
    times: on the real source, which must verify; with a probe in every
    branch that asserts, each of which must be reached; and against a copy
    of the source with one check removed (Break below), which must fail.

.PARAMETER Harness
    Run only the harness whose name matches. Default: all of them.

.PARAMETER CbmcPath
    Path to cbmc.exe. Default: the cached copy under LOCALAPPDATA, then PATH.

.NOTES
    CBMC preprocesses with MSVC's cl, so this takes vcvars64.bat's environment.
    Without that it fails with "CL Preprocessing failed / PARSING ERROR".
#>
[CmdletBinding()]
param(
    [string]$Harness,
    [string]$CbmcPath
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot

function Get-Cbmc {
    if ($CbmcPath) { return $CbmcPath }

    $cached = Join-Path $env:LOCALAPPDATA 'BlorgFS\cbmc\bin\cbmc.exe'
    if (Test-Path $cached) { return $cached }

    $onPath = Get-Command cbmc.exe -ErrorAction SilentlyContinue
    if ($onPath) { return $onPath.Source }

    throw "cbmc.exe not found. Install from https://github.com/diffblue/cbmc/releases and extract to $env:LOCALAPPDATA\BlorgFS\cbmc, or pass -CbmcPath."
}

function Get-VcVars {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $root = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($root) {
            $found = Join-Path $root 'VC\Auxiliary\Build\vcvars64.bat'
            if (Test-Path $found) { return $found }
        }
    }

    $candidates = @(
        'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat',
        'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat',
        'C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat',
        'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
    )

    foreach ($c in $candidates) { if (Test-Path $c) { return $c } }

    throw "vcvars64.bat not found; CBMC needs MSVC's cl to preprocess."
}

$proofs = @(
    @{
        Name     = 'TlsHandshakeRecord'
        Source   = 'TlsHandshake'
        Function = 'TlsHandshakeRecordHarness'
        Unwind   = 6
        Covers   = 'any record in any state of the handshake'
        Break    = '!Ctx->SawCertVerify || TLS_HASH_LEN != msgBodyLen', 'TLS_HASH_LEN != msgBodyLen'
    }
    @{
        Name     = 'TlsHandshakeReceive'
        Source   = 'TlsHandshake'
        Function = 'TlsHandshakeReceiveHarness'
        Unwind   = 3
        Covers   = 'what every receive of the handshake leads to'
        Break    = 'NT_SUCCESS(Status) && 0 == BytesTransferred', 'FALSE'
    }
    @{
        Name     = 'TlsDerReadTlv'
        Source   = 'Tls'
        Function = 'TlsDerReadTlvHarness'
        Unwind   = 12
        Covers   = 'DER tag/length reads over every input up to an 8-byte buffer'
        Break    = 'C_CAST(ULONG, End - p) < lenBytes)', 'FALSE)'
    }
    @{
        Name     = 'TlsExtractSpki'
        Source   = 'Tls'
        Function = 'TlsExtractSpkiHarness'
        Unwind   = 12
        Covers   = 'the public key span of every certificate up to 40 bytes'
        Break    = 'C_CAST(ULONG, End - p) < len)', 'FALSE)'
    }
    @{
        Name     = 'TlsCertificateVerify'
        Source   = 'Tls'
        Function = 'TlsCertificateVerifyHarness'
        Unwind   = 12
        Covers   = 'the signature of every CertificateVerify message up to 80 bytes'
        Break    = 'rLen > 32 || sLen > 32', 'sLen > 32'
    }
    @{
        Name     = 'TlsNextRecord'
        Source   = 'TlsRecord'
        Function = 'TlsNextRecordHarness'
        Unwind   = 2
        Covers   = 'the next record of every accumulator, whatever bytes are in it'
        Break    = 'payloadLength > TLS_RECORD_CIPHERTEXT_MAX', 'FALSE'
    }
    @{
        Name     = 'TlsReceive'
        Source   = 'TlsRecord'
        Function = 'TlsReceiveHarness'
        Unwind   = 2
        Covers   = 'the receive behind every partial record an accumulator can be left with'
        Break    = '(BlorgTlsRecvCapacity - Socket->TlsRecvLength) < TLS_RECORD_MAX_BYTES', 'FALSE'
    }
    @{
        Name     = 'RegistryConfig'
        Source   = 'Registry'
        Function = 'RegistryConfigHarness'
        Unwind   = 36
        Covers   = 'every answer the registry can give, strings up to 14 characters'
        Break    = 'info->DataLength > BufferSize ||', ''
    }
    @{
        Name     = 'DirCtrlEnumerate'
        Source   = 'DirCtrl'
        Function = 'DirCtrlEnumerateHarness'
        Unwind   = 6
        Covers   = 'any four entries, names of any length, into a buffer of any length'
        Break    = 'RtlZeroMemory(Entry, EntryBytes);', 'RtlZeroMemory(Entry, NameOffset + Name->Length);'
    }
    @{
        Name     = 'CreateParsePath'
        Source   = 'Create'
        Function = 'CreateParsePathHarness'
        Unwind   = 13
        Covers   = 'any path up to 12 characters'
        Break    = '(3 > length && L''.'' == Path->Buffer[start] && L''.'' == Path->Buffer[end - 1])', 'FALSE'
    }
    @{
        Name     = 'CreateIssueLookup'
        Source   = 'Create'
        Function = 'CreateIssueLookupHarness'
        Unwind   = 13
        Covers   = 'the lookup of any path up to 12 characters'
        Break    = 'sizeof(CREATE_NET_CONTEXT) + Path->Length', 'sizeof(CREATE_NET_CONTEXT)'
    }
    @{
        Name     = 'HttpRespellPath'
        Source   = 'Client'
        Function = 'HttpRespellPathHarness'
        Unwind   = 9
        Covers   = 'any answer up to 6 bytes for any path up to 9 characters'
        Break    = 'RtlEqualUnicodeString(&spelled, Path, TRUE)', 'TRUE'
    }
    @{
        Name     = 'HttpReceivePiece'
        Source   = 'Client'
        Function = 'HttpReceivePieceHarness'
        Unwind   = 3
        Covers   = 'any receive of a body of any length'
        Break    = 'SOCKET_RECEIVE_PIECE - (received % SOCKET_RECEIVE_PIECE)', 'SOCKET_RECEIVE_PIECE'
    }
    @{
        Name     = 'HttpContext'
        Source   = 'Client'
        Function = 'HttpContextHarness'
        Unwind   = 3
        Covers   = 'a request''s block, a work item of any size up to 512 bytes and a response of any length'
        Break    = 'Ctx->Buffer != HttpInlineBuffer(Ctx)', 'TRUE'
    }
    @{
        Name     = 'FileInfoQuery'
        Source   = 'FileInfo'
        Function = 'FileInfoQueryHarness'
        Unwind   = 3
        Covers   = 'every class, into a buffer of any length'
        Break    = 'RtlZeroMemory(reply, minimum);', ''
    }
    @{
        Name     = 'VolumeInfoQuery'
        Source   = 'VolumeInfo'
        Function = 'VolumeInfoQueryHarness'
        Unwind   = 3
        Covers   = 'every class, into a buffer of any length'
        Break    = 'RtlZeroMemory(reply, minimum);', ''
    }
    @{
        Name     = 'NodeTableOpen'
        Source   = 'Structs'
        Function = 'NodeTableOpenHarness'
        Unwind   = 5
        Covers   = 'any open of a path, with any two nodes in its bucket at each hold of the lock'
        Break    = 'GET_NODE_TYPE(found) != GET_NODE_TYPE(Node)', 'FALSE'
    }
    @{
        Name     = 'NodeTableReference'
        Source   = 'Structs'
        Function = 'NodeTableReferenceHarness'
        Unwind   = 5
        Covers   = 'any lookup and the close after it, with any two nodes in the bucket at each'
        Break    = 'RemoveEntryList(&Node->TableLink);', ''
    }
    @{
        Name     = 'StatisticsReset'
        Source   = 'Statistics'
        Function = 'StatisticsResetHarness'
        Unwind   = 600
        Covers   = 'any counters on two processors, any fetches in flight'
        Break    = 'BLORGFS_STAT_ADD(FetchesIssued, BlorgReadFetchesInFlight());', ''
    }
    @{
        Name     = 'StatisticsOutlier'
        Source   = 'Statistics'
        Function = 'StatisticsOutlierHarness'
        Unwind   = 17
        Covers   = 'any number of fetches, queries and resets sharing the outlier records'
        Break    = 'const ULONG64 seen = StatisticsSlow.Seen;', 'KeReleaseSpinLock(&StatisticsSlow.Lock, oldIrql); const ULONG64 seen = StatisticsSlow.Seen;'
    }
)

$sandbox = @('-DBLORGFS_SANDBOX_BUILD', '-DBLORGFS_KERNEL_BUILD', '-I', (Join-Path $repoRoot 'tests\sandbox'),
    '-I', (Join-Path $repoRoot 'third_party\plait\include'))
$client = $sandbox + @(
    '-I', (Join-Path $repoRoot 'third_party\flatcc\include'), '-I', (Join-Path $repoRoot 'third_party\picohttpparser')
)
$defines = @{
    Tls = @(); TlsRecord = $sandbox; TlsHandshake = $sandbox; Registry = $sandbox; DirCtrl = $sandbox; Create = $sandbox
    Client = $client; FileInfo = $sandbox; VolumeInfo = $sandbox; Statistics = $sandbox; Structs = $sandbox
}

$cbmc = Get-Cbmc
$vcvars = Get-VcVars

foreach ($line in & cmd.exe /c "`"$vcvars`" >nul 2>&1 && set") {
    $name, $value = $line -split '=', 2
    if ($name -and $null -ne $value) { Set-Item -LiteralPath "Env:$name" $value }
}

$sourceDir = Join-Path $repoRoot 'src'
$work = Join-Path $env:TEMP 'blorgfs-cbmc'
Remove-Item -Recurse $work -ErrorAction SilentlyContinue
New-Item -ItemType Directory $work | Out-Null

function Start-Harness {
    param($Proof, [string]$Kind, [string[]]$Extra = @())

    while (@($runs.Values | Where-Object { -not $_.Process.HasExited }).Count -ge [Environment]::ProcessorCount) {
        Start-Sleep -Milliseconds 100
    }

    $arguments = $Extra + @(
        (Join-Path $repoRoot "tests\sandbox\verification\$($Proof.Source)Harness.c")
        '--function', $Proof.Function
        '--bounds-check', '--pointer-check', '--pointer-overflow-check'
        '--object-bits', '10', '--drop-unused-functions'
        '--unwind', $Proof.Unwind, '--unwinding-assertions'
        '-I', $sourceDir, '-I', $repoRoot) + $defines[$Proof.Source]

    $output = Join-Path $work "$($Proof.Name).$Kind.txt"
    $process = Start-Process $cbmc ($arguments | ForEach-Object { "`"$_`"" }) -NoNewWindow -PassThru `
        -RedirectStandardOutput $output -RedirectStandardError "$output.err"

    $runs["$($Proof.Name).$Kind"] = @{ Process = $process; Output = $output }
}

function Get-Report {
    param($Proof, [string]$Kind)

    $run = $runs["$($Proof.Name).$Kind"]
    $run.Process.WaitForExit()
    Get-Content $run.Output
}

function Start-Proof {
    param($Proof)

    $file = "$($Proof.Source).c"
    $source = Get-Content -Raw -Encoding utf8 (Join-Path $sourceDir $file)
    $find, $replace = $Proof.Break

    if (($source.Length - $source.Replace($find, '').Length) -ne $find.Length) {
        "the check it removes is not in $file exactly once: $find"
        return
    }

    $brokenDir = Join-Path $work $Proof.Name
    New-Item -ItemType Directory $brokenDir | Out-Null
    Set-Content -Encoding utf8 (Join-Path $brokenDir $file) $source.Replace($find, $replace)

    Start-Harness $Proof 'real'
    Start-Harness $Proof 'probe' '-DBLORGFS_PROOF_REACHABILITY_PROBE'
    Start-Harness $Proof 'broken' '-I', $brokenDir
}

function Test-Proof {
    param($Proof)

    $output = Get-Report $Proof 'real'

    if (-not ($output -match 'VERIFICATION SUCCESSFUL')) {
        'not verified'
        $output | Where-Object { $_ -cmatch 'FAILURE|ERROR|error' } | Select-Object -First 10
        return
    }

    $probes = @(Get-Report $Proof 'probe' | Where-Object { $_ -match 'reached: ' })
    $missed = @($probes | Where-Object { $_ -notmatch 'FAILURE' })

    if (($probes.Count -eq 0) -or ($missed.Count -ne 0)) {
        'vacuous: a branch it asserts in is never reached'
        $missed
        return
    }

    if (-not (Get-Report $Proof 'broken' | Where-Object { $_ -match 'VERIFICATION FAILED' })) {
        "still not refuted with this check removed: $($Proof.Break[0])"
    }
}

Write-Host "==> CBMC proofs ($([IO.Path]::GetFileName($cbmc)))" -ForegroundColor Cyan

$failed = 0
$runs = @{}
$chosen = @($proofs | Where-Object { -not $Harness -or $_.Name -like "*$Harness*" })
if ($chosen.Count -eq 0) { throw "No harness matched '$Harness'." }

$unstarted = @{}
foreach ($proof in $chosen) { $unstarted[$proof.Name] = @(Start-Proof $proof) }

foreach ($proof in $chosen) {
    $problem = $unstarted[$proof.Name]
    if ($problem.Count -eq 0) { $problem = @(Test-Proof $proof) }

    if ($problem.Count -eq 0) {
        Write-Host ("  PROVED    {0}  --  {1} (unwind {2})" -f $proof.Name, $proof.Covers, $proof.Unwind) -ForegroundColor Green
    }
    else {
        $failed++
        Write-Host ("  FAILED    {0}" -f $proof.Name) -ForegroundColor Red
        $problem | ForEach-Object { Write-Host "            $_" }
    }
}

Remove-Item -Recurse $work -ErrorAction SilentlyContinue

if ($failed -gt 0) {
    Write-Host "`nFAILED ($failed of $($chosen.Count))" -ForegroundColor Red
    exit 1
}

Write-Host "`nOK ($($chosen.Count) proved)" -ForegroundColor Green
exit 0
