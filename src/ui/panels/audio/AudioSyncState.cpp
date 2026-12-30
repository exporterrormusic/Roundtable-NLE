#include "panels/audio/VideoFrameGrabber.h"
/*
 * AudioSyncState.cpp - UI state, panels, character tabs, filtering, and helpers for AudioSync.
 * Split from AudioSync.cpp for maintainability.
 */
#include "panels/audio/AudioSync.h"
#include "ai/ScriptMatcher.h"
#include "command/CommandStack.h"
#include "command/LambdaCommand.h"
#include "audio/AudioEngine.h"
#include "spine/ShotPreset.h"
#include "widgets/MiniWaveformWidget.h"
#include "Theme.h"

#include <spdlog/spdlog.h>

#include <QFileInfo>
#include <QFile>
#include <QFrame>
#include <QGraphicsDropShadowEffect>
#include <QHBoxLayout>
#include <QLabel>
#include <QParallelAnimationGroup>
#include <QPointer>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QScrollBar>
#include <QTabBar>
#include <QTextStream>
#include <QTimer>

#include <unordered_set>
#include <algorithm>
#include <numeric>

namespace rt {

// ═══════════════════════════════════════════════════════════════════════════
//  Internal helpers
// ═══════════════════════════════════════════════════════════════════════════

void AudioSync::updateWorkflowState()
{
    // Update smart bar and button states
    updateSmartBar();

    // Export needs CONFIRMED matches, not the session().syncDone workflow flag.
    // Re-syncing a URL script with GDrive remaps existing matches (they
    // survive) but resets session().syncDone=false — which used to grey out Export
    // even though confirmed clips were ready to export. So enable Export (and
    // the confirm/clear actions that operate on matches) whenever there is at
    // least one confirmed clip, regardless of session().syncDone.
    bool hasConfirmedMatch = false;
    for (const auto& clip : session().clips) {
        if (clip.scriptLineNumber >= 0 && clip.matchState == 2) {
            hasConfirmedMatch = true;
            break;
        }
    }
    const bool canExport = session().syncDone || hasConfirmedMatch;

    if (m_confirmBtn)      m_confirmBtn->setEnabled(session().syncDone);

    // Enable/disable the new action bar buttons
    if (m_syncActionBtn)       m_syncActionBtn->setEnabled(session().transcriptionDone && session().scriptLoaded);
    if (m_confirmAllActionBtn) m_confirmAllActionBtn->setEnabled(session().syncDone);
    if (m_clearActionBtn)      m_clearActionBtn->setEnabled(canExport);
    const bool videoScript = isShotScript() && (
        std::any_of(session().audioPaths.begin(), session().audioPaths.end(), VideoFrameGrabber::isVideoFile) ||
        std::any_of(session().clips.begin(), session().clips.end(),
                    [](const SyncClip& clip) { return VideoFrameGrabber::isVideoFile(clip.sourceFile); }));
    if (m_exportActionBtn) m_exportActionBtn->setEnabled(videoScript ? hasConfirmedMatch : canExport);
    if (m_reExportActionBtn) {
        // It updates sound clips in place; whole shots have none to update.
        const bool shots = videoScript || usesShowAssembly();
        m_reExportActionBtn->setEnabled(!shots);
        m_reExportActionBtn->setVisible(!shots);
        m_reExportActionBtn->setToolTip(shots
            ? tr("Cannot update whole shots yet. Use Sync to Timeline with a new sequence.")
            : m_reExportActionBtn->property("ownToolTip").toString());
    }
    refreshShow();

    // Update the status label in the action bar
    int confirmed = 0, total = 0;
    if (session().script) {
        total = static_cast<int>(session().script->lines.size());
        std::unordered_set<int> confirmedLines;
        for (const auto& clip : session().clips) {
            if (clip.scriptLineNumber > 0 && clip.matchState == 2)
                confirmedLines.insert(clip.scriptLineNumber);
        }
        confirmed = static_cast<int>(confirmedLines.size());
    }
    if (m_statusLabel) {
        QString statusText;
        if (total > 0) {
            statusText = QString("%1 / %2 confirmed").arg(confirmed).arg(total);
            // When all confirmed, add default-shot advisory
            if (confirmed >= total) {
                QStringList missingDefault = missingDefaultShots();
                if (!missingDefault.isEmpty()) {
                    statusText += QStringLiteral(" \u2014 Set default shot(s) for %1 in Compose")
                                      .arg(missingDefault.join(QStringLiteral(", ")));
                }
            }
        }
        m_statusLabel->setText(statusText);
    }

    // Manual confirmations affect button availability. Repainting the panel
    // or switching scripts must not rewrite the stored workflow flags.
    if (session().syncDone || (total > 0 && confirmed >= total)) {
        if (m_confirmBtn)      m_confirmBtn->setEnabled(true);
        if (m_confirmAllActionBtn) m_confirmAllActionBtn->setEnabled(true);
        if (m_clearActionBtn)      m_clearActionBtn->setEnabled(true);
    }

    // The script list shows each script's clip count and progress; keep the
    // open script's row in step with what just changed.
    populateScriptSessionList();
}

QStringList AudioSync::missingDefaultShots() const
{
    QStringList missing;
    if (!m_shotPresetManager || !session().script) return missing;
    if (session().script->isShotScript()) return missing;  // announcer is video, no sprite shot

    for (const auto& character : session().script->characters) {
        if (character.empty()) continue;
        auto preset = m_shotPresetManager->resolveDefaultShot(character, m_currentShow);
        if (!preset)
            missing.append(QString::fromStdString(character));
    }
    return missing;
}

void AudioSync::populateScriptList()
{
    populateCards();   // rebuilds the left list too
}

void AudioSync::populateClipList()
{
    populateCards();
}

// ═════════════════════════════════════════════════════════════════════════
//  Left pane — compact script list + orphans + progress
// ═════════════════════════════════════════════════════════════════════════


// ═══════════════════════════════════════════════════════════════════════
//  SIDE PANEL show / hide / toggle  (matches ProjectPanel pattern)
// ═══════════════════════════════════════════════════════════════════════

void AudioSync::showAudioSidePanel(int mode)
{
    if (!m_audioSidePanel || !m_audioSidePanelStack) return;

    if (mode < 4) {
        if (mode == 2) refreshTranscribeFileList();
        return;
    }

    m_audioSidePanelMode = mode;
    // Keep the public Settings and Voice mode numbers after retiring the Match page.
    m_audioSidePanelStack->setCurrentIndex(mode - 1);
    if (mode == 5)
        emit voiceContextChanged();

    // Uncheck all rail buttons, then check the active one
    if (m_scriptRailBtn)    m_scriptRailBtn->setChecked(mode == 0);
    if (m_importRailBtn)    m_importRailBtn->setChecked(mode == 1);
    if (m_transcribeRailBtn) m_transcribeRailBtn->setChecked(mode == 2);
    if (m_audioSettingsRailBtn) m_audioSettingsRailBtn->setChecked(mode == 4);
    if (m_voiceRailBtn)     m_voiceRailBtn->setChecked(mode == 5);

    m_audioSidePanel->setMaximumWidth(QWIDGETSIZE_MAX);
    m_audioSidePanel->show();
    if (auto item = m_leftScriptList->currentItem())
        m_leftScriptList->scrollToItem(item);
}
void AudioSync::hideAudioSidePanel()
{
    if (!m_audioSidePanel) return;
    if (m_audioSidePanelMode == -1) return;  // already hidden

    // Uncheck all rail buttons
    if (m_scriptRailBtn)      m_scriptRailBtn->setChecked(false);
    if (m_importRailBtn)      m_importRailBtn->setChecked(false);
    if (m_transcribeRailBtn)  m_transcribeRailBtn->setChecked(false);
    if (m_audioSettingsRailBtn) m_audioSettingsRailBtn->setChecked(false);
    if (m_voiceRailBtn)       m_voiceRailBtn->setChecked(false);

    m_audioSidePanelMode = -1;

    m_audioSidePanel->hide();
}
void AudioSync::toggleAudioSidePanel(int mode)
{
    if (m_audioSidePanelMode == mode &&
        m_audioSidePanel && m_audioSidePanel->isVisible() &&
        m_audioSidePanel->width() > 10)
    {
        hideAudioSidePanel();
    } else {
        showAudioSidePanel(mode);
    }
}

void AudioSync::updateSmartBar()
{
    if (!m_smartBarLabel || !m_smartBarIcon) return;

    // Determine current state and update label
    int confirmed = 0, tentative = 0, total = 0;
    if (session().script) {
        total = static_cast<int>(session().script->lines.size());
        std::unordered_set<int> confirmedLines, tentativeLines;
        for (const auto& clip : session().clips) {
            if (clip.scriptLineNumber > 0) {
                if (clip.matchState == 2) confirmedLines.insert(clip.scriptLineNumber);
                else if (clip.matchState == 1) tentativeLines.insert(clip.scriptLineNumber);
            }
        }
        confirmed = static_cast<int>(confirmedLines.size());
        tentative = static_cast<int>(tentativeLines.size());
    }

    if (!session().scriptLoaded) {
        m_smartBarLabel->setText("Load a script to begin");
        m_smartBarIcon->setStyleSheet(QString("QLabel { color: %1; font-size: %2px; border: none; }").arg(Theme::hex(Theme::colors().textDisabled)).arg(Theme::typography().sizeSmall));
    } else if (isShotScript() && confirmed == total && total > 0 && usesShowAssembly()) {
        m_smartBarLabel->setText(tr("All %1 lines confirmed · Check framing, then Sync to Timeline").arg(total));
        m_smartBarIcon->setStyleSheet(QString("color:%1").arg(Theme::hex(Theme::colors().success)));
    } else if (!session().audioImported) {
        m_smartBarLabel->setText(isShotScript() ? tr("%1 lines · Import a recording").arg(total)
                                                : QString("Script: %1 lines \u2014 Import audio next").arg(total));
        m_smartBarIcon->setStyleSheet(QString("QLabel { color: %1; font-size: %2px; border: none; }").arg(Theme::hex(Theme::colors().accent)).arg(Theme::typography().sizeSmall));
    } else if (isShotScript() && !session().transcriptionDone &&
               std::any_of(session().audioPaths.begin(),session().audioPaths.end(),VideoFrameGrabber::isVideoFile)) {
        m_smartBarLabel->setText(tr("Select a video in Recordings and click Frame to set WIDE and CLOSE-UP."));
        m_smartBarIcon->setStyleSheet(QString("color:%1").arg(Theme::hex(Theme::colors().accent)));
    } else if (!session().transcriptionDone) {
        m_smartBarLabel->setText(QString("Script: %1 lines | %2 audio file(s) \u2014 Ready to transcribe")
            .arg(total).arg(session().audioPaths.size()));
        m_smartBarIcon->setStyleSheet(QString("QLabel { color: %1; font-size: %2px; border: none; }").arg(Theme::hex(Theme::colors().warning)).arg(Theme::typography().sizeSmall));
    } else if (confirmed + tentative == 0) {
        m_smartBarLabel->setText(QString("%1 clips | %2 lines \u2014 Run Auto-Sync")
            .arg(session().clips.size()).arg(total));
        m_smartBarIcon->setStyleSheet(QString("QLabel { color: %1; font-size: %2px; border: none; }").arg(Theme::hex(Theme::colors().warning)).arg(Theme::typography().sizeSmall));
    } else if (confirmed == total) {
        m_smartBarLabel->setText(QString("\u2713 All %1 lines confirmed \u2014 Ready to export")
            .arg(total));
        m_smartBarIcon->setStyleSheet(QString("QLabel { color: %1; font-size: %2px; border: none; }").arg(Theme::hex(Theme::colors().success)).arg(Theme::typography().sizeSmall));
    } else {
        m_smartBarLabel->setText(QString("%1/%2 confirmed, %3 tentative, %4 unmatched")
            .arg(confirmed).arg(total).arg(tentative).arg(total - confirmed - tentative));
        m_smartBarIcon->setStyleSheet(QString("QLabel { color: %1; font-size: %2px; border: none; }").arg(Theme::hex(Theme::colors().warning)).arg(Theme::typography().sizeSmall));
    }
}

void AudioSync::populateCharacterTabs()
{
    if (!session().script) return;

    if (m_charFilterList) {
        QString currentText;
        if (m_charFilterList->currentItem())
            currentText = m_charFilterList->currentItem()->text();
        if (currentText.isEmpty()) currentText = "ALL";

        m_charFilterList->blockSignals(true);
        m_charFilterList->clear();
        m_charFilterList->addItem("ALL");
        for (const auto& character : session().script->characters) {
            auto* item = new QListWidgetItem(QString::fromStdString(character), m_charFilterList);
            item->setToolTip(item->text());
        }

        // ── UNMATCHED separator + item ──────────────────────────────
        auto* sepItem = new QListWidgetItem(m_charFilterList);
        sepItem->setFlags(Qt::NoItemFlags);
        sepItem->setSizeHint(QSize(0, 10));
        auto* sepWidget = new QFrame;
        sepWidget->setFixedHeight(2);
        sepWidget->setStyleSheet(
            QString("QFrame { background: %1; margin: 8px 8px; }")
                .arg(Theme::hex(Theme::colors().border)));
        m_charFilterList->setItemWidget(sepItem, sepWidget);

        // UNMATCHED item — red background, white text (same size as other entries)
        auto* unmatchedItem = new QListWidgetItem("UNMATCHED");
        unmatchedItem->setForeground(Theme::colors().textBright);
        unmatchedItem->setBackground(Theme::colors().error);
        unmatchedItem->setData(Qt::UserRole, QStringLiteral("unmatched"));
        m_charFilterList->addItem(unmatchedItem);

        // Restore selection
        bool restored = false;
        for (int i = 0; i < m_charFilterList->count(); ++i) {
            if (m_charFilterList->item(i)->text() == currentText) {
                m_charFilterList->setCurrentRow(i);
                restored = true;
                break;
            }
        }
        if (!restored)
            m_charFilterList->setCurrentRow(0);
        m_charFilterList->blockSignals(false);
    }
}

// ── Lightweight card restyle after matchState change (no full rebuild) ───
void AudioSync::styleConfirmButton(QPushButton* button, int ms)
{
    const auto& _tc = Theme::colors();
    const auto _radM = QString::number(Theme::metrics().radiusMd);
    const bool isConfirmed = (ms == 2);
    button->setText(isConfirmed
        ? QStringLiteral("\u2713  CONFIRMED")
        : QStringLiteral("\u2713  CONFIRM"));
    button->setToolTip(isConfirmed
        ? "Click to unconfirm match"
        : "Confirm match");
    button->setStyleSheet(
        QString("QPushButton { background: %1; color: %2; font-weight: bold; "
        "font-size: 13px; border: 2px solid %3; border-radius: %4px; }"
        "QPushButton:hover { background: %5; }").arg(
            isConfirmed ? Theme::hex(_tc.success)
                        : Theme::hex(_tc.successBtnBg),
            Theme::hex(_tc.textBright),
            Theme::hex(_tc.success), _radM,
            Theme::hex(_tc.successBtnHover)));
}

void AudioSync::updateCardMatchStyle(size_t clipIdx)
{
    if (clipIdx >= session().clips.size()) return;
    const auto& _tc = Theme::colors();
    const int matchState = session().clips[clipIdx].matchState;
    if (isShotScript() && VideoFrameGrabber::isVideoFile(session().clips[clipIdx].sourceFile))
        scheduleShowRefresh();
    const auto _radM = QString::number(Theme::metrics().radiusMd);

    // Resolve colors from matchState
    QString bgColor, borderColor, hoverBg, hoverBorder;
    switch (matchState) {
    case 2:
        bgColor     = Theme::hex(_tc.successBg);
        borderColor = Theme::hex(_tc.success);
        hoverBg     = Theme::hex(_tc.successBg.lighter(120));
        hoverBorder = Theme::hex(_tc.success.lighter(120));
        break;
    case 1:
        bgColor     = Theme::hex(_tc.warningBg);
        borderColor = Theme::hex(_tc.warning);
        hoverBg     = Theme::hex(_tc.warningBg.lighter(120));
        hoverBorder = Theme::hex(_tc.warning.lighter(120));
        break;
    default:
        // Unmatched: red, to match the left script-line list (errorBg/error).
        bgColor     = Theme::hex(_tc.errorBg);
        borderColor = Theme::hex(_tc.error);
        hoverBg     = Theme::hex(_tc.surface3);
        hoverBorder = Theme::hex(_tc.border);
        break;
    }

    // Find right-pane card for this clip
    for (size_t i = 0; i < m_cardClipIndices.size(); ++i) {
        if (m_cardClipIndices[i] == static_cast<int>(clipIdx) && i < m_cardWidgets.size()) {
            auto* frame = qobject_cast<QFrame*>(m_cardWidgets[i]);
            if (frame) {
                // Determine script line number from object name
                int lineNum = 0;
                if (i < m_cardScriptLineNums.size())
                    lineNum = m_cardScriptLineNums[i];
                frame->setStyleSheet(
                    QString("QFrame#scriptCard_%3 { background: %1; border: 1px solid %2; "
                            "border-radius: %6px; margin-bottom: 2px; }"
                            "QFrame#scriptCard_%3:hover { background: %4; border: 1px solid %5; "
                            "border-radius: %6px; margin-bottom: 2px; }")
                        .arg(bgColor, borderColor).arg(lineNum)
                        .arg(hoverBg, hoverBorder).arg(_radM));
            }
            // Update badge color inside card
            auto badges = m_cardWidgets[i]->findChildren<QLabel*>();
            for (auto* lbl : badges) {
                if (lbl->text().startsWith("#")) {
                    QString badgeColor = (matchState == 2) ? Theme::hex(_tc.successBtnBg)
                                       : (matchState == 1) ? Theme::hex(_tc.warning)
                                                           : Theme::hex(_tc.error);
                    lbl->setStyleSheet(
                        QString("QLabel { color: %2; font-weight: bold; font-size: %4px; "
                                "background: %1; border-radius: %3px; border: none; }")
                            .arg(badgeColor, Theme::hex(_tc.textBright),
                                 QString::number(Theme::metrics().radiusSm),
                                 QString::number(Theme::typography().sizeXs)));
                    break;
                }
            }
            // Update status icon
            auto statusLabels = m_cardWidgets[i]->findChildren<QLabel*>();
            for (auto* lbl : statusLabels) {
                QString txt = lbl->text();
                if (txt == QStringLiteral("\u2713") || txt == "?" || txt == QStringLiteral("\u25CB")) {
                    switch (matchState) {
                    case 2:
                        lbl->setText(QStringLiteral("\u2713"));
                        lbl->setStyleSheet(QString("QLabel { color: %1; font-weight: bold; font-size: %2px; border: none; }").arg(Theme::hex(_tc.success)).arg(Theme::typography().sizeCaption));
                        break;
                    case 1:
                        lbl->setText("?");
                        lbl->setStyleSheet(QString("QLabel { color: %1; font-weight: bold; font-size: %2px; border: none; }").arg(Theme::hex(_tc.warning)).arg(Theme::typography().sizeCaption));
                        break;
                    default:
                        lbl->setText(QStringLiteral("\u25CB"));
                        lbl->setStyleSheet(QString("QLabel { color: %1; font-size: %2px; border: none; }").arg(Theme::hex(_tc.textDisabled)).arg(Theme::typography().sizeCaption));
                        break;
                    }
                    break;
                }
            }

            // Keep the toggle, waveform and video alive while changing state.
            if (auto* button = m_cardWidgets[i]->findChild<QPushButton*>("confirmMatchButton"))
                styleConfirmButton(button, matchState);
            for (auto* chip : m_cardWidgets[i]->findChildren<QPushButton*>("takeChip")) {
                const int ci = chip->property("takeClipIndex").toInt();
                if (ci >= 0 && static_cast<size_t>(ci) < session().clips.size())
                    styleTakeChip(chip, session().clips[ci].matchState == 2,
                                  chip->property("shownTake").toBool());
            }

            break;
        }
    }
}

void AudioSync::scrollToCard(int scriptLineNumber)
{
    m_cardBuild.pendingScrollLine = -1;
    m_selectedClipIdx = -1;
    if (!m_rightScrollArea || m_cardWidgets.empty()) return;

    // Remove highlight from previously highlighted card
    setHighlightedCard(nullptr);

    // Find the card for this script line
    auto widgets = m_cardWidgets;  // local copy — protect against vector modification
    for (size_t i = 0; i < widgets.size(); ++i) {
        if (i < m_cardScriptLineNums.size() &&
            m_cardScriptLineNums[i] == scriptLineNumber)
        {
            auto widget = widgets[i];
            QWidget* rawWidget = widget;
            if (!rawWidget && m_cardBuild.active) {
                // Not built yet (the rest of the cards are streaming in):
                // scroll there as soon as its slice lands.
                m_cardBuild.pendingScrollLine = scriptLineNumber;
                break;
            }
            if (rawWidget) {
                // Resolve playback and trim shortcuts here, including deferred jumps.
                if (i < m_cardClipIndices.size())
                    m_selectedClipIdx = m_cardClipIndices[i];
                // Apply highlight: accent outline that preserves match-state colors
                setHighlightedCard(rawWidget);

                // Defer centering until layout is fully processed
                QPointer<QWidget> safeWidget(widget);
                QTimer::singleShot(0, this, [this, safeWidget]() {
                    if (!safeWidget || safeWidget != m_highlightedCard || !m_rightScrollArea) return;
                    auto* vp = m_rightScrollArea->viewport();
                    auto* sb = m_rightScrollArea->verticalScrollBar();
                    if (vp && sb) {
                        QWidget* target = safeWidget;
                        if (target->height() > vp->height()) {
                            if (auto* waveform = target->findChild<MiniWaveformWidget*>())
                                target = waveform;
                        }
                        const int center = target->mapTo(m_rightScrollContent, target->rect().center()).y();
                        int targetScroll = center - vp->height() / 2;
                        targetScroll = std::clamp(targetScroll, sb->minimum(), sb->maximum());
                        // Keep the selected row while centering its matching card.
                        setProperty("centeringCard", true);
                        sb->setValue(targetScroll);
                        setProperty("centeringCard", false);
                    }
                });
            }
            break;
        }
    }
}

void AudioSync::syncLeftListFromScroll()
{
    if (!m_rightScrollArea || !m_leftScriptList || m_cardWidgets.empty()) return;

    if (property("centeringCard").toBool()) return;
    QPoint viewportTop = m_rightScrollArea->viewport()->mapToGlobal(QPoint(0, 0));

    int bestRow = -1;
    int bestDist = INT_MAX;
    auto widgets = m_cardWidgets;  // local copy — protect against vector modification
    for (size_t i = 0; i < widgets.size(); ++i) {
        auto w = widgets[i];
        if (!w) continue;
        QPoint cardTop = w->mapToGlobal(QPoint(0, 0));
        int dist = std::abs(cardTop.y() - viewportTop.y());
        if (dist < bestDist) {
            bestDist = dist;
            bestRow = static_cast<int>(i);
        }
    }

    if (bestRow >= 0 && bestRow < m_leftScriptList->count()) {
        m_leftScriptList->blockSignals(true);
        m_leftScriptList->setCurrentRow(bestRow);
        m_leftScriptList->blockSignals(false);
    }
}


} // namespace rt
