/*---------------------------------------------------------*\
||| UpdateLogic.h — openrgb2-ui                               ||
|||                                                           ||
|||   Pure pieces of the in-app update check: release tag     ||
|||   parsing, the GitHub "latest release" JSON parse and     ||
|||   the newer-than compare. QtCore-only so it is unit-      ||
|||   tested (tests/ui/ui_update_logic_test.cpp).             ||
|||                                                           ||
|||   SPDX-License-Identifier: GPL-2.0-or-later               ||
|\*---------------------------------------------------------*/

#pragma once

#include <QByteArray>
#include <QString>
#include <QVersionNumber>

#include <optional>

namespace openrgb2::ui::update
{

/* The release a GitHub "latest" answer describes, when it carries
   an installable Windows package. */
struct ReleaseInfo
{
    QVersionNumber version;
    QString        tag;
    QString        assetName;
    QString        assetUrl;   /* https only */
    QString        sha256;     /* 64 lower-case hex chars */
    QString        notesUrl;
    qint64         size = 0;
};

/* "vX.Y.Z" or "X.Y.Z" with exactly three numeric parts; anything
   else (pre-release suffixes included) is not a release. */
std::optional<QVersionNumber> ParseTag(const QString& tag);

/* Parses GET /repos/{owner}/{repo}/releases/latest. Picks the asset
   whose name ends in "-win64.zip" and requires its "digest"
   ("sha256:<hex>"). On refusal `why` says what was missing.
   The package URL must be https; `allowFileUrls` also accepts
   file:// (offline test feeds only — the controller sets it only
   when the API URL itself is file://). */
std::optional<ReleaseInfo> ParseLatestRelease(const QByteArray& json,
                                              QString* why,
                                              bool allowFileUrls = false);

bool IsNewer(const QVersionNumber& candidate,
             const QVersionNumber& current);

} /* namespace openrgb2::ui::update */
