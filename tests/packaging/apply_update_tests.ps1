<#
.SYNOPSIS
    apply-update.ps1 suite (CTest label: packaging).

.DESCRIPTION
    Drives the REAL packaging/windows/apply-update.ps1 against a fake
    install whose stop script, and a fake package whose update script,
    are stubs that record how they were called:

      A1  SHA-256 mismatch: refused, nothing stopped or updated,
          staging removed, zip kept
      A2  package without manifest.json: refused
      A3  good zip (single top folder): stack stopped with -Force, the
          PACKAGE's update script runs with -PackageDir <root> and
          -InstallDir, staging + zip removed, log written
      A4  update script fails: exit 1, zip kept for a retry
      A5  staging folder inside the install: refused
#>
param(
    [Parameter(Mandatory = $true)] [string]$ScriptsDir
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version 2.0

$apply = Join-Path $ScriptsDir "apply-update.ps1"
$script:Fails = 0
function Check([bool]$cond, [string]$what) {
    if($cond) { Write-Host "ok   $what" }
    else      { Write-Host "FAIL $what"; $script:Fails++ }
}

$root = Join-Path ([IO.Path]::GetTempPath()) ("apply-update-test-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $root | Out-Null
Add-Type -AssemblyName System.IO.Compression.FileSystem

function New-FakeInstall([string]$name) {
    $dir = Join-Path $root $name
    New-Item -ItemType Directory -Force -Path (Join-Path $dir "scripts") | Out-Null
    Set-Content -LiteralPath (Join-Path $dir "openrgb2-engine.exe") -Value "x"
    Set-Content -LiteralPath (Join-Path $dir "scripts\stop-openrgb2.ps1") -Value @'
param([string]$InstallDir, [switch]$Force)
Add-Content -LiteralPath $env:APPLY_TEST_LOG -Value "stop force=$Force dir=$InstallDir"
exit 0
'@
    return $dir
}

function New-FakeZip([string]$name, [bool]$withManifest, [int]$updateExit) {
    $src = Join-Path $root "$name-src"
    $pkg = Join-Path $src "OpenRGB2-9.9.9-win64"
    New-Item -ItemType Directory -Force -Path (Join-Path $pkg "scripts") | Out-Null
    if($withManifest) {
        Set-Content -LiteralPath (Join-Path $pkg "manifest.json") -Value '{"version":"9.9.9"}'
    }
    Set-Content -LiteralPath (Join-Path $pkg "scripts\update-openrgb2.ps1") -Value @"
param([string]`$PackageDir, [string]`$InstallDir)
Add-Content -LiteralPath `$env:APPLY_TEST_LOG -Value "update pkg=`$PackageDir dir=`$InstallDir"
exit $updateExit
"@
    $zip = Join-Path $root "$name.zip"
    [IO.Compression.ZipFile]::CreateFromDirectory($src, $zip)
    return $zip
}

function Invoke-Apply([string]$zip, [string]$sha, [string]$install, [string]$staging) {
    $log = Join-Path $root ("calls-" + [guid]::NewGuid().ToString("N") + ".log")
    Set-Content -LiteralPath $log -Value ""
    $env:APPLY_TEST_LOG = $log
    $psArgs = @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
              "-File", $apply, "-ZipPath", $zip, "-Sha256", $sha,
              "-InstallDir", $install, "-NoRelaunch", "-UiExitTimeoutSeconds", "1")
    if($staging) { $psArgs += @("-StagingRoot", $staging) }
    $out = & powershell.exe @psArgs 2>&1 | Out-String
    $code = $LASTEXITCODE
    return [pscustomobject]@{
        Code  = $code
        Out   = $out
        Calls = (Get-Content -LiteralPath $log -Raw)
    }
}

function Sha([string]$path) {
    (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
}

try {
    # A1 hash mismatch
    $inst = New-FakeInstall "a1"
    $zip = New-FakeZip "a1" $true 0
    $r = Invoke-Apply $zip ("0" * 64) $inst $null
    Check ($r.Code -eq 1) "A1 mismatch exits 1"
    Check ($r.Out -match "SHA-256 mismatch") "A1 mismatch reported"
    Check (-not ($r.Calls -match "stop|update")) "A1 nothing stopped or updated"
    Check (-not (Test-Path -LiteralPath "$inst.download")) "A1 staging removed"
    Check (Test-Path -LiteralPath $zip) "A1 zip kept"

    # A2 no manifest
    $inst = New-FakeInstall "a2"
    $zip = New-FakeZip "a2" $false 0
    $r = Invoke-Apply $zip (Sha $zip) $inst $null
    Check ($r.Code -eq 1) "A2 no manifest exits 1"
    Check ($r.Out -match "no manifest.json") "A2 reason"
    Check (-not ($r.Calls -match "update")) "A2 update not run"

    # A3 good package
    $inst = New-FakeInstall "a3"
    $zip = New-FakeZip "a3" $true 0
    $r = Invoke-Apply $zip (Sha $zip) $inst $null
    Check ($r.Code -eq 0) "A3 good package exits 0"
    Check ($r.Calls -match "stop force=True dir=$([regex]::Escape($inst))") "A3 stack stopped with -Force"
    Check ($r.Calls -match "update pkg=$([regex]::Escape("$inst.download\pkg\OpenRGB2-9.9.9-win64")) dir=$([regex]::Escape($inst))") "A3 package update script ran with root + install"
    $stopAt = $r.Calls.IndexOf("stop ")
    $updAt  = $r.Calls.IndexOf("update ")
    Check ($stopAt -ge 0 -and $updAt -gt $stopAt) "A3 stop before update"
    Check (-not (Test-Path -LiteralPath "$inst.download")) "A3 staging removed"
    Check (-not (Test-Path -LiteralPath $zip)) "A3 zip removed after success"
    Check (Test-Path -LiteralPath (Join-Path $inst "state\apply-update.log")) "A3 log written"

    # A4 update fails
    $inst = New-FakeInstall "a4"
    $zip = New-FakeZip "a4" $true 1
    $r = Invoke-Apply $zip (Sha $zip) $inst $null
    Check ($r.Code -eq 1) "A4 failed update exits 1"
    Check (Test-Path -LiteralPath $zip) "A4 zip kept for retry"

    # A5 staging inside the install
    $inst = New-FakeInstall "a5"
    $zip = New-FakeZip "a5" $true 0
    $r = Invoke-Apply $zip (Sha $zip) $inst (Join-Path $inst "stage")
    Check ($r.Code -eq 1) "A5 staging inside install refused"
    Check (-not ($r.Calls -match "stop|update")) "A5 nothing run"
} finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}

if($script:Fails -gt 0) { Write-Host "FAILED: $script:Fails"; exit 1 }
Write-Host "PASS apply-update"
exit 0
