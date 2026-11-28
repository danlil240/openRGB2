#include "UpdateController.h"

#include "LaunchHardening.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSettings>

#ifdef Q_OS_WIN
#include <windows.h>
#include <shellapi.h>
#endif

namespace openrgb2::ui
{

namespace
{
const QString kAutoCheckKey = QStringLiteral("updates/autoCheck");
/* A package is ~100 MB; refuse anything absurd before the disk fills. */
constexpr qint64 kMaxPackageBytes = qint64(1) << 30;
}

UpdateController::UpdateController(const QString& currentVersion,
                                   const QUrl& apiUrl,
                                   const QString& downloadDir,
                                   QObject* parent)
    : QObject(parent),
      current_(QVersionNumber::fromString(currentVersion)),
      api_url_(apiUrl),
      download_dir_(downloadDir),
      nam_(new QNetworkAccessManager(this))
{
    nam_->setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);
    first_timer_.setSingleShot(true);
    connect(&first_timer_, &QTimer::timeout, this, [this] {
        if(auto_check_)
            checkNow();
    });
    connect(&interval_timer_, &QTimer::timeout, this, [this] {
        if(auto_check_)
            checkNow();
    });
}

UpdateController::~UpdateController()
{
    if(download_reply_)
        download_reply_->abort();
    if(part_.isOpen())
    {
        part_.close();
        part_.remove();
    }
}

void UpdateController::setSettings(QSettings* settings)
{
    settings_ = settings;
    if(settings_)
        auto_check_ = settings_->value(kAutoCheckKey, true).toBool();
    emit changed();
}

void UpdateController::setLauncher(Launcher launcher)
{
    launcher_ = std::move(launcher);
}

void UpdateController::startSchedule(int initialDelayMs, int intervalMs)
{
    first_timer_.start(initialDelayMs);
    interval_timer_.start(intervalMs);
}

QString UpdateController::latestVersion() const
{
    return release_ ? release_->version.toString() : QString();
}

void UpdateController::setAutoCheck(bool on)
{
    if(on == auto_check_)
        return;
    auto_check_ = on;
    if(settings_)
        settings_->setValue(kAutoCheckKey, on);
    emit changed();
}

void UpdateController::SetState(const QString& state, const QString& error)
{
    state_ = state;
    error_ = error;
    emit changed();
}

void UpdateController::checkNow()
{
    /* Never restart a check, and never disturb a download or a
       launched install. */
    if(check_reply_ || download_reply_ || state_ == QStringLiteral("installing"))
        return;
    QNetworkRequest req(api_url_);
    req.setRawHeader("Accept", "application/vnd.github+json");
    req.setRawHeader("X-GitHub-Api-Version", "2022-11-28");
    req.setHeader(QNetworkRequest::UserAgentHeader,
                  QStringLiteral("OpenRGB2-updater/%1").arg(currentVersion()));
    req.setTransferTimeout(20000);
    /* A finished download stays offered; only the status line moves. */
    if(state_ != QStringLiteral("ready"))
        SetState(QStringLiteral("checking"));
    check_reply_ = nam_->get(req);
    connect(check_reply_, &QNetworkReply::finished, this,
            &UpdateController::OnCheckFinished);
}

void UpdateController::OnCheckFinished()
{
    QNetworkReply* reply = check_reply_;
    check_reply_ = nullptr;
    if(!reply)
        return;
    reply->deleteLater();
    last_checked_ = QDateTime::currentDateTime().toString(
        QStringLiteral("yyyy-MM-dd HH:mm"));

    if(reply->error() != QNetworkReply::NoError)
    {
        const int http = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        /* 404 = the repo has no published release yet. */
        if(http == 404)
        {
            release_.reset();
            SetState(QStringLiteral("upToDate"));
            return;
        }
        const QString why = http == 403 || http == 429
            ? tr("GitHub rate limit reached — will retry later")
            : reply->errorString();
        if(state_ != QStringLiteral("ready"))
            SetState(QStringLiteral("error"), why);
        else
            emit changed();
        return;
    }

    QString why;
    const auto info = update::ParseLatestRelease(
        reply->readAll(), &why, api_url_.isLocalFile());
    if(!info)
    {
        if(state_ != QStringLiteral("ready"))
            SetState(QStringLiteral("error"), why);
        return;
    }
    if(!update::IsNewer(info->version, current_))
    {
        release_ = info;
        SetState(QStringLiteral("upToDate"));
        return;
    }
    /* Same release already downloaded and verified: keep it ready. */
    const bool same = release_ && release_->sha256 == info->sha256;
    release_ = info;
    if(!(same && state_ == QStringLiteral("ready")))
    {
        ready_path_.clear();
        SetState(QStringLiteral("available"));
    }
    else
        emit changed();
    const QString v = info->version.toString();
    if(v != notified_version_)
    {
        notified_version_ = v;
        emit updateAvailable(v);
    }
}

void UpdateController::download()
{
    if(!release_ || download_reply_ || check_reply_)
        return;
    if(state_ != QStringLiteral("available") && state_ != QStringLiteral("error"))
        return;
    if(!update::IsNewer(release_->version, current_))
        return;
    if(release_->size > kMaxPackageBytes)
    {
        SetState(QStringLiteral("error"), tr("package is too large"));
        return;
    }
    if(!QDir().mkpath(download_dir_))
    {
        SetState(QStringLiteral("error"),
                 tr("cannot create %1").arg(download_dir_));
        return;
    }
    part_.setFileName(QDir(download_dir_).filePath(
        release_->assetName + QStringLiteral(".part")));
    if(!part_.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        SetState(QStringLiteral("error"), part_.errorString());
        return;
    }
    hash_.reset();
    received_ = 0;
    progress_ = 0.0;
    QNetworkRequest req{QUrl(release_->assetUrl)};
    req.setHeader(QNetworkRequest::UserAgentHeader,
                  QStringLiteral("OpenRGB2-updater/%1").arg(currentVersion()));
    req.setRawHeader("Accept", "application/octet-stream");
    req.setTransferTimeout(60000);
    SetState(QStringLiteral("downloading"));
    download_reply_ = nam_->get(req);
    connect(download_reply_, &QNetworkReply::readyRead, this,
            &UpdateController::OnDownloadReadyRead);
    connect(download_reply_, &QNetworkReply::finished, this,
            &UpdateController::OnDownloadFinished);
}

void UpdateController::OnDownloadReadyRead()
{
    if(!download_reply_ || !part_.isOpen())
        return;
    const QByteArray chunk = download_reply_->readAll();
    received_ += chunk.size();
    const qint64 limit = release_ && release_->size > 0
        ? release_->size : kMaxPackageBytes;
    if(received_ > limit)
    {
        AbortDownload(tr("download is larger than the release says"));
        return;
    }
    hash_.addData(chunk);
    if(part_.write(chunk) != chunk.size())
    {
        AbortDownload(tr("could not write the download: %1")
                          .arg(part_.errorString()));
        return;
    }
    if(release_ && release_->size > 0)
    {
        progress_ = double(received_) / double(release_->size);
        emit changed();
    }
}

void UpdateController::AbortDownload(const QString& why)
{
    QNetworkReply* reply = download_reply_;
    download_reply_ = nullptr;
    if(reply)
    {
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }
    part_.close();
    part_.remove();
    launch_when_ready_ = false;
    progress_ = 0.0;
    SetState(QStringLiteral("error"), why);
}

void UpdateController::OnDownloadFinished()
{
    if(!download_reply_)
        return;
    OnDownloadReadyRead();          /* drain the tail */
    if(!download_reply_)
        return;                     /* aborted while draining */
    QNetworkReply* reply = download_reply_;
    if(reply->error() != QNetworkReply::NoError)
    {
        AbortDownload(tr("download failed: %1").arg(reply->errorString()));
        return;
    }
    download_reply_ = nullptr;
    reply->deleteLater();
    part_.close();

    const QString got = QString::fromLatin1(hash_.result().toHex());
    if((release_->size > 0 && received_ != release_->size)
       || got != release_->sha256)
    {
        part_.remove();
        launch_when_ready_ = false;
        progress_ = 0.0;
        SetState(QStringLiteral("error"),
                 tr("downloaded package failed verification "
                    "(SHA-256 or size mismatch) and was deleted"));
        return;
    }
    const QString final_path = QDir(download_dir_).filePath(release_->assetName);
    QFile::remove(final_path);
    if(!QFile::rename(part_.fileName(), final_path))
    {
        part_.remove();
        SetState(QStringLiteral("error"),
                 tr("could not finish the download at %1").arg(final_path));
        return;
    }
    ready_path_ = final_path;
    progress_ = 1.0;
    SetState(QStringLiteral("ready"));
    if(launch_when_ready_)
    {
        launch_when_ready_ = false;
        Launch();
    }
}

void UpdateController::install()
{
    if(!launcher_)
    {
        SetState(QStringLiteral("error"),
                 tr("this build cannot install updates — use the release page"));
        return;
    }
    if(state_ == QStringLiteral("ready"))
    {
        Launch();
        return;
    }
    if(state_ == QStringLiteral("downloading"))
    {
        launch_when_ready_ = true;
        return;
    }
    launch_when_ready_ = true;
    download();
    if(state_ != QStringLiteral("downloading"))
        launch_when_ready_ = false;
}

void UpdateController::Launch()
{
    if(!release_ || ready_path_.isEmpty() || !launcher_)
        return;
    QString why;
    if(!launcher_(ready_path_, release_->sha256, &why))
    {
        /* The verified zip stays ready for another try. */
        error_ = why;
        emit changed();
        return;
    }
    SetState(QStringLiteral("installing"));
    emit installLaunched();
}

UpdateController::Launcher
UpdateController::ElevatedScriptLauncher(const QString& installDir)
{
    const QString script = QDir(installDir).filePath(
        QStringLiteral("scripts/apply-update.ps1"));
    if(!QFileInfo::exists(script))
        return {};
#ifdef Q_OS_WIN
    return [installDir, script](const QString& zip, const QString& sha,
                                QString* error) -> bool {
        /* Already elevated (the managed stack): no UAC step needed —
           start the system PowerShell directly with the sanitised
           environment (no CLR profiler hooks, system PSModulePath),
           the same policy as every other PowerShell child. */
        if(launch::ProcessIsElevated())
        {
            QProcess ps;
            launch::PrepareHiddenPowerShell(ps);
            ps.setArguments({QStringLiteral("-NoProfile"),
                QStringLiteral("-NonInteractive"),
                QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                QStringLiteral("-File"), QDir::toNativeSeparators(script),
                QStringLiteral("-ZipPath"), QDir::toNativeSeparators(zip),
                QStringLiteral("-Sha256"), sha,
                QStringLiteral("-InstallDir"),
                QDir::toNativeSeparators(installDir)});
            ps.setWorkingDirectory(installDir);
            if(!ps.startDetached())
            {
                if(error)
                    *error = QObject::tr("could not start the installer");
                return false;
            }
            return true;
        }
        /* Not elevated: ShellExecuteEx "runas" hands this process's
           environment to the elevated child, so scrub it here first
           (harmless for a medium-integrity UI). */
        const QProcessEnvironment clean = launch::SanitizedChildEnvironment();
        const QProcessEnvironment now = QProcessEnvironment::systemEnvironment();
        for(const QString& key : now.keys())
        {
            if(!clean.contains(key))
                qunsetenv(key.toLocal8Bit().constData());
            else if(clean.value(key) != now.value(key))
                qputenv(key.toLocal8Bit().constData(),
                        clean.value(key).toLocal8Bit());
        }
        auto quoted = [](const QString& p) {
            return QLatin1Char('"') + QDir::toNativeSeparators(p)
                   + QLatin1Char('"');
        };
        /* Windows paths cannot contain '"', so plain quoting is safe;
           the hash is 64 hex chars (ParseLatestRelease). */
        const QString args =
            QStringLiteral("-NoProfile -NonInteractive -ExecutionPolicy Bypass "
                           "-WindowStyle Hidden -File %1 -ZipPath %2 "
                           "-Sha256 %3 -InstallDir %4")
                .arg(quoted(script), quoted(zip), sha, quoted(installDir));
        const QString ps = launch::SystemPowerShellPath();
        SHELLEXECUTEINFOW info{};
        info.cbSize = sizeof(info);
        info.fMask = SEE_MASK_NOCLOSEPROCESS;
        info.lpVerb = L"runas";
        info.lpFile = reinterpret_cast<LPCWSTR>(ps.utf16());
        info.lpParameters = reinterpret_cast<LPCWSTR>(args.utf16());
        const QString dir = QDir::toNativeSeparators(installDir);
        info.lpDirectory = reinterpret_cast<LPCWSTR>(dir.utf16());
        info.nShow = SW_HIDE;
        if(!ShellExecuteExW(&info))
        {
            if(error)
                *error = GetLastError() == ERROR_CANCELLED
                    ? QObject::tr("installation cancelled at the "
                                  "administrator prompt")
                    : QObject::tr("could not start the installer");
            return false;
        }
        if(info.hProcess)
            CloseHandle(info.hProcess);
        return true;
    };
#else
    Q_UNUSED(installDir);
    return {};
#endif
}

} /* namespace openrgb2::ui */
