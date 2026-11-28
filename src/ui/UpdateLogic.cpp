#include "UpdateLogic.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QRegularExpression>
#include <QUrl>

namespace openrgb2::ui::update
{

std::optional<QVersionNumber> ParseTag(const QString& tag)
{
    static const QRegularExpression re(
        QStringLiteral("^v?(\\d{1,6})\\.(\\d{1,6})\\.(\\d{1,6})$"));
    const QRegularExpressionMatch m = re.match(tag.trimmed());
    if(!m.hasMatch())
        return std::nullopt;
    return QVersionNumber(m.captured(1).toInt(), m.captured(2).toInt(),
                          m.captured(3).toInt());
}

std::optional<ReleaseInfo> ParseLatestRelease(const QByteArray& json,
                                              QString* why,
                                              bool allowFileUrls)
{
    auto refuse = [why](const QString& text) -> std::optional<ReleaseInfo> {
        if(why)
            *why = text;
        return std::nullopt;
    };

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &err);
    if(err.error != QJsonParseError::NoError || !doc.isObject())
        return refuse(QStringLiteral("the release server did not return JSON"));
    const QJsonObject obj = doc.object();
    if(obj.value(QStringLiteral("draft")).toBool()
       || obj.value(QStringLiteral("prerelease")).toBool())
        return refuse(QStringLiteral("latest release is a draft or pre-release"));

    ReleaseInfo info;
    info.tag = obj.value(QStringLiteral("tag_name")).toString();
    const auto version = ParseTag(info.tag);
    if(!version)
        return refuse(QStringLiteral("release tag '%1' is not vX.Y.Z")
                          .arg(info.tag));
    info.version  = *version;
    /* Opened with the shell from a possibly elevated UI: only ever a
       github.com https page. */
    const QString notes = obj.value(QStringLiteral("html_url")).toString();
    if(notes.startsWith(QStringLiteral("https://github.com/")))
        info.notesUrl = notes;
    static const QRegularExpression safe_name(
        QStringLiteral("^[A-Za-z0-9._-]+-win64\\.zip$"));

    static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{64}$"));
    const QJsonArray assets = obj.value(QStringLiteral("assets")).toArray();
    for(const QJsonValue& v : assets)
    {
        const QJsonObject a = v.toObject();
        const QString name = a.value(QStringLiteral("name")).toString();
        if(!name.endsWith(QStringLiteral("-win64.zip"), Qt::CaseInsensitive))
            continue;
        /* Used as a file name in the download folder. */
        if(!safe_name.match(name).hasMatch() || name.startsWith(QLatin1Char('.')))
            return refuse(QStringLiteral("package name '%1' is not a plain file name")
                              .arg(name));
        const QUrl url(a.value(QStringLiteral("browser_download_url")).toString());
        const bool scheme_ok = url.scheme() == QStringLiteral("https")
            || (allowFileUrls && url.isLocalFile());
        if(!url.isValid() || !scheme_ok)
            return refuse(QStringLiteral("package download URL is not https"));
        QString digest = a.value(QStringLiteral("digest")).toString().trimmed();
        if(!digest.startsWith(QStringLiteral("sha256:"), Qt::CaseInsensitive))
            return refuse(QStringLiteral("package %1 has no SHA-256 digest")
                              .arg(name));
        digest = digest.mid(7).toLower();
        if(!hex.match(digest).hasMatch())
            return refuse(QStringLiteral("package %1 has a malformed digest")
                              .arg(name));
        info.assetName = name;
        info.assetUrl  = url.toString();
        info.sha256    = digest;
        info.size      = static_cast<qint64>(
            a.value(QStringLiteral("size")).toDouble());
        return info;
    }
    return refuse(QStringLiteral("release %1 has no installable package "
                                 "(*-win64.zip)").arg(info.tag));
}

bool IsNewer(const QVersionNumber& candidate, const QVersionNumber& current)
{
    return QVersionNumber::compare(candidate, current) > 0;
}

} /* namespace openrgb2::ui::update */
