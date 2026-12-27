<#
.SYNOPSIS
    Builds BlorgFS and deploys it into a VMware Workstation Windows 11 guest.

.DESCRIPTION
    Runs on the HOST. Drives the guest entirely through `vmrun` (VMware Workstation's
    guest-automation CLI) + VMware Tools, so no shared folder or manual copy step is
    needed -- just a VM with VMware Tools installed and a guest account to log in as.

    Pipeline:
      1. (optional) Revert the VM to a known-good snapshot -- recommended, since a
         buggy driver load can bugcheck the guest.
      2. Power the VM on (if not already) and wait for VMware Tools to come up.
      3. (optional) Build BlorgFS.sln locally with msbuild.
      4. Copy BlorgFS.sys / BlorgFS.inf / BlorgFS.cat / BlorgFS.cer / Install-BlorgFS.ps1
         into the guest, plus PerfHarness.exe when it has been built.
      5. Run Install-BlorgFS.ps1 inside the guest as admin.
      6. If the guest reports test-signing was just turned on (exit code 2 -- see
         Install-BlorgFS.ps1), reset the VM, wait for it to come back up, and retry
         the install once automatically.

.PARAMETER VmxPath
    Path to the guest's .vmx file.

.PARAMETER GuestUser / GuestPassword
    Credentials for a guest account with admin rights. VMware Tools must be running
    in the guest for any of this to work.

.PARAMETER VmPassword
    The .vmx's own config-encryption password (separate from GuestPassword), needed
    when the VM itself is encrypted at the VMware Workstation level -- every guest
    operation against such a VM fails with "A password is required for this
    operation" without it, even though "vmrun list" alone does not need it. Leave
    unset for an unencrypted VM.

.PARAMETER SnapshotName
    If given, revert to this snapshot before deploying -- the recommended way to get
    a clean, un-bugchecked VM for each iteration.

.PARAMETER SkipBuild
    Skip the local msbuild step and deploy whatever is already in the output directory.

.PARAMETER Configuration / Platform
    Build configuration to deploy. Platform must be x64 (only platform BlorgFS builds
    test binaries for; ARM64 output, if built, isn't covered by this script).

.PARAMETER RemoteHost
    Overrides Parameters\RemoteHost -- the backend hostname/IP the driver's HTTP client
    connects to. Passed straight through to Install-BlorgFS.ps1; leave unset to keep the
    INF-seeded default (blorgfs.blorg.lan).

.EXAMPLE
    .\Deploy-ToVM.ps1 -VmxPath "D:\VMs\Win11\Win11.vmx" -GuestUser dev -GuestPassword "hunter2" -SnapshotName clean
    vmrun itself only accepts the guest password as plaintext on the command line -- there's
    no way around that with vmrun's guest-automation API -- so treat this VM's guest account
    as a disposable dev credential, not a real secret.

.EXAMPLE
    .\Deploy-ToVM.ps1 -VmxPath "D:\VMs\Win11\Win11.vmx" -GuestUser dev -GuestPassword $pw -RemoteHost "192.168.1.50"
    Deploys against a different backend than the driver's compiled-in default
    (blorgfs.blorg.lan), without touching TLS.
#>
[CmdletBinding()]
param(
    [string]$VmxPath,
    [string]$GuestUser,
    [string]$GuestPassword,
    [string]$VmPassword,
    [string]$SnapshotName,
    [switch]$SkipBuild,

    [switch]$ForBenchmark,

    [ValidateSet("Debug", "Release")][string]$Configuration = "Debug",
    [ValidateSet("x64")][string]$Platform = "x64",
    [string]$VmrunPath,
    [string]$GuestDeployDir = "C:\BlorgFS-Deploy",
    [string]$RemoteHost,
    [switch]$TlsEnabled,
    [string]$RemotePort,
    [string]$TlsPinHex,
    [int]$ToolsWaitTimeoutSeconds = 180
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot

$BlorgEnv = & (Join-Path $PSScriptRoot "Get-BlorgEnv.ps1")

function Get-Setting($Current, $Key) {
    if ($Current) { return $Current }
    if ($BlorgEnv.ContainsKey($Key)) { return $BlorgEnv[$Key] }
    return $Current
}

$VmxPath       = Get-Setting $VmxPath       "VmxPath"
$GuestUser     = Get-Setting $GuestUser     "GuestUser"
$GuestPassword = Get-Setting $GuestPassword "GuestPassword"
$VmPassword    = Get-Setting $VmPassword    "VmPassword"
$SnapshotName  = Get-Setting $SnapshotName  "SnapshotName"

$RemoteHost    = Get-Setting $RemoteHost    "RemoteHost"
$RemotePort    = Get-Setting $RemotePort    "RemotePort"

if ($ForBenchmark -and -not $PSBoundParameters.ContainsKey('Configuration')) {
    $Configuration = "Release"
}

$UsingBenchSnapshot = $false

if ($ForBenchmark -and -not $PSBoundParameters.ContainsKey('SnapshotName') -and $BlorgEnv.ContainsKey('BenchSnapshotName') -and $BlorgEnv['BenchSnapshotName']) {
    $SnapshotName = $BlorgEnv['BenchSnapshotName']
    $UsingBenchSnapshot = $true
}

foreach ($required in @("VmxPath", "GuestUser", "GuestPassword")) {
    if (-not (Get-Variable -Name $required -ValueOnly)) {
        throw "$required not supplied and not found in blorgfs.env. Copy deploylorgfs.env.example to deploylorgfs.env and fill it in, or pass -$required."
    }
}

function Write-Step($msg) { Write-Host "==> $msg" -ForegroundColor Cyan }

if (-not $VmrunPath) {
    $candidates = @(
        "C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe",
        "C:\Program Files\VMware\VMware Workstation\vmrun.exe"
    )
    $VmrunPath = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $VmrunPath) {
        $cmd = Get-Command vmrun.exe -ErrorAction SilentlyContinue
        if ($cmd) { $VmrunPath = $cmd.Source }
    }
    if (-not $VmrunPath) {
        throw "Couldn't find vmrun.exe. Pass -VmrunPath explicitly."
    }
}

# vmrun's order is fixed: [-T ws] [-gu user -gp pass] COMMAND <vmx> [args].
function Invoke-Vmrun {
    param([Parameter(Mandatory = $true)][string[]]$CommandArgs)
    $vpArgs = if ($VmPassword) { @("-vp", $VmPassword) } else { @() }
    $output = & $VmrunPath -T ws @vpArgs @CommandArgs 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "vmrun $($CommandArgs -join ' ') failed:`n$output"
    }
    return $output
}

function Invoke-VmrunGuest {
    param([Parameter(Mandatory = $true)][string[]]$CommandArgs)
    Invoke-Vmrun -CommandArgs (@("-gu", $GuestUser, "-gp", $GuestPassword) + $CommandArgs)
}

if ($SnapshotName) {
    Write-Step "Reverting to snapshot '$SnapshotName'"
    Invoke-Vmrun -CommandArgs @("revertToSnapshot", $VmxPath, $SnapshotName)
}

$runningVms = & $VmrunPath -T ws list
if ($runningVms -notmatch [Regex]::Escape($VmxPath)) {
    Write-Step "Starting VM"
    Invoke-Vmrun -CommandArgs @("start", $VmxPath, "nogui")
}

function Wait-ForTools {
    Write-Step "Waiting for VMware Tools in guest"
    $deadline = (Get-Date).AddSeconds($ToolsWaitTimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        try {
            Invoke-VmrunGuest -CommandArgs @("listProcessesInGuest", $VmxPath) | Out-Null
            return
        } catch {
            Start-Sleep -Seconds 3
        }
    }
    throw "VMware Tools didn't come up within $ToolsWaitTimeoutSeconds s."
}
Wait-ForTools

if (-not $SkipBuild) {
    Write-Step "Building BlorgFS.sln ($Configuration|$Platform)"
    # Not Get-Command: a 32-bit MSBuild picks other analysis tools and builds
    # differently without saying so.
    $msbuild = & (Join-Path $RepoRoot "tools\Get-BlorgMSBuild.ps1")
    & $msbuild (Join-Path $RepoRoot "BlorgFS.sln") /p:Configuration=$Configuration /p:Platform=$Platform /m
    if ($LASTEXITCODE -ne 0) { throw "Build failed." }
}

$outDir = Join-Path $RepoRoot "$Platform\$Configuration"
$sysPath = Join-Path $outDir "BlorgFS.sys"
$certPath = Join-Path $outDir "BlorgFS.cer"
$catPath = Join-Path $outDir "BlorgFS\BlorgFS.cat"
if (-not (Test-Path $sysPath)) { throw "BlorgFS.sys not found at '$sysPath'." }

function Copy-ToGuest {
    param([string]$LocalPath, [string]$GuestPath)
    Invoke-VmrunGuest -CommandArgs @("copyFileFromHostToGuest", $VmxPath, $LocalPath, $GuestPath)
}

Write-Step "Creating deploy directory in guest ($GuestDeployDir)"
try {
    Invoke-VmrunGuest -CommandArgs @("createDirectoryInGuest", $VmxPath, $GuestDeployDir) | Out-Null
} catch {
}

Write-Step "Copying driver files into guest"
# The staged INF, not the repository's: only it matches the catalog.
$stagedInfPath = Join-Path $outDir "BlorgFS\BlorgFS.inf"
if (-not (Test-Path $stagedInfPath)) { throw "Staged INF not found at '$stagedInfPath' -- did the build run stampinf/Inf2Cat?" }
Copy-ToGuest $sysPath "$GuestDeployDir\BlorgFS.sys"
Copy-ToGuest $stagedInfPath "$GuestDeployDir\BlorgFS.inf"
if (Test-Path $certPath) {
    Copy-ToGuest $certPath "$GuestDeployDir\BlorgFS.cer"
}
if (Test-Path $catPath) {
    Copy-ToGuest $catPath "$GuestDeployDir\BlorgFS.cat"
}
Copy-ToGuest (Join-Path $PSScriptRoot "Install-BlorgFS.ps1") "$GuestDeployDir\Install-BlorgFS.ps1"

$repoRoot = Split-Path -Parent $PSScriptRoot
$harnessPath = Join-Path $repoRoot "tests\PerfHarness\x64\Release\PerfHarness.exe"

$msbuild = & (Join-Path $repoRoot "tools\Get-BlorgMSBuild.ps1")
if ($msbuild -and (Test-Path $msbuild)) {
    Write-Step "Building PerfHarness (Release)"
    & $msbuild (Join-Path $repoRoot "tests\PerfHarness\PerfHarness.vcxproj") `
        -p:Configuration=Release -p:Platform=x64 -v:quiet -nologo | Out-Null
}

if (Test-Path $harnessPath) {
    Copy-ToGuest $harnessPath "$GuestDeployDir\PerfHarness.exe"
} else {
    Write-Host "  (PerfHarness.exe not built; skipping)" -ForegroundColor DarkGray
}

function Invoke-InstallInGuest {
    $extraArgs = @()
    if ($RemoteHost) { $extraArgs += "-RemoteHost", $RemoteHost }
    if ($TlsEnabled) { $extraArgs += "-TlsEnabled" }
    if ($RemotePort) { $extraArgs += "-RemotePort", $RemotePort }
    if ($TlsPinHex) { $extraArgs += "-TlsPinHex", $TlsPinHex }

    # runProgramInGuest does not return the guest's exit code.
    try {
        Invoke-VmrunGuest -CommandArgs @("deleteFileInGuest", $VmxPath, "$GuestDeployDir\install-status.txt") | Out-Null
    } catch {
    }

    $psCommand = "`$code = 1; try { & '$GuestDeployDir\Install-BlorgFS.ps1' $($extraArgs -join ' '); `$code = `$LASTEXITCODE } catch { Write-Host `$_ }; `$code | Out-File -Encoding ascii '$GuestDeployDir\install-status.txt'"

    Write-Step "Running Install-BlorgFS.ps1 in guest"
    Invoke-VmrunGuest -CommandArgs @(
        "runProgramInGuest", $VmxPath, "-activeWindow",
        "C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe",
        "-ExecutionPolicy", "Bypass", "-NoProfile", "-Command", $psCommand
    ) | Out-Null

    $localStatusFile = Join-Path $env:TEMP "blorgfs-install-status.txt"
    Invoke-VmrunGuest -CommandArgs @("copyFileFromGuestToHost", $VmxPath, "$GuestDeployDir\install-status.txt", $localStatusFile) | Out-Null
    return [int](Get-Content $localStatusFile | Select-Object -First 1)
}

$installStatus = Invoke-InstallInGuest

if ($installStatus -eq 2) {
    Write-Step "Test-signing was just enabled in the guest -- resetting VM to apply it"
    Invoke-Vmrun -CommandArgs @("reset", $VmxPath)
    Wait-ForTools
    Write-Step "Retrying install after reboot"
    $installStatus = Invoke-InstallInGuest
}

if ($installStatus -ne 0) {
    throw "Install-BlorgFS.ps1 in the guest exited with status $installStatus. Check the guest for details."
}

# Verifier lives in the snapshot, so every revert brings it back.
if ($ForBenchmark -and $UsingBenchSnapshot) {
    Write-Host "Verifier: using '$SnapshotName', which already has it cleared." -ForegroundColor Yellow
}
elseif ($ForBenchmark) {
    Write-Step "Clearing Driver Verifier for benchmarking (set BenchSnapshotName to skip this reboot)"

    # exit 0: verifier.exe returns non-zero to say a reboot is needed.
    $verifierCommand = "& verifier.exe /querysettings | Out-File -Encoding ascii '$GuestDeployDirerifier-before.txt'; & verifier.exe /reset | Out-Null; exit 0"

    Invoke-VmrunGuest -CommandArgs @(
        "runProgramInGuest", $VmxPath, "-activeWindow",
        "C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe",
        "-ExecutionPolicy", "Bypass", "-NoProfile", "-Command", $verifierCommand
    ) | Out-Null

    # The reset takes effect only across a boot.
    Write-Step "Rebooting to apply the verifier change"
    Invoke-Vmrun -CommandArgs @("reset", $VmxPath)
    Wait-ForTools

    Write-Step "Starting BlorgFS after reboot"
    Invoke-VmrunGuest -CommandArgs @(
        "runProgramInGuest", $VmxPath, "-activeWindow",
        "C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe",
        "-ExecutionPolicy", "Bypass", "-NoProfile", "-Command",
        "sc.exe start BlorgFS *> `$null; Start-Sleep -Seconds 4; exit 0"
    ) | Out-Null

    Write-Host "Verifier cleared; previous settings saved in the guest at $GuestDeployDirerifier-before.txt" -ForegroundColor Yellow
}

if ($ForBenchmark) {
    Write-Step "Waiting for the guest to go idle before measuring"

    Copy-ToGuest (Join-Path $PSScriptRoot "Wait-GuestIdle.ps1") "$GuestDeployDir\Wait-GuestIdle.ps1"

    Invoke-VmrunGuest -CommandArgs @(
        "runProgramInGuest", $VmxPath, "-activeWindow",
        "C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe",
        "-ExecutionPolicy", "Bypass", "-NoProfile", "-File",
        "$GuestDeployDir\Wait-GuestIdle.ps1"
    ) | Out-Null
}

Write-Host "Deployment succeeded." -ForegroundColor Green
