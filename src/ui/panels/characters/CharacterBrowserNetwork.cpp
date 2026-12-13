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

bool completeOutfit(const QTemporaryDir& stage, const QStringList& files)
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
    if (skeletons.isEmpty() || skeletons != atlases) return false;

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

bool character_download::activate(QTemporaryDir& stage, const QString& outfitPath, const QStringList& files)
{
    if (!stage.isValid() || !completeOutfit(stage, files)) return false;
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
    m_statusLabel->setText("Fetching character list from Nikke DB...");

    QNetworkRequest request{QUrl(NIKKE_DB_API)};
    request.setRawHeader("User-Agent", "ROUNDTABLE-NLE/2.0");

    auto* reply = m_networkManager->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();

        if (reply->error() != QNetworkReply::NoError) {
            spdlog::warn("CharacterBrowser: Failed to fetch remote list: {}",
                         reply->errorString().toStdString());
            m_statusLabel->setText("Failed to fetch remote list");
            m_refreshBtn->setText(QStringLiteral("\xF0\x9F\x94\x84  Refresh"));
            m_refreshBtn->setEnabled(true);
            populateCharacterList();
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        if (!doc.isArray()) {
            spdlog::warn("CharacterBrowser: Unexpected API response format");
            m_refreshBtn->setText(QStringLiteral("\xF0\x9F\x94\x84  Refresh"));
            m_refreshBtn->setEnabled(true);
            populateCharacterList();
            return;
        }

        m_remoteCharIds.clear();
        // Only accept directories matching character ID patterns (c###, c###_##)
        // to exclude story CGs, event scenes, backgrounds, and other non-character assets
        static QRegularExpression charIdRe(QStringLiteral("^c\\d+(_\\d+)?$"));
        for (const auto& val : doc.array()) {
            QJsonObject item = val.toObject();
            if (item.value("type").toString() == "dir") {
                QString name = item.value("name").toString();
                if (charIdRe.match(name).hasMatch())
                    m_remoteCharIds.insert(name);
            }
        }

        spdlog::info("CharacterBrowser: Found {} remote characters", m_remoteCharIds.size());

        // Also fetch l2d.json to get display names for new character IDs
        fetchRemoteL2dNames();
    });
}

void CharacterBrowser::fetchRemoteL2dNames()
{
    m_statusLabel->setText("Fetching character names from Nikke DB...");

    QNetworkRequest request{QUrl(NIKKE_DB_L2D_JSON)};
    request.setRawHeader("User-Agent", "ROUNDTABLE-NLE/2.0");

    auto* reply = m_networkManager->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();

        if (reply->error() != QNetworkReply::NoError) {
            spdlog::warn("CharacterBrowser: Failed to fetch l2d.json: {}",
                         reply->errorString().toStdString());
            m_statusLabel->setText("Character list updated (names unavailable)");
            m_refreshBtn->setText(QStringLiteral("\xF0\x9F\x94\x84  Refresh"));
            m_refreshBtn->setEnabled(true);
            populateCharacterList();
            return;
        }

        QJsonDocument remoteDoc = QJsonDocument::fromJson(reply->readAll());
        if (!remoteDoc.isArray()) {
            spdlog::warn("CharacterBrowser: l2d.json is not an array");
            m_refreshBtn->setText(QStringLiteral("\xF0\x9F\x94\x84  Refresh"));
            m_refreshBtn->setEnabled(true);
            populateCharacterList();
            return;
        }

        // Load the local metadata file
        QJsonObject root;
        QJsonObject chars;
        {
            QFile metaFile("assets/character_metadata.json");
            metaFile.open(QIODevice::ReadOnly);
            if (metaFile.isOpen()) {
                QJsonDocument localDoc = QJsonDocument::fromJson(metaFile.readAll());
                metaFile.close();
                root = localDoc.object();
                chars = root.value("characters").toObject();
            }
        }

        // Merge entries from l2d.json that aren't already in the local metadata
        int added = 0;
        // Regex to detect outfit variant IDs: c501_01, c010_02, c9000_01, etc.
        static QRegularExpression variantRe(QStringLiteral("^(c\\d{2,4})_(\\d{2})$"));

        QJsonArray remoteArray = remoteDoc.array();

        // --- First pass: process base character entries (no _XX suffix) ---
        for (const auto& val : remoteArray) {
            QJsonObject entry = val.toObject();
            QString id   = entry.value("id").toString();
            QString name = entry.value("name").toString();
            if (id.isEmpty() || name.isEmpty()) continue;

            // Skip non-character entries (story CGs, event scenes, etc.)
            if (!id.startsWith("c")) continue;

            // Skip variant IDs in this pass — handled in second pass
            if (variantRe.match(id).hasMatch()) continue;

            if (chars.contains(id)) {
                // If existing entry has a placeholder name (raw ID), upgrade it
                QString existingName = chars[id].toObject().value("name").toString();
                if (existingName == id) {
                    QJsonObject existing = chars[id].toObject();
                    existing["name"] = name;
                    QJsonObject outfits = existing["outfits"].toObject();
                    if (outfits.contains("default")) {
                        QJsonObject def = outfits["default"].toObject();
                        def["display_name"] = name;
                        outfits["default"] = def;
                    }
                    existing["outfits"] = outfits;
                    chars[id] = existing;
                    ++added;
                    spdlog::info("CharacterBrowser: Upgraded placeholder name for {} -> {}",
                                 id.toStdString(), name.toStdString());
                }
                continue;
            }

            // Determine category: c9xxx = NPC, others = Character
            QString category = QStringLiteral("Character");
            if (id.startsWith("c9") && id.length() >= 5)
                category = QStringLiteral("NPC");

            // Build the new metadata entry
            QJsonObject outfitDefault;
            outfitDefault["display_name"] = name;
            outfitDefault["variants"] = QJsonArray({"default", "aim", "cover"});

            QJsonObject outfits;
            outfits["default"] = outfitDefault;

            QJsonObject charEntry;
            charEntry["name"] = name;
            charEntry["category"] = category;
            charEntry["has_mouth_animation"] = true;
            charEntry["outfits"] = outfits;

            chars[id] = charEntry;
            ++added;
        }

        // --- Second pass: merge outfit variants into base character entries ---
        for (const auto& val : remoteArray) {
            QJsonObject entry = val.toObject();
            QString id   = entry.value("id").toString();
            QString name = entry.value("name").toString();
            if (id.isEmpty() || name.isEmpty()) continue;

            QRegularExpressionMatch match = variantRe.match(id);
            if (!match.hasMatch()) continue;

            QString baseId    = match.captured(1);
            QString outfitKey = QStringLiteral("outfit_") + match.captured(2);

            // Ensure base character exists in metadata
            if (!chars.contains(baseId)) continue;

            QJsonObject baseEntry = chars[baseId].toObject();
            QJsonObject outfits = baseEntry["outfits"].toObject();

            if (!outfits.contains(outfitKey)) {
                QJsonObject outfitObj;
                outfitObj["display_name"] = name;
                outfitObj["variants"] = QJsonArray({"default", "aim", "cover"});
                outfits[outfitKey] = outfitObj;
                baseEntry["outfits"] = outfits;
                chars[baseId] = baseEntry;
                ++added;
                spdlog::info("CharacterBrowser: Merged outfit {} -> {} as {}",
                             id.toStdString(), baseId.toStdString(), outfitKey.toStdString());
            }

            // Remove standalone variant entry if it was previously created
            if (chars.contains(id)) {
                chars.remove(id);
                spdlog::info("CharacterBrowser: Removed standalone variant entry {}",
                             id.toStdString());
            }
        }

        // --- Clean up: remove any existing story/CG/scene entries from metadata ---
        QStringList keysToRemove;
        for (auto it = chars.begin(); it != chars.end(); ++it) {
            const QString& key = it.key();
            if (!key.startsWith("c"))
                keysToRemove.append(key);
        }
        for (const auto& key : keysToRemove)
            chars.remove(key);

        // Add placeholder entries for remote IDs not found in any data source
        // (e.g. new characters whose names haven't been added to l2d.json yet)
        int placeholders = 0;
        for (const QString& remoteId : m_remoteCharIds) {
            if (chars.contains(remoteId)) continue;
            if (!remoteId.startsWith("c")) continue;

            // Skip variant IDs — they belong as outfits on the base character
            if (variantRe.match(remoteId).hasMatch()) continue;

            QString category = QStringLiteral("Character");
            if (remoteId.startsWith("c9") && remoteId.length() >= 5)
                category = QStringLiteral("NPC");

            QJsonObject outfitDefault;
            outfitDefault["display_name"] = remoteId;
            outfitDefault["variants"] = QJsonArray({"default", "aim", "cover"});

            QJsonObject outfits;
            outfits["default"] = outfitDefault;

            QJsonObject charEntry;
            charEntry["name"] = remoteId;
            charEntry["category"] = category;
            charEntry["has_mouth_animation"] = true;
            charEntry["outfits"] = outfits;

            chars[remoteId] = charEntry;
            ++placeholders;
        }
        if (placeholders > 0) {
            added += placeholders;
            spdlog::info("CharacterBrowser: Added {} placeholder entries for unnamed remote characters",
                         placeholders);
        }

        if (added > 0) {
            root["characters"] = chars;
            QSaveFile outFile("assets/character_metadata.json");
            if (outFile.open(QIODevice::WriteOnly)) {
                outFile.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
                outFile.commit();
                spdlog::info("CharacterBrowser: Added {} new characters ({} named, {} unnamed)",
                             added, added - placeholders, placeholders);
            }

            // Reload metadata cache
            m_metadataLoaded = false;
        }

        m_statusLabel->setText(QString("Updated — %1 new characters added").arg(added));
        m_refreshBtn->setText(QStringLiteral("\xF0\x9F\x94\x84  Refresh"));
        m_refreshBtn->setEnabled(true);
        populateCharacterList();
    });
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

void CharacterBrowser::resolveCharacterName(const QString& /*charId*/) const
{
    // Utility to resolve character ID to name from metadata
    // (currently unused externally, but available for future use)
}

// ═════════════════════════════════════════════════════════════════════════════
// Metadata caching (P1)
// ═════════════════════════════════════════════════════════════════════════════

void CharacterBrowser::loadMetadata()
{
    if (m_metadataLoaded) return;

    QFile metaFile(rt::userDataDir() + "/character_metadata.json");
    if (!metaFile.open(QIODevice::ReadOnly)) {
        // Fall back to bundled metadata in install directory
        metaFile.setFileName("assets/character_metadata.json");
        metaFile.open(QIODevice::ReadOnly);
    }
    if (metaFile.isOpen()) {
        QJsonDocument doc = QJsonDocument::fromJson(metaFile.readAll());
        metaFile.close();
        m_cachedCharacters = doc.object().value("characters").toObject();
        m_metadataLoaded = true;
        spdlog::info("CharacterBrowser: Cached {} character metadata entries",
                     m_cachedCharacters.size());
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// Context menu (F4)
// ═════════════════════════════════════════════════════════════════════════════

} // namespace rt
