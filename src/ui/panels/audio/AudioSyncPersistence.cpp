/*
 * AudioSyncPersistence.cpp - Split/merge and project state persistence for AudioSync.
 * Split from AudioSyncData.cpp for maintainability.
 *
 * Contains: splitClip, mergeClipWithNext, saveProjectState, restoreProjectState.
 */

#include "panels/audio/AudioSync.h"

#include <spdlog/spdlog.h>

#include <QFile>
#include <QFileInfo>
#include <QScopedValueRollback>
#include <QSignalBlocker>

#include <climits>
#include <cmath>
#include <string_view>
#include <QSettings>

#include "Settings.h"

#include "ai/ScriptMatcher.h"     // For Script (complete type needed by ScriptSession dtor)
#include "project/BinaryIO.h"

namespace rt {
// ═══════════════════════════════════════════════════════════════════════════
//  Split & merge
// ═══════════════════════════════════════════════════════════════════════════

void AudioSync::splitClip(size_t clipIdx)
{
    if (clipIdx >= session().clips.size()) return;
    // Default: split at midpoint
    auto& clip = editSession().clips[clipIdx];
    double mid = (clip.start + clip.end) / 2.0;
    SyncClip newClip = clip;
    newClip.start = mid;
    newClip.id = static_cast<int>(session().clips.size());
    clip.end = mid;
    editSession().clips.insert(editSession().clips.begin() + static_cast<ptrdiff_t>(clipIdx) + 1, newClip);
    populateClipList();
}

void AudioSync::mergeClipWithNext(size_t clipIdx)
{
    if (clipIdx + 1 >= session().clips.size()) return;
    auto& clip = editSession().clips[clipIdx];
    const auto& next = session().clips[clipIdx + 1];
    clip.end = next.end;
    if (!next.editedText.empty()) {
        if (!clip.editedText.empty())
            clip.editedText += " ";
        clip.editedText += next.editedText;
    }
    if (!next.transcript.empty()) {
        if (!clip.transcript.empty())
            clip.transcript += " ";
        clip.transcript += next.transcript;
    }
    editSession().clips.erase(editSession().clips.begin() + static_cast<ptrdiff_t>(clipIdx) + 1);
    populateClipList();
}

// ═══════════════════════════════════════════════════════════════════════════
//  Project state persistence
/// Save a single SyncClip to QSettings under a given prefix+index.
static void saveClipToSettings(QSettings& settings, const QString& prefix, size_t clipIdx, const SyncClip& c)
{
    QString cp = prefix + "clip/" + QString::number(static_cast<int>(clipIdx)) + "/";
    settings.setValue(cp + "id",              c.id);
    settings.setValue(cp + "sourceFile",      QString::fromStdString(c.sourceFile));
    settings.setValue(cp + "character",       QString::fromStdString(c.character));
    settings.setValue(cp + "start",           c.start);
    settings.setValue(cp + "end",             c.end);
    settings.setValue(cp + "transcript",      QString::fromStdString(c.transcript));
    settings.setValue(cp + "editedText",      QString::fromStdString(c.editedText));
    settings.setValue(cp + "matchState",      c.matchState);
    settings.setValue(cp + "confidence",      static_cast<double>(c.confidence));
    settings.setValue(cp + "scriptLineNumber", c.scriptLineNumber);
    settings.setValue(cp + "scriptSegment",   QString::fromStdString(c.scriptSegment));

    // Deleted regions
    QVariantList regions;
    for (const auto& [rs, re] : c.deletedRegions) {
        QVariantList pair;
        pair.append(rs);
        pair.append(re);
        regions.append(QVariant(pair));
    }
    settings.setValue(cp + "deletedRegions", regions);
}

/// Restore a single SyncClip from QSettings given a prefix+index.
static SyncClip loadClipFromSettings(QSettings& settings, const QString& prefix, int clipIdx)
{
    QString cp = prefix + "clip/" + QString::number(clipIdx) + "/";
    SyncClip c;
    c.id              = settings.value(cp + "id", clipIdx).toInt();
    c.sourceFile      = settings.value(cp + "sourceFile").toString().toStdString();
    c.character       = settings.value(cp + "character").toString().toStdString();
    c.start           = settings.value(cp + "start", 0.0).toDouble();
    c.end             = settings.value(cp + "end", 0.0).toDouble();
    c.transcript      = settings.value(cp + "transcript").toString().toStdString();
    c.editedText      = settings.value(cp + "editedText").toString().toStdString();
    c.matchState      = settings.value(cp + "matchState", 0).toInt();
    c.confidence      = static_cast<float>(settings.value(cp + "confidence", 0.0).toDouble());
    c.scriptLineNumber = settings.value(cp + "scriptLineNumber", -1).toInt();
    c.scriptSegment   = settings.value(cp + "scriptSegment").toString().toStdString();

    QVariantList regions = settings.value(cp + "deletedRegions").toList();
    for (const auto& r : regions) {
        QVariantList pair = r.toList();
        if (pair.size() >= 2)
            c.deletedRegions.emplace_back(pair[0].toDouble(), pair[1].toDouble());
    }
    return c;
}

void AudioSync::saveProjectState(const QString& projectName)
{
    if (projectName.isEmpty()) return;

    auto settings = rt::appSettings();
    QString prefix = "Project/" + projectName + "/AudioSync/";

    // Save active session key
    settings.setValue(prefix + "activeSessionKey", QString::fromStdString(m_sessions->activeKey));

    // Save number of sessions
    settings.setValue(prefix + "sessionCount", static_cast<int>(m_sessions->sessions.size()));

    int sessionIdx = 0;
    for (const auto& [key, session] : m_sessions->sessions) {
        QString sp = prefix + "session/" + QString::number(sessionIdx) + "/";

        settings.setValue(sp + "key",         QString::fromStdString(key));
        settings.setValue(sp + "displayName", QString::fromStdString(session.displayName));
        settings.setValue(sp + "sourceUrl",   QString::fromStdString(session.sourceUrl));
        settings.setValue(sp + "rawContent",  QString::fromStdString(session.rawContent));

        QStringList audioPaths;
        for (const auto& p : session.audioPaths)
            audioPaths.append(QString::fromStdString(p));
        settings.setValue(sp + "audioPaths", audioPaths);

        settings.setValue(sp + "audioPath", QString::fromStdString(session.audioPath));
        settings.setValue(sp + "scriptLoaded",      session.scriptLoaded);
        settings.setValue(sp + "audioImported",      session.audioImported);
        settings.setValue(sp + "transcriptionDone",  session.transcriptionDone);
        settings.setValue(sp + "syncDone",           session.syncDone);

        // Save stored session clips
        settings.setValue(sp + "clipCount", static_cast<int>(session.clips.size()));
        for (size_t i = 0; i < session.clips.size(); ++i) {
            saveClipToSettings(settings, sp, i, session.clips[i]);
        }

        // lineAudioFile
        settings.setValue(sp + "lineAudioFileCount", static_cast<int>(session.lineAudioFile.size()));
        int lafIdx = 0;
        for (const auto& [lineNum, audioFile] : session.lineAudioFile) {
            settings.setValue(sp + "laf/" + QString::number(lafIdx) + "/line", lineNum);
            settings.setValue(sp + "laf/" + QString::number(lafIdx) + "/file",
                              QString::fromStdString(audioFile));
            ++lafIdx;
        }

        ++sessionIdx;
    }

    spdlog::info("AudioSync::saveProjectState: saved {} sessions (active='{}')",
                 m_sessions->sessions.size(), m_sessions->activeKey);
}

void AudioSync::restoreProjectState(const QString& projectName)
{
    if (projectName.isEmpty()) return;

    m_restoring = true;  // Suppress redundant UI rebuilds inside loadScript

    auto settings = rt::appSettings();
    QString prefix = "Project/" + projectName + "/AudioSync/";

    // ── Check for multi-session format ──────────────────────────────────
    int sessionCount = settings.value(prefix + "sessionCount", 0).toInt();

    if (sessionCount > 0) {
        // Multi-session format — restore all sessions
        detachTranscriptionRun();
        m_sessions->install({});
        clearCurrentSession();

        QString activeKey = settings.value(prefix + "activeSessionKey").toString();

        for (int si = 0; si < sessionCount; ++si) {
            QString sp = prefix + "session/" + QString::number(si) + "/";

            QString key         = settings.value(sp + "key").toString();
            QString dispName    = settings.value(sp + "displayName").toString();
            QString sourceUrl   = settings.value(sp + "sourceUrl").toString();
            QString rawContent  = settings.value(sp + "rawContent").toString();

            if (key.isEmpty()) continue;

            ScriptSession session;
            session.displayName = dispName.toStdString();
            session.sourceUrl   = sourceUrl.toStdString();
            session.rawContent  = rawContent.toStdString();

            // Parse the script from raw content so the Script object is available
            if (!rawContent.isEmpty()) {
                try {
                    auto parsed = Script::load(rawContent.toStdString());
                    if (!parsed.isEmpty())
                        session.script = std::make_unique<Script>(std::move(parsed));
                } catch (const std::exception& e) {
                    spdlog::warn("  session '{}': failed to parse script: {}", key.toStdString(), e.what());
                }
            }

            // Restore audio paths
            QStringList audioPaths = settings.value(sp + "audioPaths").toStringList();
            for (const auto& ap : audioPaths) {
                if (!ap.isEmpty())
                    session.audioPaths.push_back(ap.toStdString());
            }
            session.audioPath = settings.value(sp + "audioPath").toString().toStdString();
            session.scriptLoaded      = settings.value(sp + "scriptLoaded", false).toBool();
            session.audioImported     = settings.value(sp + "audioImported", false).toBool();
            session.transcriptionDone = settings.value(sp + "transcriptionDone", false).toBool();
            session.syncDone          = settings.value(sp + "syncDone", false).toBool();

            // Restore clips
            int clipCount = settings.value(sp + "clipCount", 0).toInt();
            for (int ci = 0; ci < clipCount; ++ci)
                session.clips.push_back(loadClipFromSettings(settings, sp, ci));

            // Restore lineAudioFile
            int lafCount = settings.value(sp + "lineAudioFileCount", 0).toInt();
            for (int li = 0; li < lafCount; ++li) {
                int lineNum = settings.value(sp + "laf/" + QString::number(li) + "/line", -1).toInt();
                QString audioFile = settings.value(sp + "laf/" + QString::number(li) + "/file").toString();
                if (lineNum >= 0 && !audioFile.isEmpty())
                    session.lineAudioFile[lineNum] = audioFile.toStdString();
            }

            // Only keep if it has a source URL or raw content
            if (!session.sourceUrl.empty() || !session.rawContent.empty())
                m_sessions->sessions[key.toStdString()] = std::move(session);
        }

        spdlog::info("AudioSync::restoreProjectState: restored {} sessions, active='{}'",
                     m_sessions->sessions.size(), activeKey.toStdString());

        // Restore the active session
        std::string targetKey = activeKey.toStdString();
        if (!m_sessions->sessions.count(targetKey)) {
            // Fall back to first available session
            if (!m_sessions->sessions.empty())
                targetKey = m_sessions->sessions.begin()->first;
            else
                targetKey.clear();
        }

        if (!targetKey.empty()) {
            restoreSession(targetKey);

            // Load audio samples FIRST so waveforms appear in the list items
            if (!session().audioPaths.empty())
                loadAudioSamples();

            // Build audio file list UI
            if (m_audioFileList) {
                m_audioFileList->blockSignals(true);
                m_audioFileList->clear();
                for (const auto& ap : session().audioPaths) {
                    if (QFile::exists(QString::fromStdString(ap)))
                        addAudioFileListItem(QString::fromStdString(ap));
                }
                m_audioFileList->blockSignals(false);
            }
            if (m_audioStatus)
                m_audioStatus->setText(session().audioPaths.empty() ? "No files imported"
                    : QString("%1 file(s)").arg(session().audioPaths.size()));
        }

        // Rebuild transcription results for each session
        // Build a sourceFile→transcript map for O(clips + audioFiles) instead of O(clips × audioFiles)
        for (auto& [key, session] : m_sessions->sessions) {
            if (session.transcriptionDone && !session.audioPaths.empty()) {
                std::unordered_map<std::string, std::string> fileToTranscript;
                fileToTranscript.reserve(session.audioPaths.size());
                for (const auto& c : session.clips) {
                    if (!c.transcript.empty()) {
                        auto& t = fileToTranscript[c.sourceFile];
                        if (!t.empty()) t += ' ';
                        t += c.transcript;
                    }
                }
                session.allTranscriptionResults.resize(session.audioPaths.size());
                for (size_t fi = 0; fi < session.audioPaths.size(); ++fi) {
                    // Don't clobber/duplicate a restored word segment (v5/v6) with a
                    // wordless text-only one — only fill files that have no words.
                    if (!session.allTranscriptionResults[fi].segments.empty())
                        continue;
                    auto it = fileToTranscript.find(session.audioPaths[fi]);
                    if (it != fileToTranscript.end() && !it->second.empty()) {
                        TranscriptionSegment seg;
                        seg.text = it->second;
                        session.allTranscriptionResults[fi].segments.push_back(std::move(seg));
                    }
                }
            }
        }

        populateScriptSessionList();
        m_restoring = false;
        updateWorkflowState();
        if (session().script) {
            // Rebuild the Match-tab character filter list; restoreSession()
            // does not do this, so without it the Match tab shows no characters.
            populateScriptFilter();
            if (isVisible()) {
                populateCards();      // <-- also calls populateLeftList() internally
            } else {
                populateLeftList();   // <-- need explicit left-list when cards deferred
                m_cardsDirty = true;
            }
        } else {
            populateLeftList();
        }
        if (!session().clips.empty() && session().syncDone)
            showAudioSidePanel(3);

        return;
    }

    // ═══════════════════════════════════════════════════════════════════
    //  Legacy single-session format (backward compat)
    // ═══════════════════════════════════════════════════════════════════

    // Restore script source
    QString scriptSource = settings.value(prefix + "scriptSource").toString();
    if (!scriptSource.isEmpty()) {
        m_lastScriptSource = scriptSource;

        // Restore display name so it persists across sessions
        QString savedName = settings.value(prefix + "scriptDisplayName").toString();
        if (!savedName.isEmpty())
            m_pendingSessionName = savedName.toStdString();

        // Restore raw script content to avoid auto-fetching from URL on project open.
        QString rawContent = settings.value(prefix + "scriptRawContent").toString();
        editSession().rawContent = rawContent.toStdString();

        if (!session().rawContent.empty()) {
            // Restore from saved content instead of re-fetching
            loadScript(session().rawContent, scriptSource.toStdString());
        } else if (scriptSource.startsWith("http://") || scriptSource.startsWith("https://")) {
            fetchScriptFromUrl(scriptSource);
        } else {
            loadScript(scriptSource.toStdString());
        }
    }

    // Restore audio paths — batch import
    editSession().audioPaths.clear();
    if (m_audioFileList) m_audioFileList->clear();
    m_fileWaveforms.clear();
    m_filePlayBtns.clear();
    m_fileTimeLabels.clear();
    QStringList audioPaths = settings.value(prefix + "audioPaths").toStringList();
    for (const auto& path : audioPaths) {
        if (!path.isEmpty() && QFile::exists(path))
            editSession().audioPaths.push_back(path.toStdString());
    }
    if (!session().audioPaths.empty()) {
        editSession().audioImported = true;
        editSession().audioPath = editSession().audioPaths.back();
        if (m_audioPathEdit) m_audioPathEdit->setText(QString::fromStdString(session().audioPath));
        m_audioStatus->setText(QString("%1 file(s) imported").arg(session().audioPaths.size()));
        loadAudioSamples();
        if (m_audioFileList) {
            for (const auto& p : session().audioPaths)
                addAudioFileListItem(QString::fromStdString(p));
        }
    }

    // Restore clips
    int clipCount = settings.value(prefix + "clipCount", 0).toInt();
    if (clipCount > 0) {
        editSession().clips.clear();
        editSession().clips.reserve(static_cast<size_t>(clipCount));
        for (int i = 0; i < clipCount; ++i)
            editSession().clips.push_back(loadClipFromSettings(settings, prefix, i));
        spdlog::info("AudioSync: Restored {} clips from legacy project state", session().clips.size());
    }

    // Restore workflow state flags
    editSession().scriptLoaded      = settings.value(prefix + "scriptLoaded",     editSession().scriptLoaded).toBool();
    editSession().audioImported     = settings.value(prefix + "audioImported",    editSession().audioImported).toBool();
    editSession().transcriptionDone = settings.value(prefix + "transcriptionDone", editSession().transcriptionDone).toBool();
    editSession().syncDone          = settings.value(prefix + "syncDone",         editSession().syncDone).toBool();

    // Rebuild transcription results from clips
    // Build a sourceFile→transcript map for O(clips + audioFiles) instead of O(clips × audioFiles)
    if (session().transcriptionDone && !session().audioPaths.empty()) {
        std::unordered_map<std::string, std::string> fileToTranscript;
        fileToTranscript.reserve(session().audioPaths.size());
        for (const auto& c : session().clips) {
            if (!c.transcript.empty()) {
                auto& t = fileToTranscript[c.sourceFile];
                if (!t.empty()) t += ' ';
                t += c.transcript;
            }
        }
        editSession().allTranscriptionResults.resize(editSession().audioPaths.size());
        for (size_t i = 0; i < session().audioPaths.size(); ++i) {
            if (!session().allTranscriptionResults[i].segments.empty())
                continue;
            auto it = fileToTranscript.find(session().audioPaths[i]);
            if (it != fileToTranscript.end() && !it->second.empty()) {
                TranscriptionSegment seg;
                seg.text = it->second;
                editSession().allTranscriptionResults[i].segments.push_back(std::move(seg));
            }
        }
    }

    // Persist restored data into the current session
    saveCurrentSession();
    m_restoring = false;

    updateWorkflowState();
    if (session().script) {
        // Rebuild the Match-tab character filter list (see restoreProjectState
        // multi-session path above for why this is required).
        populateScriptFilter();
        if (isVisible()) {
            populateCards();      // <-- also calls populateLeftList() internally
        } else {
            populateLeftList();   // <-- need explicit left-list when cards deferred
            m_cardsDirty = true;
        }
    } else {
        populateLeftList();
    }
    if (!session().clips.empty() && session().syncDone)
        showAudioSidePanel(3);
    emit voiceContextChanged();
}

void AudioSync::restoreAudioPaths(const QString& projectName)
{
    if (projectName.isEmpty() || !session().audioPaths.empty()) return;

    auto settings = rt::appSettings();
    QString prefix = "Project/" + projectName + "/AudioSync/";

    QStringList audioPaths = settings.value(prefix + "audioPaths").toStringList();
    if (audioPaths.isEmpty()) return;

    editSession().audioPaths.clear();
    if (m_audioFileList) m_audioFileList->clear();
    for (const auto& path : audioPaths) {
        if (!path.isEmpty() && QFile::exists(path))
            editSession().audioPaths.push_back(path.toStdString());
    }
    if (!session().audioPaths.empty()) {
        editSession().audioImported = true;
        editSession().audioPath = editSession().audioPaths.back();
        if (m_audioPathEdit) m_audioPathEdit->setText(QString::fromStdString(session().audioPath));
        m_audioStatus->setText(QString("%1 file(s) imported").arg(session().audioPaths.size()));
        loadAudioSamples();
        if (m_audioFileList) {
            for (const auto& p : session().audioPaths)
                addAudioFileListItem(QString::fromStdString(p));
        }
        spdlog::info("AudioSync::restoreAudioPaths: supplemented {} paths from QSettings",
                     session().audioPaths.size());
        emit voiceContextChanged();
    }
}

// ═══════════════════════════════════════════════════════════════════════════
//  Binary blob serialization (for .rtp project file)
// ═══════════════════════════════════════════════════════════════════════════

static constexpr uint32_t AUDIO_SYNC_BLOB_VERSION = 8;  // v8: per-session COMFYUI pipeline block; v7: per-session shot picks; v6: per-file word TEXT + timestamps (v5 saved timestamps only)

/// Write a single session's clip/audio data into the writer.
/// Used by serializeToBlob for each session (active or stored).
static void writeSessionData(BinaryWriter& w,
                             const std::vector<SyncClip>& clips,
                             const std::vector<std::string>& audioPaths,
                             const std::string& audioPath,
                             bool scriptLoaded, bool audioImported,
                             bool transcriptionDone, bool syncDone,
                             const std::unordered_map<int, std::string>& lineAudioFile,
                             const std::vector<TranscriptionResult>& transcriptionResults)
{
    // Audio paths
    w.writeU32(static_cast<uint32_t>(audioPaths.size()));
    for (const auto& p : audioPaths)
        w.writeString(p);

    // Workflow flags
    w.writeU8(scriptLoaded      ? 1 : 0);
    w.writeU8(audioImported     ? 1 : 0);
    w.writeU8(transcriptionDone ? 1 : 0);
    w.writeU8(syncDone          ? 1 : 0);

    // Currently-transcribing audio path
    w.writeString(audioPath);

    // Clips
    w.writeU32(static_cast<uint32_t>(clips.size()));
    for (const auto& c : clips) {
        w.writeU32(static_cast<uint32_t>(c.id));
        w.writeString(c.sourceFile);
        w.writeString(c.character);
        w.writeF64(c.start);
        w.writeF64(c.end);
        w.writeString(c.transcript);
        w.writeString(c.editedText);
        w.writeU32(static_cast<uint32_t>(c.matchState));
        w.writeF32(c.confidence);
        w.writeU32(static_cast<uint32_t>(c.scriptLineNumber));
        w.writeString(c.scriptSegment);

        // Deleted regions
        w.writeU32(static_cast<uint32_t>(c.deletedRegions.size()));
        for (const auto& [rs, re] : c.deletedRegions) {
            w.writeF64(rs);
            w.writeF64(re);
        }
    }

    // lineAudioFile per-line mapping
    w.writeU32(static_cast<uint32_t>(lineAudioFile.size()));
    for (const auto& [lineNum, audioFile] : lineAudioFile) {
        w.writeI64(static_cast<int64_t>(lineNum));
        w.writeString(audioFile);
    }

    // Per-file word TEXT + timestamps (v6+; v5 saved timestamps only).  Auto-sync
    // needs the word start/end (boundary trim) AND the word text (word-level
    // alignment to the script) — neither is reconstructable from the saved clips
    // after a reload (only the matched line text is persisted).  Parallel to
    // audioPaths.
    w.writeU32(static_cast<uint32_t>(audioPaths.size()));
    for (size_t fi = 0; fi < audioPaths.size(); ++fi) {
        uint32_t nWords = 0;
        if (fi < transcriptionResults.size())
            for (const auto& seg : transcriptionResults[fi].segments)
                nWords += static_cast<uint32_t>(seg.words.size());
        w.writeU32(nWords);
        if (fi < transcriptionResults.size())
            for (const auto& seg : transcriptionResults[fi].segments)
                for (const auto& wd : seg.words) {
                    w.writeF64(wd.start);
                    w.writeF64(wd.end);
                    w.writeString(wd.word);   // v6: word text
                }
    }
}

// The v8 envelope can carry a recording before a script exists. Give it a
// reserved identity so older readers can still see its files and clips.
static constexpr auto kRecordingKey = "roundtable://recording-before-script";

std::vector<uint8_t> AudioSync::serializeToBlob() const
{
    return m_sessions->serializeToBlob();
}

std::vector<uint8_t> AudioSessionStore::serializeToBlob() const
{
    BinaryWriter w;
    w.writeU32(AUDIO_SYNC_BLOB_VERSION);
    const bool recording = !(scratch == AudioSessionFields{}) || scratch.pipeline != ShowPipelineState{};
    std::string recordingKey = kRecordingKey;
    while (sessions.contains(recordingKey)) recordingKey += "~";
    w.writeU32(static_cast<uint32_t>(sessions.size()) + (recording ? 1u : 0u));
    w.writeString(recording && !sessions.contains(activeKey) ? recordingKey : activeKey);

    auto writeSession = [&](const std::string& key, const ScriptSession& session) {
        w.writeString(key);
        const bool preScript = &session == &scratch;
        w.writeString(preScript ? "Imported audio" : session.displayName);
        w.writeString(preScript ? kRecordingKey : session.sourceUrl);
        w.writeString(session.rawContent);

        writeSessionData(w, session.clips, session.audioPaths, session.audioPath,
                         session.scriptLoaded, session.audioImported,
                         session.transcriptionDone, session.syncDone,
                         session.lineAudioFile, session.allTranscriptionResults);

        // v7: shots picked in-app for blank SHOT cells (shot-table scripts)
        const auto& overrides = session.shotOverrides;
        w.writeU32(static_cast<uint32_t>(overrides.size()));
        for (const auto& [lineKey, shot] : overrides) {
            w.writeString(lineKey);
            w.writeString(shot);
        }

        // v8: COMFYUI page state as a length-prefixed, self-versioned block.
        {
            BinaryWriter block;
            session.pipeline.write(block);
            w.writeU32(static_cast<uint32_t>(block.data().size()));
            w.writeBytes(block.data().data(), block.data().size());
        }
    };
    for (const auto& [key, session] : sessions) writeSession(key, session);
    if (recording) writeSession(recordingKey, scratch);
    return w.data();
}

namespace {

// Bound the combined cost of all sessions, including the self-versioned
// pipeline blocks. The file's section limit alone cannot bound decoded size.
constexpr size_t kDecodeBudget = 256u * 1024u * 1024u;
constexpr size_t kNodeOverhead = 4 * sizeof(void*);
constexpr uint32_t kMaxSessions = 4096;
constexpr uint32_t kMaxFiles = 16384;

bool validRange(double start, double end)
{
    // Zero-length words and overlapping takes are valid. These times are
    // converted to integral sample positions and 48 kHz timeline ticks.
    return std::isfinite(start) && std::isfinite(end) && start >= 0.0 &&
           start <= end && end < static_cast<double>(INT64_MAX) / 1'000'000.0;
}

bool readClips(BinaryReader& r, size_t& budget, ScriptSession& session)
{
    const auto count = r.readBudgetedCount(budget, sizeof(SyncClip), 56);
    session.clips.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        SyncClip c;
        c.id = static_cast<int>(r.readU32());
        c.sourceFile = r.readString(budget);
        c.character = r.readString(budget);
        c.start = r.readF64();
        c.end = r.readF64();
        c.transcript = r.readString(budget);
        c.editedText = r.readString(budget);
        c.matchState = static_cast<int>(r.readU32());
        c.confidence = r.readF32();
        c.scriptLineNumber = static_cast<int>(r.readU32());
        c.scriptSegment = r.readString(budget);
        if (!r.ok() || !validRange(c.start, c.end) ||
            c.matchState < 0 || c.matchState > static_cast<int>(MatchState::Confirmed) ||
            !std::isfinite(c.confidence) || c.confidence < 0 || c.confidence > 1 ||
            c.scriptLineNumber < -1) return false;

        const auto regions = r.readBudgetedCount(budget, sizeof(std::pair<double, double>), 16);
        if (!r.ok()) return false;
        c.deletedRegions.reserve(regions);
        for (uint32_t j = 0; j < regions; ++j) {
            const double start = r.readF64();
            const double end = r.readF64();
            if (!r.ok() || !validRange(start, end)) return false;
            c.deletedRegions.emplace_back(start, end);
        }
        session.clips.push_back(std::move(c));
    }
    return r.ok();
}

bool readSessionData(BinaryReader& r, size_t& budget, uint32_t version, ScriptSession& s)
{
    const auto paths = r.readBudgetedCount(budget, sizeof(std::string), 4, kMaxFiles);
    s.audioPaths.reserve(paths);
    for (uint32_t i = 0; i < paths; ++i) {
        auto path = r.readString(budget);
        if (!r.ok() || path.empty()) return false;
        s.audioPaths.push_back(std::move(path)); // Keep offline files at their original indices.
    }

    for (auto* flag : {&s.scriptLoaded, &s.audioImported, &s.transcriptionDone, &s.syncDone}) {
        const auto value = r.readU8();
        if (!r.ok() || value > 1) return false;
        *flag = value != 0;
    }
    if (version >= 4) s.audioPath = r.readString(budget);
    else if (!s.audioPaths.empty()) s.audioPath = s.audioPaths.back();
    if (!readClips(r, budget, s)) return false;

    if (version >= 4) {
        const auto mappings = r.readBudgetedCount(budget,
            sizeof(decltype(s.lineAudioFile)::value_type) + kNodeOverhead, 12);
        for (uint32_t i = 0; i < mappings; ++i) {
            const auto line = r.readI64();
            auto path = r.readString(budget);
            if (!r.ok() || line < INT_MIN || line > INT_MAX ||
                !s.lineAudioFile.emplace(static_cast<int>(line), std::move(path)).second)
                return false;
        }
    }

    if (version >= 5) {
        const auto files = r.readBudgetedCount(budget, sizeof(TranscriptionResult), 4, kMaxFiles);
        if (!r.ok() || files != paths) return false;
        s.allTranscriptionResults.resize(files);
        for (uint32_t i = 0; i < files; ++i) {
            const auto words = r.readBudgetedCount(budget, sizeof(WordSegment), version >= 6 ? 20 : 16);
            if (!r.ok()) return false;
            if (!words) continue;
            if (budget < sizeof(TranscriptionSegment)) return false;
            budget -= sizeof(TranscriptionSegment);
            TranscriptionSegment seg;
            seg.words.reserve(words);
            for (uint32_t j = 0; j < words; ++j) {
                WordSegment word;
                word.start = r.readF64();
                word.end = r.readF64();
                if (version >= 6) word.word = r.readString(budget);
                if (!r.ok() || !validRange(word.start, word.end)) return false;
                seg.words.push_back(std::move(word));
            }
            seg.start = seg.words.front().start;
            seg.end = seg.words.back().end;
            s.allTranscriptionResults[i].segments.push_back(std::move(seg));
        }
    }

    if (version >= 7) {
        const auto overrides = r.readBudgetedCount(budget,
            sizeof(decltype(s.shotOverrides)::value_type) + kNodeOverhead, 8);
        for (uint32_t i = 0; i < overrides; ++i) {
            auto key = r.readString(budget);
            auto shot = r.readString(budget);
            if (!r.ok() || !s.shotOverrides.emplace(std::move(key), std::move(shot)).second)
                return false;
        }
    }

    if (version >= 8) {
        const auto length = r.readU32();
        auto block = r.readSubReader(length);
        if (!r.ok() || !s.pipeline.read(block, budget) || !block.ok() || block.remaining())
            return false;
    }
    return r.ok();
}

// Reconstruct legacy text-only transcriptions without replacing saved word
// timing. Charge each copy, including duplicate paths sharing a long text.
bool rebuildTranscripts(ScriptSession& s, size_t& budget)
{
    if (!s.transcriptionDone || s.audioPaths.empty()) return true;
    if (s.allTranscriptionResults.empty()) {
        const auto bytes = s.audioPaths.size() * sizeof(TranscriptionResult);
        if (bytes > budget) return false;
        budget -= bytes;
        s.allTranscriptionResults.resize(s.audioPaths.size());
    }

    std::unordered_map<std::string_view, std::string> transcripts;
    for (const auto& c : s.clips) {
        if (c.transcript.empty()) continue;
        const auto bytes = sizeof(decltype(transcripts)::value_type) + kNodeOverhead + c.transcript.size() + 1;
        if (bytes > budget) return false;
        budget -= bytes;
        auto& text = transcripts[c.sourceFile];
        if (!text.empty()) text += ' ';
        text += c.transcript;
    }
    for (size_t i = 0; i < s.audioPaths.size(); ++i) {
        auto& segments = s.allTranscriptionResults[i].segments;
        if (!segments.empty()) continue;
        const auto it = transcripts.find(s.audioPaths[i]);
        if (it == transcripts.end()) continue;
        const auto bytes = sizeof(TranscriptionSegment) + it->second.size();
        if (bytes > budget) return false;
        budget -= bytes;
        segments.emplace_back().text = it->second;
    }
    return true;
}

bool readSessions(BinaryReader& r, DecodedAudioSync& decoded, size_t& budget)
{
    const auto version = r.readU32();
    if (!r.ok() || version == 0 || version > AUDIO_SYNC_BLOB_VERSION) return false;

    if (version < 4) {
        ScriptSession s;
        s.sourceUrl = r.readString(budget);
        if (version >= 2) s.displayName = r.readString(budget);
        if (version >= 3) s.rawContent = r.readString(budget);
        if (!r.ok() || !readSessionData(r, budget, version, s)) return false;
        decoded.activeKey = s.sourceUrl.empty() ? "legacy-session" : s.sourceUrl;
        decoded.sessions.emplace(decoded.activeKey, std::move(s));
    } else {
        const auto count = r.readBudgetedCount(budget,
            sizeof(decltype(decoded.sessions)::value_type) + kNodeOverhead, 36, kMaxSessions);
        decoded.activeKey = r.readString(budget);
        if (!r.ok()) return false;
        for (uint32_t i = 0; i < count; ++i) {
            auto key = r.readString(budget);
            if (!r.ok() || key.empty() || decoded.sessions.contains(key)) return false;
            ScriptSession s;
            s.displayName = r.readString(budget);
            s.sourceUrl = r.readString(budget);
            s.rawContent = r.readString(budget);
            if (!r.ok() || !readSessionData(r, budget, version, s)) return false;
            if (i == 0 && decoded.activeKey.empty()) decoded.activeKey = key;
            decoded.sessions.emplace(std::move(key), std::move(s));
        }
        if (!decoded.activeKey.empty() && !decoded.sessions.contains(decoded.activeKey))
            return false;
    }
    if (!r.ok() || r.remaining()) return false;
    for (auto& [key, s] : decoded.sessions)
        if (!rebuildTranscripts(s, budget)) return false;
    return true;
}

// Old sessions can point at a local script instead of embedding text.
// Missing files and URL-only sessions retain their clips and source for
// relinking. An open must never start a later download into another session.
bool prepareScript(ScriptSession& s, size_t& budget)
{
    const auto& source = s.rawContent.empty() ? s.sourceUrl : s.rawContent;
    if (source.empty()) return true;
    std::string localContent;
    const std::string* content = &source;
    if (source.size() < 500 && source.find('\n') == std::string::npos &&
        (s.rawContent.empty() || s.sourceUrl == s.rawContent)) {
        if (source.find("://") != std::string::npos) return true;
        const QFileInfo info(QString::fromStdString(source));
        if (info.isFile()) {
            QFile file(info.filePath());
            if (!file.open(QIODevice::ReadOnly)) return true;
            const auto bytes = file.size();
            if (bytes < 0 || bytes > BinaryReader::kMaxStringBytes ||
                static_cast<size_t>(bytes) > budget) return false;
            budget -= static_cast<size_t>(bytes);
            const auto data = file.read(bytes);
            if (data.size() != bytes) return true;
            localContent = data.toStdString();
            content = &localContent;
        } else if (s.rawContent.empty() || info.isAbsolute()) {
            return true;
        }
    }

    auto parsed = Script::fromContent(*content);
    if (!parsed.isEmpty())
        s.script = std::make_unique<Script>(std::move(parsed));
    return true;
}

std::unique_ptr<DecodedAudioSync> decodeSessions(const std::vector<uint8_t>& blob,
                                                 bool prepareScripts)
try {
    auto decoded = std::make_unique<DecodedAudioSync>();
    if (blob.empty()) return decoded;
    if (blob.size() > kDecodeBudget) return {};
    size_t budget = kDecodeBudget;
    BinaryReader r(blob.data(), blob.size());
    if (!readSessions(r, *decoded, budget)) return {};
    for (auto it = decoded->sessions.begin(); it != decoded->sessions.end(); ++it) {
        auto& entry = it->second;
        if (it->first.starts_with(kRecordingKey) && entry.sourceUrl == kRecordingKey &&
            !entry.scriptLoaded && entry.rawContent.empty()) {
            decoded->scratch = std::move(entry);
            decoded->scratch.sourceUrl.clear();
            decoded->scratch.displayName.clear();
            if (decoded->activeKey == it->first) decoded->activeKey.clear();
            decoded->sessions.erase(it);
            break;
        }
    }
    if (prepareScripts) {
        for (auto& [key, s] : decoded->sessions)
            if (!prepareScript(s, budget)) return {};
    }
    return decoded;
} catch (const std::exception& e) {
    spdlog::warn("Could not prepare AudioSync sessions: {}", e.what());
    return {};
}

} // namespace

bool AudioSync::validateBlob(const std::vector<uint8_t>& blob)
{
    return decodeSessions(blob, false) != nullptr;
}

std::unique_ptr<DecodedAudioSync> AudioSync::decodeBlob(const std::vector<uint8_t>& blob)
{
    auto decoded = decodeSessions(blob, true);
    if (decoded) {
        for (auto& [key, s] : decoded->sessions) {
            if (s.displayName.empty())
                s.displayName = displayNameForScriptUrl(QString::fromStdString(key)).toStdString();
        }
    }
    return decoded;
}

bool AudioSync::deserializeFromBlob(const std::vector<uint8_t>& blob)
{
    if (blob.empty()) return true;
    auto decoded = decodeBlob(blob);
    if (!decoded) return false;
    installDecodedBlob(std::move(decoded));
    return true;
}

void AudioSync::installDecodedBlob(std::unique_ptr<DecodedAudioSync> decoded)
{
    if (!decoded) return;
    detachTranscriptionRun();
    clearCurrentSession();
    m_pendingSessionName.clear();
    m_sessions->install(std::move(*decoded));
    refreshBoundSession();
}

void AudioSync::refreshBoundSession()
{
    {
        QScopedValueRollback<bool> restoring(m_restoring, true);
        const auto& current = session();
        m_lastScriptSource = QString::fromStdString(current.sourceUrl);
        if (m_audioPathEdit)
            m_audioPathEdit->setText(QString::fromStdString(current.audioPath));
        if (!current.audioPaths.empty()) loadAudioSamples();
        if (m_audioFileList) {
            const QSignalBlocker blocker(m_audioFileList);
            for (const auto& path : current.audioPaths)
                addAudioFileListItem(QString::fromStdString(path));
        }
        if (m_audioStatus)
            m_audioStatus->setText(current.audioPaths.empty() ? tr("No files imported")
                : tr("%1 file(s)").arg(current.audioPaths.size()));
    }

    populateScriptSessionList();
    updateWorkflowState();
    populateScriptFilter();
    if (session().script) {
        if (m_scriptStatus)
            m_scriptStatus->setText(tr("%1 lines, %2 characters")
                .arg(session().script->lineCount()).arg(session().script->characters.size()));
        if (isVisible())
            populateCards();
        else
            m_cardsDirty = true;
    } else {
        populateLeftList();
    }
    refreshTranscribeFileList();
    if (!session().clips.empty() && session().syncDone) showAudioSidePanel(3);
    emit voiceContextChanged();
}

} // namespace rt

