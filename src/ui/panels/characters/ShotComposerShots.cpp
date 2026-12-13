/*
 * ShotComposerShots.cpp — Shot CRUD and configuration for ShotComposer.
 * Extracted from ShotComposer.cpp for maintainability.
 */

#include "panels/characters/ShotComposer.h"
#include "PathUtils.h"

#include "panels/characters/ShotComposerInternal.h"
#include "Theme.h"

#ifdef ROUNDTABLE_HAS_SPINE
#include "spine/ModelManager.h"
#include "spine/AnimationVideoCache.h"
#include "widgets/SpinePreviewWidget.h"
#endif

#include <QFileInfo>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QComboBox>
#include <QCheckBox>
#include <QMap>
#include <QMessageBox>
#include <QSet>

#include <fstream>
#include <spdlog/spdlog.h>

namespace rt {

void ShotComposer::showPresetSaveError(const QString& action)
{
    QString detail = QString::fromStdString(m_presetManager.lastError());
    if (detail.isEmpty())
        detail = tr("The storage operation failed.");
    QMessageBox::warning(
        this, tr("Shot Library"), tr("%1\n\n%2").arg(action, detail));
}

// =====================================================================
//  Configuration
// =====================================================================

void ShotComposer::setModelManager(ModelManager* mgr)
{
    m_modelManager = mgr;
    refreshCharacterLibrary();
}

void ShotComposer::setAnimVideoCache(const AnimationVideoCache* cache)
{
    m_animVideoCache = cache;
    refreshCharacterLibrary();
}

void ShotComposer::setPresetsDirectory(const std::filesystem::path& dir)
{
    if (dir != m_presetManager.directory()) m_lastSavedName.clear();
    m_presetManager.scan(dir);
    if (m_migratePresetsBtn)
        m_migratePresetsBtn->setVisible(!m_presetManager.legacyPresets().empty());
    loadDefaults();
    refreshShotList();
    // Aliases live beside shot presets, so the character asset library must
    // be rebuilt after this scan even if ModelManager was attached earlier.
    refreshCharacterLibrary();
    refreshBackgroundLibrary();
    refreshVideoLibrary();
    refreshPuppetLibrary();
}

void ShotComposer::migrateLegacyPresets()
{
    const auto items = m_presetManager.legacyPresets();
    if (items.empty()) return;
    QStringList paths;
    for (const auto& item : items) {
        const auto source = QString::fromStdString(pathToUtf8(item.source));
        const auto destination = item.destination.empty()
            ? tr("Reserved name. Original stays in place.")
            : QString::fromStdString(pathToUtf8(item.destination));
        paths << tr("%1\n    → %2").arg(source, destination);
    }
    QMessageBox preview(QMessageBox::Question, tr("Organize Legacy Shots"),
        tr("Organize %1 legacy shot file(s) into show folders?\n\n"
           "The original moves to the _legacy folder only after the new copy is verified. "
           "Different versions stay in place. Review file paths in Details.").arg(items.size()),
        QMessageBox::Yes | QMessageBox::Cancel, this);
    preview.setDetailedText(paths.join("\n\n"));
    preview.setDefaultButton(QMessageBox::Cancel);
    if (preview.exec() != QMessageBox::Yes) return;

    QStringList failures;
    for (const auto& item : items) {
        if (!m_presetManager.migrateLegacyPreset(item.source))
            failures << QString::fromStdString(pathToUtf8(item.source)) + "\n" +
                        QString::fromStdString(m_presetManager.lastError());
    }
    m_migratePresetsBtn->setVisible(!m_presetManager.legacyPresets().empty());
    refreshShotList();
    if (!failures.empty()) {
        QMessageBox report(QMessageBox::Warning, tr("Legacy Shots Kept"),
            tr("%1 file(s) stayed in place. Review Details for paths and reasons.")
                .arg(failures.size()), QMessageBox::Ok, this);
        report.setDetailedText(failures.join("\n\n"));
        report.exec();
    }
}

void ShotComposer::loadDefaults()
{
    m_characterDefaults.clear();
    auto dir = m_presetManager.directory();
    if (dir.empty()) return;
    auto path = dir / "_defaults.json";
    std::ifstream f(path);
    if (!f.is_open()) return;
    std::string contents((std::istreambuf_iterator<char>(f)),
                          std::istreambuf_iterator<char>());
    auto doc = QJsonDocument::fromJson(QByteArray::fromStdString(contents));
    if (!doc.isObject()) return;
    auto obj = doc.object();
    for (auto it = obj.begin(); it != obj.end(); ++it)
        m_characterDefaults[it.key().toStdString()] = it.value().toString().toStdString();
}

void ShotComposer::ensureDefaultShotsForCharacters(const QStringList& characters)
{
    bool added = false;
    for (const auto& charName : characters) {
        std::string name = charName.toStdString();
        // Check if a default shot already exists for this character
        std::string defaultName = name + " (Default)";
        if (m_presetManager.hasPreset(defaultName))
            continue;

        // Also check upper-case variant
        std::string upperName = charName.toUpper().toStdString() + " (Default)";
        if (m_presetManager.hasPreset(upperName))
            continue;

        // Create a default shot preset for this character
        auto preset = ShotPreset::createDefault(name);
        preset.setName(defaultName);
        if (m_presetManager.saveNew(preset)) {
            spdlog::info("ShotComposer: Created default shot for '{}'", name);
            added = true;
        }
    }
    if (added)
        refreshShotList();
}

std::string ShotComposer::activeShowNamespace() const
{
    const QString show = activeShowFilter();
    if (show.isEmpty() || show == QStringLiteral("__UNASSIGNED__"))
        return {};                       // ALL SHOWS / NO SHOW → No-Show namespace
    return show.toStdString();
}

QString ShotComposer::activeCharFilter() const
{
    if (m_charFilterList) {
        auto* curItem = m_charFilterList->currentItem();
        if (curItem) {
            QString val = curItem->data(Qt::UserRole).toString();
            if (!val.isEmpty())
                return val;
        }
    }
    return m_charGroupFilterCombo
        ? m_charGroupFilterCombo->currentData().toString()
        : QString{};
}

QString ShotComposer::activeShowFilter() const
{
    if (m_showFilterList) {
        auto* curItem = m_showFilterList->currentItem();
        if (curItem) {
            QString val = curItem->data(Qt::UserRole).toString();
            if (!val.isEmpty())
                return val;
        }
    }
    return {};
}

QStringList ShotComposer::knownShows() const
{
    // Collect distinct show names — registered shows (the "+"-created registry)
    // plus shows actually used by shots. Case-insensitive dedupe, preserving
    // first-seen casing; result sorted alphabetically.
    QMap<QString, QString> byLower; // lower -> first-seen display
    for (const auto& s : m_presetManager.knownShows()) {
        QString qs = QString::fromStdString(s).trimmed();
        if (qs.isEmpty()) continue;
        QString key = qs.toLower();
        if (!byLower.contains(key))
            byLower.insert(key, qs);
    }
    for (const auto& [k, p] : m_presetManager.allPresets()) {
        (void)k;
        QString qs = QString::fromStdString(p.show()).trimmed();
        if (qs.isEmpty()) continue;
        QString key = qs.toLower();
        if (!byLower.contains(key))
            byLower.insert(key, qs);
    }
    QStringList out = byLower.values();
    std::sort(out.begin(), out.end(),
        [](const QString& a, const QString& b) {
            return a.compare(b, Qt::CaseInsensitive) < 0;
        });
    return out;
}

void ShotComposer::onShotShowsChanged()
{
    if (!m_showsEdit) return;
    if (m_currentShot.name().empty()) return;

    // A shot belongs to a single show (its namespace). The field is treated as
    // a single value (first entry if the user typed several). Changing it MOVES
    // the shot into that show's namespace.
    QString newShow;
    for (const QString& part : m_showsEdit->text().split(',', Qt::SkipEmptyParts)) {
        QString s = part.trimmed();
        if (!s.isEmpty()) { newShow = s; break; }
    }

    const std::string newShowStd = newShow.toStdString();
    if (newShowStd == m_currentShot.show())
        return; // no change

    auto moved = m_currentShot;
    moved.setShow(newShowStd);
    if (!(m_lastSavedName.empty() ? m_presetManager.saveNew(moved)
                                  : m_presetManager.saveRenamed(m_lastSavedName, moved))) {
        m_updating = true;
        m_showsEdit->setText(QString::fromStdString(m_currentShot.show()));
        m_updating = false;
        showPresetSaveError(tr("The shot could not be moved to the selected show."));
        return;
    }
    m_currentShot = std::move(moved);
    m_lastSavedName = ShotPresetManager::makeKey(newShowStd, m_currentShot.name());
    if (!newShowStd.empty() && !m_presetManager.addShow(newShowStd))
        showPresetSaveError(tr("The shot moved, but the show list could not be saved."));

    refreshShotList();
    emit shotChanged();
    spdlog::info("ShotComposer: moved shot '{}' to show '{}'",
                 m_currentShot.name(), newShowStd);
}

// =====================================================================
//  Shot management
// =====================================================================

void ShotComposer::newShot()
{
    bool ok = false;
    QString name = QInputDialog::getText(this, "New Shot", "Shot Name:",
                                         QLineEdit::Normal, "", &ok);
    if (!ok || name.trimmed().isEmpty()) return;
    newShot(name.trimmed());
}

void ShotComposer::newShot(const QString& name)
{
    ShotPreset created(name.toStdString());
    // The new shot lives in the active show's namespace, so creating
    // "CROWN (Default)" under one show never collides with another show's.
    created.setShow(activeShowNamespace());

    // If a specific character filter is active, auto-add that character
    QString filterVal = activeCharFilter();
    if (!filterVal.isEmpty() && !filterVal.startsWith(QStringLiteral("__"))) {
        std::string folderName = m_modelManager
            ? m_modelManager->getFolderName(filterVal.toStdString())
            : filterVal.toStdString();

        CharacterState ch;
        ch.characterName = folderName;
        ch.outfit    = "default";
        ch.animation = "idle";
        ch.isTalking = true;
        ch.posX      = 0.5f;
        ch.posY      = 0.75f;
        ch.scale     = 1.0f;

        // Check for video character (e.g. "Wells")
        {
            QString qFolder  = QString::fromStdString(folderName).toLower();
            QString qDisplay = filterVal.toLower();
            for (const auto& [fn, info] : videoCharacterFiles()) {
                if (QString::fromStdString(fn).toLower() == qFolder ||
                    QString::fromStdString(info.charName).toLower() == qDisplay) {
                    ch.videoMutePath = info.mutePath;
                    ch.videoTalkPath = info.talkPath;
                    break;
                }
            }
        }

        created.addCharacter(ch);
    }

    if (!m_presetManager.saveNew(created)) {
        showPresetSaveError(tr("The new shot could not be saved."));
        return;
    }
    m_currentShot = std::move(created);
    m_selectedLayer = -1;
    m_lastSavedName = ShotPresetManager::makeKey(m_currentShot.show(), m_currentShot.name());
    if (!m_currentShot.show().empty() && !m_presetManager.addShow(m_currentShot.show()))
        showPresetSaveError(tr("The shot was saved, but the show list could not be updated."));

    m_updating = true;
    m_shotNameEdit->setText(name);
    m_shotNameEdit->setEnabled(true);
    if (m_showsEdit) {
        m_showsEdit->setText(QString::fromStdString(m_currentShot.show()));
        m_showsEdit->setEnabled(true);
    }
    m_defaultShotCheck->setEnabled(true);
    m_defaultCharCombo->setEnabled(true);
    m_setDefaultBtn->setEnabled(true);
    m_defaultCharCombo->clear();
    m_updating = false;

    refreshLayerList();
    clearLayerProperties();
    refreshShotList();
    updatePreview();
    emit shotChanged();
}

void ShotComposer::setCurrentShot(const ShotPreset& preset)
{
    m_currentShot = preset;
    m_selectedLayer = -1;
    // Track the full (show/name) key so renames/moves clean up the old file.
    m_lastSavedName = m_presetManager.hasPreset(preset.show(), preset.name())
        ? ShotPresetManager::makeKey(preset.show(), preset.name()) : std::string{};

    // ── Migrate legacy video-character backgrounds → proper CharacterState ──
    // Old shots stored Wells as a Background with layerType="video".
    // Convert them to CharacterState entries so they get character properties.
    {
        const auto& vcFiles = videoCharacterFiles();
        // Collect indices to migrate (reverse order so removal doesn't shift)
        struct MigrationInfo {
            int bgIndex;
            std::string charName, mutePath, talkPath;
            BackgroundState bg;
        };
        std::vector<MigrationInfo> migrations;

        for (int i = 0; i < m_currentShot.backgroundCount(); ++i) {
            const auto* bg = m_currentShot.background(i);
            if (!bg || !bg->isVideo()) continue;

            // Extract filename from path and lowercase it
            QString qpath = QString::fromStdString(bg->path);
            std::string filename = QFileInfo(qpath).fileName().toLower().toStdString();
            auto it = vcFiles.find(filename);
            if (it != vcFiles.end()) {
                const auto& [charName, mutePath, talkPath] = it->second;
                migrations.push_back({i, charName, mutePath, talkPath, *bg});
            }
        }

        // Apply migrations (reverse order to preserve indices)
        for (auto rit = migrations.rbegin(); rit != migrations.rend(); ++rit) {
            // Check if this video character was already added
            bool alreadyExists = false;
            for (const auto& ch : m_currentShot.characters()) {
                if (ch.characterName == rit->charName && ch.isVideoCharacter()) {
                    alreadyExists = true;
                    break;
                }
            }

            // Create character from the old background
            CharacterState ch;
            ch.characterName = rit->charName;
            ch.videoMutePath = rit->mutePath;
            ch.videoTalkPath = rit->talkPath;
            ch.posX      = rit->bg.posX;
            ch.posY      = rit->bg.posY;
            ch.scale     = rit->bg.scale;
            ch.opacity   = rit->bg.opacity;
            ch.visible   = rit->bg.visible;
            ch.isTalking = (rit->bg.path.find("TALK") != std::string::npos);

            if (!alreadyExists) {
                // Remove the old background first, then add as character
                // We need to update layerOrder: find the bg's position, remove it,
                // then insert the new character at the same z-position
                int layerPos = m_currentShot.findLayerIndex(
                    {LayerType::Background, rit->bgIndex});
                m_currentShot.removeBackground(rit->bgIndex);
                int chIdx = m_currentShot.addCharacter(ch);
                // Move the new character to the same visual position
                if (layerPos >= 0) {
                    // addCharacter inserts at front (index 0), move it to layerPos
                    int newLayerIdx = m_currentShot.findLayerIndex(
                        {LayerType::Character, chIdx});
                    // Shift it to the right position via layer moves
                    while (newLayerIdx >= 0 && newLayerIdx < layerPos &&
                           newLayerIdx + 1 < m_currentShot.layerCount()) {
                        m_currentShot.moveLayerDown(newLayerIdx);
                        newLayerIdx++;
                    }
                }
                spdlog::info("ShotComposer: Migrated '{}' from video background to video character",
                             rit->charName);
            } else {
                // Just remove the duplicate background
                m_currentShot.removeBackground(rit->bgIndex);
                spdlog::info("ShotComposer: Removed duplicate video bg for '{}'",
                             rit->charName);
            }
        }
    }

    // Sanitize layer order after migration — remove any stale references
    // that could cause out-of-bounds access in updatePreview
    m_currentShot.ensureLayerOrder();

    m_updating = true;
    m_shotNameEdit->setText(QString::fromStdString(preset.name()));
    m_shotNameEdit->setEnabled(true);
    if (m_showsEdit) {
        m_showsEdit->setText(QString::fromStdString(m_currentShot.show()));
        m_showsEdit->setEnabled(true);
    }
    m_defaultShotCheck->setEnabled(true);
    m_defaultCharCombo->setEnabled(true);
    m_setDefaultBtn->setEnabled(true);

    refreshDefaultCharacterCombo();

    m_cameraZoomSpin->setValue(preset.cameraZoom() * 100.0);
    m_cameraPanXSpin->setValue(static_cast<double>(preset.cameraX()) * 100.0);
    m_cameraPanYSpin->setValue(static_cast<double>(preset.cameraY()) * 100.0);
    m_updating = false;

    // Apply camera transform now (spins were set with m_updating=true so
    // onCameraPropertyChanged didn't fire)
#ifdef ROUNDTABLE_HAS_SPINE
    if (m_spinePreview)
        m_spinePreview->setCameraTransform(
            preset.cameraZoom(),
            preset.cameraX(),
            preset.cameraY());
#endif

    refreshLayerList();

    // Auto-select the first character layer (or first layer) for preview
    if (m_currentShot.layerCount() > 0) {
        int firstCharLayer = -1;
        for (int i = 0; i < m_currentShot.layerCount(); ++i) {
            const auto& ref = m_currentShot.layerOrder()[static_cast<size_t>(i)];
            if (ref.type == LayerType::Character) {
                firstCharLayer = i;
                break;
            }
        }
        int autoSelect = (firstCharLayer >= 0) ? firstCharLayer : 0;
        selectLayer(autoSelect);
    } else {
        clearLayerProperties();
        updatePreview();
    }

    emit shotChanged();
}

bool ShotComposer::saveCurrentShot()
{
    if (m_currentShot.name().empty())
        return false;

    const auto currentKey = ShotPresetManager::makeKey(m_currentShot.show(), m_currentShot.name());
    const bool ok = m_lastSavedName.empty()
        ? m_presetManager.saveNew(m_currentShot)
        : m_presetManager.saveRenamed(m_lastSavedName, m_currentShot);
    if (ok) {
        m_lastSavedName = currentKey;
        // Generate & persist a thumbnail PNG next to the preset JSON
        saveShotThumbnail(m_currentShot);
        refreshShotList();
        refreshLayerList();
        emit shotChanged();
        spdlog::info("ShotComposer: Saved shot '{}'", m_currentShot.name());
    }
    return ok;
}

void ShotComposer::duplicateCurrentShot()
{
    if (m_currentShot.name().empty())
        return;

    // Generate a unique name within the same show namespace
    const std::string show = m_currentShot.show();
    std::string baseName = m_currentShot.name() + " Copy";
    std::string newName  = baseName;
    int counter = 2;
    while (m_presetManager.hasPreset(show, newName)) {
        newName = baseName + " " + std::to_string(counter++);
    }

    bool ok = false;
    QString name = QInputDialog::getText(this, "Duplicate Shot",
        "Name for the duplicate:", QLineEdit::Normal,
        QString::fromStdString(newName), &ok);
    if (!ok || name.trimmed().isEmpty())
        return;

    ShotPreset dupe = m_currentShot;   // keeps the same show
    dupe.setName(name.trimmed().toStdString());
    if (!m_presetManager.saveNew(dupe)) {
        showPresetSaveError(tr("The duplicate shot could not be saved."));
        return;
    }
    setCurrentShot(dupe);
    refreshShotList();

    spdlog::info("ShotComposer: Duplicated shot '{}' as '{}'",
        m_currentShot.name(), dupe.name());
}

} // namespace rt
