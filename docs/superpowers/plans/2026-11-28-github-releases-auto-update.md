# GitHub Releases + In-App Update Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Tag-triggered GitHub Releases of the staged package, and a UI that finds, downloads, verifies and installs newer releases.

**Architecture:** `release.yml` builds + stages + zips on `v*` tags. A Qt `UpdateController` polls the GitHub releases API, downloads the zip with streaming SHA-256, then hands off to an elevated `apply-update.ps1` that re-verifies in an admin-only folder and drives the existing `update-openrgb2.ps1`.

**Tech Stack:** GitHub Actions (windows-2022), PowerShell 5.1, Qt 6.8.3 (Network, QML), CTest.

**Spec:** `docs/superpowers/specs/2026-11-28-github-releases-auto-update-design.md`

## Global Constraints

- Repo `danlil240/openRGB2`; API `https://api.github.com/repos/danlil240/openRGB2/releases/latest`.
- Tag format `vX.Y.Z`, must equal `project(OpenRGB2 VERSION X.Y.Z)`.
- Asset name `OpenRGB2-X.Y.Z-win64.zip`; integrity from the asset `digest` (`sha256:<hex>`).
- Check at startup (+30 s) and every 6 h; one tray balloon per version per session.
- CI holds no secrets; only `release.yml` gets `contents: write`.
- Elevated children use `launch::SystemPowerShellPath()`; the installed script, never a user-writable one.

## Review Focus

- Network down / API rate-limited (403) → status "error: …", no crash, next timer retries.
- Release without a win64 zip or without `digest` → reported as "release has no installable package", Install hidden.
- Local build NEWER than latest release (dev box) → "up to date", never a downgrade offer.
- Tag with suffix (`v0.3.0-rc1`) or garbage → parse refuses, treated as no update.
- Download truncated / hash mismatch → file deleted, error shown, Install not offered.

---

### Task 1: Version plumbing + TLS plugin in the package

**Files:** Modify `ui/CMakeLists.txt` (add `OPENRGB2_VERSION="${PROJECT_VERSION}"` PUBLIC define), `packaging/windows/stage-release.ps1` (copy `plugins\tls\qschannelbackend.dll` → `tls\`, add `tls\qschannelbackend.dll` to `$required` only when present in QtDir), stage-release fake-Qt test fixtures if they break.

- [ ] Build; `ctest -L packaging` passes.
- [ ] Commit.

### Task 2: Update logic (pure) + tests

**Files:** Create `src/ui/UpdateLogic.h/.cpp`; test `tests/ui/ui_update_logic_test.cpp` (register `ui_suite(ui_update_logic_test)`).

**Interfaces (namespace `openrgb2::ui::update`):**
- `std::optional<QVersionNumber> ParseTag(const QString&)` — accepts `vX.Y.Z` / `X.Y.Z` exactly 3 numeric parts, else nullopt.
- `struct ReleaseInfo { QVersionNumber version; QString tag, assetName, assetUrl, sha256, notesUrl; qint64 size = 0; }`
- `std::optional<ReleaseInfo> ParseLatestRelease(const QByteArray& json, QString* why)` — picks the asset ending `-win64.zip`; requires `digest` `sha256:` + 64 hex.
- `bool IsNewer(const QVersionNumber& candidate, const QVersionNumber& current)`.

Tests: `v0.2.0`→0.2.0; `0.2.0-rc1`, `v1.2`, `abc` → nullopt; JSON missing zip → nullopt with why; JSON with digest → sha256 lowercase hex; IsNewer(0.1.0,0.1.0)=false, (0.2.0,0.1.0)=true, (0.1.0,0.2.0)=false.

### Task 3: UpdateController (check + download)

**Files:** Create `src/ui/UpdateController.h/.cpp`; add to `ui/CMakeLists.txt` SOURCES; test `tests/ui/ui_update_controller_test.cpp`.

**Interfaces:** QObject, ctor `(QString currentVersion, QUrl apiUrl, QString downloadDir, QObject* parent)`.
Properties: `currentVersion`, `state` (QString: idle|checking|upToDate|available|downloading|ready|installing|error), `latestVersion`, `notesUrl`, `progress` (0..1), `error`, `autoCheck` (bool, persisted via QSettings key `updates/autoCheck`), `lastChecked` (QString).
Invokables: `checkNow()`, `download()`, `install()`. Signal `updateAvailable(QString version)` emitted once per version.
`install()` is behind a virtual-free injected `std::function<bool(QString zip, QString sha, QString* err)> launcher` (default: ShellExecuteEx runas of system PowerShell on `<install>\scripts\apply-update.ps1`).

Tests (file:// URLs, no network): check against fixture with 9.9.9 → state `available`, signal once; 0.0.1 → `upToDate`; download of a fixture zip whose sha matches → `ready`; mismatched sha → `error` and file removed.

### Task 4: apply-update.ps1 + staging

**Files:** Create `packaging/windows/apply-update.ps1`; add to stage-release script list + `$required`; test `tests/packaging/apply_update_tests.ps1` (+ `add_test(NAME package_apply_update_test …)`).

Params: `-ZipPath`, `-Sha256`, `-InstallDir`, `-UserSid`, `[-NoRelaunch]`, `[-StagingRoot]` (default `<InstallDir>.download`). Steps per spec 1–5; log `state\apply-update.log`; exit 0/1.

Tests (non-elevated, temp dirs, `-NoRelaunch`): bad hash → exit 1, install untouched; zip without manifest → exit 1; good zip of a minimal fake package with a stub `scripts\update-openrgb2.ps1` that records its args → called with `-PackageDir <staging>\…` and `-InstallDir`.

### Task 5: Wire UI

**Files:** `src/ui/main.cpp` (construct controller, context property `updater`, timers, tray balloon, message-click → `showUpdates()`), `ui/Main.qml` (`function showUpdates()` → Settings view), `ui/pages/SettingsPage.qml` ("Updates" card, objectNames `updateCheckNow`, `updateInstall`, `updateAutoCheck`).

- [ ] QML smoke suite still loads Settings (`ctest -L ui`).
- [ ] Manual: run UI with `OPENRGB2_UPDATE_API=file:///…fixture.json` → card shows available.

### Task 6: Release workflow + release.ps1 + docs

**Files:** Create `.github/workflows/release.yml`, `scripts/release.ps1`; doc lines in `AGENTS.md` (CI section) and `packaging/windows/install-recovery.md`.

`release.ps1 -Version X.Y.Z`: clean tree, on `main`, up to date with `origin/main`, tag absent; edits CMake VERSION; commits `release: vX.Y.Z`; annotated tag; pushes main + tag.
`release.yml`: version check, build, backend (cached), CTest, stage, `Compress-Archive`, `gh release create vX.Y.Z <zip> --generate-notes`.

- [ ] `actionlint`-style sanity: YAML parses (`python -c "import yaml…"`).
- [ ] Commit; push; first tag cut by Daniel's go-ahead.
