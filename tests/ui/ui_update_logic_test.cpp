/* UpdateLogic: tag parsing, the GitHub "latest release" parse and
   the newer-than check behind the in-app update prompt. */
#include "UpdateLogic.h"

#include <QCoreApplication>

#include <cstdio>

using namespace openrgb2::ui::update;

static int g_fail = 0;
#define CHECK(cond, what)                                            \
    do {                                                             \
        if(!(cond)) { std::printf("FAIL %s\n", what); ++g_fail; }    \
    } while(0)

static const char* kDigest =
    "sha256:ABCDEF0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789";

static QByteArray Release(const char* tag, const char* assets)
{
    return QStringLiteral(
        R"({"tag_name":"%1","html_url":"https://github.com/x/y/releases/tag/%1",)"
        R"("draft":false,"prerelease":false,"assets":[%2]})")
        .arg(QString::fromLatin1(tag), QString::fromLatin1(assets))
        .toUtf8();
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);

    /* Tags: exactly three numeric parts, optional leading v. */
    CHECK(ParseTag(QStringLiteral("v0.2.0")) == QVersionNumber(0, 2, 0),
          "v0.2.0 parses");
    CHECK(ParseTag(QStringLiteral("1.10.3")) == QVersionNumber(1, 10, 3),
          "1.10.3 parses");
    CHECK(!ParseTag(QStringLiteral("v0.2.0-rc1")), "pre-release refused");
    CHECK(!ParseTag(QStringLiteral("v1.2")), "two parts refused");
    CHECK(!ParseTag(QStringLiteral("abc")), "garbage refused");
    CHECK(!ParseTag(QStringLiteral("v1.2.3.4")), "four parts refused");
    CHECK(!ParseTag(QString()), "empty refused");

    /* Newer-than: never offer the same or an older build. */
    CHECK(!IsNewer(QVersionNumber(0, 1, 0), QVersionNumber(0, 1, 0)),
          "same is not newer");
    CHECK(IsNewer(QVersionNumber(0, 2, 0), QVersionNumber(0, 1, 0)),
          "0.2.0 newer than 0.1.0");
    CHECK(!IsNewer(QVersionNumber(0, 1, 0), QVersionNumber(0, 2, 0)),
          "dev build ahead of the release is not offered a downgrade");
    CHECK(IsNewer(QVersionNumber(0, 10, 0), QVersionNumber(0, 9, 9)),
          "numeric, not lexical, compare");

    /* A good release: the win64 zip wins over other assets. */
    {
        const QString asset = QStringLiteral(
            R"({"name":"notes.txt","browser_download_url":"https://e/notes.txt","size":3,"digest":"%1"},)"
            R"({"name":"OpenRGB2-0.2.0-win64.zip","browser_download_url":"https://e/OpenRGB2-0.2.0-win64.zip","size":1234,"digest":"%1"})")
            .arg(QString::fromLatin1(kDigest));
        QString why;
        const auto info = ParseLatestRelease(
            Release("v0.2.0", asset.toLatin1().constData()), &why);
        CHECK(info.has_value(), "good release parses");
        if(info)
        {
            CHECK(info->version == QVersionNumber(0, 2, 0), "version");
            CHECK(info->tag == QStringLiteral("v0.2.0"), "tag");
            CHECK(info->assetName == QStringLiteral("OpenRGB2-0.2.0-win64.zip"),
                  "asset name");
            CHECK(info->assetUrl
                      == QStringLiteral("https://e/OpenRGB2-0.2.0-win64.zip"),
                  "asset url");
            CHECK(info->size == 1234, "size");
            CHECK(info->sha256 == QStringLiteral(
                      "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789"),
                  "sha256 lower-cased, prefix stripped");
            CHECK(info->notesUrl.endsWith(QStringLiteral("/tag/v0.2.0")),
                  "notes url");
        }
    }

    /* No installable package. */
    {
        QString why;
        CHECK(!ParseLatestRelease(Release("v0.2.0", ""), &why),
              "release without a zip refused");
        CHECK(!why.isEmpty(), "missing zip explained");
    }
    /* Zip without a digest: nothing to verify against. */
    {
        QString why;
        CHECK(!ParseLatestRelease(Release("v0.2.0",
            R"({"name":"OpenRGB2-0.2.0-win64.zip","browser_download_url":"https://e/z.zip","size":5})"),
            &why), "zip without digest refused");
        CHECK(!why.isEmpty(), "missing digest explained");
    }
    /* Malformed digest. */
    {
        QString why;
        CHECK(!ParseLatestRelease(Release("v0.2.0",
            R"({"name":"OpenRGB2-0.2.0-win64.zip","browser_download_url":"https://e/z.zip","size":5,"digest":"sha256:xyz"})"),
            &why), "bad digest refused");
    }
    /* Non-https download URL refused. */
    {
        QString why;
        const QString asset = QStringLiteral(
            R"({"name":"OpenRGB2-0.2.0-win64.zip","browser_download_url":"http://e/z.zip","size":5,"digest":"%1"})")
            .arg(QString::fromLatin1(kDigest));
        CHECK(!ParseLatestRelease(Release("v0.2.0", asset.toLatin1().constData()),
                                  &why), "http asset refused");
    }
    /* Pre-release tag refused even if GitHub returned it. */
    {
        QString why;
        const QString asset = QStringLiteral(
            R"({"name":"OpenRGB2-0.3.0-win64.zip","browser_download_url":"https://e/z.zip","size":5,"digest":"%1"})")
            .arg(QString::fromLatin1(kDigest));
        CHECK(!ParseLatestRelease(Release("v0.3.0-rc1", asset.toLatin1().constData()),
                                  &why), "rc tag refused");
    }
    /* The notes link is only kept when it is a github.com https page. */
    {
        QString why;
        const QString asset = QStringLiteral(
            R"({"name":"OpenRGB2-0.2.0-win64.zip","browser_download_url":"https://e/z.zip","size":5,"digest":"%1"})")
            .arg(QString::fromLatin1(kDigest));
        QByteArray json = Release("v0.2.0", asset.toLatin1().constData());
        json.replace("https://github.com/x/y/releases/tag/v0.2.0",
                     "file:///C:/Windows/System32/calc.exe");
        const auto info = ParseLatestRelease(json, &why);
        CHECK(info.has_value(), "odd notes url does not block the release");
        CHECK(info && info->notesUrl.isEmpty(), "non-github notes url dropped");
    }
    /* The asset name becomes a file name: no path pieces. */
    {
        QString why;
        const QString asset = QStringLiteral(
            R"({"name":"..\\..\\evil-win64.zip","browser_download_url":"https://e/z.zip","size":5,"digest":"%1"})")
            .arg(QString::fromLatin1(kDigest));
        CHECK(!ParseLatestRelease(Release("v0.2.0", asset.toLatin1().constData()),
                                  &why), "path-like asset name refused");
    }

    /* Not JSON at all (e.g. a proxy error page). */
    {
        QString why;
        CHECK(!ParseLatestRelease(QByteArray("<html>rate limited</html>"), &why),
              "non-json refused");
        CHECK(!why.isEmpty(), "non-json explained");
    }

    if(g_fail == 0)
        std::puts("PASS update logic");
    return g_fail == 0 ? 0 : 1;
}
