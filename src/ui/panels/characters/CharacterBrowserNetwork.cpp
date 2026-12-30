// CharacterBrowserNetwork.cpp - Network/download (extracted from CharacterBrowser.cpp).

#include "panels/characters/CharacterBrowser.h"
#include "panels/characters/CharacterDownload.h"
#include "LibraryFiles.h"
#include "panels/characters/CharacterThumbnailCache.h"
#include "Theme.h"
#include "QtHelpers.h"

#ifdef ROUNDTABLE_HAS_SPINE
#include "spine/ModelManager.h"


#endif

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QPointer>
#include <QSet>
#include <QTemporaryDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QSaveFile>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProgressBar>
#include <QRegularExpression>
#include <spdlog/spdlog.h>

namespace {
    const QString NIKKE_DB_API     = QStringLiteral("https://api.github.com/repos/Nikke-db/nikke-db.github.io/contents/l2d");
    const QString NIKKE_DB_RAW     = QStringLiteral("https://raw.githubusercontent.com/Nikke-db/nikke-db.github.io/main/l2d");
    const QString NIKKE_DB_L2D_JSON = QStringLiteral("https://raw.githubusercontent.com/Nikke-db/nikke-db-vue/main/src/utils/json/l2d.json");
}

namespace rt {

namespace {

bool completeOutfit(const QDir& stage, const QStringList& files)
{
    QSet<QString> names;
    QSet<QString> skeletons, atlases;
    for (const auto& relative : files) {
        const auto parts = relative.split('/');
        if (parts.size() > 2 || names.contains(relative.toCaseFolded())) return false;
        for (const auto& part : parts)
            if (!library::validLeaf(part)) return false;
        const auto path = stage.filePath(relative);
        const QFileInfo info(path);
        if (!info.isFile() || !info.size() || library::isLinked(path)
            || library::isLinked(info.absolutePath())) return false;
        names.insert(relative.toCaseFolded());
        const auto folder = parts.size() == 1 ? QString() : parts.front() + '/';
        if (relative.endsWith(".skel", Qt::CaseInsensitive)) skeletons.insert(folder);
        if (relative.endsWith(".atlas", Qt::CaseInsensitive)) atlases.insert(folder);
    }
    if (!skeletons.contains(QString()) || skeletons != atlases) return false;

    for (const auto& relative : files) {
        if (!relative.endsWith(".atlas", Qt::CaseInsensitive)) continue;
        const auto folder = relative.left(relative.lastIndexOf('/') + 1);
        QFile atlas(stage.filePath(relative));
        if (!atlas.open(QIODevice::ReadOnly | QIODevice::Text)) return false;
        bool needPage = true, found = false;
        while (!atlas.atEnd()) {
            auto line = QString::fromUtf8(atlas.readLine()).trimmed();
            if (line.isEmpty()) { needPage = true; continue; }
            if (!needPage) continue;
            const auto page = folder + line;
            if (!library::validLeaf(line) || !line.endsWith(".png", Qt::CaseInsensitive)
                || !names.contains(page.toCaseFolded())) return false;
            QImageReader reader(stage.filePath(page));
            if (!reader.canRead() || !reader.size().isValid()) return false;
            found = true;
            needPage = false;
        }
        if (!found || atlas.error() != QFileDevice::NoError) return false;
    }
    return true;
}

} // namespace

bool character_download::installed(const QString& target)
{
    if (!QDir(target).exists() || library::isLinked(target)) return false;
    QStringList files;
    for (const QString& prefix : QStringList{"", "aim/", "cover/"}) {
        const QDir dir(QDir(target).filePath(prefix));
        if (!dir.exists()) continue;
        if (library::isLinked(dir.absolutePath())) return false;
        for (const auto& leaf : dir.entryList({"*.skel", "*.atlas", "*.png"}, QDir::Files))
            files.append(prefix + leaf);
    }
    return completeOutfit(QDir(target), files);
}

bool character_download::activate(QTemporaryDir& stage, const QString& outfitPath, const QStringList& files)
{
    if (!stage.isValid() || !completeOutfit(QDir(stage.path()), files)) return false;
    const QDir target(outfitPath);
    const auto character = QFileInfo(outfitPath).absolutePath();
    if (library::isLinked(outfitPath) || library::isLinked(character)
        || library::isLinked(QFileInfo(character).absolutePath())) return false;
    for (const auto& relative : files) {
        const QFileInfo dest(target.filePath(relative));
        if (library::isLinked(dest.filePath()) || library::isLinked(dest.absolutePath())
            || (dest.exists() && !dest.isFile())) return false;
    }
    QStringList published, backedUp;
    const auto backup = [&](const QString& name) { return stage.filePath(".previous/" + name); };
    auto rollback = [&] {
        bool restored = true;
        for (const auto& name : published)
            restored &= QFile::rename(target.filePath(name), stage.filePath(name));
        for (const auto& name : backedUp)
            restored &= QFile::rename(backup(name), target.filePath(name));
        if (!restored) {
            stage.setAutoRemove(false);
            spdlog::warn("Character download: previous files retained at {}", stage.path().toStdString());
        }
        return false;
    };
    for (const auto& name : files) {
        const auto path = target.filePath(name);
        if (!QDir().mkpath(QFileInfo(path).absolutePath())) return rollback();
        if (QFileInfo::exists(path)) {
            // Local metadata edits take precedence over repository defaults.
            if (name.endsWith(".json", Qt::CaseInsensitive) || name.endsWith(".txt", Qt::CaseInsensitive))
                continue;
            if (!QDir().mkpath(QFileInfo(backup(name)).absolutePath())
                || !QFile::rename(path, backup(name))) return rollback();
            backedUp.append(name);
        }
        if (!QFile::rename(stage.filePath(name), path)) return rollback();
        published.append(name);
    }
    return true;
}

void CharacterBrowser::enqueueModelRequest(const QString& url, std::function<void(QNetworkReply*)> complete)
{
    m_modelRequests.emplace_back(url, std::move(complete));
    pumpModelRequests();
}

void CharacterBrowser::pumpModelRequests()
{
    // Bound both the listing requests and the larger image downloads across
    // every queued character and outfit, including retries.
    while (m_activeModelRequests < 4 && !m_modelRequests.empty()) {
        auto request = std::move(m_modelRequests.front());
        m_modelRequests.pop_front();
        QNetworkRequest network{QUrl(request.first)};
        network.setRawHeader("User-Agent", "ROUNDTABLE-NLE/2.0");
        network.setTransferTimeout(60000);
        ++m_activeModelRequests;
        auto* reply = m_networkManager->get(network);
        connect(reply, &QNetworkReply::finished, this,
            [this, reply, complete = std::move(request.second)] {
                QPointer<CharacterBrowser> guard(this);
                reply->deleteLater();
                --m_activeModelRequests;
                complete(reply);
                if (guard) pumpModelRequests();
            });
    }
}

void CharacterBrowser::fetchRemoteCharacterList()
{
    m_statusLabel->setText(tr("Checking NKAS and Nikke-DB..."));
    const QStringList urls{"https://nkas-l2d.pages.dev/characters.json",
                           "https://nkas-l2d.pages.dev/new.json",
                           NIKKE_DB_API, NIKKE_DB_L2D_JSON};
    struct Refresh {
        QJsonDocument documents[4];
        int pending = 4;
    };
    auto state = std::make_shared<Refresh>();
    for (int i = 0; i < urls.size(); ++i) {
        enqueueModelRequest(urls[i], [this, state, i](QNetworkReply* reply) {
            if (reply->error() == QNetworkReply::NoError)
                state->documents[i] = QJsonDocument::fromJson(reply->readAll());
            if (--state->pending) return;

            const auto& data = state->documents;
            const auto sources = character_download::catalog(
                data[0].object(), data[1].array(), data[2].array(), data[3].array());
            m_refreshBtn->setText(QString::fromUtf8("\xF0\x9F\x94\x84  Refresh"));
            m_refreshBtn->setEnabled(true);
            if (sources.names.isEmpty()) {
                populateCharacterList();
                m_statusLabel->setText(tr("Catalogs unavailable. Showing saved characters."));
                return;
            }

            m_remoteCharIds.clear();
            for (auto it = sources.names.begin(); it != sources.names.end(); ++it)
                m_remoteCharIds.insert(it.key());
            m_nkasIds = sources.nkas;
            m_nkasNames.clear();
            const auto names = data[0].object();
            for (auto it = m_nkasIds.begin(); it != m_nkasIds.end(); ++it)
                if (!it.key().contains('_'))
                    m_nkasNames.insert(it.key(), names.value(it.value()).toString().trimmed());
            m_recentOutfits = sources.recent;

            // ModelManager reads this file next to the downloaded characters.
            // Preserve extra fields and never overwrite unreadable metadata.
            const auto path = QDir(downloadedCharacterAssetsDir()).filePath("character_metadata.json");
            QFile file(path);
            QJsonObject root;
            bool writable = !file.exists();
            if (file.open(QIODevice::ReadOnly)) {
                root = QJsonDocument::fromJson(file.readAll()).object();
                file.close();
                writable = root.value("characters").isObject();
            }
            auto chars = root.value("characters").toObject();
            const int added = character_download::mergeCharacters(chars, sources);
            bool saved = false;
            if (added && writable) {
                root["characters"] = chars;
                const auto bytes = QJsonDocument(root).toJson();
                QSaveFile out(path);
                saved = out.open(QIODevice::WriteOnly) && out.write(bytes) == bytes.size() && out.commit();
            }
            m_metadataLoaded = false;
            loadMetadata();
            if (added && !saved) {
                character_download::mergeCharacters(m_cachedCharacters, sources);
                m_metadataLoaded = true;
            }
            if (saved) rescanCharacterModels(m_modelManager);
            populateCharacterList();
            if (added && !saved)
                m_statusLabel->setText(tr("New models available for this session. Could not save catalog."));
            else if (sources.nkas.isEmpty())
                m_statusLabel->setText(tr("NKAS unavailable. Showing Nikke-DB and saved characters."));
            else if (data[2].array().isEmpty() && data[3].array().isEmpty())
                m_statusLabel->setText(tr("Nikke-DB unavailable. Showing NKAS and saved characters."));
        });
    }
}

void CharacterBrowser::downloadCharacterModel(const QString& repoPath,
                                               const QString& charName,
                                               const QString& outfitName,
                                               std::function<void(bool, const QString&)> onOutfitComplete,
                                               std::function<void(int, int)> onFileProgress)
{
    // Resolve display name if not provided
    QString displayName = charName;
    if (displayName.isEmpty()) {
        displayName = repoPath;
        loadMetadata();
        // repoPath might be "c010" or "c010_02" — base charId is first part
        QString baseId = repoPath.contains('_') ? repoPath.left(repoPath.indexOf('_')) : repoPath;
        if (m_cachedCharacters.contains(baseId)) {
            QString name = m_cachedCharacters.value(baseId).toObject().value("name").toString();
            if (!name.isEmpty())
                displayName = name;
        }
    }

    // Sanitize for Windows filesystem (replace illegal path characters)
    for (QChar& c : displayName) {
        if (c == ':' || c == '*' || c == '?' || c == '"' ||
            c == '<' || c == '>' || c == '|')
            c = '_';
    }
    while (displayName.endsWith('.') || displayName.endsWith(' '))
        displayName.chop(1);

    if (!library::validLeaf(displayName) || !library::validLeaf(outfitName) || !library::validLeaf(repoPath)) {
        if (onOutfitComplete) onOutfitComplete(false, displayName + ": invalid outfit path");
        return;
    }
    QString targetDir = QDir(rt::downloadedCharacterAssetsDir())
                            .filePath(QString("characters/%1/%2")
                                          .arg(displayName, outfitName));

    if (character_download::installed(targetDir)) {
        if (onFileProgress) onFileProgress(1, 1);
        if (onOutfitComplete) onOutfitComplete(true, {});
        return;
    }

    // Before the first refresh, derive the NKAS path from the stable local ID.
    const auto id = m_nkasIds.isEmpty() ? character_download::nkasId(repoPath)
                                        : m_nkasIds.value(repoPath);
    auto legacy = [this, repoPath, displayName, outfitName, targetDir, onOutfitComplete, onFileProgress] {
        downloadLegacy(repoPath, displayName, outfitName, targetDir, onOutfitComplete, onFileProgress);
    };
    if (id.isEmpty()) return legacy();

    character_download::fetchNkas(id, downloadedCharacterAssetsDir(), targetDir,
        [this](const QString& url, character_download::Response respond) {
            enqueueModelRequest(url, [respond = std::move(respond)](QNetworkReply* reply) {
                const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                if (reply->error() != QNetworkReply::NoError)
                    return respond(status == 404 ? 404 : 0, {});
                const auto data = reply->readAll();
                const auto size = reply->header(QNetworkRequest::ContentLengthHeader);
                if (size.isValid() && size.toLongLong() != data.size()) return respond(0, {});
                respond(status, data);
            });
        }, onFileProgress,
        [this, displayName, id, legacy, onOutfitComplete](bool ok) {
            if (!ok) {
                spdlog::warn("NKAS outfit {} unavailable or incomplete, trying Nikke-DB", id.toStdString());
                return legacy();
            }
            renderAndCacheCharacterThumbnail(displayName.toStdString());
            if (onOutfitComplete) onOutfitComplete(true, {});
        });
}

void CharacterBrowser::downloadLegacy(const QString& repoPath, const QString& displayName,
                                      const QString& outfitName, const QString& targetDir,
                                      OutfitComplete onOutfitComplete, FileProgress onFileProgress)
{
    spdlog::info("CharacterBrowser: Fetching file list from: l2d/{}", repoPath.toStdString());

    // Fetch the directory listing from GitHub API
    const QString apiUrl = NIKKE_DB_API + "/" + repoPath;
    enqueueModelRequest(apiUrl, [this, repoPath, displayName, outfitName, targetDir,
         onOutfitComplete = std::move(onOutfitComplete),
         onFileProgress = std::move(onFileProgress)](QNetworkReply* reply) {
        if (reply->error() != QNetworkReply::NoError) {
            auto errStr = reply->errorString();
            spdlog::error("CharacterBrowser: Failed to list files for {}: {}",
                          repoPath.toStdString(), errStr.toStdString());
            m_statusLabel->setText("Download failed: " + errStr);
            if (onOutfitComplete)
                onOutfitComplete(false, QString("%1 (%2): %3").arg(displayName, outfitName, errStr));
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        if (!doc.isArray()) {
            spdlog::error("CharacterBrowser: Unexpected response for {}", repoPath.toStdString());
            m_statusLabel->setText("Download failed: bad response");
            if (onOutfitComplete)
                onOutfitComplete(false, QString("%1 (%2): unexpected response; the remote "
                                                 "repository may have changed")
                                            .arg(displayName, outfitName));
            return;
        }

        const auto assets = rt::downloadedCharacterAssetsDir();
        if (!QDir().mkpath(assets)) {
            if (onOutfitComplete) onOutfitComplete(false, displayName + ": cannot create assets directory");
            return;
        }
        struct DownloadState {
            explicit DownloadState(const QString& root)
                : stage(QDir(root).filePath(".roundtable-outfit-XXXXXX")) {}
            QTemporaryDir stage;
            QStringList files;
            QSet<QString> names;
            int downloaded = 0;
            int failed = 0;
            int pendingLists = 1;
            bool finished = false;
        };
        auto state = std::make_shared<DownloadState>(assets);
        if (!state->stage.isValid()) {
            if (onOutfitComplete) onOutfitComplete(false, displayName + ": cannot stage outfit");
            return;
        }

        auto checkComplete = [this, displayName, outfitName, targetDir, state, onOutfitComplete]() {
            if (state->finished || state->pendingLists || state->downloaded != state->files.size()) return;
            state->finished = true;
            if (!state->failed && !character_download::activate(state->stage, targetDir, state->files))
                ++state->failed;
            if (state->failed) {
                m_statusLabel->setText(QString("Downloaded %1 (%2 failed)").arg(displayName).arg(state->failed));
            } else {
                m_statusLabel->setText(QString("Downloaded %1 (%2 files)").arg(displayName).arg(state->files.size()));
                renderAndCacheCharacterThumbnail(displayName.toStdString());
            }
            if (onOutfitComplete)
                onOutfitComplete(!state->failed, !state->failed ? QString()
                    : QString("%1 (%2): %3 file(s) failed").arg(displayName, outfitName).arg(state->failed));
        };

        auto queueFiles = [this, state, checkComplete, onFileProgress, repoPath](
                const QJsonArray& listing, const QString& folder) {
            static const QStringList suffixes = {"skel", "atlas", "png", "json", "txt"};
            for (const auto& value : listing) {
                const auto item = value.toObject();
                if (item.value("type").toString() != "file") continue;
                const auto name = item.value("name").toString();
                if (!suffixes.contains(QFileInfo(name).suffix(), Qt::CaseInsensitive)) continue;
                const auto relative = folder + name;
                if (!library::validLeaf(name) || state->names.contains(relative.toCaseFolded())) {
                    ++state->failed;
                    continue;
                }
                auto url = item.value("download_url").toString();
                if (url.isEmpty()) url = NIKKE_DB_RAW + "/" + repoPath + "/" + relative;
                const auto path = state->stage.filePath(relative);
                if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
                    ++state->failed;
                    continue;
                }
                state->names.insert(relative.toCaseFolded());
                state->files.append(relative);
                downloadFile(url, path, [state, checkComplete, onFileProgress](bool ok) {
                    ++state->downloaded;
                    if (!ok) ++state->failed;
                    if (onFileProgress) onFileProgress(state->downloaded, static_cast<int>(state->files.size()));
                    checkComplete();
                });
            }
        };

        queueFiles(doc.array(), {});
        for (const auto& value : doc.array()) {
            const auto item = value.toObject();
            if (item.value("type").toString() != "dir") continue;
            const auto name = item.value("name").toString();
            if (!library::validLeaf(name) || name.compare(".previous", Qt::CaseInsensitive) == 0
                || state->names.contains(name.toCaseFolded())) {
                ++state->failed;
                continue;
            }
            state->names.insert(name.toCaseFolded());
            ++state->pendingLists;
            enqueueModelRequest(NIKKE_DB_API + "/" + repoPath + "/" + name,
                [state, name, queueFiles, checkComplete](QNetworkReply* subReply) {
                    const auto listing = QJsonDocument::fromJson(subReply->readAll());
                    if (subReply->error() != QNetworkReply::NoError || !listing.isArray()) ++state->failed;
                    else queueFiles(listing.array(), name + "/");
                    --state->pendingLists;
                    checkComplete();
                });
        }
        --state->pendingLists;
        checkComplete();
    });
}

void CharacterBrowser::downloadFile(const QString& remotePath, const QString& localPath,
                                     std::function<void(bool)> callback)
{
    enqueueModelRequest(remotePath, [localPath, cb = std::move(callback)](QNetworkReply* reply) {
        if (reply->error() != QNetworkReply::NoError) {
            cb(false);
            return;
        }
        const auto data = reply->readAll();
        const auto size = reply->header(QNetworkRequest::ContentLengthHeader);
        QSaveFile file(localPath);
        cb(!data.isEmpty() && (!size.isValid() || data.size() == size.toLongLong())
           && file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit());
    });
}

// ═════════════════════════════════════════════════════════════════════════════
// Metadata caching (P1)
// ═════════════════════════════════════════════════════════════════════════════

void CharacterBrowser::loadMetadata()
{
    if (m_metadataLoaded) return;

    QFile bundled(QDir(bundledAssetsDir()).filePath("character_metadata.json"));
    m_cachedCharacters = {};
    if (bundled.open(QIODevice::ReadOnly))
        m_cachedCharacters = QJsonDocument::fromJson(bundled.readAll()).object().value("characters").toObject();

    // Older installs may have a user catalog. Keep its overrides while still
    // seeing newly discovered characters and outfits in the shared catalog.
    QFile user(QDir(userDataDir()).filePath("character_metadata.json"));
    if (user.open(QIODevice::ReadOnly)) {
        const auto overrides = QJsonDocument::fromJson(user.readAll()).object().value("characters").toObject();
        for (auto it = overrides.begin(); it != overrides.end(); ++it) {
            auto character = it.value().toObject();
            auto outfits = character.value("outfits").toObject();
            const auto bundledOutfits = m_cachedCharacters.value(it.key()).toObject().value("outfits").toObject();
            for (auto o = bundledOutfits.begin(); o != bundledOutfits.end(); ++o)
                if (!outfits.contains(o.key())) outfits[o.key()] = o.value();
            character["outfits"] = outfits;
            m_cachedCharacters[it.key()] = character;
        }
    }
    m_metadataLoaded = true;
}

} // namespace rt
