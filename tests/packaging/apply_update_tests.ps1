<#
.SYNOPSIS
    apply-update.ps1 suite (CTest label: packaging).

.DESCRIPTION
    Drives the REAL packaging/windows/apply-update.ps1 against a fake
    install whose stop script, and a fake package whose update and
    rollback scripts, are stubs that record how they were called:

      A1  SHA-256 mismatch: refused, nothing stopped or updated,
          staging removed, zip kept
      A2  package without manifest.json: refused
      A3  good zip (single top folder) in <install>.updates: stack
          stopped with -Force before the PACKAGE's update script runs
          with -PackageDir <root> and -InstallDir; staging + zip
          removed; log in <install>.updates, nothing in state\
      A4  update fails before changing anything: exit 1, no rollback,
          zip kept for a retry
      A5  staging folder inside the install: refused
      A6  update fails part-way (leaves .update-in-progress.json): the
          PACKAGE's rollback script runs, reported as restored
      A7  a successful update never deletes a zip outside the working
          folder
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

function New-FakeZip([string]$name, [bool]$withManifest, [int]$updateExit,
                     [bool]$leaveMarker = $false) {
    $src = Join-Path $root "$name-src"
    $pkg = Join-Path $src "OpenRGB2-9.9.9-win64"
    New-Item -ItemType Directory -Force -Path (Join-Path $pkg "scripts") | Out-Null
    if($withManifest) {
        Set-Content -LiteralPath (Join-Path $pkg "manifest.json") -Value '{"version":"9.9.9"}'
    }
    $marker = if($leaveMarker) { '$true' } else { '$false' }
    Set-Content -LiteralPath (Join-Path $pkg "scripts\update-openrgb2.ps1") -Value @"
param([string]`$PackageDir, [string]`$InstallDir)
Add-Content -LiteralPath `$env:APPLY_TEST_LOG -Value "update pkg=`$PackageDir dir=`$InstallDir"
if($marker) { Set-Content -LiteralPath (Join-Path `$InstallDir '.update-in-progress.json') -Value '{}' }
exit $updateExit
"@
    Set-Content -LiteralPath (Join-Path $pkg "scripts\rollback-openrgb2.ps1") -Value @'
param([string]$InstallDir)
Add-Content -LiteralPath $env:APPLY_TEST_LOG -Value "rollback dir=$InstallDir"
Remove-Item -LiteralPath (Join-Path $InstallDir ".update-in-progress.json") -ErrorAction SilentlyContinue
exit 0
'@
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
    Check (-not (Test-Path -LiteralPath "$inst.updates\staging")) "A1 staging removed"
    Check (Test-Path -LiteralPath $zip) "A1 zip kept"

    # A2 no manifest
    $inst = New-FakeInstall "a2"
    $zip = New-FakeZip "a2" $false 0
    $r = Invoke-Apply $zip (Sha $zip) $inst $null
    Check ($r.Code -eq 1) "A2 no manifest exits 1"
    Check ($r.Out -match "no manifest.json") "A2 reason"
    Check (-not ($r.Calls -match "update")) "A2 update not run"

    # A3 good package, downloaded into the working folder
    $inst = New-FakeInstall "a3"
    $built = New-FakeZip "a3" $true 0
    New-Item -ItemType Directory -Force -Path "$inst.updates" | Out-Null
    $zip = Join-Path "$inst.updates" "OpenRGB2-9.9.9-win64.zip"
    Move-Item -LiteralPath $built -Destination $zip
    $r = Invoke-Apply $zip (Sha $zip) $inst $null
    Check ($r.Code -eq 0) "A3 good package exits 0"
    Check ($r.Calls -match "stop force=True dir=$([regex]::Escape($inst))") "A3 stack stopped with -Force"
    $pkgRoot = "$inst.updates\staging\pkg\OpenRGB2-9.9.9-win64"
    Check ($r.Calls -match "update pkg=$([regex]::Escape($pkgRoot)) dir=$([regex]::Escape($inst))") "A3 package update script ran with root + install"
    $stopAt = $r.Calls.IndexOf("stop ")
    $updAt  = $r.Calls.IndexOf("update ")
    Check ($stopAt -ge 0 -and $updAt -gt $stopAt) "A3 stop before update"
    Check (-not (Test-Path -LiteralPath "$inst.updates\staging")) "A3 staging removed"
    Check (-not (Test-Path -LiteralPath $zip)) "A3 zip removed after success"
    Check (Test-Path -LiteralPath "$inst.updates\apply-update.log") "A3 log in the working folder"
    Check (-not (Test-Path -LiteralPath (Join-Path $inst "state"))) "A3 nothing written to state"

    # A4 update fails before changing anything
    $inst = New-FakeInstall "a4"
    $zip = New-FakeZip "a4" $true 1
    $r = Invoke-Apply $zip (Sha $zip) $inst $null
    Check ($r.Code -eq 1) "A4 failed update exits 1"
    Check (-not ($r.Calls -match "rollback")) "A4 no rollback when nothing changed"
    Check (Test-Path -LiteralPath $zip) "A4 zip kept for retry"

    # A5 staging inside the install
    $inst = New-FakeInstall "a5"
    $zip = New-FakeZip "a5" $true 0
    $r = Invoke-Apply $zip (Sha $zip) $inst (Join-Path $inst "stage")
    Check ($r.Code -eq 1) "A5 staging inside install refused"
    Check (-not ($r.Calls -match "stop|update")) "A5 nothing run"

    # A6 update fails part-way -> the package's rollback runs
    $inst = New-FakeInstall "a6"
    $zip = New-FakeZip "a6" $true 1 $true
    $r = Invoke-Apply $zip (Sha $zip) $inst $null
    Check ($r.Code -eq 1) "A6 failed update exits 1"
    Check ($r.Calls -match "rollback dir=$([regex]::Escape($inst))") "A6 rollback ran"
    Check ($r.Out -match "previous install was restored") "A6 reported as restored"

    # A7 success with the zip outside the working folder: zip kept
    $inst = New-FakeInstall "a7"
    $zip = New-FakeZip "a7" $true 0
    $r = Invoke-Apply $zip (Sha $zip) $inst $null
    Check ($r.Code -eq 0) "A7 exits 0"
    Check (Test-Path -LiteralPath $zip) "A7 foreign zip not deleted"
} finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}

if($script:Fails -gt 0) { Write-Host "FAILED: $script:Fails"; exit 1 }
Write-Host "PASS apply-update"
exit 0
