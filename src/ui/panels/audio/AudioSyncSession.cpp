/*
 * AudioSyncSession.cpp - Script session management for AudioSync.
 *
 * Each loaded script gets its own session storing clips, audio paths,
 * transcription state, etc.  Users can switch between sessions freely.
 */
#include "panels/audio/AudioSync.h"
#include "ai/ScriptMatcher.h"
#include "Theme.h"
#include "command/LambdaCommand.h"
#include <spdlog/spdlog.h>

namespace rt {

// ═══════════════════════════════════════════════════════════════════════════
//  Session save / restore / clear
// ═══════════════════════════════════════════════════════════════════════════

std::unique_ptr<Command> AudioSync::clipCommand(std::string description,
                                               std::function<void()> apply,
                                               std::function<void()> undo)
{
    // A clip index only belongs to the script that created this command.
    auto guard = [this](std::function<void()> action) {
        return [panel = QPointer<AudioSync>(this), owner = std::weak_ptr(m_sessions),
                identity = session().identity, action = std::move(action)] {
            if (!panel || owner.lock() != panel->m_sessions) return;
            if (panel->session().identity != identity) {
                // A pre-script recording may have acquired a script since the edit.
                for (const auto& [key, candidate] : panel->m_sessions->sessions) {
                    if (candidate.identity != identity) continue;
                    panel->switchToScript(key);
                    break;
                }
                if (panel->session().identity != identity) return;
            }
            action();
        };
    };
    return std::make_unique<AudioSessionCommand>(std::move(description),
                                                  guard(std::move(apply)), guard(std::move(undo)));
}

void AudioSync::saveCurrentSession()
{
    if (m_sessions->activeKey.empty() || !session().script) return;
    // Waiting actions and the card build belong to the outgoing session.
    m_sampleLoader->dropWaitingActions();
    cancelCardBuild();

    // The open script's data already lives in its session. Only data entered
    // before that session existed (the scratch session) still has to move in.
    if (!m_sessions->sessions.count(m_sessions->activeKey)) {
        m_sessions->add(m_sessions->activeKey, std::move(editSession()));
        m_sessions->scratch = ScriptSession{};
    }

    const auto& saved = m_sessions->sessions[m_sessions->activeKey];
    spdlog::info("AudioSync: Saved session '{}' ({} clips, {} audio files)",
                 saved.displayName, saved.clips.size(), saved.audioPaths.size());
}

void AudioSync::restoreSession(const std::string& sessionKey)
{
    auto it = m_sessions->sessions.find(sessionKey);
    if (it == m_sessions->sessions.end()) return;

    m_sessions->activeKey = sessionKey;
    ++m_generation;
    if (m_loadScriptBtn) m_loadScriptBtn->setEnabled(true);
    if (m_trimDebounceTimer) m_trimDebounceTimer->stop();

    spdlog::info("AudioSync: Restored session '{}'", it->second.displayName);
}

void AudioSync::clearCurrentSession()
{
    m_sampleLoader->dropWaitingActions();
    cancelCardBuild();
    stopPlayback();
    m_cardsDirty = false;
    m_takePreviewLabels.clear();
    if (m_charFilterList) {
        const QSignalBlocker blocker(m_charFilterList);
        m_charFilterList->clear();
    }
    if (m_scriptFilterCombo) {
        const QSignalBlocker blocker(m_scriptFilterCombo);
        m_scriptFilterCombo->clear();
    }
    m_fileWaveforms.clear();
    m_filePlayBtns.clear();
    m_fileTimeLabels.clear();
    // Also clear the audio file list widget so old entries don't linger
    if (m_audioFileList) {
        m_audioFileList->blockSignals(true);
        m_audioFileList->clear();
        m_audioFileList->blockSignals(false);
    }
    if (m_audioStatus)
        m_audioStatus->setText("No files imported");
    m_displayedTakeId.clear();
    m_cardWaveforms.clear();
    m_cardWidgets.clear();
    m_cardScriptLineNums.clear();
    m_cardClipIndices.clear();
    setHighlightedCard(nullptr);
    m_selectedLeftCard = nullptr;
    // Delete the pooled cards through the pool: the loop below would delete
    // the ones in the layout behind its back, and the next populateCards()
    // hid those freed cards (crash opening the Audio page after a project
    // switch).  Deleting a widget also takes it out of its layout.
    m_cardPool.shrink(0);
    if (m_rightLayout) {
        QLayoutItem* child;
        while ((child = m_rightLayout->takeAt(0)) != nullptr) {
            if (auto* w = child->widget()) {
                w->setParent(nullptr);
                delete w;
            }
            delete child;
        }
        auto* placeholder = new QLabel("Load a script and import audio to begin.");
        placeholder->setAlignment(Qt::AlignCenter);
        placeholder->setStyleSheet(
            QString("QLabel { color: %1; font-size: 13px; padding: 40px; border: none; }")
                .arg(Theme::hex(Theme::colors().textTertiary)));
        m_rightLayout->addWidget(placeholder);
        m_rightLayout->addStretch();
    }
    m_playingClipIdx = -1;
    m_selectedClipIdx = -1;
    m_sessions->activeKey.clear();
    ++m_generation;
    if (m_loadScriptBtn) m_loadScriptBtn->setEnabled(true);
    if (m_trimDebounceTimer) m_trimDebounceTimer->stop();
    m_lastScriptSource.clear();
    if (m_scriptStatus)
        m_scriptStatus->setText("No script loaded");
}

void AudioSync::switchToScript(const std::string& sessionKey)
{
    if (sessionKey == m_sessions->activeKey) return;

    saveCurrentSession();
    clearCurrentSession();
    if (m_sessions->sessions.contains(sessionKey))
        restoreSession(sessionKey);
    else
        m_sessions->activeKey = sessionKey;
    refreshBoundSession();
}

void AudioSync::resetForNewProject()
{
    bindAudioSessions(nullptr);
}

void AudioSync::bindAudioSessions(std::shared_ptr<AudioSessionStore> store)
{
    if (store == m_sessions) return;
    detachTranscriptionRun();
    // Clear the widgets using a fresh store. Never clear the document being
    // detached, which may still be held by the project or another view.
    m_sessions = std::make_shared<AudioSessionStore>();
    clearCurrentSession();
    m_pendingSessionName.clear();

    // Rebuild UI widgets to show empty state
    populateScriptSessionList();
    if (m_scriptStatus)
        m_scriptStatus->setText("No script loaded");
    if (m_audioStatus)
        m_audioStatus->setText("No files imported");
    populateLeftList();
    updateWorkflowState();
    updateSmartBar();

    if (store) {
        m_sessions = std::move(store);
        refreshBoundSession();
    } else {
        emit voiceContextChanged();
    }
}

void AudioSync::populateScriptSessionList()
{
    if (!m_scriptSessionList) return;

    m_scriptSessionList->blockSignals(true);
    m_scriptSessionList->clear();

    for (const auto& [key, session] : m_sessions->sessions) {
        QString displayName = QString::fromStdString(
            session.displayName.empty() ? key : session.displayName);

        // Build meta info string
        QString meta;
        const Script* scriptPtr = session.script.get();
        if (scriptPtr) {
            meta = QString("%1 lines \u00B7 %2 clips")
                .arg(scriptPtr->lineCount())
                .arg(session.clips.size());
        } else {
            meta = "No script loaded";
        }

        // Determine workflow state for the status dot
        // 0=empty, 1=loaded, 2=transcribed, 3=synced
        int state = 0;
        if (session.scriptLoaded) state = 1;
        if (session.transcriptionDone) state = 2;
        if (session.syncDone) state = 3;

        auto* item = new QListWidgetItem(displayName);
        item->setData(Qt::UserRole, QString::fromStdString(key));       // session key
        item->setData(Qt::UserRole + 1, meta);                         // meta info
        item->setData(Qt::UserRole + 2, key == m_sessions->activeKey);     // is active
        item->setData(Qt::UserRole + 3, state);                        // workflow state
        m_scriptSessionList->addItem(item);
    }

    m_scriptSessionList->blockSignals(false);
}

} // namespace rt

// ═══════════════════════════════════════════════════════════════════════════
//  Update existing session with new script content (same URL reload)
// ═══════════════════════════════════════════════════════════════════════════

namespace rt {

void AudioSync::updateExistingSessionScript(const std::string& sessionKey,
                                            std::unique_ptr<Script> newScript,
                                            const std::string& rawContent)
{
    if (!newScript || newScript->isEmpty()) {
        spdlog::warn("AudioSync: updateExistingSessionScript called with empty script");
        return;
    }

    auto it = m_sessions->sessions.find(sessionKey);
    if (it == m_sessions->sessions.end()) return;

    auto& session = m_sessions->edit(sessionKey);
    session.identity = ScriptSession::nextIdentity();
    if (sessionKey == m_sessions->activeKey) {
        ++m_generation;
        if (m_loadScriptBtn) m_loadScriptBtn->setEnabled(true);
    }

    Script* oldScript = session.script.get();

    // ── Step 1: Remap existing clips to new script lines ───────────────
    // For each matched clip, locate the line it is currently matched to in
    // the NEW script.  The reference text is the dialogue of the OLD line it
    // points at — NOT the clip's transcript.  A matched clip's transcript
    // (raw Whisper output) is rarely a byte-exact match to the script line,
    // so comparing the transcript would wrongly drop matches for lines that
    // never changed.  Comparing old-line dialogue → new-line dialogue means
    // an unchanged line matches exactly (score 1.0) and keeps its match;
    // only genuinely edited/removed lines fall through to unmatched.
    //
    // IMPORTANT: clip.scriptLineNumber holds ScriptLine::lineNumber (the
    // source-text line number), NOT the index into Script::lines.  Blank
    // lines and segment markers advance lineNumber without producing a
    // ScriptLine, so the two are different.  Look lines up BY lineNumber and
    // store the matched line's lineNumber back — using the array index here
    // is what made re-synced clips point at the wrong (or no) line.
    auto dialogueForLineNumber = [](const Script* scr, int lineNumber) -> std::string {
        if (!scr) return {};
        for (const auto& ln : scr->lines)
            if (ln.lineNumber == lineNumber)
                return ln.dialogue;
        return {};
    };

    auto remapClips = [&](std::vector<SyncClip>& clips) {
        for (auto& clip : clips) {
            if (clip.scriptLineNumber < 0)
                continue;

            // Reference = dialogue of the line this clip is currently matched
            // to in the old script (looked up by lineNumber).  Fall back to
            // the clip's own text only when the old line can't be found.
            std::string refText = dialogueForLineNumber(oldScript, clip.scriptLineNumber);
            if (refText.empty())
                refText = clip.editedText.empty() ? clip.transcript : clip.editedText;
            if (refText.empty())
                continue;

            std::string refNorm = ScriptMatcher::normalize(refText);

            // ── Fast path: keep an UNCHANGED line exactly where it is ──────
            // If the clip's CURRENT line still exists in the new script with
            // the same dialogue, preserve its assignment (and confirmed
            // state). The fuzzy loop below picks the FIRST line with the best
            // score, so two identically-worded lines (e.g. two short "Hey!" /
            // "Marian!" lines) would let an EARLIER line steal a confirmed
            // clip from its real line — scrambling matches on a GDrive
            // re-sync even when nothing in the doc actually moved. Honoring the
            // existing line when unchanged keeps confirmed clips stable.
            {
                const std::string oldDlg =
                    dialogueForLineNumber(oldScript, clip.scriptLineNumber);
                const std::string newDlg =
                    dialogueForLineNumber(newScript.get(), clip.scriptLineNumber);
                if (!oldDlg.empty() && !newDlg.empty()
                    && ScriptMatcher::normalize(oldDlg)
                       == ScriptMatcher::normalize(newDlg)) {
                    for (const auto& ln : newScript->lines) {
                        if (ln.lineNumber == clip.scriptLineNumber) {
                            clip.scriptSegment = ln.character + ": " + ln.dialogue;
                            break;
                        }
                    }
                    continue;   // scriptLineNumber + matchState untouched
                }
            }

            int bestIdx = -1;
            float bestScore = 0.0f;

            // Case-insensitive speaker compare — never remap a clip onto a
            // DIFFERENT character's line. The audio is per-character, so a
            // Marian clip must only match Marian lines; matching purely on text
            // similarity (the auto-matcher groups by character, but this remap
            // didn't) is what dropped a speaker's audio onto another's line.
            auto sameSpeaker = [](const std::string& a, const std::string& b) {
                if (a.empty() || b.empty()) return true;   // unknown → don't block
                if (a.size() != b.size()) return false;
                for (size_t i = 0; i < a.size(); ++i)
                    if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i]))
                        return false;
                return true;
            };

            for (size_t j = 0; j < newScript->lines.size(); ++j) {
                if (!sameSpeaker(clip.character, newScript->lines[j].character))
                    continue;   // different speaker — not a candidate
                std::string newDialogue = ScriptMatcher::normalize(newScript->lines[j].dialogue);

                float score;
                if (refNorm == newDialogue) {
                    score = 1.0f; // exact match — line unchanged
                } else {
                    score = ScriptMatcher::sequenceRatio(refNorm, newDialogue);
                }

                if (score > bestScore) {
                    bestScore = score;
                    bestIdx = static_cast<int>(j);
                }
            }

            if (bestScore >= 0.6f && bestIdx >= 0) {
                const auto& newLine = newScript->lines[bestIdx];
                clip.scriptLineNumber = newLine.lineNumber;   // line NUMBER, not index
                // Match runAutoSync's scriptSegment format ("CHAR: dialogue")
                // so a re-synced clip looks identical to a freshly synced one.
                clip.scriptSegment = newLine.character + ": " + newLine.dialogue;
                // The line's wording changed (the unchanged case took the
                // fast path above), so the recorded audio no longer says
                // what the script says. Drop a confirmed match to tentative
                // so it shows as needing review and stays out of export.
                if (bestScore < 1.0f && clip.matchState == 2)
                    clip.matchState = 1;
            } else {
                // Could not remap — mark as unmatched
                clip.scriptLineNumber = -1;
                clip.matchState = 0;
                clip.confidence = 0.0f;
                clip.scriptSegment.clear();
            }
        }
    };

    remapClips(session.clips);

    // ── Step 2: Update the session with the new script ─────────────────
    // Retain display name and source URL from the old session
    std::string oldDisplayName = session.displayName;
    std::string oldSourceUrl = session.sourceUrl;

    session.script = std::move(newScript);
    session.scriptLoaded = true;
    session.displayName = oldDisplayName;
    session.sourceUrl = oldSourceUrl;
    // The latest text, so the session restores it offline.
    session.rawContent = rawContent;

    // Reset sync state since line numbers may have shifted;
    // transcription results are still valid but need re-syncing
    session.syncDone = false;

    spdlog::info("AudioSync: Updated session '{}' — new script has {} lines, {} clips remapped",
                 session.displayName,
                 session.script ? session.script->lineCount() : 0,
                 session.clips.size());
}

} // namespace rt
