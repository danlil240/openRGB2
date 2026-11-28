# GitHub releases + in-app update check — design

Date: 2026-11-28 · Size: small change (short design)

## Intent

Stop rebuilding and reinstalling locally after every change. GitHub
builds and publishes the package; the installed app notices a newer
release, tells the user, and installs it on request.

## Goals / non-goals

- Goal: a tag `vX.Y.Z` produces a GitHub Release with a ready-to-install
  zip of the staged package.
- Goal: the UI checks at startup and every 6 h, shows "Update
  available" in Settings plus one tray notification per version, and
  installs on one click (one UAC prompt).
- Non-goal: silent/automatic install, pre-release channels, delta
  updates, code signing in CI (no secrets in CI; builds stay unsigned
  as today).
- Anti-goal: any path where a medium-integrity process can swap the
  bytes an elevated process installs.

## Approaches (picked: A)

- **A. Tag-triggered releases (picked by Daniel).** `scripts/release.ps1
  X.Y.Z` bumps `project(VERSION)`, commits, tags `vX.Y.Z`, pushes; CI
  publishes. Updates arrive only when Daniel decides.
- B. Publish on every push to `main` with an auto build number —
  rejected: half-done work reaches the app.

## Design

**Release pipeline.** `.github/workflows/release.yml` on `push: tags:
v*` (+ manual dispatch with a tag input): checks the tag equals the
CMake version, builds Release + the qmake backend (same steps as the
nightly `packaging` job), runs CTest labels
`core|engine|sdk|backend|ui|packaging`, runs `stage-release.ps1`,
zips the package as `OpenRGB2-X.Y.Z-win64.zip` and creates the GitHub
Release (generated notes). `permissions: contents: write` on this
workflow only.

**Version in the binary.** `OPENRGB2_VERSION` compile definition from
`PROJECT_VERSION`; shown in Settings.

**Packaging fix.** Stage `tls/qschannelbackend.dll` next to the UI
(windeployqt runs with `--no-network`), so HTTPS works with Windows'
own TLS stack.

**UpdateController (UI, C++).** `GET
https://api.github.com/repos/danlil240/openRGB2/releases/latest`
(drafts/pre-releases excluded by GitHub). Parses `tag_name`, the
`*-win64.zip` asset's `browser_download_url`, `size` and `digest`
(`sha256:…`). Newer = numeric semver compare against
`OPENRGB2_VERSION`. Auto-check toggle persisted in `UiSettings`
(default on). States: idle / checking / upToDate / available /
downloading (progress) / ready / installing / error. An elevated UI
downloads into `<InstallDir>.updates\` (admin-only sibling of the
install — a per-user folder could be redirected under an admin
writer); a non-elevated one into `%LOCALAPPDATA%\OpenRGB2\OpenRGB2\updates\`.
Hashed while writing, rejected on size or SHA-256 mismatch. API URL is
injectable so tests use `file://`; the env override is honoured only
by an unmanaged, non-elevated UI.

**Install hand-off.** An elevated UI starts the system PowerShell
directly with the sanitised child environment (no CLR profiler vars,
system PSModulePath); a non-elevated one scrubs its own environment
and uses `ShellExecuteEx runas`. Either way it runs the INSTALLED
`scripts\apply-update.ps1` (admin-only after hardening) with
`-ZipPath -Sha256 -InstallDir`. The helper:
1. copies the zip into `<InstallDir>.updates\staging\` and re-verifies
   the SHA-256 on that copy — closes the swap-after-check window;
2. extracts there, finds the package root (the dir with
   `manifest.json`);
3. waits for the UI to exit, stops the stack with the install's
   `stop-openrgb2.ps1 -Force`;
4. runs the NEW package's `update-openrgb2.ps1 -PackageDir
   -InstallDir` (manifest verify, state preserved, `.previous`
   rollback, ACL hardening; `-UserSid` resolves from the folder ACL);
   if it fails part-way (marker left) the package's
   `rollback-openrgb2.ps1` runs;
5. waits for the old UI to be gone, starts `openrgb2-ui.exe` again,
   deletes the staging dir; logs to `<InstallDir>.updates\apply-update.log`.

**UI.** Settings "Updates" card: current version, status line, Check
now, Install vX.Y.Z (with release-notes link), auto-check checkbox.
Tray: one balloon per new version per session; clicking it opens
Settings.

## Left to the builder

- Exact card layout and wording.
- First rollout: the currently installed 0.1.0 has no
  `apply-update.ps1`, so the first install with this feature is one
  last `build-all-and-install` run.
