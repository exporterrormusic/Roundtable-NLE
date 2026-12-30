/*
 * AudioSync.cpp — 5-step audio sync workflow panel implementation.
 */

#include "panels/audio/AudioSync.h"
#include "panels/comfy/ShowFraming.h"
#include "panels/audio/VideoFrameGrabber.h"
#include "widgets/VideoFrameView.h"

#include "ai/Transcriber.h"
#include "ai/ScriptMatcher.h"
#include "command/CommandStack.h"
#include "command/LambdaCommand.h"
#include "audio/AudioEngine.h"
#include "audio/AudioFile.h"
#include "spine/ShotPreset.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/AudioClip.h"
#include "timeline/SpineClip.h"
#include "timeline/VideoClip.h"
#include "widgets/MiniWaveformWidget.h"
#include "widgets/ManualMatchDialog.h"
#include "Theme.h"
#include "QtHelpers.h"
#include "MediaTaskQueue.h"

#include <spdlog/spdlog.h>

#include <QBoxLayout>
#include <QCoreApplication>
#include <QDir>
#include <QAction>
#include <QKeyEvent>
#include <QListView>
#include <QMouseEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGraphicsDropShadowEffect>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QHeaderView>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QParallelAnimationGroup>
#include <QPropertyAnimation>
#include <QScrollBar>
#include <QSettings>
#include <QTabBar>
#include <QTimer>
#include <QTextStream>
#include <QUrl>
#include <QRegularExpression>
#include <QStyledItemDelegate>
#include <QPainter>

#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <cmath>
#include <exception>
#include <numeric>
#include <sstream>
#include <filesystem>

namespace rt {

// ═══════════════════════════════════════════════════════════════════════════
//  AudioSync — construction
// ═══════════════════════════════════════════════════════════════════════════

AudioSync::AudioSync(QWidget* parent)
    : QWidget(parent)
    , m_transcriber(std::make_unique<Transcriber>())
{
    // Point whisper model downloads to writable user data directory
    m_transcriber->setModelsDirectory(
#ifdef ROUNDTABLE_PORTABLE_EDITOR
        (rt::findProjectRoot() + "/models").toStdString());
#else
        (rt::userDataDir() + "/models").toStdString());
#endif

    m_transcriptionRunner = std::make_unique<TranscriptionRunner>(
        [transcriber = m_transcriber.get()] { transcriber->cancelAsync(); });
    connect(m_transcriptionRunner.get(), &TranscriptionRunner::fileStarted,
            this, &AudioSync::onTranscriptionFileStarted);
    connect(m_transcriptionRunner.get(), &TranscriptionRunner::fileProgress, this,
            [this](const std::string&, float percent, const QString& status) {
                onTranscriptionProgress(percent, status);
            });
    connect(m_transcriptionRunner.get(), &TranscriptionRunner::fileFinished,
            this, &AudioSync::onTranscriptionFileFinished);
    connect(m_transcriptionRunner.get(), &TranscriptionRunner::fileFailed, this,
            [this](const std::string&, const QString& error) { onTranscriptionFileFailed(error); });
    connect(m_transcriptionRunner.get(), &TranscriptionRunner::finished,
            this, &AudioSync::finishTranscriptionRun);

    m_sampleLoader = std::make_unique<AudioSampleLoader>(AudioSampleLoader::Hooks{
        [this](const std::string& path) {
            const auto& paths = session().audioPaths;
            return std::find(paths.begin(), paths.end(), path) != paths.end();
        },
        [this](const std::string& path) { return session().audioSamples.count(path) > 0; },
        [this](const std::string& path, AudioSampleData samples) {
            installAudioSamples(path, std::move(samples));
        }});

    // MATCH cards past the first screenful build in short slices.
    m_cardBuildTimer = new QTimer(this);
    m_cardBuildTimer->setSingleShot(true);
    m_cardBuildTimer->setInterval(0);
    connect(m_cardBuildTimer, &QTimer::timeout, this, &AudioSync::continueCardBuild);

    // Trim-drag undo debounce timer
    m_trimDebounceTimer = new QTimer(this);
    m_trimDebounceTimer->setSingleShot(true);
    m_trimDebounceTimer->setInterval(400);
    connect(m_trimDebounceTimer, &QTimer::timeout, this, [this]() {
        if (m_destroying.load(std::memory_order_acquire)) return;
        if (m_trimDebounceClipIdx < session().clips.size()) {
            auto ci   = m_trimDebounceClipIdx;
            double oS = m_preTrimStart, oE = m_preTrimEnd;
            int    oM = m_preTrimMatchState;
            double nS = session().clips[ci].start, nE = session().clips[ci].end;
            int    nM = session().clips[ci].matchState;
            if (m_commandStack) {
                m_commandStack->pushWithoutExecute(clipCommand(
                    "Trim audio clip",
                    [this, ci, nS, nE, nM]() {
                        if (m_destroying.load(std::memory_order_acquire)) return;
                        if (ci < session().clips.size()) {
                            editSession().clips[ci].start = nS; editSession().clips[ci].end = nE;
                            editSession().clips[ci].matchState = nM;
                            if (auto* wf = waveformForClip(static_cast<int>(ci)))
                                wf->setTrimRange(nS, nE);
                            populateLeftList();
                            updateCardMatchStyle(ci);
                            updateSmartBar();
                        }
                    },
                    [this, ci, oS, oE, oM]() {
                        if (m_destroying.load(std::memory_order_acquire)) return;
                        if (ci < session().clips.size()) {
                            editSession().clips[ci].start = oS; editSession().clips[ci].end = oE;
                            editSession().clips[ci].matchState = oM;
                            if (auto* wf = waveformForClip(static_cast<int>(ci)))
                                wf->setTrimRange(oS, oE);
                            populateLeftList();
                            updateCardMatchStyle(ci);
                            updateSmartBar();
                        }
                    }
                ));
            }
            // Refresh card colors after drag completes
            populateLeftList();
            updateCardMatchStyle(ci);
            updateSmartBar();
        }
    });

    showframing::loadLastUsedLooks();
    setupUi();
    updateWorkflowState();
}

AudioSync::~AudioSync()
{
    m_destroying.store(true);
    // A run in progress is cancelled and waited for (cancellation is
    // cooperative for both whisper.cpp and the CrisperWhisper pipe worker);
    // nothing it queued reaches this panel. Before m_transcriber goes.
    m_transcriptionRunner.reset();
    // Drop queued waveform decodes; a running one is cancelled and its
    // completion never reaches this panel.
    cancelAudioSampleDecodes();
    if (m_cardBuildTimer) m_cardBuildTimer->stop();
}

void AudioSync::setCommandStack(CommandStack* stack)
{
    m_commandStack = stack;
}

void AudioSync::setAudioEngine(AudioEngine* engine)
{
    m_audioEngine = engine;
    m_player.setEngine(engine);
}

void AudioSync::runClipsMutationWithUndo(const std::string& description,
                                          std::function<void()> mutate,
                                          std::function<void()> rebuild)
{
    auto oldClips = session().clips;
    const bool oldSyncDone = session().syncDone;
    if (mutate) mutate();
    if (session().clips == oldClips && session().syncDone == oldSyncDone) {
        // No observable change — refresh UI but don't pollute undo history.
        if (rebuild) rebuild();
        return;
    }
    auto newClips = session().clips;
    const bool newSyncDone = session().syncDone;
    auto apply = [this, rebuild](const std::vector<SyncClip>& clips, bool syncDone) {
        if (m_destroying.load(std::memory_order_acquire)) return;
        editSession().clips = clips;
        editSession().syncDone = syncDone;
        if (rebuild) rebuild();
    };
    if (rebuild) rebuild();
    if (m_commandStack) {
        m_commandStack->pushWithoutExecute(clipCommand(
            description,
            [apply, newClips, newSyncDone]() {
                apply(newClips, newSyncDone);
            },
            [apply, oldClips, oldSyncDone]() {
                apply(oldClips, oldSyncDone);
            }));
    }
}

// ─── Event filter: route spacebar / J / K / L to the selected clip ──────────

// Helper: walk up from a widget to find which clip index it belongs to.
int AudioSync::clipRowForWidget(QWidget* widget) const
{
    if (!widget) return -1;
    // Walk up through card widgets
    QWidget* w = widget;
    while (w) {
        auto widgets = m_cardWidgets;  // local copy — protect against vector modification
        for (size_t i = 0; i < widgets.size(); ++i) {
            if (widgets[i] == w && i < m_cardClipIndices.size()) {
                return m_cardClipIndices[i];
            }
        }
        w = w->parentWidget();
    }
    return -1;
}

// Helper: find the MiniWaveformWidget for a given clip index via card mapping.
MiniWaveformWidget* AudioSync::waveformForClip(int clipIdx) const
{
    if (clipIdx < 0) return nullptr;
    for (size_t i = 0; i < m_cardClipIndices.size(); ++i) {
        if (m_cardClipIndices[i] == clipIdx && i < m_cardWaveforms.size()) {
            return m_cardWaveforms[i];
        }
    }
    return nullptr;
}

bool AudioSync::eventFilter(QObject* watched, QEvent* event)
{
    // Keep the selected-card outline sized to its card.
    if (event->type() == QEvent::Resize && watched == m_highlightedCard.data() &&
        m_cardHighlight && m_cardHighlight->parentWidget() == m_highlightedCard.data()) {
        m_cardHighlight->setGeometry(m_highlightedCard->rect());
    }

    // While ManualMatchDialog is open, don't intercept any events
    if (m_manualMatchOpen)
        return QWidget::eventFilter(watched, event);

    // ── Right-click context menu on transcribe file list ────────────────
    if (watched == m_transcribeFileList && event->type() == QEvent::ContextMenu) {
        auto* ctxEvent = static_cast<QContextMenuEvent*>(event);
        QListWidgetItem* item = m_transcribeFileList->itemAt(ctxEvent->pos());
        if (!item) return QWidget::eventFilter(watched, event);
        int row = m_transcribeFileList->row(item);
        if (row < 0 || row >= static_cast<int>(session().audioPaths.size()))
            return QWidget::eventFilter(watched, event);

        // "Transcribed" if it has segments OR clips (clips can outlive segments
        // across state restores — match startTranscription's skip rule).
        const std::string& rowPath = session().audioPaths[static_cast<size_t>(row)];
        bool transcribed =
            (row < static_cast<int>(session().allTranscriptionResults.size()) &&
             !session().allTranscriptionResults[static_cast<size_t>(row)].segments.empty());
        if (!transcribed)
            for (const auto& c : session().clips)
                if (c.sourceFile == rowPath) { transcribed = true; break; }

        QMenu menu(m_transcribeFileList);
        menu.setStyleSheet(QStringLiteral(
            "QMenu { background: %1; color: %2; border: 1px solid %3;"
            "  border-radius: 6px; padding: 4px; }"
            "QMenu::item { padding: 8px 24px; border-radius: 4px; }"
            "QMenu::item:selected { background: %4; color: %5; }"
            "QMenu::item:disabled { color: %6; }"
            "QMenu::separator { height: 1px; background: %7; margin: 4px 8px; }")
            .arg(Theme::hex(Theme::colors().surface2))
            .arg(Theme::hex(Theme::colors().textPrimary))
            .arg(Theme::hex(Theme::colors().border))
            .arg(Theme::hex(Theme::colors().accentDim))
            .arg(Theme::hex(Theme::colors().textPrimary))
            .arg(Theme::hex(Theme::colors().textTertiary))
            .arg(Theme::hex(Theme::colors().borderLight)));

        QAction* resetAction = menu.addAction(
            QStringLiteral("\U0001F504  Reset Transcription"));
        resetAction->setEnabled(transcribed);
        menu.addSeparator();
        QAction* resetAllAction = menu.addAction(
            QStringLiteral("Reset All Transcriptions"));

        QAction* chosen = menu.exec(m_transcribeFileList->mapToGlobal(ctxEvent->pos()));
        if (chosen == resetAction)
            clearTranscriptionForFile(static_cast<size_t>(row));
        else if (chosen == resetAllAction)
            clearAllTranscriptions();
        return true;
    }

    // ── Right-click context menu on script session list ─────────────────
    if (watched == m_scriptSessionList && event->type() == QEvent::ContextMenu) {
        auto* ctxEvent = static_cast<QContextMenuEvent*>(event);
        QPoint pos = ctxEvent->pos();
        QListWidgetItem* item = m_scriptSessionList->itemAt(pos);
        if (!item) return QWidget::eventFilter(watched, event);

        QString key = item->data(Qt::UserRole).toString();

        QMenu menu(m_scriptSessionList);
        menu.setStyleSheet(QStringLiteral(
            "QMenu { background: %1; color: %2; border: 1px solid %3;"
            "  border-radius: 6px; padding: 4px; }"
            "QMenu::item { padding: 8px 24px; border-radius: 4px; }"
            "QMenu::item:selected { background: %4; color: %5; }"
            "QMenu::separator { height: 1px; background: %6; margin: 4px 8px; }")
            .arg(Theme::hex(Theme::colors().surface2))
            .arg(Theme::hex(Theme::colors().textPrimary))
            .arg(Theme::hex(Theme::colors().border))
            .arg(Theme::hex(Theme::colors().accentDim))
            .arg(Theme::hex(Theme::colors().textPrimary))
            .arg(Theme::hex(Theme::colors().borderLight)));

        QAction* switchAction = menu.addAction(QStringLiteral("\U0001F517  Switch to this script"));
        menu.addSeparator();

        // Show "Sync with GDrive" only for URL-based scripts
        bool isUrl = key.startsWith("http://") || key.startsWith("https://");
        QAction* syncAction = nullptr;
        if (isUrl) {
            syncAction = menu.addAction(QStringLiteral("\U0001F504  Sync with GDrive"));
            menu.addSeparator();
        }

        QAction* renameAction = menu.addAction(QStringLiteral("\u270F  Rename"));
        QAction* deleteAction = menu.addAction(QStringLiteral("\u2716  Delete"));

        QAction* chosen = menu.exec(ctxEvent->globalPos());
        if (chosen == switchAction) {
            if (!key.isEmpty())
                switchToScript(key.toStdString());
        } else if (chosen == syncAction) {
            if (!key.isEmpty()) {
                // Switch to this session first, then fetch the latest from URL
                switchToScript(key.toStdString());
                m_scriptStatus->setText("Syncing with GDrive...");
                fetchScriptFromUrl(key);
            }
        } else if (chosen == renameAction) {
            // Find the history entry by URL and rename
            QString historyPath = rt::userDataDir() + QStringLiteral("/script_history.txt");
            QStringList lines;
            QFile rf(historyPath);
            if (rf.open(QIODevice::ReadOnly | QIODevice::Text)) {
                QTextStream in(&rf);
                while (!in.atEnd()) {
                    QString line = in.readLine().trimmed();
                    if (!line.isEmpty()) lines.append(line);
                }
                rf.close();
            }
            int foundIdx = -1;
            for (int i = 0; i < lines.size(); ++i) {
                int sep = lines[i].lastIndexOf('|');
                QString url = (sep >= 0) ? lines[i].mid(sep + 1).trimmed() : lines[i].trimmed();
                if (url == key) { foundIdx = i; break; }
            }
            if (foundIdx >= 0)
                renameScriptHistoryEntry(foundIdx);
        } else if (chosen == deleteAction) {
            // Remove session and delete history entry
            if (m_transcriptionSessionKey == key.toStdString()) detachTranscriptionRun();
            m_sessions->remove(key.toStdString());
            QString historyPath = rt::userDataDir() + QStringLiteral("/script_history.txt");
            QStringList lines;
            QFile rf(historyPath);
            if (rf.open(QIODevice::ReadOnly | QIODevice::Text)) {
                QTextStream in(&rf);
                while (!in.atEnd()) {
                    QString line = in.readLine().trimmed();
                    if (!line.isEmpty()) lines.append(line);
                }
                rf.close();
            }
            int foundIdx = -1;
            for (int i = 0; i < lines.size(); ++i) {
                int sep = lines[i].lastIndexOf('|');
                QString url = (sep >= 0) ? lines[i].mid(sep + 1).trimmed() : lines[i].trimmed();
                if (url == key) { foundIdx = i; break; }
            }
            if (foundIdx >= 0)
                deleteScriptHistoryEntry(foundIdx);
            if (m_sessions->activeKey == key.toStdString()) {
                clearCurrentSession();
                refreshBoundSession();
            } else {
                populateScriptSessionList();
            }
        }
        return true;
    }

    // ---- Right-click context menu on import / transcribe file lists -----
    {
        auto* ctxEv = (event->type() == QEvent::ContextMenu)
            ? static_cast<QContextMenuEvent*>(event) : nullptr;
        QListWidget* list = nullptr;
        if (ctxEv && m_audioFileList) {
            auto* w = qobject_cast<QWidget*>(watched);
            if (w && (w == m_audioFileList || m_audioFileList->isAncestorOf(w)))
                list = m_audioFileList;
        }
        if (!list && ctxEv && m_transcribeFileList) {
            auto* w = qobject_cast<QWidget*>(watched);
            if (w && (w == m_transcribeFileList || m_transcribeFileList->isAncestorOf(w)))
                list = m_transcribeFileList;
        }
        if (list) {
            // Map context menu position from the watched widget's coords to the list's
            auto* w = qobject_cast<QWidget*>(watched);
            QPoint mappedPos = (w && w != list)
                ? list->mapFromGlobal(ctxEv->globalPos())
                : ctxEv->pos();
            QListWidgetItem* item = list->itemAt(mappedPos);
            if (!item) return QWidget::eventFilter(watched, event);
            int row = list->row(item);
            if (row < 0 || row >= static_cast<int>(session().audioPaths.size()))
                return QWidget::eventFilter(watched, event);
            bool hasTx = (row < static_cast<int>(session().allTranscriptionResults.size()) &&
                          !session().allTranscriptionResults[row].segments.empty());
            QMenu menu(list);
            menu.setStyleSheet(QStringLiteral(
                "QMenu { background: %1; color: %2; border: 1px solid %3;"
                "  border-radius: 6px; padding: 4px; }"
                "QMenu::item { padding: 8px 24px; border-radius: 4px; }"
                "QMenu::item:selected { background: %4; color: %5; }"
                "QMenu::separator { height: 1px; background: %6; margin: 4px 8px; }")
                .arg(Theme::hex(Theme::colors().surface2))
                .arg(Theme::hex(Theme::colors().textPrimary))
                .arg(Theme::hex(Theme::colors().border))
                .arg(Theme::hex(Theme::colors().accentDim))
                .arg(Theme::hex(Theme::colors().textPrimary))
                .arg(Theme::hex(Theme::colors().borderLight)));
            if (list == m_audioFileList) {
                const auto source = item->data(Qt::UserRole).toString().toStdString();
                QAction* framing = (!session().script || isShotScript()) && VideoFrameGrabber::isVideoFile(source)
                    ? menu.addAction(tr("Video framing…")) : nullptr;
                QAction* trAct = menu.addAction(QStringLiteral("\u25B6  Transcribe"));
                menu.addSeparator();
                QAction* relinkAct = menu.addAction(QStringLiteral("\U0001F517  Re-link..."));
                auto removeRows = item->isSelected() ? selectedAudioFileRows() : std::vector<int>{row};
                QAction* rmAct = menu.addAction(removeRows.size() > 1
                    ? tr("\u2716  Remove %1 Files").arg(removeRows.size())
                    : tr("\u2716  Remove File"));
                menu.addSeparator();
                QAction* expAct = menu.addAction(QStringLiteral("\U0001F4C2  Show in Explorer"));
                QAction* ch = menu.exec(ctxEv->globalPos());
                if (framing && ch == framing) {
                    editVideoFraming(source);
                } else if (ch == trAct) {
                    showAudioSidePanel(2);
                    startSingleFileTranscription(static_cast<size_t>(row));
                } else if (ch == relinkAct) {
                    relinkAudioFile(row);
                } else if (ch == rmAct) {
                    removeFilesFromSync(std::move(removeRows));
                } else if (ch == expAct) {
                    QString fp = QString::fromStdString(session().audioPaths[static_cast<size_t>(row)]);
                    if (QFileInfo::exists(fp))
                        QProcess::startDetached("explorer", {"/select,", QDir::toNativeSeparators(fp)});
                }
            } else {
                QAction* trAct = menu.addAction(hasTx
                    ? QStringLiteral("\U0001F504  Re-transcribe")
                    : QStringLiteral("\u25B6  Transcribe"));
                QAction* clAct = hasTx ? menu.addAction(QStringLiteral("\U0001F5D1  Clear Transcription")) : nullptr;
                menu.addSeparator();
                QAction* rmAct = menu.addAction(QStringLiteral("\u2716  Remove File"));
                QAction* expAct = menu.addAction(QStringLiteral("\U0001F4C2  Show in Explorer"));
                QAction* ch = menu.exec(ctxEv->globalPos());
                if (ch == trAct) {
                    startSingleFileTranscription(static_cast<size_t>(row));
                } else if (ch == clAct) {
                    clearTranscriptionForFile(static_cast<size_t>(row));
                } else if (ch == rmAct) {
                    removeFileFromSync(row);
                } else if (ch == expAct) {
                    QString fp = QString::fromStdString(session().audioPaths[static_cast<size_t>(row)]);
                    if (QFileInfo::exists(fp))
                        QProcess::startDetached("explorer", {"/select,", QDir::toNativeSeparators(fp)});
                }
            }
            return true;
        }
    }

    if (event->type() == QEvent::MouseButtonRelease && m_leftScriptList) {
        auto* label = qobject_cast<QLabel*>(watched);
        if (label && m_leftScriptList->isAncestorOf(label) && !label->hasSelectedText() &&
            static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton)
            m_leftScriptList->setFocus(Qt::MouseFocusReason);
    }

    if (event->type() == QEvent::MouseButtonPress) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton) {
            auto* w = qobject_cast<QWidget*>(watched);
            if (w && m_leftScriptList) {
                auto* viewport = m_leftScriptList->viewport();
                if (w == viewport || viewport->isAncestorOf(w)) {
                    auto* item = m_leftScriptList->itemAt(w->mapTo(viewport, me->pos()));
                    // Selectable dialogue consumes the press before the list sees it.
                    // Clicking the current row must also jump, even after manual scrolling.
                    if (item && item == m_leftScriptList->currentItem())
                        scrollToCard(item->data(Qt::UserRole).toInt());
                    else if (item && w != viewport)
                        m_leftScriptList->setCurrentItem(item);
                    return false;
                }
            }
            if (w) {
                // Walk up to find the card frame
                QWidget* card = w;
                while (card && !card->objectName().startsWith("scriptCard_"))
                    card = card->parentWidget();
                if (card) {
                    // Find card index
                    auto widgets = m_cardWidgets;  // local copy — protect against vector modification
                    for (size_t i = 0; i < widgets.size(); ++i) {
                        if (widgets[i] == card) {
                            // Set selected clip
                            m_cardBuild.pendingScrollLine = -1;
                            m_selectedClipIdx = i < m_cardClipIndices.size() ? m_cardClipIndices[i] : -1;
                            // Apply card highlight (no scroll — only highlight)
                            if (i < m_cardScriptLineNums.size()) {
                                if (m_highlightedCard != card)
                                    setHighlightedCard(card);
                            }
                            // Sync left list selection
                            if (m_leftScriptList && i < m_cardScriptLineNums.size()) {
                                auto scriptLineNum = m_cardScriptLineNums[i];
                                for (int r = 0; r < m_leftScriptList->count(); ++r) {
                                    auto* item = m_leftScriptList->item(r);
                                    if (item &&
                                        item->data(Qt::UserRole).toInt() == scriptLineNum) {
                                        m_leftScriptList->blockSignals(true);
                                        m_leftScriptList->setCurrentRow(r);
                                        m_leftScriptList->blockSignals(false);
                                        break;
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
            }
        }
    }

    if (event->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(event);
        const int key = ke->key();

        // Don't steal keys from editable text widgets
        if (auto* w = qobject_cast<QWidget*>(watched)) {
            if (qobject_cast<QLineEdit*>(w) || qobject_cast<QComboBox*>(w))
                return QWidget::eventFilter(watched, event);
        }

        // Resolve the target clip row.  Priority:
        //   1. m_selectedClipIdx  (set reliably by waveform click / play btn)
        //   2. Walk widget hierarchy from the watched widget
        //   3. QListWidget::currentRow()
        auto resolveRow = [&]() -> int {
            if (m_selectedClipIdx >= 0 &&
                static_cast<size_t>(m_selectedClipIdx) < session().clips.size())
                return m_selectedClipIdx;
            int r = clipRowForWidget(qobject_cast<QWidget*>(watched));
            if (r >= 0) return r;
            return -1;
        };

        // ── Space key ───────────────────────────────────────────────
        // Always handle Space here.  Never pass through to the widget’s
        // keyPressEvent—focus can end up on the QListWidget itself rather
        // than on the MiniWaveformWidget, making the per-widget handler
        // unreliable.
        if (key == Qt::Key_Space) {
            int row = resolveRow();
            if (row >= 0 && static_cast<size_t>(row) < session().clips.size()) {
                spdlog::debug("AudioSync::eventFilter  Space → clip {}", row);
                m_selectedClipIdx = row;
                togglePlayClip(static_cast<size_t>(row));
                return true;  // consumed
            }
            return QWidget::eventFilter(watched, event);
        }

        // ── J / K / L / I / O keys ──────────────────────────────────
        if (key == Qt::Key_J || key == Qt::Key_K || key == Qt::Key_L ||
            key == Qt::Key_I || key == Qt::Key_O)
        {
            if (m_forwardingKey)
                return false;  // inside sendEvent — let it reach the target widget

            int row = resolveRow();
            if (row < 0 || static_cast<size_t>(row) >= session().clips.size())
                return QWidget::eventFilter(watched, event);

            auto* wf = waveformForClip(row);
            if (wf) {
                m_forwardingKey = true;
                QCoreApplication::sendEvent(wf, ke);
                m_forwardingKey = false;
                return true;
            }
        }
    }

    return QWidget::eventFilter(watched, event);
}

// ── Safety-net: catch Space that propagates up from unfiltered children ──
void AudioSync::keyPressEvent(QKeyEvent* event)
{
    if (m_manualMatchOpen) { QWidget::keyPressEvent(event); return; }

    // Ctrl+Z / Ctrl+Shift+Z (undo / redo)
    if (event->key() == Qt::Key_Z && (event->modifiers() & Qt::ControlModifier)) {
        if (m_commandStack) {
            if (event->modifiers() & Qt::ShiftModifier)
                m_commandStack->redo();
            else
                m_commandStack->undo();
            event->accept();
            return;
        }
    }
    // Ctrl+Y (redo)
    if (event->key() == Qt::Key_Y && (event->modifiers() & Qt::ControlModifier)) {
        if (m_commandStack) {
            m_commandStack->redo();
            event->accept();
            return;
        }
    }

    if (event->key() == Qt::Key_Space && event->modifiers() == Qt::NoModifier) {
        int row = (m_selectedClipIdx >= 0 &&
                   static_cast<size_t>(m_selectedClipIdx) < session().clips.size())
                      ? m_selectedClipIdx
                      : -1;
        if (row >= 0 && static_cast<size_t>(row) < session().clips.size()) {
            m_selectedClipIdx = row;
            togglePlayClip(static_cast<size_t>(row));
            event->accept();
            return;
        }
    }
    QWidget::keyPressEvent(event);
}

// ═══════════════════════════════════════════════════════════════════════════
//  UI setup
// ═══════════════════════════════════════════════════════════════════════════


// ═══════════════════════════════════════════════════════════════════════════
//  Workflow actions
// ═══════════════════════════════════════════════════════════════════════════

void AudioSync::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (m_cardsDirty) {
        // populateCards() rebuilds both the left list and the cards; calling
        // populateLeftList()/populateClipList() as well built them twice.
        populateCards();
        m_cardsDirty = false;
    } else {
        refreshShow();   // framing may have changed on another page
    }
}

bool AudioSync::loadScript(const std::string& pathOrContent,
                           const std::string& sourceIdentifier)
{
    try {
        // Parse first: a script that fails to load leaves the open one as it is.
        auto parsed = Script::load(pathOrContent);
        if (parsed.isEmpty()) {
            spdlog::warn("AudioSync: Script is empty");
            m_scriptStatus->setText("No lines found");
            m_pendingSessionName.clear();
            return false;
        }

        // Save the current session before loading a new script
        saveCurrentSession();

        // Determine session key: use sourceIdentifier if provided, else pathOrContent
        std::string sessionKey = sourceIdentifier.empty() ? pathOrContent : sourceIdentifier;
        if (sessionKey.empty()) sessionKey = "script_" + std::to_string(parsed.lineCount());

        // If this exact source was loaded before, update the session with
        // the new script content instead of ignoring the download.
        if (m_sessions->sessions.count(sessionKey)) {
            spdlog::info("AudioSync: Re-loading URL '{}' — updating existing session",
                         sessionKey);
            m_pendingSessionName.clear();
            updateExistingSessionScript(sessionKey,
                std::make_unique<Script>(std::move(parsed)), pathOrContent);

            // Update UI — switchToScript returns early if same session,
            // so refresh manually if this is the active session.
            if (sessionKey == m_sessions->activeKey) {
                // The session was updated in place (clips remapped); the
                // views below rebuild from it.
                editSession().syncDone = false;

                // Rebuild the audio file list widget from the restored paths
                // (it was never cleared, so it would otherwise drift from
                // session().audioPaths after the move/restore round-trip).
                if (m_audioFileList) {
                    m_audioFileList->blockSignals(true);
                    m_audioFileList->clear();
                    for (const auto& ap : session().audioPaths)
                        addAudioFileListItem(QString::fromStdString(ap));
                    m_audioFileList->blockSignals(false);
                }
                if (m_audioStatus)
                    m_audioStatus->setText(session().audioPaths.empty()
                        ? "No files imported"
                        : QString("%1 file(s)").arg(session().audioPaths.size()));

                populateCharacterTabs();
                populateScriptList();
                if (!session().clips.empty())
                    populateClipList();
                refreshTranscribeFileList();
                updateWorkflowState();
                m_scriptStatus->setText(QString("%1 lines, %2 characters")
                    .arg(session().script ? session().script->lineCount() : 0)
                    .arg(session().script ? session().script->characters.size() : 0));
                populateScriptSessionList();
            } else {
                switchToScript(sessionKey);
            }
            return true;
        }

        // A recording made without a script survives visits to other scripts.
        // Only a newly created session takes ownership of that recording.
        auto carried = std::move(m_sessions->edit({}));
        m_sessions->scratch = ScriptSession{};
        if (m_transcriptionSessionKey && m_transcriptionSessionKey->empty())
            m_transcriptionSessionKey = sessionKey;
        QString savedSource = m_lastScriptSource;
        clearCurrentSession();
        m_lastScriptSource = savedSource;
        m_sessions->activeKey = sessionKey;
        // Keep the whole pre-script recording, including words, sync status,
        // line mappings and pending pipeline settings.
        auto& entry = m_sessions->add(sessionKey, std::move(carried));
        entry.script = std::make_unique<Script>(std::move(parsed));
        entry.scriptLoaded = true;
        if (entry.script->isShotScript()) entry.pipeline.direct.pinLooks();
        entry.rawContent = pathOrContent;
        if (!entry.audioPaths.empty()) {
            entry.audioImported = true;
            if (m_audioStatus)
                m_audioStatus->setText(QString("%1 file(s)").arg(session().audioPaths.size()));
            // Rebuild audio file list widget (cleared by clearCurrentSession)
            if (m_audioFileList) {
                m_audioFileList->blockSignals(true);
                m_audioFileList->clear();
                for (const auto& ap : session().audioPaths)
                    addAudioFileListItem(QString::fromStdString(ap));
                m_audioFileList->blockSignals(false);
            }
            // Rebuild card widgets since clearCurrentSession cleared them
            populateScriptList();
            populateClipList();
        }

        // Determine display name
        if (!m_pendingSessionName.empty()) {
            // Interactive load — use user-chosen name
            entry.displayName = m_pendingSessionName;
            m_pendingSessionName.clear();
        } else {
            // Restore or auto — derive from source
            entry.displayName = displayNameForScriptUrl(QString::fromStdString(sessionKey)).toStdString();
        }
        entry.sourceUrl = sessionKey;

        populateCharacterTabs();
        if (!m_restoring) {
            populateScriptList();
            updateWorkflowState();
        }

        m_scriptStatus->setText(QString("%1 lines, %2 characters")
            .arg(session().script->lineCount())
            .arg(session().script->characters.size()));

        populateScriptSessionList();

        spdlog::info("AudioSync: Loaded script session '{}' with {} lines",
                     entry.displayName, session().script->lineCount());
        emit scriptLoaded(static_cast<int>(session().script->lineCount()));
        emit voiceContextChanged();
        return true;
    } catch (const std::exception& e) {
        spdlog::error("AudioSync: Failed to load script: {}", e.what());
        m_scriptStatus->setText(QString("Error: %1").arg(e.what()));
        m_pendingSessionName.clear();
        return false;
    }
}

bool AudioSync::importAudio(const std::string& audioPath)
{
    if (audioPath.empty()) return false;

    // One imported path owns exactly one transcription-result slot. Avoid a
    // duplicate row if the same file is selected twice.
    if (std::find(session().audioPaths.begin(), session().audioPaths.end(), audioPath)
        != session().audioPaths.end()) {
        spdlog::info("AudioSync: Audio already imported: {}", audioPath);
        return true;
    }
    m_sampleLoader->forgetFailure(audioPath);   // re-imported: try decoding again

    // Repair any legacy size mismatch before appending the new parallel slot.
    editSession().allTranscriptionResults.resize(editSession().audioPaths.size());

    editSession().audioPath = audioPath;
    editSession().audioPaths.push_back(audioPath);
    editSession().allTranscriptionResults.emplace_back();
    editSession().audioImported = true;
    m_audioStatus->setText(QString("%1 file(s)").arg(session().audioPaths.size()));

    // Load audio samples FIRST so the list item can display a waveform
    loadAudioSamples();

    // Add to the audio file list widget
    if (m_audioFileList) {
        addAudioFileListItem(QString::fromStdString(audioPath));
    }
    refreshTranscribeFileList();

    updateWorkflowState();

    spdlog::info("AudioSync: Imported audio: {}", audioPath);
    emit audioImported(QString::fromStdString(audioPath));
    return true;
}

void AudioSync::importAudioFiles(const QStringList& paths)
{
    for (const auto& path : paths)
        importAudio(path.toStdString());
}

void AudioSync::startTranscription()
{
    if (m_transcriptionRunner->isActive()) {
        spdlog::warn("AudioSync: Ignoring Transcribe request while run {} is active",
                     m_transcriptionRunner->runId());
        return;
    }

    if (session().audioPaths.empty()) {
        m_transcribeStatus->setText("No audio files imported");
        return;
    }

    // The model loads on the transcription thread (whisperTranscribeFunction)
    // so a download from HuggingFace does not block the UI.

    // Preserve existing transcription results — only transcribe new files
    if (session().allTranscriptionResults.size() < session().audioPaths.size()) {
        editSession().allTranscriptionResults.resize(editSession().audioPaths.size());
    }

    // A file counts as already transcribed if it has stored segments OR has
    // already produced clips. Clips persist across some state restores (e.g.
    // loadScript's preserve block) where the raw segments do not — without the
    // clip check those files would be needlessly re-transcribed, which is the
    // "Transcribe All re-does everything" bug.
    std::unordered_set<std::string> filesWithClips;
    for (const auto& c : session().clips)
        filesWithClips.insert(c.sourceFile);

    // Build list of file indices that still need transcription
    std::vector<size_t> pendingIndices;
    for (size_t i = 0; i < session().audioPaths.size(); ++i) {
        const bool hasSegments = !session().allTranscriptionResults[i].segments.empty();
        const bool hasClips    = filesWithClips.count(session().audioPaths[i]) > 0;
        if (!hasSegments && !hasClips)
            pendingIndices.push_back(i);
    }

    if (pendingIndices.empty()) {
        m_transcribeStatus->setText("All files already transcribed");
        m_transcribeStatus->setStyleSheet(QString("color: %1;").arg(Theme::hex(Theme::colors().success)));
        return;
    }

    beginTranscriptionRun(std::move(pendingIndices));
}

void AudioSync::startSingleFileTranscription(size_t index)
{
    if (m_transcriptionRunner->isActive()) {
        spdlog::warn("AudioSync: Ignoring per-file Transcribe request while run {} is active",
                     m_transcriptionRunner->runId());
        if (m_transcribeStatus)
            m_transcribeStatus->setText(QStringLiteral("A transcription is already in progress"));
        return;
    }
    if (index >= session().audioPaths.size())
        return;

    if (session().allTranscriptionResults.size() < session().audioPaths.size())
        editSession().allTranscriptionResults.resize(editSession().audioPaths.size());
    beginTranscriptionRun({index});
}

void AudioSync::beginTranscriptionRun(std::vector<size_t> indices)
{
    if (m_transcriptionRunner->isActive() || indices.empty())
        return;
    if (!ensureCrisperWhisperConsent()) {
        selectDefaultWhisperModel();
        if (m_transcribeStatus)
            m_transcribeStatus->setText(QStringLiteral("CrisperWhisper was not enabled"));
        return;
    }

    indices.erase(std::remove_if(indices.begin(), indices.end(), [this](size_t index) {
        return index >= session().audioPaths.size();
    }), indices.end());
    std::sort(indices.begin(), indices.end());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    if (indices.empty())
        return;

    std::vector<std::string> paths;
    paths.reserve(indices.size());
    for (size_t index : indices)
        paths.push_back(session().audioPaths[index]);
    const size_t total = paths.size();
    if (!m_transcriptionRunner->start(std::move(paths),
            m_transcribeForTesting ? m_transcribeForTesting : whisperTranscribeFunction()))
        return;
    // Results go to this session even if another script is opened mid-run.
    m_transcriptionSessionKey = m_sessions->activeKey;

    m_transcribeStatus->setText(QString("Transcribing file 1/%1...").arg(total));
    m_progressBar->setVisible(true);
    m_progressBar->setValue(0);
    updateTranscriptionControls();
    emit transcriptionStarted();
}

TranscriptionRunner::TranscribeFn AudioSync::whisperTranscribeFunction() const
{
    const QString modelId = m_modelCombo->currentData().isValid()
        ? m_modelCombo->currentData().toString()
        : m_modelCombo->currentText();
    const WhisperModelSize model = whisperModelFromName(modelId.toStdString());
    Transcriber* transcriber = m_transcriber.get();

    return [transcriber, model](const std::string& path, std::stop_token stop,
                                const TranscriptionRunner::ProgressFn& progress) {
        // Load the model here, off the UI thread: it may download from
        // HuggingFace, which can take a while on slow connections.
        if (!transcriber->isModelLoaded() || transcriber->currentModel() != model) {
            progress(0.0f, "Loading transcription model...");
            if (!transcriber->loadModel(model, progress)) {
                TranscriptionResult failed;
                failed.status = TranscriptionStatus::Failed;
                failed.error.message = transcriber->lastError().empty()
                    ? "Failed to load Whisper model" : transcriber->lastError();
                return failed;
            }
        }
        // A cancel may arrive while loadModel() runs, and the Transcriber
        // resets its backend cancel flag at model boundaries: check the run's
        // own stop request before inference.
        if (stop.stop_requested()) {
            transcriber->cancelAsync();
            TranscriptionResult cancelled;
            cancelled.status = TranscriptionStatus::Cancelled;
            return cancelled;
        }
        return transcriber->transcribe(path, {}, progress);
    };
}

int AudioSync::scriptLineCount() const
{
    return session().script ? static_cast<int>(session().script->lineCount()) : 0;
}

QStringList AudioSync::scriptCharacters() const
{
    QStringList result;
    if (session().script) {
        for (const auto& ch : session().script->characters)
            result.append(QString::fromStdString(ch));
    }
    // MATCH can retain valid character-tagged clips in restored/legacy
    // projects even if the parsed Script character cache is incomplete.
    for (const auto& clip : session().clips) {
        const QString character = QString::fromUtf8(clip.character).trimmed();
        if (!character.isEmpty() && !result.contains(character, Qt::CaseInsensitive))
            result.append(character);
    }
    return result;
}

} // namespace rt
