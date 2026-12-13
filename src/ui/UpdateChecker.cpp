/*
 * UpdateChecker.cpp — Check GitHub Releases, download, and install silently.
 */

#include "UpdateChecker.h"

#include <QApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QMessageBox>
#include <QNetworkRequest>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QCryptographicHash>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTemporaryDir>
#include <memory>
#include <utility>

#include <spdlog/spdlog.h>

namespace rt {

struct UpdateChecker::Download
{
    QTemporaryDir directory;
    QSaveFile file{directory.filePath("Roundtable-Setup.exe")};
    QCryptographicHash hash{QCryptographicHash::Sha256};
    qint64 size;
    QByteArray digest;
    bool failed{false};

    Download(qint64 bytes, QByteArray sha256) : size(bytes), digest(std::move(sha256)) {}

    bool drain(QNetworkReply& reply)
    {
        while (!failed && reply.bytesAvailable() > 0) {
            const auto data = reply.read(128 * 1024);
            if (data.isEmpty() || data.size() > size - file.pos() || file.write(data) != data.size()) {
                failed = true;
                file.cancelWriting();
                return false;
            }
            if (!digest.isEmpty()) hash.addData(data);
        }
        return !failed;
    }

    bool finish(QNetworkReply& reply)
    {
        return drain(reply) && file.pos() == size
            && (digest.isEmpty() || hash.result().toHex() == digest) && file.commit();
    }
};

// ---------------------------------------------------------------------------
// Compare two dotted version strings (e.g. "0.5", "0.51", "1.2.3").
// Returns  +1 if a > b,  0 if a == b,  -1 if a < b.
// ---------------------------------------------------------------------------
static int compareVersions(const QString &a, const QString &b)
{
    const auto partsA = a.split('.');
    const auto partsB = b.split('.');
    const int maxLen = qMax(partsA.size(), partsB.size());

    for (int i = 0; i < maxLen; ++i) {
        int numA = (i < partsA.size()) ? partsA[i].toInt() : 0;
        int numB = (i < partsB.size()) ? partsB[i].toInt() : 0;
        if (numA > numB) return +1;
        if (numA < numB) return -1;
    }
    return 0;
}

UpdateChecker::UpdateChecker(QObject *parent)
    : QObject(parent)
{
    m_nam = new QNetworkAccessManager(this);
    m_launch = [](const QString& program, const QStringList& arguments) {
        return QProcess::startDetached(program, arguments);
    };
}

void UpdateChecker::check(const QString &githubUser, const QString &repoName)
{
    m_githubUser = githubUser;
    m_repoName = repoName;
    m_downloadUrl.clear();

    QString url = QString(
        "https://api.github.com/repos/%1/%2/releases/latest")
        .arg(githubUser, repoName);

    QNetworkRequest req;
    req.setUrl(QUrl(url));
    req.setRawHeader("Accept", "application/json");
    req.setTransferTimeout(10000);

    auto *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, gen = ++m_checkGeneration]() {
        if (gen != m_checkGeneration) { reply->deleteLater(); return; }
        onVersionFetched(reply);
    });
}

void UpdateChecker::onVersionFetched(QNetworkReply *reply)
{
    reply->deleteLater();
    m_downloadUrl.clear();
    m_latestVersion.clear();
    m_downloadSize = 0;
    m_downloadDigest.clear();

    if (reply->error() != QNetworkReply::NoError) {
        spdlog::warn("UpdateChecker: GitHub API error: {}",
                     reply->errorString().toStdString());
        emit checkComplete(false, QString());
        return;
    }

    QByteArray data = reply->readAll();
    QJsonDocument doc = QJsonDocument::fromJson(data);
    QJsonObject root = doc.object();

    const auto tag = root["tag_name"].toString();
    static const QRegularExpression tagFormat(QStringLiteral(R"(^v[0-9]+(?:\.[0-9]+)*$)"));
    if (!tagFormat.match(tag).hasMatch() || root["draft"].toBool() || root["prerelease"].toBool()) {
        spdlog::warn("UpdateChecker: could not parse latest version from GitHub");
        emit checkComplete(false, QString());
        return;
    }

    m_latestVersion = tag.mid(1);
    // Matches installer.iss. Other executables may be attached to the release.
    const auto installer = QStringLiteral("Roundtable-NLE-%1-Setup.exe").arg(tag);
    const auto repo = QStringLiteral("https://github.com/%1/%2/").arg(m_githubUser, m_repoName);
    const auto path = QStringLiteral("releases/download/%1/%2").arg(tag, installer);
    QJsonArray assets = root["assets"].toArray();
    for (const auto &a : assets) {
        QJsonObject asset = a.toObject();
        if (asset["name"].toString() != installer) continue;
        auto digest = asset["digest"].toString().toLower();
        static const QRegularExpression sha256(QStringLiteral("^sha256:[0-9a-f]{64}$"));
        // GitHub canonicalizes organization/repository casing. The release
        // tag and artifact leaf still need exact matches.
        const auto url = asset["browser_download_url"].toString();
        if (!m_downloadUrl.isEmpty() || !url.startsWith(repo, Qt::CaseInsensitive) || url.mid(repo.size()) != path
            || asset["size"].toInteger() <= 0 || (!digest.isEmpty() && !sha256.match(digest).hasMatch())) {
            m_downloadUrl.clear();
            break;
        }
        m_downloadUrl = repo + path;
        m_downloadSize = asset["size"].toInteger();
        // Transfer integrity only. This does not authenticate a publisher.
        m_downloadDigest = digest.mid(7).toLatin1();
    }

    if (m_downloadUrl.isEmpty()) {
        spdlog::warn("UpdateChecker: no installer asset found in latest release");
        emit checkComplete(false, QString());
        return;
    }

    // Compare versions using semantic versioning (e.g. 0.5 < 0.51).
    QString currentVersion = QApplication::applicationVersion();
    int cmp = compareVersions(m_latestVersion, currentVersion);
    if (cmp <= 0) {
        m_downloadUrl.clear();
        spdlog::info("UpdateChecker: already at latest version ({})",
                     currentVersion.toStdString());
        emit checkComplete(false, QString());
        return;
    }

    spdlog::info("UpdateChecker: new version {} available (current: {})",
                 m_latestVersion.toStdString(), currentVersion.toStdString());

    emit checkComplete(true, m_latestVersion);
}

void UpdateChecker::onDownloadProgress(qint64 received, qint64 total)
{
    if (m_progress && total > 0) {
        m_progress->setValue(static_cast<int>(100.0 * received / total));
    }
}

void UpdateChecker::onDownloadFinished(QNetworkReply *reply, std::shared_ptr<Download> download,
                                       std::function<void()> requestClose)
{
    reply->deleteLater();

    if (m_progress) {
        m_progress->hide();
        m_progress->deleteLater();
        m_progress = nullptr;
    }

    if (reply->error() == QNetworkReply::OperationCanceledError && !download->failed)
        return;

    if (!download->failed && reply->error() != QNetworkReply::NoError) {
        spdlog::error("UpdateChecker: download failed: {}",
                      reply->errorString().toStdString());
        QMessageBox::warning(nullptr, tr("Update Failed"),
            tr("Failed to download the update:\n%1")
            .arg(reply->errorString()));
        return;
    }

    const auto installerPath = download->file.fileName();
    if (!download->finish(*reply)) {
        QMessageBox::warning(nullptr, tr("Update Failed"),
            tr("Could not write installer to:\n%1").arg(installerPath));
        return;
    }

    spdlog::info("UpdateChecker: downloaded installer to {}",
                 installerPath.toStdString());

    // The window's normal closeEvent is the only place that can approve an
    // install. If the user cancels either prompt, forget this update so a
    // later, unrelated close cannot install it.
    m_pendingInstaller = std::move(download);
    QPointer<UpdateChecker> guard(this);
    requestClose();
    if (guard) m_pendingInstaller = nullptr;
}

bool UpdateChecker::launchPendingInstaller()
{
    if (!m_pendingInstaller)
        return true;

    auto pending = std::move(m_pendingInstaller);
    const QFileInfo installer(pending->file.fileName());
    if (!installer.isFile() || installer.isSymLink() || installer.size() != pending->size
        || !m_launch(installer.filePath(), {"/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART"})) {
        QMessageBox::warning(nullptr, tr("Update Failed"),
            tr("Could not launch the installer."));
        return false;
    }
    pending->directory.setAutoRemove(false);
    return true;
}

void UpdateChecker::doUpdate(std::function<void()> requestClose)
{
    if (!requestClose || m_progress || m_pendingInstaller)
        return;

    QString downloadUrl = m_downloadUrl;
    if (downloadUrl.isEmpty()) {
        spdlog::error("UpdateChecker: no download URL available");
        return;
    }
    spdlog::info("UpdateChecker: downloading {} ...", downloadUrl.toStdString());

    auto download = std::make_shared<Download>(m_downloadSize, m_downloadDigest);
    if (!download->directory.isValid() || !download->file.open(QIODevice::WriteOnly)) {
        QMessageBox::warning(nullptr, tr("Update Failed"),
            tr("Could not write installer to:\n%1").arg(download->file.fileName()));
        return;
    }

    // Show download progress
    m_progress = new QProgressDialog(
        tr("Downloading update v%1 ...").arg(m_latestVersion),
        tr("Cancel"), 0, 100, nullptr);
    m_progress->setWindowTitle(tr("Updating ROUNDTABLE"));
    m_progress->setWindowFlags(m_progress->windowFlags() &
                               ~Qt::WindowCloseButtonHint);
    m_progress->setMinimumDuration(0);
    m_progress->setAutoReset(false);
    m_progress->setValue(0);
    connect(this, &QObject::destroyed, m_progress, &QObject::deleteLater);

    QNetworkRequest req;
    req.setUrl(QUrl(downloadUrl));
    req.setTransferTimeout(300000); // 5 minutes
    auto *reply = m_nam->get(req);
    reply->setReadBufferSize(512 * 1024);
    connect(reply, &QNetworkReply::readyRead, this, [download, reply]() {
        if (!download->drain(*reply)) reply->abort();
    });

    connect(reply, &QNetworkReply::downloadProgress,
            this, &UpdateChecker::onDownloadProgress);
    connect(m_progress, &QProgressDialog::canceled, reply, &QNetworkReply::abort);
    connect(reply, &QNetworkReply::finished, this, [this, reply, download, requestClose = std::move(requestClose)]() {
        onDownloadFinished(reply, download, requestClose);
    });
}

} // namespace rt
