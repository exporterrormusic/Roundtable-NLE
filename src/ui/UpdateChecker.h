/*
 * UpdateChecker — Checks for new releases on GitHub and handles seamless update.
 *
 * On app launch, queries the GitHub Releases API in the background.
 * If a newer version is found, offers to download and install silently.
 * The installer runs with /VERYSILENT /SUPPRESSMSGBOXES /NORESTART so the
 * user barely notices — just a brief "Updating…" splash.
 *
 * Usage:
 *   auto* updater = new UpdateChecker(this);
 *   updater->check("YourGitHubUser", "roundtable");
 */

#pragma once

#include <QObject>
#include <QString>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProgressDialog>
#include <QPointer>

#include <functional>
#include <memory>

namespace rt {

class UpdateChecker : public QObject
{
    Q_OBJECT

public:
    explicit UpdateChecker(QObject *parent = nullptr);

    /// Start checking for updates. Runs asynchronously.
    void check(const QString &githubUser, const QString &repoName);

signals:
    /// Emitted when the check completes (whether or not an update was found).
    void checkComplete(bool updateAvailable, const QString &latestVersion);

private slots:
    void onVersionFetched(QNetworkReply *reply);
    void onDownloadProgress(qint64 received, qint64 total);

public:
    /// On success, request a synchronous close so the window can veto installation.
    void doUpdate(std::function<void()> requestClose);

    /// Called by closeEvent after the export and unsaved-project checks.
    /// A failed launch vetoes shutdown. Ordinary closes have no pending installer.
    [[nodiscard]] bool launchPendingInstaller();

private:
    friend struct UpdateCheckerTestAccess;
    struct Download;
    QString m_githubUser;
    QString m_repoName;
    QString m_latestVersion;
    QString m_downloadUrl;
    qint64 m_downloadSize{0};
    QByteArray m_downloadDigest;
    quint64 m_checkGeneration{0};
    QNetworkAccessManager *m_nam{nullptr};
    QPointer<QProgressDialog> m_progress;

    void onDownloadFinished(QNetworkReply *reply, std::shared_ptr<Download> download,
                            std::function<void()> requestClose);
    std::function<bool(const QString&, const QStringList&)> m_launch;
    std::shared_ptr<Download> m_pendingInstaller;
};

} // namespace rt
