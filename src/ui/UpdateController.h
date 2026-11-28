/*---------------------------------------------------------*\
||| UpdateController.h — openrgb2-ui                          ||
|||                                                           ||
|||   The in-app update check: polls GitHub's "latest         ||
|||   release" for this repo, offers a newer vX.Y.Z, downloads ||
|||   its *-win64.zip with a streaming SHA-256 check against   ||
|||   the asset digest, then hands the verified zip to the     ||
|||   installed scripts\apply-update.ps1 (elevated, one UAC    ||
|||   prompt) which stops the stack, runs update-openrgb2.ps1  ||
|||   and starts the UI again.                                 ||
|||                                                           ||
|||   SPDX-License-Identifier: GPL-2.0-or-later               ||
|\*---------------------------------------------------------*/

#pragma once

#include "UpdateLogic.h"

#include <QCryptographicHash>
#include <QFile>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QUrl>

#include <functional>

class QNetworkAccessManager;
class QNetworkReply;
class QSettings;

namespace openrgb2::ui
{

class UpdateController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString currentVersion READ currentVersion CONSTANT)
    /* idle | checking | upToDate | available | downloading | ready |
       installing | error */
    Q_PROPERTY(QString state READ state NOTIFY changed)
    Q_PROPERTY(QString latestVersion READ latestVersion NOTIFY changed)
    Q_PROPERTY(QString notesUrl READ notesUrl NOTIFY changed)
    Q_PROPERTY(double progress READ progress NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(QString lastChecked READ lastChecked NOTIFY changed)
    Q_PROPERTY(bool autoCheck READ autoCheck WRITE setAutoCheck
               NOTIFY changed)
    /* False when no installer hand-off exists (dev build run from
       the build tree): the card then only links the release. */
    Q_PROPERTY(bool canInstall READ canInstall CONSTANT)

public:
    /* Starts the installer for a verified zip. Returns false with a
       reason (UAC declined, script missing...). */
    using Launcher = std::function<bool(const QString& zipPath,
                                        const QString& sha256,
                                        QString* error)>;

    UpdateController(const QString& currentVersion, const QUrl& apiUrl,
                     const QString& downloadDir,
                     QObject* parent = nullptr);
    ~UpdateController() override;

    /* Persists autoCheck under "updates/autoCheck" (nullptr = in-memory). */
    void setSettings(QSettings* settings);
    void setLauncher(Launcher launcher);
    /* Schedules the first automatic check after `initialDelayMs`, then
       every `intervalMs`, while autoCheck is on. */
    void startSchedule(int initialDelayMs, int intervalMs);

    QString currentVersion() const { return current_.toString(); }
    QString state() const { return state_; }
    QString latestVersion() const;
    QString notesUrl() const { return release_ ? release_->notesUrl : QString(); }
    double  progress() const { return progress_; }
    QString error() const { return error_; }
    QString lastChecked() const { return last_checked_; }
    bool    autoCheck() const { return auto_check_; }
    void    setAutoCheck(bool on);
    bool    canInstall() const { return static_cast<bool>(launcher_); }
    QString downloadedPath() const { return ready_path_; }

    Q_INVOKABLE void checkNow();
    Q_INVOKABLE void download();
    /* One click: downloads when needed, then launches the installer. */
    Q_INVOKABLE void install();

    /* The default launcher: ShellExecuteEx "runas" of the system
       PowerShell on <installDir>\scripts\apply-update.ps1. Empty
       std::function when that script is absent. */
    static Launcher ElevatedScriptLauncher(const QString& installDir);

signals:
    void changed();
    /* Once per version per process. */
    void updateAvailable(const QString& version);
    /* The installer is running and will stop this UI: exit now. */
    void installLaunched();

private:
    void SetState(const QString& state, const QString& error = QString());
    void OnCheckFinished();
    void OnDownloadReadyRead();
    void OnDownloadFinished();
    void AbortDownload(const QString& why);
    void Launch();

    QVersionNumber                       current_;
    QUrl                                 api_url_;
    QString                              download_dir_;
    QNetworkAccessManager*               nam_ = nullptr;
    QPointer<QNetworkReply>              check_reply_;
    QPointer<QNetworkReply>              download_reply_;
    QFile                                part_;
    QCryptographicHash                   hash_{QCryptographicHash::Sha256};
    qint64                               received_ = 0;
    std::optional<update::ReleaseInfo>   release_;
    QString                              notified_version_;
    QString                              ready_path_;
    QString                              state_ = QStringLiteral("idle");
    QString                              error_;
    QString                              last_checked_;
    double                               progress_ = 0.0;
    bool                                 auto_check_ = true;
    bool                                 launch_when_ready_ = false;
    QSettings*                           settings_ = nullptr;
    Launcher                             launcher_;
    QTimer                               first_timer_;
    QTimer                               interval_timer_;
};

} /* namespace openrgb2::ui */
