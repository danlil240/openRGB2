<#
.SYNOPSIS
    Install a downloaded OpenRGB2 release zip over this install (the
    in-app updater's elevated hand-off).

.DESCRIPTION
    Started by openrgb2-ui (UpdateController) after it downloaded a
    GitHub release zip and verified its SHA-256 against the release
    asset digest. The UI exits right after starting this script.

    Working folder: <InstallDir>.updates\ -- a sibling of the install,
    so under %ProgramFiles% it is admin-only by inheritance. The
    elevated UI downloads into it; this script stages and logs there
    too. Nothing elevated is written to a folder the user controls.

      1. copies the zip into <InstallDir>.updates\staging\ and
         RE-VERIFIES the SHA-256 on that copy (only the copy this
         script owns is trusted -- no swap after the check);
      2. extracts it there and finds the package root (the folder that
         holds manifest.json: the zip root or its single top folder);
      3. waits for this install's UI to exit, then stops the managed
         stack with the install's scripts\stop-openrgb2.ps1 -Force
         (verified own processes only);
      4. runs the NEW package's scripts\update-openrgb2.ps1 -PackageDir
         <root> -InstallDir <InstallDir>: manifest verification,
         profiles\local\ + state\ preserved, one-level .previous
         rollback, ACL hardening when elevated. If it fails part-way
         (its .update-in-progress.json marker is left), the package's
         rollback-openrgb2.ps1 restores the previous install;
      5. waits again for the old UI to be gone (an early failure can
         get here first), starts openrgb2-ui.exe again, removes the
         staging folder and, on success, the downloaded zip when it
         lives in the working folder.

    Log: <InstallDir>.updates\apply-update.log.

    Exit codes: 0 updated, 1 failure (install unchanged or rolled back;
    the log says which).

.EXAMPLE
    powershell -File scripts\apply-update.ps1 -ZipPath "C:\Program Files\OpenRGB2.updates\OpenRGB2-0.2.0-win64.zip" -Sha256 <hex> -InstallDir "C:\Program Files\OpenRGB2"
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)] [string]$ZipPath,
    [Parameter(Mandatory = $true)] [string]$Sha256,
    [Parameter(Mandatory = $true)] [string]$InstallDir,

    # Working folder (staging + log). Default: <InstallDir>.updates
    [string]$UpdatesRoot,

    # Where the zip is copied, verified and extracted. Default:
    # <UpdatesRoot>\staging
    [string]$StagingRoot,

    # Do not start the UI afterwards (offline tests).
    [switch]$NoRelaunch,

    # Seconds to wait for the UI to exit on its own before the stop
    # script's -Force path ends it.
    [int]$UiExitTimeoutSeconds = 20
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version 2.0

# Child PowerShells: this host's own binary (never a PATH lookup) with
# the system module path only.
$PsExe = Join-Path $PSHOME "powershell.exe"
$env:PSModulePath = Join-Path $PSHOME "Modules"

function Info([string]$msg) { Write-Host "  $msg" }
function Step([string]$msg) { Write-Host "==> $msg" }

function Same-Path([string]$a, [string]$b) {
    $a.TrimEnd('\').Equals($b.TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)
}

# Waits (bounded) until no openrgb2-ui.exe from THIS install runs.
function Wait-UiExit([string]$uiExe, [int]$seconds) {
    $deadline = (Get-Date).AddSeconds($seconds)
    while((Get-Date) -lt $deadline) {
        $ui = @(Get-Process -Name "openrgb2-ui" -ErrorAction SilentlyContinue |
                Where-Object { $_.Path -and (Same-Path $_.Path $uiExe) })
        if($ui.Count -eq 0) { return $true }
        Start-Sleep -Milliseconds 250
    }
    return $false
}

$InstallDir = [IO.Path]::GetFullPath($InstallDir.TrimEnd('\', '/'))
if(-not $UpdatesRoot) { $UpdatesRoot = "$InstallDir.updates" }
$UpdatesRoot = [IO.Path]::GetFullPath($UpdatesRoot.TrimEnd('\', '/'))
if(-not $StagingRoot) { $StagingRoot = Join-Path $UpdatesRoot "staging" }
$StagingRoot = [IO.Path]::GetFullPath($StagingRoot.TrimEnd('\', '/'))
$uiExe = Join-Path $InstallDir "openrgb2-ui.exe"

$transcript = $false
try {
    New-Item -ItemType Directory -Force -Path $UpdatesRoot | Out-Null
    Start-Transcript -LiteralPath (Join-Path $UpdatesRoot "apply-update.log") -Append | Out-Null
    $transcript = $true
} catch { }

$exitCode = 1
$updated  = $false
try {
    Step "OpenRGB2 apply-update $(Get-Date -Format o)"
    Info "zip:     $ZipPath"
    Info "install: $InstallDir"
    Info "staging: $StagingRoot"

    #-------------------------------------------------------------#
    # Preconditions                                               #
    #-------------------------------------------------------------#
    if($Sha256 -notmatch '^[0-9a-fA-F]{64}$') {
        throw "Sha256 must be 64 hex characters"
    }
    $Sha256 = $Sha256.ToLowerInvariant()
    if(-not (Test-Path -LiteralPath $ZipPath -PathType Leaf)) {
        throw "zip not found: $ZipPath"
    }
    if(-not (Test-Path -LiteralPath (Join-Path $InstallDir "openrgb2-engine.exe"))) {
        throw "not an OpenRGB2 install (no openrgb2-engine.exe): $InstallDir"
    }
    foreach($p in @($StagingRoot, $UpdatesRoot)) {
        if((Same-Path $p $InstallDir) -or
           $p.StartsWith("$InstallDir\", [StringComparison]::OrdinalIgnoreCase)) {
            throw "working folders must not be inside the install"
        }
    }

    #-------------------------------------------------------------#
    # 1. Copy into the staging folder and re-verify               #
    #-------------------------------------------------------------#
    Step "Verifying the package"
    if(Test-Path -LiteralPath $StagingRoot) {
        Remove-Item -LiteralPath $StagingRoot -Recurse -Force
    }
    New-Item -ItemType Directory -Force -Path $StagingRoot | Out-Null
    $zipCopy = Join-Path $StagingRoot "package.zip"
    Copy-Item -LiteralPath $ZipPath -Destination $zipCopy
    $got = (Get-FileHash -LiteralPath $zipCopy -Algorithm SHA256).Hash.ToLowerInvariant()
    if($got -ne $Sha256) {
        throw "SHA-256 mismatch: expected $Sha256, got $got -- package refused"
    }
    Info "SHA-256 ok ($got)"

    #-------------------------------------------------------------#
    # 2. Extract and find the package root                        #
    #-------------------------------------------------------------#
    Step "Extracting"
    $extract = Join-Path $StagingRoot "pkg"
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    # .NET 4.6.2+ refuses entries that escape the target (zip slip).
    [IO.Compression.ZipFile]::ExtractToDirectory($zipCopy, $extract)
    $pkgRoot = $null
    if(Test-Path -LiteralPath (Join-Path $extract "manifest.json")) {
        $pkgRoot = $extract
    } else {
        $dirs = @(Get-ChildItem -LiteralPath $extract -Directory)
        $files = @(Get-ChildItem -LiteralPath $extract -File)
        if($dirs.Count -eq 1 -and $files.Count -eq 0 -and
           (Test-Path -LiteralPath (Join-Path $dirs[0].FullName "manifest.json"))) {
            $pkgRoot = $dirs[0].FullName
        }
    }
    if(-not $pkgRoot) { throw "package has no manifest.json at its root" }
    $newUpdate = Join-Path $pkgRoot "scripts\update-openrgb2.ps1"
    if(-not (Test-Path -LiteralPath $newUpdate)) {
        throw "package has no scripts\update-openrgb2.ps1"
    }
    Info "package root: $pkgRoot"

    #-------------------------------------------------------------#
    # 3. Stop the running stack                                   #
    #-------------------------------------------------------------#
    Step "Stopping OpenRGB2"
    Wait-UiExit $uiExe $UiExitTimeoutSeconds | Out-Null
    $stop = Join-Path $InstallDir "scripts\stop-openrgb2.ps1"
    if(Test-Path -LiteralPath $stop) {
        & $PsExe -NoProfile -NonInteractive -ExecutionPolicy Bypass `
            -File $stop -InstallDir $InstallDir -Force
        if($LASTEXITCODE -ne 0) {
            throw "stop-openrgb2.ps1 failed (exit $LASTEXITCODE)"
        }
    } else {
        Info "no stop script in the install -- skipping"
    }

    #-------------------------------------------------------------#
    # 4. Update (the NEW package's own update script)             #
    #-------------------------------------------------------------#
    Step "Updating"
    & $PsExe -NoProfile -NonInteractive -ExecutionPolicy Bypass `
        -File $newUpdate -PackageDir $pkgRoot -InstallDir $InstallDir
    $updateExit = $LASTEXITCODE
    if($updateExit -ne 0) {
        $marker = Join-Path $InstallDir ".update-in-progress.json"
        $rollback = Join-Path $pkgRoot "scripts\rollback-openrgb2.ps1"
        if((Test-Path -LiteralPath $marker) -and (Test-Path -LiteralPath $rollback)) {
            Step "Update failed part-way (exit $updateExit) -- rolling back"
            & $PsExe -NoProfile -NonInteractive -ExecutionPolicy Bypass `
                -File $rollback -InstallDir $InstallDir
            if($LASTEXITCODE -eq 0) {
                throw "update-openrgb2.ps1 failed (exit $updateExit); the previous install was restored"
            }
            throw "update-openrgb2.ps1 failed (exit $updateExit) and rollback failed (exit $LASTEXITCODE) -- run scripts\rollback-openrgb2.ps1 elevated"
        }
        throw "update-openrgb2.ps1 failed (exit $updateExit) before changing the install"
    }
    $updated  = $true
    $exitCode = 0
    Step "Update applied"
} catch {
    Write-Host "ERROR: $($_.Exception.Message)"
} finally {
    #-------------------------------------------------------------#
    # 5. Clean up and start the UI again                          #
    #-------------------------------------------------------------#
    try {
        if(Test-Path -LiteralPath $StagingRoot) {
            Remove-Item -LiteralPath $StagingRoot -Recurse -Force
        }
    } catch { Write-Host "WARNING: could not remove $StagingRoot" }
    # Only ever delete a download inside our own working folder.
    if($updated -and (Same-Path ([IO.Path]::GetDirectoryName(
            [IO.Path]::GetFullPath($ZipPath))) $UpdatesRoot)) {
        try { Remove-Item -LiteralPath $ZipPath -Force } catch { }
    }
    if(-not $NoRelaunch -and (Test-Path -LiteralPath $uiExe)) {
        # An early failure gets here while the old UI may still be
        # closing; a new UI would hand off to it and exit.
        if(-not (Wait-UiExit $uiExe $UiExitTimeoutSeconds)) {
            Write-Host "WARNING: the previous UI is still running -- not starting another"
        } else {
            try {
                Start-Process -FilePath $uiExe -WorkingDirectory $InstallDir
                Info "UI restarted"
            } catch { Write-Host "WARNING: could not restart the UI: $($_.Exception.Message)" }
        }
    }
    if($transcript) { try { Stop-Transcript | Out-Null } catch { } }
}
exit $exitCode
