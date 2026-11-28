/* UpdateController over file:// feeds (no network): newer release ->
   available (+ one notification), older/same -> upToDate, verified
   download -> ready -> launcher called with the zip + hash, a hash
   mismatch -> error with the partial file removed. */
#include "UpdateController.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>
#include <QUrl>

#include <cstdio>

using openrgb2::ui::UpdateController;

static int g_fail = 0;
#define CHECK(cond, what)                                            \
    do {                                                             \
        if(!(cond)) { std::printf("FAIL %s\n", what); ++g_fail; }    \
    } while(0)

static bool WaitFor(UpdateController& c, std::initializer_list<const char*> states)
{
    QElapsedTimer t;
    t.start();
    while(t.elapsed() < 10000)
    {
        QCoreApplication::processEvents();
        for(const char* s : states)
            if(c.state() == QLatin1String(s))
                return true;
        QThread::msleep(5);
    }
    return false;
}

static QString WriteFile(const QTemporaryDir& dir, const QString& name,
                         const QByteArray& data)
{
    QFile f(dir.filePath(name));
    if(!f.open(QIODevice::WriteOnly))
        return {};
    f.write(data);
    return f.fileName();
}

static QString Feed(const QTemporaryDir& dir, const QString& name,
                    const char* tag, const QString& zipPath,
                    const QByteArray& sha, qint64 size)
{
    const QByteArray json = QStringLiteral(
        R"({"tag_name":"%1","html_url":"https://example/releases/%1","assets":[)"
        R"({"name":"OpenRGB2-%2-win64.zip","browser_download_url":"%3","size":%4,"digest":"sha256:%5"}]})")
        .arg(QString::fromLatin1(tag),
             QString::fromLatin1(tag).mid(1),
             QUrl::fromLocalFile(zipPath).toString())
        .arg(size)
        .arg(QString::fromLatin1(sha))
        .toUtf8();
    return WriteFile(dir, name, json);
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    if(!dir.isValid())
        return 1;

    const QByteArray payload(300 * 1024, 'x');
    const QString zip = WriteFile(dir, QStringLiteral("source.zip"), payload);
    const QByteArray sha =
        QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex();
    const QString downloads = dir.filePath(QStringLiteral("downloads"));

    /* Newer release: available, one notification, then a verified
       download hands the zip + hash to the launcher. */
    {
        const QString feed = Feed(dir, QStringLiteral("newer.json"), "v9.9.9",
                                  zip, sha, payload.size());
        UpdateController c(QStringLiteral("0.1.0"), QUrl::fromLocalFile(feed),
                           downloads);
        QString launched_zip, launched_sha;
        c.setLauncher([&](const QString& z, const QString& s, QString*) {
            launched_zip = z;
            launched_sha = s;
            return true;
        });
        int notices = 0;
        int exits = 0;
        QObject::connect(&c, &UpdateController::updateAvailable,
                         [&](const QString&) { ++notices; });
        QObject::connect(&c, &UpdateController::installLaunched,
                         [&] { ++exits; });
        c.checkNow();
        CHECK(WaitFor(c, {"available", "error"}) && c.state() == QLatin1String("available"),
              "newer release -> available");
        CHECK(c.latestVersion() == QStringLiteral("9.9.9"), "latest version");
        c.checkNow();
        WaitFor(c, {"available", "error"});
        QThread::msleep(20);
        QCoreApplication::processEvents();
        CHECK(notices == 1, "one notification per version");

        c.install();
        CHECK(WaitFor(c, {"installing", "error"}) && c.state() == QLatin1String("installing"),
              "install downloads, verifies, launches");
        CHECK(launched_sha == QString::fromLatin1(sha), "launcher gets the hash");
        CHECK(QFileInfo(launched_zip).fileName()
                  == QStringLiteral("OpenRGB2-9.9.9-win64.zip"),
              "launcher gets the final zip");
        QFile got(launched_zip);
        CHECK(got.open(QIODevice::ReadOnly) && got.readAll() == payload,
              "downloaded bytes intact");
        CHECK(exits == 1, "installLaunched emitted");
        CHECK(!QFile::exists(launched_zip + QStringLiteral(".part")),
              "no .part left");
    }

    /* Hash mismatch: error, nothing left behind, launcher untouched. */
    {
        const QByteArray bad(64, 'a');
        const QString feed = Feed(dir, QStringLiteral("bad.json"), "v9.9.8",
                                  zip, bad, payload.size());
        UpdateController c(QStringLiteral("0.1.0"), QUrl::fromLocalFile(feed),
                           downloads);
        bool launched = false;
        c.setLauncher([&](const QString&, const QString&, QString*) {
            launched = true;
            return true;
        });
        c.checkNow();
        WaitFor(c, {"available", "error"});
        c.install();
        CHECK(WaitFor(c, {"error", "installing"}) && c.state() == QLatin1String("error"),
              "hash mismatch -> error");
        CHECK(!launched, "mismatched package never launched");
        CHECK(!QFile::exists(QDir(downloads).filePath(
                  QStringLiteral("OpenRGB2-9.9.8-win64.zip"))), "no zip kept");
        CHECK(!QFile::exists(QDir(downloads).filePath(
                  QStringLiteral("OpenRGB2-9.9.8-win64.zip.part"))), "no .part kept");
    }

    /* Same / older release: up to date, no notification. */
    {
        const QString feed = Feed(dir, QStringLiteral("same.json"), "v0.1.0",
                                  zip, sha, payload.size());
        UpdateController c(QStringLiteral("0.1.0"), QUrl::fromLocalFile(feed),
                           downloads);
        int notices = 0;
        QObject::connect(&c, &UpdateController::updateAvailable,
                         [&](const QString&) { ++notices; });
        c.checkNow();
        CHECK(WaitFor(c, {"upToDate", "error"}) && c.state() == QLatin1String("upToDate"),
              "same version -> upToDate");
        CHECK(notices == 0, "no notification when up to date");
    }

    /* Missing feed file: error, not a crash. */
    {
        UpdateController c(QStringLiteral("0.1.0"),
                           QUrl::fromLocalFile(dir.filePath(QStringLiteral("nope.json"))),
                           downloads);
        c.checkNow();
        CHECK(WaitFor(c, {"error", "upToDate"}), "unreachable feed settles");
    }

    /* Launcher refusal (UAC declined) keeps the zip ready. */
    {
        const QString feed = Feed(dir, QStringLiteral("decline.json"), "v9.9.7",
                                  zip, sha, payload.size());
        UpdateController c(QStringLiteral("0.1.0"), QUrl::fromLocalFile(feed),
                           downloads);
        c.setLauncher([&](const QString&, const QString&, QString* e) {
            *e = QStringLiteral("cancelled");
            return false;
        });
        c.checkNow();
        WaitFor(c, {"available", "error"});
        c.install();
        CHECK(WaitFor(c, {"ready", "error"}) && c.state() == QLatin1String("ready"),
              "declined launch stays ready");
        QThread::msleep(20);
        QCoreApplication::processEvents();
        CHECK(c.state() == QLatin1String("ready") && c.error() == QStringLiteral("cancelled"),
              "declined launch reports why");
    }

    if(g_fail == 0)
        std::puts("PASS update controller");
    return g_fail == 0 ? 0 : 1;
}
