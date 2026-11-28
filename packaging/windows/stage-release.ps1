<#
.SYNOPSIS
    Stage the OpenRGB2 release package for Windows (Task 6.1).

.DESCRIPTION
    Reproducibly assembles the release tree under <OutDir>:

      <OutDir>/
        openrgb2-ui.exe        + windeployqt -qmldir output (Qt runtime + QML)
        openrgb2-engine.exe    Qt-free; MSVC CRT copied in
        openrgb2-ctl.exe       Qt-free; MSVC CRT copied in
        presets/devices|effects   bundled device/effect JSON library
        profiles/                 committed topology profiles (no unique IDs)
        backend/OpenRGB.exe    the PINNED vendored backend + windeployqt
                               output + non-Qt payloads (PawnIO, hidapi,
                               libusb, *.bin firmware blobs)
        licenses/              full license texts
        NOTICES.txt            license/provenance manifest
        scripts/*.ps1          managed lifecycle (Task 6.2): start /
                               stop / update / rollback
        OpenRGB2.cmd           double-click launcher -> scripts\start
        OpenRGB2.vbs + .ico    compatibility launcher and application icon
        INSTALL.md             install/startup/recovery guide
        manifest.json          source/build manifest (per-file SHA-256)

    After staging, a verification pass asserts required files are present
    and forbidden components are absent (old effect plugins, the
    WinRing0-based HardwareSync dependency, the L-Connect yuz.dll,
    debug Qt DLLs, backend user state).

    The backend binary is taken ONLY from the vendored fork's own build
    output (vendor/OpenRGB/"OpenRGB Windows 64-bit" or vendor/OpenRGB/release)
    -- never from an installed system OpenRGB.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File packaging\windows\stage-release.ps1

.EXAMPLE
    # Re-check an already staged tree
    powershell -File packaging\windows\stage-release.ps1 -VerifyOnly -OutDir build\package\OpenRGB2-0.1.0-win64

.EXAMPLE
    # Stage and Authenticode-sign every staged .exe via Azure Trusted
    # Signing (needs signtool 10.0.22621+, the Microsoft.Trusted.Signing
    # .Client NuGet dlib, and a signed-in Azure credential):
    powershell -File packaging\windows\stage-release.ps1 -Sign -SignMetadata .\trusted-signing.json
#>
[CmdletBinding()]
param(
    # CMake build tree that contains src/*/Release and tools/*/Release outputs.
    [string]$BuildDir,

    # Package output directory. Default: <build>\package\OpenRGB2-<version>-win64
    [string]$OutDir,

    # Build configuration of the inputs.
    [string]$Configuration = "Release",

    # Qt installation root (contains bin\windeployqt.exe).
    # Falls back to $env:OPENRGB2_QT_DIR, then the pinned toolchain path.
    [string]$QtDir,

    # Vendored backend deploy dir containing OpenRGB.exe + its payload.
    # Falls back to $env:OPENRGB2_BACKEND_DIR, then the bat recipe output,
    # then vendor/OpenRGB/release (mid-recipe state).
    [string]$BackendDeployDir,

    # MSVC redist CRT folder (contains vcruntime140.dll etc.).
    # Falls back to $env:OPENRGB2_VC_REDIST, then the newest
    # VC\Redist\MSVC\<ver>\x64\Microsoft.VC143.CRT under BuildTools.
    [Diagnostics.CodeAnalysis.SuppressMessageAttribute(
        'PSAvoidUsingPlainTextForPassword', 'VcRedistDir',
        Justification = 'Filesystem path, not a credential -- the rule heuristic matches "cred" inside "VcRedist".')]
    [string]$VcRedistDir,

    # Authenticode-sign every staged *.exe with Azure Trusted Signing
    # after staging, before hashing/verification (Smart App Control
    # blocks the unsigned local builds). Auth is whatever the dlib's
    # DefaultAzureCredential chain resolves -- `az login`, the
    # AZURE_* service-principal env vars, managed identity, etc.
    [switch]$Sign,

    # Trusted Signing metadata.json containing Endpoint,
    # CodeSigningAccountName and CertificateProfileName. Falls back to
    # $env:OPENRGB2_TS_METADATA; when neither is set it is synthesized
    # from -TsEndpoint/-TsAccount/-TsProfile (env: OPENRGB2_TS_*).
    [string]$SignMetadata,

    # Azure.CodeSigning.Dlib.dll from the Microsoft.Trusted.Signing.Client
    # NuGet package. Falls back to $env:OPENRGB2_TS_DLIB, then the newest
    # copy under the per-user NuGet cache.
    [string]$SignDlib,

    # signtool.exe path. Falls back to $env:OPENRGB2_SIGNTOOL, then the
    # newest Windows SDK copy under Windows Kits\10\bin (needs
    # 10.0.22621+ for the Trusted Signing dlib flow).
    [string]$SignTool,

    # Trusted Signing account fields -- only used to synthesize a
    # metadata.json when -SignMetadata/OPENRGB2_TS_METADATA is unset.
    # Endpoint example: https://wus2.codesigning.azure.net/
    [string]$TsEndpoint,
    [string]$TsAccount,
    [string]$TsProfile,

    # Skip re-staging; only verify an existing -OutDir. With -Sign this
    # asserts the staged .exe files carry a Valid signature instead of
    # signing anything.
    [switch]$VerifyOnly
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version 2.0

#--------------------------------------------------------------------#
# Resolve roots                                                       #
#--------------------------------------------------------------------#
$PkgDir   = Split-Path -Parent $MyInvocation.MyCommand.Path          # packaging/windows
$RepoRoot = (Resolve-Path (Join-Path $PkgDir "..\..")).Path

if(-not $BuildDir) { $BuildDir = Join-Path $RepoRoot "build" }
$BuildDir = (Resolve-Path $BuildDir).Path

# Version from the top-level CMakeLists (project(OpenRGB2 VERSION x.y.z)).
$cmakeTop = Get-Content (Join-Path $RepoRoot "CMakeLists.txt") -Raw
$version  = "0.0.0"
if($cmakeTop -match "project\s*\(\s*OpenRGB2\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)") {
    $version = $Matches[1]
}

if(-not $OutDir) {
    $OutDir = Join-Path $BuildDir "package\OpenRGB2-$version-win64"
}
# Full path from here on: the manifest's relative paths are computed
# with $OutDir.Length against Get-ChildItem's FullName, so a relative
# -OutDir would corrupt every entry. This resolves against the
# PowerShell location (not the process cwd) and works before the
# directory exists.
$OutDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutDir).TrimEnd('\','/')

if(-not $QtDir) {
    if($env:OPENRGB2_QT_DIR) { $QtDir = $env:OPENRGB2_QT_DIR }
    else                   { $QtDir = "C:\Qt\6.8.3\msvc2022_64" }
}
$windeployqt = Join-Path $QtDir "bin\windeployqt.exe"

if(-not $BackendDeployDir) {
    if($env:OPENRGB2_BACKEND_DIR) {
        $BackendDeployDir = $env:OPENRGB2_BACKEND_DIR
    } else {
        $BackendDeployDir = Join-Path $RepoRoot "vendor\OpenRGB\OpenRGB Windows 64-bit"
        if(-not (Test-Path (Join-Path $BackendDeployDir "OpenRGB.exe"))) {
            $BackendDeployDir = Join-Path $RepoRoot "vendor\OpenRGB\release"
        }
    }
}

if(-not $VcRedistDir) {
    if($env:OPENRGB2_VC_REDIST) {
        $VcRedistDir = $env:OPENRGB2_VC_REDIST
    } else {
        $redistRoot = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Redist\MSVC"
        $newest = Get-ChildItem $redistRoot -Directory -ErrorAction SilentlyContinue |
                  Where-Object { $_.Name -match '^\d+\.\d+' } |
                  Sort-Object { [version]($_.Name -replace '[^0-9\.]','') } -Descending |
                  Select-Object -First 1
        if($newest) {
            $VcRedistDir = Join-Path $newest.FullName "x64\Microsoft.VC143.CRT"
        }
    }
}

#--------------------------------------------------------------------#
# Small helpers                                                       #
#--------------------------------------------------------------------#
function Fail([string]$msg) {
    Write-Host "ERROR: $msg" -ForegroundColor Red
    if($script:UserStateHolding -and (Test-Path -LiteralPath $script:UserStateHolding)) {
        Write-Host ("  the package's user state (state\, profiles\local\) is kept " +
            "in $script:UserStateHolding -- the next successful staging run " +
            "puts it back") -ForegroundColor Yellow
    }
    exit 1
}
function Info([string]$msg) { Write-Host "  $msg" }
function Step([string]$msg) { Write-Host "==> $msg" -ForegroundColor Cyan }

function Require([string]$path, [string]$what) {
    if(-not (Test-Path $path)) { Fail "$what not found: $path" }
    return (Resolve-Path $path).Path
}

function Copy-Tree([string]$src, [string]$dst) {
    New-Item -ItemType Directory -Force -Path $dst | Out-Null
    Copy-Item -Recurse -Force -Path (Join-Path $src "*") -Destination $dst
}

# Scrub private path prefixes before they land in the shipped
# manifest.json: repo-local paths become <repo>-relative and anything
# under the build user's profile collapses to <profile>, so the package
# never leaks a local username (same redaction class as the docs pass).
function ConvertTo-ManifestPath([string]$p) {
    if(-not $p) { return $p }
    $norm = $p -replace '/','\'
    if($norm.StartsWith($RepoRoot, [StringComparison]::OrdinalIgnoreCase)) {
        return ('<repo>' + $norm.Substring($RepoRoot.Length))
    }
    $prof = [Environment]::GetFolderPath('UserProfile')
    if($prof -and $norm.StartsWith($prof, [StringComparison]::OrdinalIgnoreCase)) {
        return ('<profile>' + $norm.Substring($prof.Length))
    }
    return $norm
}

# The vendored backend's pin as the provenance record states it
# (vendor/provenance/MANIFEST.md, row "OpenRGB submodule (backend)":
# fork commit + branch). It used to be a string literal here that
# could silently drift from the record (audit P-14); a record without
# that row is an error, never a default.
function Get-BackendPin([string]$Root) {
    $md = Join-Path $Root "vendor\provenance\MANIFEST.md"
    if(-not (Test-Path -LiteralPath $md)) { throw "provenance record not found: $md" }
    $row = [regex]::Match((Get-Content -Raw -LiteralPath $md),
                          '(?m)^\|\s*OpenRGB submodule \(backend\)\s*\|.*$')
    $sha = if($row.Success) { [regex]::Match($row.Value, '\b[0-9a-f]{40}\b') } else { $null }
    $branch = if($row.Success) { [regex]::Match($row.Value, 'branch\s+`([^`]+)`') } else { $null }
    if(-not $sha -or -not $sha.Success -or -not $branch.Success) {
        throw "$md has no 'OpenRGB submodule (backend)' row with a 40-hex commit and a branch"
    }
    return "vendor/OpenRGB @ $($sha.Value) ($($branch.Groups[1].Value); see vendor/provenance/MANIFEST.md)"
}

#--------------------------------------------------------------------#
# Re-staging over a package that was RUN IN PLACE (audit P-2)         #
#--------------------------------------------------------------------#
# Running a staged package (OpenRGB2.cmd straight from build\package)
# writes user state INTO it: state\ (backend config, run file, logs)
# and profiles\local\ (the engine profile, workspaces). Re-staging
# used to Remove-Item the whole tree, deleting both. Now:
#  * the wipe is refused unless the directory is recognisably a
#    staged package -- manifest.json, or the marker of a staging run
#    that did not finish -- or is empty: a mistyped -OutDir is never
#    deleted;
#  * the two user-state folders move to the sibling holding dir
#    "<OutDir>.user-state" before the wipe and move back only after
#    manifest.json is written, so they are never staged, hashed or
#    verified as package content (the exclusion asserts below still
#    hold). A failed run leaves them in the holding dir (Fail says
#    where); the next run keeps them there and restores them.
$UserStateDirs = @("state", "profiles\local")
$StagingMarker = ".staging-incomplete"
$script:UserStateHolding = $null

# $null when $Dir may be wiped and re-staged, else why not.
function Test-RestageableDir([string]$Dir) {
    if(Test-Path -LiteralPath (Join-Path $Dir "manifest.json")) { return $null }
    if(Test-Path -LiteralPath (Join-Path $Dir $StagingMarker)) { return $null }
    if(-not (Get-ChildItem -LiteralPath $Dir -Force | Select-Object -First 1)) { return $null }
    return "it has no manifest.json, so it is not a staged OpenRGB2 package"
}

# Moves the user-state folders of $Dir into $Holding. A folder already
# held by an earlier failed run stays where it is; one present in BOTH
# places is ambiguous and throws before anything moves.
function Save-PackageUserState([string]$Dir, [string]$Holding) {
    foreach($rel in $UserStateDirs) {
        if((Test-Path -LiteralPath (Join-Path $Dir $rel)) -and
           (Test-Path -LiteralPath (Join-Path $Holding $rel))) {
            throw ("both $(Join-Path $Dir $rel) and $(Join-Path $Holding $rel) " +
                   "exist -- keep one of them, then re-run")
        }
    }
    $moved = @()
    foreach($rel in $UserStateDirs) {
        $src = Join-Path $Dir $rel
        if(-not (Test-Path -LiteralPath $src)) { continue }
        $dst = Join-Path $Holding $rel
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dst) | Out-Null
        Move-Item -LiteralPath $src -Destination $dst
        $moved += $rel
    }
    return ,$moved
}

# Moves held user-state folders back into $Dir, then drops the holding
# dir once nothing is left in it.
function Restore-PackageUserState([string]$Dir, [string]$Holding) {
    $restored = @()
    if(-not (Test-Path -LiteralPath $Holding)) { return ,$restored }
    foreach($rel in $UserStateDirs) {
        $src = Join-Path $Holding $rel
        if(-not (Test-Path -LiteralPath $src)) { continue }
        $dst = Join-Path $Dir $rel
        if(Test-Path -LiteralPath $dst) {
            throw "$dst exists in the freshly staged package -- $src was left in place"
        }
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dst) | Out-Null
        Move-Item -LiteralPath $src -Destination $dst
        $restored += $rel
    }
    if(-not (Get-ChildItem -LiteralPath $Holding -Recurse -File -Force |
             Select-Object -First 1)) {
        Remove-Item -LiteralPath $Holding -Recurse -Force
    }
    return ,$restored
}

#--------------------------------------------------------------------#
# Input binaries                                                      #
#--------------------------------------------------------------------#
$uiExe     = Join-Path $BuildDir "src\ui\$Configuration\openrgb2-ui.exe"
$engineExe = Join-Path $BuildDir "src\engine\$Configuration\openrgb2-engine.exe"
$ctlExe    = Join-Path $BuildDir "tools\engine_ctl\$Configuration\openrgb2-ctl.exe"
$backendExe = Join-Path $BackendDeployDir "OpenRGB.exe"

if(-not $VerifyOnly) {
    Require $uiExe     "UI executable (build it: cmake --build build --config $Configuration)" | Out-Null
    Require $engineExe "engine executable" | Out-Null
    Require $ctlExe    "openrgb2-ctl executable" | Out-Null
    Require $backendExe "pinned vendored backend (build: vendor\OpenRGB\scripts\build-windows.bat)" | Out-Null
    Require $windeployqt "windeployqt (QtDir '$QtDir')" | Out-Null
    if(-not $VcRedistDir -or -not (Test-Path (Join-Path $VcRedistDir "vcruntime140.dll"))) {
        Fail "MSVC redist CRT not found (set -VcRedistDir or OPENRGB2_VC_REDIST)"
    }
    Require (Join-Path $RepoRoot "src\core\presets\devices") "bundled device presets" | Out-Null
    Require (Join-Path $RepoRoot "src\core\presets\effects") "bundled effect presets" | Out-Null
    Require (Join-Path $PkgDir "NOTICES.txt") "notices manifest source" | Out-Null
    Require (Join-Path $PkgDir "licenses")    "license texts" | Out-Null
    foreach($s in @("start-openrgb2.ps1","start-openrgb2-gui.ps1",
                    "startup-task.ps1",
                    "stop-openrgb2.ps1","update-openrgb2.ps1",
                    "rollback-openrgb2.ps1","create-desktop-shortcut.ps1",
                    "OpenRGB2.cmd","OpenRGB2.vbs","OpenRGB2.ico",
                    "install-recovery.md","RELEASE.md")) {
        Require (Join-Path $PkgDir $s) "managed-lifecycle file $s" | Out-Null
    }
    try { $backendPin = Get-BackendPin $RepoRoot }
    catch { Fail "backend pin: $($_.Exception.Message)" }

    Step "Staging OpenRGB2 $version -> $OutDir"
    $holding = "$OutDir.user-state"
    if(Test-Path -LiteralPath $holding) { $script:UserStateHolding = $holding }
    if(Test-Path $OutDir) {
        $notPackage = Test-RestageableDir $OutDir
        if($notPackage) {
            Fail ("refusing to delete ${OutDir}: $notPackage. Pass a new " +
                  "or empty -OutDir, or remove that directory yourself.")
        }
        # A running staged stack holds its payload DLLs locked -- refuse
        # the wipe with a pointer at the managed stop instead of dying
        # mid-delete on UnauthorizedAccess. Two signals, both scoped to
        # THIS package dir (a stack running from an install elsewhere,
        # or a stock OpenRGB anywhere, must not block staging):
        #  * a process whose image path is under $OutDir;
        #  * a staged .exe that cannot be opened for exclusive write --
        #    a loaded image holds a sharing lock at any integrity
        #    level, so this also catches an ELEVATED stack whose image
        #    path a non-elevated Get-Process cannot read.
        $outFull  = $OutDir
        $locking  = @(Get-Process -ErrorAction SilentlyContinue | Where-Object {
            try { $_.Path -and $_.Path.StartsWith($outFull + '\',
                    [StringComparison]::OrdinalIgnoreCase) }
            catch { $false }
        } | ForEach-Object { "$($_.ProcessName)#$($_.Id)" })
        foreach($exe in @(Get-ChildItem -LiteralPath $outFull -Recurse -File `
                              -Filter *.exe -ErrorAction SilentlyContinue)) {
            try {
                $fs = [IO.File]::Open($exe.FullName, [IO.FileMode]::Open,
                    [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
                $fs.Dispose()
            } catch [UnauthorizedAccessException] {
                # read-only/protected file -- not a running image
            } catch {
                $locking += "$($exe.FullName.Substring($outFull.Length + 1)) (in use)"
            }
        }
        if($locking.Count -gt 0) {
            # Name-only hints: same-named processes whose image path is
            # unreadable here (elevated) may be what holds the lock.
            $hidden = @(Get-Process -Name "openrgb2-engine","openrgb2-ui",
                          "openrgb2-ctl","OpenRGB" -ErrorAction SilentlyContinue |
                Where-Object { $img = $null; try { $img = $_.Path } catch { }; -not $img } |
                ForEach-Object { "$($_.ProcessName)#$($_.Id)" })
            $hint = if($hidden.Count -gt 0) {
                        " -- possibly the elevated $($hidden -join ', ') " +
                        "(their image path is unreadable from this shell)"
                    } else { "" }
            Fail ("staged binaries are still running (" + ($locking -join ', ') +
                  ")$hint -- stop them first: scripts\stop-openrgb2.ps1 " +
                  "(elevated instances need an elevated shell)")
        }
        # A package that was run in place holds user state: set it
        # aside BEFORE the wipe (moves within the volume; refusal here
        # deletes nothing).
        try { $held = Save-PackageUserState $OutDir $holding }
        catch { Fail "could not set the package's user state aside: $($_.Exception.Message) -- nothing was deleted" }
        if($held.Count -gt 0) {
            $script:UserStateHolding = $holding
            Info "user state of the run-in-place package set aside ($($held -join ', ')) -> $holding"
        }
        # Retry past transient locks (AV/indexer), then give up cleanly.
        $wiped = $false
        foreach($try_ in 1..3) {
            try { Remove-Item -Recurse -Force $OutDir -ErrorAction Stop; $wiped = $true; break }
            catch { Start-Sleep -Seconds 2 }
        }
        if(-not $wiped) {
            Fail "could not clear $OutDir -- a process still holds a file/dir handle inside it (check for an elevated OpenRGB2 stack or a shell parked in that directory)"
        }
    }
    New-Item -ItemType Directory -Force -Path $OutDir          | Out-Null
    # Until manifest.json exists this marks the tree as a staging run
    # in progress, so a failed run can still be re-staged.
    Set-Content -Encoding ASCII -LiteralPath (Join-Path $OutDir $StagingMarker) `
        "stage-release.ps1 run in progress (no manifest.json yet)"
    New-Item -ItemType Directory -Force -Path (Join-Path $OutDir "backend") | Out-Null

    #--------------------------------------------------------------#
    # Application binaries                                          #
    #--------------------------------------------------------------#
    Copy-Item $uiExe     (Join-Path $OutDir "openrgb2-ui.exe")
    Copy-Item $engineExe (Join-Path $OutDir "openrgb2-engine.exe")
    Copy-Item $ctlExe    (Join-Path $OutDir "openrgb2-ctl.exe")
    Info "application executables copied"

    #--------------------------------------------------------------#
    # Qt runtime for the UI (windeployqt scans ui/*.qml imports)    #
    #--------------------------------------------------------------#
    & $windeployqt --release `
        --qmldir (Join-Path $RepoRoot "ui") `
        --no-translations --no-system-d3d-compiler `
        --no-compiler-runtime --no-opengl-sw --no-network `
        (Join-Path $OutDir "openrgb2-ui.exe") | Out-Null
    if($LASTEXITCODE -ne 0) { Fail "windeployqt failed for openrgb2-ui.exe" }
    # --no-network skips Qt6Network.dll, but Qt6Qml/Qt6Quick STATICALLY
    # import it -- without this copy the staged UI dies at loader init
    # (0xC0000135, "Qt6Network.dll was not found"). Shipping the lib
    # adds no listener surface by itself.
    Copy-Item (Require (Join-Path $QtDir "bin\Qt6Network.dll") "Qt6Network.dll") $OutDir
    # The update check (UpdateController) talks HTTPS to the GitHub
    # releases API. --no-network also drops Qt's TLS plugins; ship
    # only the Schannel one (Windows' own TLS stack, no OpenSSL).
    $tlsPlugin = Join-Path $QtDir "plugins\tls\qschannelbackend.dll"
    if(Test-Path $tlsPlugin) {
        New-Item -ItemType Directory -Force -Path (Join-Path $OutDir "tls") | Out-Null
        Copy-Item $tlsPlugin (Join-Path $OutDir "tls")
    } else {
        Write-Warning "Qt Schannel TLS plugin not found ($tlsPlugin) -- the update check cannot reach GitHub"
    }
    Info "Qt runtime + QML modules deployed for UI (+Qt6Network.dll, tls\qschannelbackend.dll)"

    #--------------------------------------------------------------#
    # MSVC CRT runtime (engine/ctl have no windeployqt step)        #
    #--------------------------------------------------------------#
    Copy-Item (Join-Path $VcRedistDir "*.dll") $OutDir
    Copy-Item (Join-Path $VcRedistDir "*.dll") (Join-Path $OutDir "backend")
    Info "MSVC CRT runtime copied (root + backend/)"

    #--------------------------------------------------------------#
    # Pinned vendored backend                                       #
    #--------------------------------------------------------------#
    $backendDir = Join-Path $OutDir "backend"
    Copy-Item $backendExe (Join-Path $backendDir "OpenRGB.exe")

    # Fresh Qt deployment matching the backend's own recipe
    # (vendor/OpenRGB/scripts/build-windows.bat windeployqt flags).
    & $windeployqt --release --no-patchqt --no-quick-import `
        --no-translations --no-system-d3d-compiler `
        --no-compiler-runtime --no-opengl-sw --no-network `
        (Join-Path $backendDir "OpenRGB.exe") | Out-Null
    if($LASTEXITCODE -ne 0) { Fail "windeployqt failed for OpenRGB.exe" }

    # The recipe's manual extras (kept for parity with the pinned tree).
    foreach($dll in @("Qt6Core5Compat.dll", "Qt6OpenGL.dll", "Qt6Svg.dll")) {
        $src = Join-Path $QtDir "bin\$dll"
        $dst = Join-Path $backendDir $dll
        if((Test-Path $src) -and -not (Test-Path $dst)) { Copy-Item $src $dst }
    }

    # Non-Qt payloads pinned in the vendored deploy dir: hardware-access
    # DLLs and PawnIO firmware modules (*.bin). Top-level only --
    # Qt plugin subdirs are re-created by windeployqt above.
    $nonQt = Get-ChildItem $BackendDeployDir -File |
        Where-Object {
            ($_.Extension -eq ".bin") -or
            ($_.Extension -eq ".dll" -and $_.Name -notmatch "^Qt6")
        }
    foreach($f in $nonQt) { Copy-Item $f.FullName $backendDir }
    Info "pinned backend staged from $BackendDeployDir"

    #--------------------------------------------------------------#
    # Bundled preset library + committed profiles                   #
    #--------------------------------------------------------------#
    Copy-Tree (Join-Path $RepoRoot "src\core\presets") (Join-Path $OutDir "presets")
    foreach($p in @("devices", "effects")) {   # drop build-system sources
        Remove-Item -Force -ErrorAction SilentlyContinue `
            (Join-Path $OutDir "presets\$p\*.cpp"), (Join-Path $OutDir "presets\$p\*.h")
    }
    Remove-Item -Force -ErrorAction SilentlyContinue `
        (Join-Path $OutDir "presets\*.cpp"), (Join-Path $OutDir "presets\*.h")
    # Stage committed topology profiles whenever the dir holds at
    # least one *.json -- not keyed on a specific filename, so a
    # profile rename can't silently drop them.
    $profilesSrc  = Join-Path $RepoRoot "profiles"
    $profileFiles = @(Get-ChildItem $profilesSrc -Filter *.json -File -ErrorAction SilentlyContinue)
    if($profileFiles.Count -ge 1) {
        Copy-Tree $profilesSrc (Join-Path $OutDir "profiles")
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue (Join-Path $OutDir "profiles\local")
        Info "preset library + committed profiles staged ($($profileFiles.Count) profile(s))"
    } else {
        Write-Host "WARNING: no committed profiles under $profilesSrc -- package ships without profiles/" -ForegroundColor Yellow
        Info "preset library staged"
    }

    #--------------------------------------------------------------#
    # Notices + licenses                                            #
    #--------------------------------------------------------------#
    Copy-Item (Join-Path $PkgDir "NOTICES.txt") $OutDir
    Copy-Tree (Join-Path $PkgDir "licenses") (Join-Path $OutDir "licenses")
    Info "NOTICES.txt + license texts staged"

    #--------------------------------------------------------------#
    # Managed lifecycle (Task 6.2): startup/stop/update/rollback    #
    # scripts under scripts/, the double-click launcher at the      #
    # root, and the install/recovery guide as INSTALL.md.           #
    #--------------------------------------------------------------#
    New-Item -ItemType Directory -Force -Path (Join-Path $OutDir "scripts") | Out-Null
    foreach($s in @("start-openrgb2.ps1","start-openrgb2-gui.ps1",
                    "startup-task.ps1",
                    "stop-openrgb2.ps1","update-openrgb2.ps1",
                    "rollback-openrgb2.ps1","create-desktop-shortcut.ps1",
                    "apply-update.ps1")) {
        Copy-Item (Join-Path $PkgDir $s) (Join-Path $OutDir "scripts")
    }
    Copy-Item (Join-Path $PkgDir "OpenRGB2.cmd") $OutDir
    Copy-Item (Join-Path $PkgDir "OpenRGB2.vbs") $OutDir
    Copy-Item (Join-Path $PkgDir "OpenRGB2.ico") $OutDir
    Copy-Item (Join-Path $PkgDir "install-recovery.md") `
              (Join-Path $OutDir "INSTALL.md")
    Copy-Item (Join-Path $PkgDir "RELEASE.md") $OutDir
    Info "managed-lifecycle scripts + INSTALL.md staged"

    #--------------------------------------------------------------#
    # Authenticode signing (Azure Trusted Signing)                  #
    #                                                              #
    # Runs AFTER all binaries are staged and BEFORE the manifest is #
    # collected, so the shipped SHA-256s describe the signed files. #
    # Smart App Control has no exclusion list and blocks the        #
    # unsigned local builds on sight (CodeIntegrity 3077/3118); a   #
    # valid Authenticode signature is the only per-file pass it     #
    # honors.                                                      #
    #--------------------------------------------------------------#
    $signedRel = @()
    if($Sign) {
        Step "Signing staged executables via Azure Trusted Signing"

        if(-not $SignTool -and $env:OPENRGB2_SIGNTOOL) { $SignTool = $env:OPENRGB2_SIGNTOOL }
        if(-not $SignTool) {
            $kitsBin = "C:\Program Files (x86)\Windows Kits\10\bin"
            $newestKit = Get-ChildItem $kitsBin -Directory -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -match '^\d+\.\d+\.\d+\.\d+$' -and
                               (Test-Path (Join-Path $_.FullName "x64\signtool.exe")) } |
                Sort-Object { [version]$_.Name } -Descending |
                Select-Object -First 1
            if($newestKit) { $SignTool = Join-Path $newestKit.FullName "x64\signtool.exe" }
        }
        if(-not $SignTool) {
            Fail "signtool.exe not found (needs Windows SDK 10.0.22621+; set -SignTool or OPENRGB2_SIGNTOOL)"
        }
        $SignTool = (Require $SignTool "signtool.exe")

        if(-not $SignDlib -and $env:OPENRGB2_TS_DLIB) { $SignDlib = $env:OPENRGB2_TS_DLIB }
        if(-not $SignDlib) {
            $pkgRoot = Join-Path $env:USERPROFILE ".nuget\packages\microsoft.trusted.signing.client"
            $newestPkg = Get-ChildItem $pkgRoot -Directory -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -match '^\d+\.\d+' } |
                Sort-Object { [version]($_.Name -replace '[^0-9\.]','') } -Descending |
                Select-Object -First 1
            if($newestPkg) {
                $cand = Join-Path $newestPkg.FullName "bin\x64\Azure.CodeSigning.Dlib.dll"
                if(Test-Path $cand) { $SignDlib = $cand }
            }
        }
        if(-not $SignDlib) {
            Fail "Azure.CodeSigning.Dlib.dll not found (nuget install Microsoft.Trusted.Signing.Client, or set -SignDlib / OPENRGB2_TS_DLIB)"
        }
        $SignDlib = (Require $SignDlib "Trusted Signing dlib")

        # Metadata json: an explicit file wins; otherwise synthesize
        # one from the three account fields (params or env).
        if(-not $SignMetadata -and $env:OPENRGB2_TS_METADATA) {
            $SignMetadata = $env:OPENRGB2_TS_METADATA
        }
        if($SignMetadata) {
            $metaPath = (Require $SignMetadata "Trusted Signing metadata json")
        } else {
            if(-not $TsEndpoint) { $TsEndpoint = $env:OPENRGB2_TS_ENDPOINT }
            if(-not $TsAccount)  { $TsAccount  = $env:OPENRGB2_TS_ACCOUNT }
            if(-not $TsProfile)  { $TsProfile  = $env:OPENRGB2_TS_PROFILE }
            if(-not ($TsEndpoint -and $TsAccount -and $TsProfile)) {
                Fail "no Trusted Signing metadata: pass -SignMetadata/OPENRGB2_TS_METADATA or -TsEndpoint+-TsAccount+-TsProfile (OPENRGB2_TS_ENDPOINT/_ACCOUNT/_PROFILE)"
            }
            $metaPath = Join-Path $BuildDir "openrgb2-ts-metadata.json"
            [ordered]@{
                Endpoint               = $TsEndpoint
                CodeSigningAccountName = $TsAccount
                CertificateProfileName = $TsProfile
            } | ConvertTo-Json | Set-Content -Encoding UTF8 $metaPath
        }

        foreach($exe in (Get-ChildItem $OutDir -Recurse -File -Filter *.exe)) {
            & $SignTool sign /fd SHA256 `
                /tr http://timestamp.acs.microsoft.com /td SHA256 `
                /dlib $SignDlib /dmdf $metaPath $exe.FullName
            if($LASTEXITCODE -ne 0) {
                Fail "signtool failed for $($exe.Name) (exit $LASTEXITCODE) -- check Azure credential (az login / AZURE_* env) and the Trusted Signing metadata"
            }
            $signedRel += ($exe.FullName.Substring($OutDir.Length).TrimStart('\','/') -replace '\\','/')
        }
        Info "signed $($signedRel.Count) executable(s): $($signedRel -join ', ')"
    }

    #--------------------------------------------------------------#
    # Source/build manifest -- collected now, but only WRITTEN after #
    # the verification pass below succeeds, so a failed package can  #
    # never carry an "exclusions_verified" claim.                    #
    #--------------------------------------------------------------#
    $gitRev = ""
    $gitDirty = $null
    try { $gitRev = (& git -C $RepoRoot rev-parse HEAD 2>$null).Trim() } catch {}
    if($gitRev) {
        # The revision alone does not describe a build from a modified
        # tree: record whether tracked files differed from HEAD.
        try {
            $st = @(& git -C $RepoRoot status --porcelain --untracked-files=no 2>$null)
            if($LASTEXITCODE -eq 0) { $gitDirty = ($st.Count -gt 0) }
        } catch {}
    }

    $files = @()
    Get-ChildItem $OutDir -Recurse -File |
        Where-Object { $_.Name -ne "manifest.json" -and $_.Name -ne $StagingMarker } |
        ForEach-Object {
            $rel = ($_.FullName.Substring($OutDir.Length).TrimStart('\','/') -replace '\\','/')
            $origin =
                if($rel -like "backend/Qt6*" -or $rel -match "^backend/(platforms|styles|imageformats|iconengines)/") {
                    "qt-runtime" }
                elseif($_.Name -match "^(vcruntime|msvcp|concrt|vccorlib)") {
                    "msvc-crt" }
                elseif($rel -like "backend/*")      { "vendored-backend" }
                elseif($rel -like "presets/*")      { "src/core/presets" }
                elseif($rel -like "profiles/*")     { "profiles" }
                elseif($rel -like "licenses/*")     { "packaging/windows/licenses" }
                elseif($rel -like "scripts/*")      { "packaging/windows" }
                elseif($rel -eq "OpenRGB2.ico")  { "packaging/windows/OpenRGB2.ico" }
                elseif($rel -eq "NOTICES.txt" -or $rel -eq "OpenRGB2.cmd" -or
                       $rel -eq "OpenRGB2.vbs" -or
                       $rel -eq "INSTALL.md" -or $rel -eq "RELEASE.md") {
                                                       "packaging/windows" }
                elseif($_.Name -like "Qt6*.dll" -or
                       $_.FullName -match "platforms|styles|imageformats|iconengines|qml|qmltooling|translations|tls|generic|networkinformation") {
                    "qt-runtime" }
                else { "app-build" }
            $files += [ordered]@{
                path   = $rel
                sha256 = (Get-FileHash -Algorithm SHA256 $_.FullName).Hash.ToLower()
                bytes  = $_.Length
                origin = $origin
                signed = [bool]($signedRel -contains $rel)
            }
        }

    $manifest = [ordered]@{
        package      = "OpenRGB2"
        version      = $version
        platform     = "windows-x64"
        generated_utc = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
        source = [ordered]@{
            repository   = "openRGB2"
            revision     = $gitRev
            revision_dirty = $gitDirty
            build_dir    = ConvertTo-ManifestPath $BuildDir
            configuration= $Configuration
            qt_dir       = ConvertTo-ManifestPath $QtDir
            backend_dir  = ConvertTo-ManifestPath $BackendDeployDir
            backend_pin  = $backendPin
            vc_redist    = ConvertTo-ManifestPath $VcRedistDir
        }
        exclusions_verified = @(
            "old effect plugins (plugins/ dirs, *EffectPlugin*)",
            "WinRing0-based HardwareSync dependency",
            "installed L-Connect yuz.dll"
        )
        files = $files
    }
    if($Sign) {
        $manifest.signing = [ordered]@{
            provider = "azure-trusted-signing"
            signtool = ConvertTo-ManifestPath $SignTool
            files    = $signedRel
        }
    }
    Info "manifest content collected ($($files.Count) files) -- written after verification"
}

#--------------------------------------------------------------------#
# Verification (always runs -- this is the exclusion assert)          #
#--------------------------------------------------------------------#
Step "Verifying package at $OutDir"
if(-not (Test-Path $OutDir)) { Fail "package dir does not exist" }

$required = @(
    "openrgb2-ui.exe",
    "openrgb2-engine.exe",
    "openrgb2-ctl.exe",
    "Qt6Core.dll",
    "Qt6Network.dll",
    "Qt6QuickControls2.dll",
    "platforms\qwindows.dll",
    "backend\OpenRGB.exe",
    "backend\Qt6Widgets.dll",
    "backend\platforms\qwindows.dll",
    "backend\libusb-1.0.dll",
    "backend\hidapi-hotplug.dll",
    "backend\PawnIOLib.dll",
    "presets\devices",
    "presets\effects",
    "NOTICES.txt",
    "licenses",
    "scripts\start-openrgb2.ps1",
    "scripts\start-openrgb2-gui.ps1",
    "scripts\startup-task.ps1",
    "scripts\stop-openrgb2.ps1",
    "scripts\update-openrgb2.ps1",
    "scripts\rollback-openrgb2.ps1",
    "scripts\create-desktop-shortcut.ps1",
    "scripts\apply-update.ps1",
    "OpenRGB2.cmd",
    "OpenRGB2.vbs",
    "OpenRGB2.ico",
    "INSTALL.md",
    "RELEASE.md"
)
# manifest.json is only written AFTER this verification passes (see
# below); when re-checking an existing tree it must already be there.
if($VerifyOnly) { $required += "manifest.json" }
$missing = @()
foreach($r in $required) {
    if(-not (Test-Path (Join-Path $OutDir $r))) { $missing += $r }
}
if($missing.Count -gt 0) {
    Fail "missing required package files: $($missing -join ', ')"
}

# QML modules must have been deployed for the UI's QtQuick imports.
if(-not (Test-Path (Join-Path $OutDir "qml"))) {
    Fail "qml/ module directory missing -- windeployqt -qmldir did not run?"
}
# Task 8 viewport: a Quick3D build must deploy BOTH the runtime DLL
# and the qml\QtQuick3D module tree -- a half-deployed Quick3D fails
# the Layout page's viewport Loader at runtime. When the staging kit
# carries Quick3D (QtDir\bin\Qt6Quick3D.dll) it is required outright:
# the full-Studio package must include it.
$q3dDll = Test-Path (Join-Path $OutDir "Qt6Quick3D.dll")
$q3dQml = Test-Path (Join-Path $OutDir "qml\QtQuick3D")
if(Test-Path (Join-Path $QtDir "bin\Qt6Quick3D.dll")) {
    if(-not $q3dDll) {
        Fail "Qt6Quick3D.dll missing -- windeployqt did not pick up the viewport's QtQuick3D import"
    }
    if(-not $q3dQml) {
        Fail "qml\QtQuick3D module tree missing -- the 3D viewport cannot load"
    }
} elseif($q3dDll -xor $q3dQml) {
    Fail "Quick3D half-deployed (Qt6Quick3D.dll=$q3dDll qml\QtQuick3D=$q3dQml)"
}
if((Get-ChildItem (Join-Path $OutDir "presets\devices") -Filter *.json).Count -eq 0) {
    Fail "presets/devices is empty"
}
if((Get-ChildItem (Join-Path $OutDir "presets\effects") -Filter *.json).Count -eq 0) {
    Fail "presets/effects is empty"
}

# Forbidden components -- the plan's explicit exclusions.
$all = Get-ChildItem $OutDir -Recurse -Force
$forbidden = @()

# 1. Old effect plugins: any plugins/ directory (OpenRGB's plugin
#    loader location) or plugin DLLs outside Qt's qml/ tree (Qt's own
#    QML plugin DLLs such as effectsplugin.dll legitimately live under
#    qml\ only). Also the app-side plugin names outright.
$forbidden += $all | Where-Object {
    $_.PSIsContainer -and $_.Name -match '^(plugins|OpenRGBPlugins?)$'
}
$qtPluginDirs = '\\(qml|qmltooling|generic|platforminputcontexts|' +
                'platforms|imageformats|iconengines|styles|tls|' +
                'networkinformation|scenegraph|multimedia|sqldrivers)\\'
$forbidden += $all | Where-Object {
    -not $_.PSIsContainer -and
    $_.Name -match '(?i)plugin.*\.dll$' -and
    $_.FullName -notmatch $qtPluginDirs
}
$forbidden += $all | Where-Object {
    -not $_.PSIsContainer -and
    $_.Name -match '(?i)(HardwareSync|OpenRGBPlugin|LightingStudio)'
}
# 2. WinRing0 driver/dependency.
$forbidden += $all | Where-Object { $_.Name -match '(?i)^WinRing0' }
# 3. Installed L-Connect yuz.dll (tinyuz is compiled in statically --
#    no DLL must ship).
$forbidden += $all | Where-Object { -not $_.PSIsContainer -and $_.Name -match '(?i)^yuz\.dll$' }
# 4. Backend user state / logs must not leak into the package.
$forbidden += $all | Where-Object {
    $_.Name -match '^(OpenRGB\.json|.*\.log)$' -and $_.FullName -match '\\backend\\'
}
# 4b. Gitignored user-local profiles must not leak into the package
#     (same class of assert as backend\OpenRGB.json above).
$forbidden += $all | Where-Object {
    $_.FullName -match '\\profiles\\local(\\|$)'
}
# 5. Debug Qt runtime DLLs. Qt debug builds are '<module>d.dll'
#    (Qt6Cored.dll). A RELEASE Qt module whose name ends in 'd'
#    would false-positive -- allowlist such names here if ever staged.
# Quick3D is a RELEASE module whose name legitimately ends in 'd'
# (the Studio viewport needs it — it is REQUIRED, not forbidden).
$qtReleaseNamesEndingInD = @('Qt6Quick3D.dll')
$forbidden += $all | Where-Object {
    -not $_.PSIsContainer -and
    $_.Name -match '^Qt6\w*d\.dll$' -and
    $qtReleaseNamesEndingInD -notcontains $_.Name
}

if($forbidden.Count -gt 0) {
    Write-Host "FORBIDDEN package members:" -ForegroundColor Red
    $forbidden | ForEach-Object { Write-Host "  $($_.FullName)" -ForegroundColor Red }
    Fail "package contains excluded components (effect plugins / WinRing0 / yuz.dll / debug DLLs / user state)"
}

# -VerifyOnly re-checks the tree against the manifest.json written when
# it was staged (audit P-14: it used to check presence and exclusions
# only, so a changed, missing or planted file still passed). Every
# listed file must exist with its recorded SHA-256 and size, and every
# file present must be listed -- except manifest.json itself and the
# user state a run-in-place package writes (state\, profiles\local\;
# executables and DLLs there are still reported).
if($VerifyOnly) {
    $vm = $null
    try { $vm = Get-Content -Raw -LiteralPath (Join-Path $OutDir "manifest.json") | ConvertFrom-Json }
    catch { $vm = $null }
    if(-not $vm -or -not $vm.PSObject.Properties['files']) {
        Fail "manifest.json is unreadable or lists no files"
    }
    $mismatch = @()
    $listed   = @{}
    $hashed   = 0
    foreach($e in @($vm.files)) {
        $rel = [string]$e.path
        if(-not $rel -or [IO.Path]::IsPathRooted($rel) -or $rel.Contains(':') -or
           $rel -match '(^|[\\/])\.{1,2}([\\/]|$)') {
            $mismatch += "unsafe path: $rel"; continue
        }
        $rel = $rel -replace '\\','/'
        $listed[$rel.ToLowerInvariant()] = $true
        $full = Join-Path $OutDir ($rel -replace '/','\')
        if(-not (Test-Path -LiteralPath $full -PathType Leaf)) {
            $mismatch += "missing: $rel"; continue
        }
        $hash = (Get-FileHash -Algorithm SHA256 -LiteralPath $full).Hash.ToLower()
        $size = (Get-Item -LiteralPath $full).Length
        $hashed++
        if($hash -ne ([string]$e.sha256).ToLower() -or
           ($e.PSObject.Properties['bytes'] -and [int64]$e.bytes -ne $size)) {
            $mismatch += "changed: $rel"
        }
    }
    foreach($f in @(Get-ChildItem -LiteralPath $OutDir -Recurse -File -Force)) {
        $rel = ($f.FullName.Substring($OutDir.Length).TrimStart('\','/') -replace '\\','/')
        if($rel -eq "manifest.json") { continue }
        if(($rel -like "state/*" -or $rel -like "profiles/local/*") -and
           $rel -notmatch '\.(dll|exe)$') { continue }
        if(-not $listed.ContainsKey($rel.ToLowerInvariant())) {
            $mismatch += "not in manifest: $rel"
        }
    }
    if($mismatch.Count -gt 0) {
        Write-Host "MANIFEST MISMATCH:" -ForegroundColor Red
        $mismatch | Select-Object -First 25 | ForEach-Object { Write-Host "  $_" -ForegroundColor Red }
        Fail "$($mismatch.Count) file(s) do not match manifest.json"
    }
    Info "manifest check passed ($hashed files hashed)"
}

# Signature assert -- runs for both staging and -VerifyOnly: with -Sign
# every staged executable must carry a Valid Authenticode signature.
if($Sign) {
    $badSig = @(Get-ChildItem $OutDir -Recurse -File -Filter *.exe |
        Where-Object { (Get-AuthenticodeSignature $_.FullName).Status -ne 'Valid' })
    if($badSig.Count -gt 0) {
        Fail "executables without a Valid signature: $($badSig.Name -join ', ')"
    }
    Info "signature check passed on all staged executables"
}

# Verification passed -- only now is it truthful to stamp the manifest
# with exclusions_verified and ship it inside the package.
if(-not $VerifyOnly) {
    ($manifest | ConvertTo-Json -Depth 6) |
        Set-Content -Encoding UTF8 (Join-Path $OutDir "manifest.json")
    if(-not (Test-Path (Join-Path $OutDir "manifest.json"))) {
        Fail "manifest.json was not written"
    }
    Info "manifest.json written ($($files.Count) files) after verification passed"
    Remove-Item -Force -ErrorAction SilentlyContinue -LiteralPath (Join-Path $OutDir $StagingMarker)
    # Only now does the run-in-place user state go back (audit P-2):
    # it was never part of what was verified and hashed above.
    if(Test-Path -LiteralPath $holding) {
        try { $back = Restore-PackageUserState $OutDir $holding }
        catch { Fail "could not restore the package's user state: $($_.Exception.Message)" }
        if($back.Count -gt 0) { Info "user state restored ($($back -join ', '))" }
    }
}

Write-Host "PACKAGE OK: $OutDir" -ForegroundColor Green
exit 0
