<#
.SYNOPSIS
    Cut an OpenRGB2 release: bump the version, tag, push. GitHub
    Actions (.github/workflows/release.yml) builds, tests, packages
    and publishes it; installed apps then offer the update.

.DESCRIPTION
    1. refuses unless: on main, clean working tree, main up to date
       with origin/main, tag vX.Y.Z not present locally or on origin,
       and X.Y.Z newer than the current project(VERSION);
    2. sets project(OpenRGB2 VERSION X.Y.Z) in CMakeLists.txt and
       commits "release: vX.Y.Z";
    3. creates the annotated tag vX.Y.Z;
    4. pushes main and the tag (-NoPush stops before this).

    Watch the build: gh run watch  (or the repo's Actions tab).

.EXAMPLE
    powershell -File scripts\release.ps1 0.2.0
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Version,

    # Commit + tag locally only.
    [switch]$NoPush
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version 2.0

function Fail([string]$msg) { Write-Host "ERROR: $msg" -ForegroundColor Red; exit 1 }
function Invoke-Git { & git @args; if($LASTEXITCODE -ne 0) { Fail "git $($args -join ' ') failed" } }

$Version = $Version.TrimStart('v')
if($Version -notmatch '^\d+\.\d+\.\d+$') { Fail "version must be X.Y.Z (got '$Version')" }
$tag = "v$Version"

$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo

$branch = (& git rev-parse --abbrev-ref HEAD).Trim()
if($branch -ne "main") { Fail "releases are cut from main (on '$branch')" }
if((& git status --porcelain)) { Fail "working tree is not clean -- commit or stash first" }

Invoke-Git fetch --quiet origin main --tags
$local  = (& git rev-parse HEAD).Trim()
$remote = (& git rev-parse origin/main).Trim()
if($local -ne $remote) { Fail "main is not in sync with origin/main -- pull/push first" }
if((& git tag --list $tag)) { Fail "tag $tag already exists" }

$cmake = Join-Path $repo "CMakeLists.txt"
$text  = [IO.File]::ReadAllText($cmake)
$re    = [regex]'(project\(OpenRGB2\s+VERSION\s+)(\d+\.\d+\.\d+)'
$m     = $re.Match($text)
if(-not $m.Success) { Fail "project(OpenRGB2 VERSION ...) not found in CMakeLists.txt" }
$current = $m.Groups[2].Value
if([version]$Version -le [version]$current) {
    Fail "$Version is not newer than the current version $current"
}

Write-Host "==> Releasing OpenRGB2 $current -> $Version"
$text = $re.Replace($text, "`${1}$Version", 1)
[IO.File]::WriteAllText($cmake, $text, (New-Object Text.UTF8Encoding($false)))

Invoke-Git add CMakeLists.txt
Invoke-Git commit --quiet -m "release: $tag"
Invoke-Git tag -a $tag -m "OpenRGB2 $Version"
Write-Host "  committed + tagged $tag"

if($NoPush) {
    Write-Host "  -NoPush: push later with  git push origin main $tag"
    exit 0
}
# Atomic: either main and the tag both land, or neither does (a
# half-push would leave the bump on main with no tag to build).
Invoke-Git push --quiet --atomic origin main $tag
Write-Host "  pushed. GitHub Actions is building the release:"
Write-Host "    gh run watch   (or https://github.com/danlil240/openRGB2/actions)"
