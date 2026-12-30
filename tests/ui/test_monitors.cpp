/*
 * test_monitors.cpp — Tests for Step 15: Source & Program Monitors
 *
 * Tests pure-logic aspects of:
 *   - MiniTimeline: coordinate mapping, clamping, in/out points, selected duration
 *   - Viewport: fit mode layout, coordinate mapping, frame display state
 *   - SourceMonitor: source region computation
 *   - ProgramMonitor: output resolution, composite callback
 *
 * These tests exercise the logic without needing Vulkan or a visible window,
 * but they DO require QApplication for widget instantiation.
 */

#include <gtest/gtest.h>

#include <QApplication>
#include <QColor>
#include <QImage>
#include <QDialog>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QEnterEvent>
#include <QScopeGuard>
#include <QFocusEvent>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalSpy>
#include <QAction>
#include <QComboBox>
#include <QMenu>
#include <QPushButton>
#include <QThread>
#include <QTest>
#include <QTextLayout>
#include <QSettings>
#include <QTemporaryDir>
#include <QSlider>
#include <QMessageBox>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QTimer>
#include <QPushButton>
#include "project/Project.h"
#include "panels/tierlist/TierListThumbnailCache.h"
#include "panels/export/ExportPanel.h"
#include "panels/export/ExportFileName.h"
#include "panels/export/ExportMiniTimeline.h"
#include <QCheckBox>
#include <QLabel>

// MiniTimeline and Viewport are Qt widgets, need headers
#include "widgets/MiniTimeline.h"
#include "viewport/Viewport.h"
#include "viewport/VulkanViewport.h"
#include "viewport/OverlayMath.h"
#include "viewport/TransformOverlayWidget.h"
#include "panels/monitors/SourceMonitor.h"
#include "panels/monitors/ProgramMonitor.h"
#include "ShortcutManager.h"
#include "ToolCursors.h"
#include "widgets/TransportButton.h"
#include "panels/monitors/ScopesPanel.h"
#include "../gpu/IndexedVideoFixture.h"
#include "../support/KeepSetting.h"
#include "../support/StallGuard.h"
#include "playback/AVSyncClock.h"
#include "playback/MediaPool.h"
#include "playback/PlaybackController.h"
#include "cache/FrameCache.h"
#include "timeline/Timeline.h"
#include "timeline/GraphicClip.h"
#include "timeline/CaptionClip.h"
#include "timeline/PngPuppetClip.h"
#include "ClipRenderers.h"
#include "Constants.h"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <mutex>
#include <set>
#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

using namespace rt;

namespace rt {
struct ProgramMonitorQueueTestAccess {
    static bool enqueue(ProgramMonitor& monitor, const std::shared_ptr<CachedFrame>& frame)
    {
        return monitor.queuePresent(frame);
    }
};
std::shared_ptr<CachedFrame> renderGraphicClip(
    GraphicClip* clip, int64_t tick, uint32_t outW, uint32_t outH,
    uint32_t refW, uint32_t refH);
std::shared_ptr<CachedFrame> renderCaptionClip(
    CaptionClip* clip, int64_t tick, uint32_t outW, uint32_t outH,
    uint32_t refW, uint32_t refH);
}

TEST(TransformOverlayInput, CropGestureRequiresControlModifier)
{
    EXPECT_FALSE(TransformOverlayWidget::cropGestureRequested(Qt::NoModifier));
    EXPECT_FALSE(TransformOverlayWidget::cropGestureRequested(Qt::ShiftModifier));
    EXPECT_FALSE(TransformOverlayWidget::cropGestureRequested(Qt::AltModifier));
    EXPECT_TRUE(TransformOverlayWidget::cropGestureRequested(Qt::ControlModifier));
    EXPECT_TRUE(TransformOverlayWidget::cropGestureRequested(
        Qt::ControlModifier | Qt::ShiftModifier));
}

TEST(TransformOverlayInput, SelectionToolPreservesSelectedMask)
{
    std::vector<OpacityMask> masks(1);
    TransformOverlayWidget overlay(nullptr);
    overlay.setMasks(&masks);
    overlay.setActiveMaskIndex(0);

    // Effect Controls focuses the mask, then returns to the ordinary
    // Selection tool for path manipulation.
    overlay.setEditTool(9);
    overlay.setEditTool(0);
    EXPECT_EQ(overlay.activeMaskIndex(), 0);
}

TEST(TransformOverlayInput, ToolCursorsAreLocalAndRespectBusyOverride)
{
    using ToolCursors::Kind;
    QWidget unrelated;
    const auto original = unrelated.cursor();
    QGuiApplication::setOverrideCursor(Qt::WaitCursor);
    const auto restore = qScopeGuard([] { QGuiApplication::restoreOverrideCursor(); });
    const QCursor* busy = QGuiApplication::overrideCursor();
    ASSERT_NE(busy, nullptr);
    VulkanViewport viewport;
    {
        TransformOverlayWidget overlay(&viewport);
        overlay.show();
        auto expectTool = [&](uint8_t tool, Kind kind) {
            overlay.setEditTool(tool);
            const auto cursor = ToolCursors::get(kind, overlay.devicePixelRatioF());
            EXPECT_EQ(overlay.cursor(), cursor);
            EXPECT_EQ(viewport.cursor(), cursor);
            EXPECT_EQ(unrelated.cursor(), original);
            EXPECT_EQ(QGuiApplication::overrideCursor(), busy);
        };
        expectTool(7, Kind::ZoomIn);
        expectTool(8, Kind::Eyedropper);
        expectTool(9, Kind::Pen);
        expectTool(10, Kind::Ellipse);
        expectTool(11, Kind::Rectangle);
        overlay.setEditTool(6);
        EXPECT_EQ(overlay.cursor().shape(), Qt::IBeamCursor);
        EXPECT_EQ(viewport.cursor().shape(), Qt::IBeamCursor);
        overlay.setEditTool(0);
        EXPECT_EQ(overlay.cursor().shape(), Qt::ArrowCursor);
        expectTool(9, Kind::Pen);
    }
    EXPECT_EQ(viewport.cursor().shape(), Qt::ArrowCursor);
    ASSERT_EQ(QGuiApplication::overrideCursor(), busy);
    EXPECT_EQ(busy->shape(), Qt::WaitCursor);
}

TEST(TransformOverlayInput, LeaveHideAndDeactivateResetLocalToolCursor)
{
    VulkanViewport viewport;
    TransformOverlayWidget overlay(&viewport);
    overlay.show();
    const QCursor* original = QGuiApplication::overrideCursor();
    overlay.setEditTool(9);
    const auto pen = ToolCursors::get(ToolCursors::Kind::Pen, overlay.devicePixelRatioF());
    EXPECT_EQ(overlay.cursor(), pen);
    EXPECT_EQ(QGuiApplication::overrideCursor(), original);

    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(&overlay, &leave);
    EXPECT_EQ(overlay.cursor().shape(), Qt::ArrowCursor);
    EXPECT_EQ(viewport.cursor().shape(), Qt::ArrowCursor);
    QEnterEvent enter(QPointF(8, 8), QPointF(8, 8), QPointF(8, 8));
    QApplication::sendEvent(&overlay, &enter);
    EXPECT_EQ(overlay.cursor(), pen);
    EXPECT_EQ(viewport.cursor(), pen);

    QEvent deactivate(QEvent::ApplicationDeactivate);
    QApplication::sendEvent(qApp, &deactivate);
    EXPECT_EQ(overlay.cursor().shape(), Qt::ArrowCursor);
    EXPECT_EQ(viewport.cursor().shape(), Qt::ArrowCursor);
    overlay.setEditTool(8);
    overlay.hide();
    EXPECT_EQ(viewport.cursor().shape(), Qt::ArrowCursor);
    EXPECT_EQ(QGuiApplication::overrideCursor(), original);
}

TEST(TransformOverlayInput, InlineSelectionSurvivesCharacterFormatting)
{
    TransformOverlayWidget overlay(nullptr);
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    info.contentL = 700.0f;
    info.contentT = 480.0f;
    info.contentR = 1220.0f;
    info.contentB = 600.0f;
    info.contentCanvasW = 1920.0f;
    info.contentCanvasH = 1080.0f;
    overlay.setTransformOverlay(info);
    overlay.show();

    QWidget formattingPanel;
    formattingPanel.setFocusPolicy(Qt::StrongFocus);
    formattingPanel.show();
    overlay.setInlineTextFormattingWidget(&formattingPanel);
    overlay.beginInlineTextEdit(QStringLiteral("alpha beta"),
                                QStringLiteral("Arial"), 72.0f, 400,
                                false, Qt::white);
    QApplication::processEvents();
    EXPECT_TRUE(overlay.currentInlineTextStyles().empty());
    QSignalSpy formatChanged(&overlay,
        &TransformOverlayWidget::inlineTextSelectionFormatChanged);

    overlay.setInlineTextSelection(6, 4);
    EXPECT_EQ(overlay.inlineTextSelection(), std::make_pair(6, 4));

    // Moving focus to Premiere-style character controls must not commit or
    // discard the monitor selection before the control's click is handled.
    formattingPanel.activateWindow();
    formattingPanel.setFocus(Qt::MouseFocusReason);
    QApplication::processEvents();
    EXPECT_TRUE(overlay.isInlineTextEditing());
    EXPECT_EQ(overlay.inlineTextSelection(), std::make_pair(6, 4));

    ASSERT_TRUE(overlay.applyInlineTextFontWeight(700));
    ASSERT_TRUE(overlay.applyInlineTextCapitalization(true, false));
    ASSERT_TRUE(overlay.applyInlineTextTracking(12.0f));
    ASSERT_TRUE(overlay.applyInlineTextBaselineShift(8.0f));
    ASSERT_TRUE(overlay.applyInlineTextLeading(24.0f));
    ASSERT_TRUE(overlay.applyInlineTextFontStyle(QStringLiteral("Regular")));
    ASSERT_TRUE(overlay.applyInlineTextKerning(3.0f));
    ASSERT_TRUE(overlay.applyInlineTextTabWidth(96.0f));
    ASSERT_TRUE(overlay.applyInlineTextTsume(15.0f));
    ASSERT_TRUE(overlay.applyInlineTextFauxStyles(true, true));
    ASSERT_TRUE(overlay.applyInlineTextUnderline(true));
    ASSERT_TRUE(overlay.applyInlineTextScript(true, false));
    ASSERT_TRUE(overlay.applyInlineTextFill(true, 0xFFFF3300u));
    ASSERT_TRUE(overlay.applyInlineTextStroke(
        true, 0xFF0033FFu, 5.0f, static_cast<int>(StrokePosition::Outer)));
    ASSERT_TRUE(overlay.applyInlineTextShadow(
        true, 0x99000000u, 8.0f, 45.0f, 6.0f, 0.5f));
    ASSERT_TRUE(overlay.applyInlineTextBackground(
        true, 0x8800FF00u, 7.0f));
    ASSERT_TRUE(overlay.applyInlineTextFontSize(90.0f));
    EXPECT_EQ(overlay.inlineTextSelection(), std::make_pair(6, 4));
    const auto runs = overlay.currentInlineTextStyles();
    const auto bold = std::find_if(runs.begin(), runs.end(),
        [](const TextStyleRun& run) {
            return run.start <= 6 && run.start + run.length >= 10
                && run.fontWeight >= 700
                && std::abs(run.fontSize - 90.0f) < 0.01f
                && run.allCaps && !run.smallCaps
                && std::abs(run.tracking - 12.0f) < 0.01f
                && std::abs(run.baselineShift - 8.0f) < 0.01f
                && std::abs(run.leading - 24.0f) < 0.01f
                && run.fontStyle == "Regular"
                && std::abs(run.kerning - 3.0f) < 0.01f
                && std::abs(run.tabWidth - 96.0f) < 0.01f
                && std::abs(run.tsume - 15.0f) < 0.01f
                && run.fauxBold && run.fauxItalic && run.underline
                && run.superscript && !run.subscript
                && run.appearance.fillColor == 0xFFFF3300u
                && run.appearance.strokeEnabled
                && run.appearance.strokeColor == 0xFF0033FFu
                && run.appearance.strokePosition == StrokePosition::Outer
                && run.appearance.shadowEnabled
                && run.appearance.backgroundEnabled
                && run.appearance.backgroundColor == 0x8800FF00u
                && (run.overrideMask & TextOverrideCapitalization)
                && (run.overrideMask & TextOverrideTracking)
                && (run.overrideMask & TextOverrideBaseline)
                && (run.overrideMask & TextOverrideLeading);
        });
    ASSERT_NE(bold, runs.end());
    EXPECT_EQ(bold->start, 6u);
    EXPECT_EQ(bold->length, 4u);

    // Selecting base and formatted characters produces explicit mixed
    // control state instead of reporting the first character as universal.
    formatChanged.clear();
    overlay.setInlineTextSelection(0, 10);
    ASSERT_FALSE(formatChanged.isEmpty());
    const uint32_t mixedFlags = formatChanged.last().at(9).toUInt();
    EXPECT_NE(mixedFlags & InlineMixedWeight, 0u);
    EXPECT_NE(mixedFlags & InlineMixedCapitalization, 0u);
    EXPECT_NE(mixedFlags & InlineMixedTracking, 0u);
    EXPECT_NE(mixedFlags & InlineMixedBaseline, 0u);
    EXPECT_NE(mixedFlags & InlineMixedLeading, 0u);
    EXPECT_NE(mixedFlags & InlineMixedKerning, 0u);
    EXPECT_NE(mixedFlags & InlineMixedDecoration, 0u);
    EXPECT_NE(mixedFlags & InlineMixedFill, 0u);
    EXPECT_NE(mixedFlags & InlineMixedStroke, 0u);
    EXPECT_NE(mixedFlags & InlineMixedShadow, 0u);
    EXPECT_NE(mixedFlags & InlineMixedBackground, 0u);

    // Leave no active top-level editor/focus state for the next UI test.
    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    QKeyEvent cancelPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(editor, &cancelPress);
    EXPECT_FALSE(overlay.isInlineTextEditing());
}

TEST(TransformOverlayInput, ReplacingSelectedPlaceholderInheritsBaseAppearance)
{
    TransformOverlayWidget overlay(nullptr);
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    overlay.setTransformOverlay(info);
    overlay.show();

    TextRunAppearance baseAppearance;
    baseAppearance.fillEnabled = true;
    baseAppearance.fillColor = 0xFFFFFFFFu;
    overlay.beginInlineTextEdit(
        QStringLiteral("Title"), QStringLiteral("Arial"), 72.0f, 400,
        false, Qt::white, 1.0f, Qt::AlignHCenter, {}, 1.0f, false,
        false, 0.0f, 0.0f, 1.2f, baseAppearance);
    QApplication::processEvents();

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    EXPECT_EQ(overlay.inlineTextSelection(), std::make_pair(0, 5));

    editor->insertPlainText(QStringLiteral("SOMEHOW, I GOT TO EDEN"));
    EXPECT_EQ(editor->toPlainText(),
              QStringLiteral("SOMEHOW, I GOT TO EDEN"));
    EXPECT_TRUE(overlay.currentInlineTextStyles().empty());

    QKeyEvent commitPress(QEvent::KeyPress, Qt::Key_Return,
                          Qt::ControlModifier);
    QApplication::sendEvent(editor, &commitPress);
    EXPECT_TRUE(overlay.committedInlineTextStyles().empty());
    EXPECT_FALSE(overlay.isInlineTextEditing());
}

TEST(TransformOverlayInput, CompositorBackedEditHidesDuplicateGlyphsAndPreviewsLive)
{
    TransformOverlayWidget overlay(nullptr);
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    overlay.setTransformOverlay(info);
    overlay.show();

    QSignalSpy preview(&overlay,
        &TransformOverlayWidget::inlineTextPreviewChanged);
    overlay.beginInlineTextEdit(QStringLiteral("Impact title"),
        QStringLiteral("impact"), 72.0f, 400, false, Qt::white);
    QApplication::processEvents();

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    EXPECT_EQ(editor->currentCharFormat().foreground().color().alpha(), 0);
    EXPECT_TRUE(editor->styleSheet().contains(
        QStringLiteral("color: transparent")));
    EXPECT_TRUE(editor->styleSheet().contains(
        QStringLiteral("selection-color: transparent")));
    EXPECT_TRUE(editor->styleSheet().contains(
        QStringLiteral("selection-background-color: transparent")));

    overlay.setInlineTextSelection(editor->toPlainText().size(), 0);
    QTest::keyClicks(editor, QStringLiteral("!"));
    QApplication::processEvents();
    ASSERT_GE(preview.count(), 1);
    EXPECT_EQ(preview.last().at(0).toString(),
              QStringLiteral("Impact title!"));

    // Appearance controls update compositor metadata without re-enabling the
    // editor's differently hinted duplicate glyph rendering.
    ASSERT_TRUE(overlay.applyInlineTextFill(true, 0xFFFF0000u));
    EXPECT_EQ(editor->currentCharFormat().foreground().color().alpha(), 0);

    QTest::keyClick(editor, Qt::Key_Escape);
    QApplication::processEvents();
    EXPECT_FALSE(overlay.isInlineTextEditing());
}

TEST(TransformOverlayInput, MultilineCaretSurfaceAnchorsToRenderedTextTop)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    TransformOverlayWidget overlay(&viewport);
    overlay.setGeometry(0, 0, 640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    info.contentL = 600.0f;
    info.contentT = 300.0f;
    info.contentR = 1320.0f;
    info.contentB = 600.0f;
    info.contentCanvasW = 1920.0f;
    info.contentCanvasH = 1080.0f;
    overlay.setTransformOverlay(info);
    overlay.show();

    overlay.beginInlineTextEdit(
        QStringLiteral("first line\nsecond line\nthird line"),
        QStringLiteral("impact"), 72.0f, 400, false, Qt::white);
    QApplication::processEvents();

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);

    // Compare in global coordinates because this standalone test widget has
    // a native window frame on Windows, while the production overlay is a
    // frameless child. QWidget::geometry() and mapFromGlobal() otherwise
    // differ by that non-client frame.
    const int renderedInkTopGlobal =
        overlay.mapToGlobal(QPoint(0, 100)).y(); // 300 mapped by 640/1920
    EXPECT_LE(std::abs(editor->geometry().top()
                       - renderedInkTopGlobal), 2);

    const int anchoredTop = editor->geometry().top();
    overlay.setInlineTextSelection(editor->toPlainText().size(), 0);
    QTest::keyClick(editor, Qt::Key_Return);
    QTest::keyClicks(editor, QStringLiteral("fourth line"));
    QApplication::processEvents();
    EXPECT_EQ(editor->geometry().top(), anchoredTop);

    QTest::keyClick(editor, Qt::Key_Escape);
    QApplication::processEvents();
}

namespace {
// A started monitor text editor (top-level QPlainTextEdit "inlineTextEdit").
QPlainTextEdit* startInlineEditor(TransformOverlayWidget& overlay,
                                  QWidget& formattingPanel,
                                  const QString& text)
{
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    info.contentL = 700.0f;
    info.contentT = 480.0f;
    info.contentR = 1220.0f;
    info.contentB = 600.0f;
    info.contentCanvasW = 1920.0f;
    info.contentCanvasH = 1080.0f;
    overlay.setTransformOverlay(info);
    overlay.show();
    formattingPanel.setFocusPolicy(Qt::StrongFocus);
    formattingPanel.show();
    overlay.setInlineTextFormattingWidget(&formattingPanel);
    overlay.beginInlineTextEdit(text, QStringLiteral("Arial"), 72.0f, 400,
                                false, Qt::white);
    QApplication::processEvents();
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible())
            return qobject_cast<QPlainTextEdit*>(widget);
    }
    return nullptr;
}

void cancelInlineEditor(QPlainTextEdit* editor)
{
    if (!editor || !editor->isVisible()) return;
    QKeyEvent cancelPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(editor, &cancelPress);
    QApplication::processEvents();
}
} // namespace

TEST(TransformOverlayInput, InlineTypingUndoesOneWordAtATime)
{
    TransformOverlayWidget overlay(nullptr);
    QWidget formattingPanel;
    QPlainTextEdit* editor = startInlineEditor(overlay, formattingPanel, QString());
    ASSERT_NE(editor, nullptr);
    QTextCursor end = editor->textCursor();
    end.movePosition(QTextCursor::End);
    editor->setTextCursor(end);

    // Before: QTextDocument folded the whole run into one step, so a single
    // Ctrl+Z erased everything typed in the session.
    QTest::keyClicks(editor, QStringLiteral("Hello big world"));
    ASSERT_EQ(editor->toPlainText(), QStringLiteral("Hello big world"));

    editor->undo();
    EXPECT_EQ(editor->toPlainText(), QStringLiteral("Hello big "));
    editor->undo();
    EXPECT_EQ(editor->toPlainText(), QStringLiteral("Hello "));
    editor->undo();
    EXPECT_EQ(editor->toPlainText(), QString());
    editor->redo();
    EXPECT_EQ(editor->toPlainText(), QStringLiteral("Hello "));

    // Typing after an undo starts fresh steps; it never joins the step the
    // undo left on top.
    QTextCursor caret = editor->textCursor();
    caret.movePosition(QTextCursor::End);
    editor->setTextCursor(caret);
    QTest::keyClicks(editor, QStringLiteral("you"));
    EXPECT_EQ(editor->toPlainText(), QStringLiteral("Hello you"));
    editor->undo();
    EXPECT_EQ(editor->toPlainText(), QStringLiteral("Hello "));

    cancelInlineEditor(editor);
}

TEST(TransformOverlayInput, InlineFontPreviewRevertsWithoutAnUndoStep)
{
    TransformOverlayWidget overlay(nullptr);
    QWidget formattingPanel;
    QPlainTextEdit* editor = startInlineEditor(
        overlay, formattingPanel, QStringLiteral("alpha beta"));
    ASSERT_NE(editor, nullptr);
    overlay.setInlineTextSelection(6, 4);
    QTextDocument* document = editor->document();
    const int stepsBefore = document->availableUndoSteps();

    const auto familyAt = [&](int position) {
        QTextCursor probe(document);
        probe.setPosition(position);
        const QStringList families = probe.charFormat().fontFamilies().toStringList();
        return families.isEmpty() ? QString() : families.front();
    };
    const QString original = familyAt(8);

    // Hovering two fonts in the menu: each previews live...
    ASSERT_TRUE(overlay.previewInlineTextFontFamily(QStringLiteral("Courier New")));
    EXPECT_EQ(familyAt(8), QStringLiteral("Courier New"));
    ASSERT_TRUE(overlay.previewInlineTextFontFamily(QStringLiteral("Times New Roman")));
    EXPECT_EQ(familyAt(8), QStringLiteral("Times New Roman"));
    EXPECT_EQ(familyAt(3), original);   // outside the selection untouched

    // ...closing the menu restores the text and leaves no history behind.
    overlay.endInlineTextFontPreview();
    EXPECT_EQ(familyAt(8), original);
    EXPECT_EQ(document->availableUndoSteps(), stepsBefore);
    EXPECT_FALSE(document->isRedoAvailable());
    EXPECT_EQ(overlay.inlineTextSelection(), std::make_pair(6, 4));

    // Preview then choose: exactly ONE undo step for the font change.
    ASSERT_TRUE(overlay.previewInlineTextFontFamily(QStringLiteral("Courier New")));
    ASSERT_TRUE(overlay.applyInlineTextFontFamily(QStringLiteral("Courier New")));
    EXPECT_EQ(familyAt(8), QStringLiteral("Courier New"));
    EXPECT_EQ(document->availableUndoSteps(), stepsBefore + 1);
    document->undo();
    EXPECT_EQ(familyAt(8), original);

    cancelInlineEditor(editor);
}

TEST(TransformOverlayInput, InlineTitlerShortcutsMatchPremiere)
{
    // Ctrl+Alt+Left/Right size, Alt+Up/Down leading, Ctrl+Shift+L/C/R align.
    const Qt::KeyboardModifiers ctrlAlt = Qt::ControlModifier | Qt::AltModifier;
    QKeyEvent sizeUp(QEvent::KeyPress, Qt::Key_Right, ctrlAlt);
    QKeyEvent leadDown(QEvent::KeyPress, Qt::Key_Down, Qt::AltModifier);
    QKeyEvent alignCenter(QEvent::KeyPress, Qt::Key_C,
                          Qt::ControlModifier | Qt::ShiftModifier);
    QKeyEvent plainLeft(QEvent::KeyPress, Qt::Key_Left, Qt::NoModifier);
    QKeyEvent ctrlC(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier);
    EXPECT_TRUE(TransformOverlayWidget::isInlineTitlerShortcut(&sizeUp));
    EXPECT_TRUE(TransformOverlayWidget::isInlineTitlerShortcut(&leadDown));
    EXPECT_TRUE(TransformOverlayWidget::isInlineTitlerShortcut(&alignCenter));
    EXPECT_FALSE(TransformOverlayWidget::isInlineTitlerShortcut(&plainLeft));
    EXPECT_FALSE(TransformOverlayWidget::isInlineTitlerShortcut(&ctrlC));

    TransformOverlayWidget overlay(nullptr);
    QWidget formattingPanel;
    QPlainTextEdit* editor = startInlineEditor(
        overlay, formattingPanel, QStringLiteral("alpha beta"));
    ASSERT_NE(editor, nullptr);
    overlay.setInlineTextSelection(0, 5);
    QApplication::sendEvent(editor, &sizeUp);
    QKeyEvent sizeUp5(QEvent::KeyPress, Qt::Key_Right,
                      ctrlAlt | Qt::ShiftModifier);
    QApplication::sendEvent(editor, &sizeUp5);
    const auto runs = overlay.currentInlineTextStyles();
    const auto grown = std::find_if(runs.begin(), runs.end(),
        [](const TextStyleRun& run) {
            return run.start == 0 && std::abs(run.fontSize - 78.0f) < 0.05f;
        });
    EXPECT_NE(grown, runs.end());   // 72 + 1 + 5
    cancelInlineEditor(editor);
}

TEST(TransformOverlayInput, InlineEditorUsesLogicalTextRectNotPaddedHandleRect)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    TransformOverlayWidget overlay(&viewport);
    overlay.setGeometry(0, 0, 640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    // Transform handles intentionally include generous breathing room.
    info.contentL = 480.0f;
    info.contentT = 240.0f;
    info.contentR = 1440.0f;
    info.contentB = 660.0f;
    info.contentCanvasW = 1920.0f;
    info.contentCanvasH = 1080.0f;
    // The renderer's actual pen/line-metric rectangle is narrower and lower.
    info.useTextLayoutRect = true;
    info.textLayoutL = 690.0f;
    info.textLayoutT = 300.0f;
    info.textLayoutR = 1230.0f;
    info.textLayoutB = 570.0f;
    overlay.setTransformOverlay(info);
    overlay.show();

    overlay.beginInlineTextEdit(
        QStringLiteral("first line\nsecond line\nthird line"),
        QStringLiteral("Arial"), 72.0f, 400, false, Qt::white,
        1.0f, Qt::AlignLeft);
    QApplication::processEvents();

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);

    const QPoint expectedGlobal = overlay.mapToGlobal(QPoint(230, 100));
    EXPECT_LE(std::abs(editor->geometry().left() - expectedGlobal.x()), 2);
    EXPECT_LE(std::abs(editor->geometry().top() - expectedGlobal.y()), 2);

    QTest::keyClick(editor, Qt::Key_Escape);
    QApplication::processEvents();
}

TEST(TransformOverlayInput, InlineCaretUsesFullResolutionRendererAdvances)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    TransformOverlayWidget overlay(&viewport);
    overlay.setGeometry(0, 0, 640, 360);
    overlay.setSequenceResolution(1920, 1080);

    const QString value = QStringLiteral("WIDE lettering test");
    QFont rendererFont(QStringLiteral("Arial"));
    rendererFont.setPointSizeF(73.0);
    const QFontMetricsF metrics(rendererFont);
    const double lineWidth = metrics.horizontalAdvance(value);
    const double lineHeight = metrics.lineSpacing();

    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    info.contentCanvasW = 1920.0f;
    info.contentCanvasH = 1080.0f;
    info.useTextLayoutRect = true;
    info.textLayoutL = static_cast<float>(960.0 - lineWidth * 0.5);
    info.textLayoutR = static_cast<float>(960.0 + lineWidth * 0.5);
    info.textLayoutT = static_cast<float>(540.0 - lineHeight * 0.5);
    info.textLayoutB = static_cast<float>(540.0 + lineHeight * 0.5);
    info.contentL = info.textLayoutL - 40.0f;
    info.contentR = info.textLayoutR + 40.0f;
    info.contentT = info.textLayoutT - 30.0f;
    info.contentB = info.textLayoutB + 30.0f;
    QTextLayout shaped(value, rendererFont);
    shaped.beginLayout();
    QTextLine shapedLine = shaped.createLine();
    ASSERT_TRUE(shapedLine.isValid());
    shapedLine.setLineWidth(1.0e9);
    shaped.endLayout();
    info.textCarets.resize(static_cast<size_t>(value.size()) + 1);
    for (int position = 0; position <= static_cast<int>(value.size()); ++position) {
        info.textCarets[static_cast<size_t>(position)] = {
            static_cast<float>(960.0 - lineWidth * 0.5
                               + shapedLine.cursorToX(position)),
            info.textLayoutT, info.textLayoutB, true};
    }
    overlay.setTransformOverlay(info);
    overlay.show();

    overlay.beginInlineTextEdit(value, QStringLiteral("Arial"), 73.0f,
        400, false, Qt::white, 1.0f, Qt::AlignHCenter);
    QApplication::processEvents();
    constexpr int caretPosition = 13;
    overlay.setInlineTextSelection(caretPosition, 0);

    const double prefix = metrics.horizontalAdvance(value.left(caretPosition));
    const double expectedX = 320.0 + (prefix - lineWidth * 0.5) / 3.0;
    const QLineF caret = overlay.inlineTextCaretLine();
    EXPECT_FALSE(caret.isNull());
    EXPECT_NEAR(caret.p1().x(), expectedX, 1.0);
    const QPoint clickGlobal = overlay.mapToGlobal(
        caret.pointAt(0.5).toPoint());
    EXPECT_EQ(overlay.inlineTextPositionAtGlobal(clickGlobal), caretPosition);

    // Selection uses those same renderer boundaries, not QPlainTextEdit's
    // independently hinted on-screen glyph positions.
    constexpr int selectionStart = 5;
    constexpr int selectionLength = 4;
    overlay.setInlineTextSelection(selectionStart, selectionLength);
    const QRectF selectionBounds = overlay.inlineTextSelectionPath().boundingRect();
    const double expectedSelectionLeft = 320.0
        + (info.textCarets[selectionStart].x - 960.0) / 3.0;
    const double expectedSelectionRight = 320.0
        + (info.textCarets[selectionStart + selectionLength].x - 960.0) / 3.0;
    EXPECT_NEAR(selectionBounds.left(), expectedSelectionLeft, 1.0);
    EXPECT_NEAR(selectionBounds.right(), expectedSelectionRight, 1.0);

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    EXPECT_EQ(editor->cursorWidth(), 0);
    QTest::keyClick(editor, Qt::Key_Escape);
    QApplication::processEvents();
}

TEST(TransformOverlayInput, ParagraphFormattingTargetsSelectedParagraphs)
{
    TransformOverlayWidget overlay(nullptr);
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    overlay.setTransformOverlay(info);
    overlay.show();
    overlay.beginInlineTextEdit(QStringLiteral("one\ntwo"),
        QStringLiteral("Arial"), 72.0f, 400, false, Qt::white);
    QApplication::processEvents();
    overlay.setInlineTextSelection(4, 3);
    ASSERT_TRUE(overlay.applyInlineParagraphAlignment(
        static_cast<int>(GTextAlign::Right)));
    ASSERT_TRUE(overlay.applyInlineParagraphDirection(true));
    EXPECT_EQ(overlay.inlineTextSelection(), std::make_pair(4, 3));
    const auto paragraphs = overlay.currentInlineParagraphStyles();
    ASSERT_EQ(paragraphs.size(), 1u);
    EXPECT_EQ(paragraphs[0].start, 4u);
    EXPECT_EQ(paragraphs[0].alignment, GTextAlign::Right);
    EXPECT_TRUE(paragraphs[0].rightToLeft);

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    QKeyEvent cancelPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(editor, &cancelPress);
}

TEST(TransformOverlayInput, ActivationFocusOutDoesNotImmediatelyCommit)
{
    TransformOverlayWidget overlay(nullptr);
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    overlay.setTransformOverlay(info);
    overlay.show();

    QSignalSpy committed(&overlay,
        &TransformOverlayWidget::inlineTextCommitted);
    overlay.beginInlineTextEdit(QStringLiteral("focus race"),
        QStringLiteral("Arial"), 72.0f, 400, false, Qt::white);

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);

    // Windows can send this while the newly-created editor and the embedded
    // Vulkan HWND are still exchanging activation during the double-click.
    QFocusEvent activationHandoff(QEvent::FocusOut,
                                  Qt::ActiveWindowFocusReason);
    QApplication::sendEvent(editor, &activationHandoff);
    QTest::qWait(160);
    QApplication::processEvents();

    EXPECT_TRUE(overlay.isInlineTextEditing());
    EXPECT_EQ(committed.count(), 0);

    QTest::keyClick(editor, Qt::Key_Escape);
    QApplication::processEvents();
}

TEST(TransformOverlayInput, ReturnInsertsNewlineAndControlReturnCommits)
{
    TransformOverlayWidget overlay(nullptr);
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    overlay.setTransformOverlay(info);
    overlay.show();

    QSignalSpy committed(&overlay,
        &TransformOverlayWidget::inlineTextCommitted);
    overlay.beginInlineTextEdit(QStringLiteral("alpha"),
        QStringLiteral("Arial"), 72.0f, 400, false, Qt::white);
    QApplication::processEvents();
    overlay.setInlineTextSelection(5, 0);

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    const int firstLineTop = editor->geometry().top();
    const int singleLineHeight = editor->height();
    QKeyEvent newlinePress(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(editor, &newlinePress);
    QTest::keyClicks(editor, QStringLiteral("beta"));
    QApplication::sendEvent(editor, &newlinePress);
    QTest::keyClicks(editor, QStringLiteral("gamma"));
    QApplication::processEvents();
    EXPECT_TRUE(overlay.isInlineTextEditing());
    EXPECT_EQ(committed.count(), 0);
    EXPECT_EQ(editor->geometry().top(), firstLineTop);
    EXPECT_GT(editor->height(), singleLineHeight * 2);
    EXPECT_EQ(editor->verticalScrollBar()->maximum(), 0);

    QKeyEvent commitPress(QEvent::KeyPress, Qt::Key_Return,
                          Qt::ControlModifier);
    QApplication::sendEvent(editor, &commitPress);
    ASSERT_EQ(committed.count(), 1);
    EXPECT_EQ(committed.at(0).at(0).toString(),
              QStringLiteral("alpha\nbeta\ngamma"));
    EXPECT_FALSE(overlay.isInlineTextEditing());
}

TEST(TransformOverlayInput, TypingClaimsSingleLetterToolShortcuts)
{
    TransformOverlayWidget overlay(nullptr);
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    overlay.setTransformOverlay(info);
    overlay.show();

    QShortcut textToolShortcut(QKeySequence(Qt::Key_T), &overlay);
    textToolShortcut.setContext(Qt::ApplicationShortcut);
    int shortcutHits = 0;
    QObject::connect(&textToolShortcut, &QShortcut::activated,
                     [&shortcutHits]() { ++shortcutHits; });

    overlay.beginInlineTextEdit(QStringLiteral("a"),
        QStringLiteral("Arial"), 72.0f, 400, false, Qt::white);
    QApplication::processEvents();

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    QTextCursor cursor = editor->textCursor();
    cursor.clearSelection();
    cursor.movePosition(QTextCursor::End);
    editor->setTextCursor(cursor);
    QTest::keyClick(editor, Qt::Key_T);
    QApplication::processEvents();

    EXPECT_EQ(shortcutHits, 0);
    EXPECT_EQ(editor->toPlainText(), QStringLiteral("at"));

    QKeyEvent cancelPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(editor, &cancelPress);
}

TEST(TransformOverlayInput, InlineEditorTransparentAreaRemainsMouseInteractive)
{
    TransformOverlayWidget overlay(nullptr);
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    info.contentL = 600.0f;
    info.contentT = 480.0f;
    info.contentR = 1320.0f;
    info.contentB = 600.0f;
    info.contentCanvasW = 1920.0f;
    info.contentCanvasH = 1080.0f;
    overlay.setTransformOverlay(info);
    overlay.show();

    overlay.beginInlineTextEdit(QStringLiteral("alpha beta"),
        QStringLiteral("Arial"), 72.0f, 400, false, Qt::white);
    QApplication::processEvents();

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);

    // The transparent hit surface spans the original layer box, not merely
    // the glyph width. Dragging from blank space beside the word therefore
    // remains inside the editor and cannot create another text layer.
    EXPECT_GE(editor->width(), 150);

    // Windows performs per-pixel hit testing for WA_TranslucentBackground
    // windows.  A zero-alpha background lets a caret-placement click between
    // glyphs fall through to the Program Monitor and end the edit session.
    EXPECT_TRUE(editor->styleSheet().contains(
        QStringLiteral("background: rgba(0, 0, 0, 1)")));

    QKeyEvent cancelPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(editor, &cancelPress);
    EXPECT_FALSE(overlay.isInlineTextEditing());
}

TEST(TransformOverlayInput, FallthroughClickInsideEditorRepositionsCaret)
{
    TransformOverlayWidget overlay(nullptr);
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    info.contentL = 600.0f;
    info.contentT = 480.0f;
    info.contentR = 1320.0f;
    info.contentB = 600.0f;
    info.contentCanvasW = 1920.0f;
    info.contentCanvasH = 1080.0f;
    overlay.setTransformOverlay(info);
    overlay.show();
    overlay.beginInlineTextEdit(QStringLiteral("alpha beta gamma"),
        QStringLiteral("Arial"), 72.0f, 400, false, Qt::white);
    QApplication::processEvents();

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    overlay.setInlineTextSelection(editor->toPlainText().size(), 0);

    const QPoint viewportPoint(editor->viewport()->width() / 3,
                               editor->viewport()->height() / 2);
    const QPoint globalPoint =
        editor->viewport()->mapToGlobal(viewportPoint);
    const int expectedPosition =
        overlay.inlineTextPositionAtGlobal(globalPoint);

    // Mimic Windows assigning a transparent editor pixel to the native
    // surface below it. The application-level overlay filter must reclaim
    // the event and perform the same caret move as QPlainTextEdit.
    QWidget underlyingSurface;
    QMouseEvent press(QEvent::MouseButtonPress, QPointF(1, 1),
                      QPointF(globalPoint), Qt::LeftButton, Qt::LeftButton,
                      Qt::NoModifier);
    QApplication::sendEvent(&underlyingSurface, &press);
    EXPECT_TRUE(press.isAccepted());
    EXPECT_TRUE(overlay.isInlineTextEditing());
    EXPECT_EQ(overlay.inlineTextSelection(),
              std::make_pair(expectedPosition, 0));

    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(1, 1),
                        QPointF(globalPoint), Qt::LeftButton, Qt::NoButton,
                        Qt::NoModifier);
    QApplication::sendEvent(&underlyingSurface, &release);

    QKeyEvent cancelPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(editor, &cancelPress);
}

TEST(TransformOverlayInput, InlineEditorUsesLatestMovedTextPosition)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    viewport.show();
    QApplication::processEvents();

    TransformOverlayWidget overlay(&viewport);
    overlay.setGeometry(viewport.rect());
    overlay.setSequenceResolution(1920, 1080);
    overlay.show();

    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    info.contentL = 800.0f;
    info.contentT = 480.0f;
    info.contentR = 1120.0f;
    info.contentB = 600.0f;
    info.contentCanvasW = 1920.0f;
    info.contentCanvasH = 1080.0f;
    overlay.setTransformOverlay(info);

    // Simulate moving the layer after its first edit. The next edit must use
    // this latest overlay, not the original centre cached by a prior session.
    info.posX = 300.0f;
    overlay.setTransformOverlay(info);
    overlay.beginInlineTextEdit(QStringLiteral("moved text"),
        QStringLiteral("Arial"), 72.0f, 400, false, Qt::white);
    QApplication::processEvents();

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    const QPoint editorCenter = overlay.mapFromGlobal(editor->geometry().center());
    EXPECT_NEAR(editorCenter.x(), 420.0, 3.0);
    EXPECT_NEAR(editorCenter.y(), 180.0, 3.0);

    QKeyEvent cancelPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(editor, &cancelPress);
}

TEST(TransformOverlayInput, DoubleClickUsesSequenceSpaceBeforePreviewArrives)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    viewport.show();
    QApplication::processEvents();

    TransformOverlayWidget overlay(&viewport);
    overlay.setGeometry(viewport.rect());
    overlay.setSequenceResolution(3840, 2160);
    overlay.show();
    QApplication::processEvents();

    QSignalSpy editRequested(&overlay,
        &TransformOverlayWidget::textEditRequested);
    QTest::mouseDClick(&overlay, Qt::LeftButton, Qt::NoModifier,
                      QPoint(320, 180));

    ASSERT_EQ(editRequested.count(), 1);
    const QList<QVariant> args = editRequested.takeFirst();
    EXPECT_NEAR(args.at(0).toFloat(), 1920.0f, 2.0f);
    EXPECT_NEAR(args.at(1).toFloat(), 1080.0f, 2.0f);
}

TEST(TransformOverlayInput, NativeSurfaceDoubleClickReachesTextEditorRequest)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    viewport.show();
    QApplication::processEvents();

    TransformOverlayWidget overlay(&viewport);
    overlay.setGeometry(viewport.rect());
    overlay.setSequenceResolution(1920, 1080);
    overlay.show();
    QApplication::processEvents();

    QSignalSpy editRequested(&overlay,
        &TransformOverlayWidget::textEditRequested);
    emit viewport.nativeLeftDoubleClicked(
        overlay.mapToGlobal(QPoint(320, 180)), Qt::NoModifier);
    QApplication::processEvents();

    ASSERT_EQ(editRequested.count(), 1);
    const QList<QVariant> args = editRequested.takeFirst();
    EXPECT_NEAR(args.at(0).toFloat(), 960.0f, 2.0f);
    EXPECT_NEAR(args.at(1).toFloat(), 540.0f, 2.0f);
}

TEST(TransformOverlayInput, OverlayHandlesDirectDoubleClick)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    viewport.show();
    QApplication::processEvents();

    TransformOverlayWidget overlay(&viewport);
    overlay.setGeometry(QRect(viewport.mapToGlobal(QPoint(0, 0)),
                              viewport.size()));
    overlay.setSequenceResolution(1920, 1080);
    overlay.show();
    QApplication::processEvents();

    QSignalSpy editRequested(&overlay,
        &TransformOverlayWidget::textEditRequested);
    const QPoint globalPoint = overlay.mapToGlobal(QPoint(320, 180));
    QMouseEvent event(QEvent::MouseButtonDblClick,
                      QPointF(320, 180), QPointF(globalPoint),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);

    // Deliver directly to the overlay rather than the native Vulkan QWindow.
    QApplication::sendEvent(&overlay, &event);
    QApplication::processEvents();

    ASSERT_EQ(editRequested.count(), 1);
    const QList<QVariant> args = editRequested.takeFirst();
    EXPECT_NEAR(args.at(0).toFloat(), 960.0f, 2.0f);
    EXPECT_NEAR(args.at(1).toFloat(), 540.0f, 2.0f);
}

TEST(TransformOverlayInput, DoesNotClaimDoubleClickFromOverlappingWindow)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    viewport.show();
    QApplication::processEvents();

    TransformOverlayWidget overlay(&viewport);
    overlay.setGeometry(QRect(viewport.mapToGlobal(QPoint(0, 0)),
                              viewport.size()));
    overlay.setSequenceResolution(1920, 1080);
    overlay.show();

    QWidget unrelatedWindow;
    unrelatedWindow.setGeometry(overlay.geometry());
    unrelatedWindow.show();
    QApplication::processEvents();

    QSignalSpy editRequested(&overlay,
        &TransformOverlayWidget::textEditRequested);
    const QPoint localPoint(320, 180);
    const QPoint globalPoint = unrelatedWindow.mapToGlobal(localPoint);
    QMouseEvent event(QEvent::MouseButtonDblClick,
                      QPointF(localPoint), QPointF(globalPoint),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(&unrelatedWindow, &event);
    QApplication::processEvents();

    EXPECT_EQ(editRequested.count(), 0)
        << "the monitor overlay claimed another top-level window's gesture";
}

TEST(TransformOverlayInput, NativeViewportOwnsTextAndResetDoubleClicks)
{
    EXPECT_TRUE(VulkanViewport::ownsNativeDoubleClick(Qt::MiddleButton));
    EXPECT_TRUE(VulkanViewport::ownsNativeDoubleClick(Qt::LeftButton));
    EXPECT_FALSE(VulkanViewport::ownsNativeDoubleClick(Qt::RightButton));
}

TEST(TransformOverlayInput, PartialFontGrowthExpandsEditorWithoutScrollingFirstLine)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    viewport.show();
    QApplication::processEvents();

    TransformOverlayWidget overlay(&viewport);
    overlay.setGeometry(viewport.rect());
    overlay.setSequenceResolution(1920, 1080);
    overlay.show();
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    info.contentL = 810.0f;
    info.contentT = 490.0f;
    info.contentR = 1110.0f;
    info.contentB = 590.0f;
    info.contentCanvasW = 1920.0f;
    info.contentCanvasH = 1080.0f;
    overlay.setTransformOverlay(info);
    overlay.beginInlineTextEdit(QStringLiteral("alpha beta"),
        QStringLiteral("Arial"), 72.0f, 400, false, Qt::white);
    QApplication::processEvents();

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    const QSize before = editor->size();
    overlay.setInlineTextSelection(6, 4);
    ASSERT_TRUE(overlay.applyInlineTextFontSize(180.0f));
    QApplication::processEvents();

    EXPECT_GT(editor->width(), before.width());
    EXPECT_GT(editor->height(), before.height());
    EXPECT_EQ(editor->verticalScrollBar()->maximum(), 0);

    QKeyEvent cancelPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(editor, &cancelPress);
}

TEST(TransformOverlayInput, PointTextExpandsPastOriginalBoxWithoutWrapping)
{
    TransformOverlayWidget overlay(nullptr);
    overlay.resize(640, 360);
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    info.contentL = 900.0f;
    info.contentT = 500.0f;
    info.contentR = 1020.0f;
    info.contentB = 580.0f;
    info.contentCanvasW = 1920.0f;
    info.contentCanvasH = 1080.0f;
    overlay.setTransformOverlay(info);
    overlay.show();
    overlay.beginInlineTextEdit(QStringLiteral("short"),
        QStringLiteral("Arial"), 72.0f, 400, false, Qt::white);
    QApplication::processEvents();

    QPlainTextEdit* editor = nullptr;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == QStringLiteral("inlineTextEdit")
            && widget->isVisible()) {
            editor = qobject_cast<QPlainTextEdit*>(widget);
            break;
        }
    }
    ASSERT_NE(editor, nullptr);
    const int originalWidth = editor->width();
    EXPECT_EQ(editor->lineWrapMode(), QPlainTextEdit::NoWrap);

    editor->selectAll();
    editor->insertPlainText(QStringLiteral(
        "This title is deliberately much wider than its original text box"));
    QApplication::processEvents();
    EXPECT_GT(editor->width(), originalWidth);
    EXPECT_EQ(editor->horizontalScrollBar()->maximum(), 0);

    QKeyEvent cancelPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(editor, &cancelPress);
}

TEST(GraphicTextRendering, CharacterStyleRunChangesCompositePixels)
{
    GraphicClip clip;
    clip.setTimelineIn(0);
    auto* text = clip.addTextLayer("mixed style");
    text->setFontFamily("Arial");
    text->setFontSize(72.0f);
    text->setFontWeight(400);

    const auto plain = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(plain, nullptr);

    TextStyleRun bold;
    bold.start = 6;
    bold.length = 5;
    bold.fontFamily = "Arial";
    bold.fontSize = 96.0f;
    bold.fontWeight = 900;
    text->setStyleRuns({bold});
    const auto mixed = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(mixed, nullptr);
    EXPECT_NE(plain->pixels, mixed->pixels);
}

TEST(GraphicTextRendering, StyledMeasurementTracksPartialFontGrowth)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer("alpha beta");
    text->setFontFamily("Arial");
    text->setFontSize(72.0f);
    const auto base = measureGraphicTextLayout(
        text, 0, 960.0, 540.0, Qt::AlignHCenter, Qt::AlignVCenter);
    ASSERT_TRUE(base.valid);
    ASSERT_TRUE(base.layoutValid);
    ASSERT_EQ(base.carets.size(), QStringLiteral("alpha beta").size() + 1);
    for (const auto& caret : base.carets) EXPECT_TRUE(caret.valid);
    EXPECT_LT(base.layoutLeft, base.layoutRight);
    EXPECT_LT(base.layoutTop, base.layoutBottom);

    TextStyleRun run;
    run.start = 6;
    run.length = 4;
    run.fontFamily = "Arial";
    run.fontSize = 180.0f;
    run.fontWeight = 400;
    text->setStyleRuns({run});
    const auto grown = measureGraphicTextLayout(
        text, 0, 960.0, 540.0, Qt::AlignHCenter, Qt::AlignVCenter);
    ASSERT_TRUE(grown.valid);
    ASSERT_TRUE(grown.layoutValid);
    EXPECT_GT(grown.right - grown.left, base.right - base.left);
    EXPECT_GT(grown.bottom - grown.top, base.bottom - base.top);
    EXPECT_GT(grown.layoutRight - grown.layoutLeft,
              base.layoutRight - base.layoutLeft);
}

TEST(GraphicTextRendering, RangeAppearanceAndDecorationChangeCompositePixels)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer("red blue");
    text->setFontFamily("Arial");
    text->setFontSize(72.0f);
    const auto plain = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(plain, nullptr);

    TextStyleRun run;
    run.start = 4;
    run.length = 4;
    run.fontFamily = "Arial";
    run.fontSize = 72.0f;
    run.fontWeight = 400;
    run.underline = true;
    run.kerning = 4.0f;
    run.appearance.fillEnabled = true;
    run.appearance.fillColor = 0xFF2277FFu;
    run.appearance.strokeEnabled = true;
    run.appearance.strokeColor = 0xFFFFFFFFu;
    run.appearance.strokeWidth = 3.0f;
    run.appearance.backgroundEnabled = true;
    run.appearance.backgroundColor = 0x88000000u;
    run.appearance.backgroundPadding = 5.0f;
    run.overrideMask = TextOverrideDecoration | TextOverrideKerning
        | TextOverrideFill | TextOverrideStroke | TextOverrideBackground;
    text->setStyleRuns({run});
    const auto styled = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(styled, nullptr);
    EXPECT_NE(plain->pixels, styled->pixels);
}

TEST(GraphicTextRendering, BackgroundIsAUniformTextBlockRectangle)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer("Jagged gap");
    text->setFontFamily("Arial");
    text->setFontSize(72.0f);
    text->setFillForAll(false, 0xFFFFFFFFu);
    text->setStrokeForAll(false, 0xFFFFFFFFu, 0.0f,
                          StrokePosition::Outer);
    text->setBackgroundForAll(true, 0xFF00FF00u, 8.0f);

    const auto frame = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(frame, nullptr);

    int left = static_cast<int>(frame->width);
    int top = static_cast<int>(frame->height);
    int right = -1;
    int bottom = -1;
    for (int y = 0; y < static_cast<int>(frame->height); ++y) {
        for (int x = 0; x < static_cast<int>(frame->width); ++x) {
            const size_t offset = static_cast<size_t>(y) * frame->stride
                + static_cast<size_t>(x) * 4;
            if (frame->pixels[offset + 3] == 0) continue;
            left = std::min(left, x);
            top = std::min(top, y);
            right = std::max(right, x);
            bottom = std::max(bottom, y);
        }
    }
    ASSERT_GT(right, left);
    ASSERT_GT(bottom, top);

    // Ignore the anti-aliased outermost edge. Every pixel inside it must be
    // occupied; glyph-bounds backgrounds leave transparent holes here.
    for (int y = top + 1; y < bottom; ++y) {
        for (int x = left + 1; x < right; ++x) {
            const size_t offset = static_cast<size_t>(y) * frame->stride
                + static_cast<size_t>(x) * 4;
            EXPECT_EQ(frame->pixels[offset + 3], 255)
                << "transparent gap at (" << x << ", " << y << ')';
        }
    }
}

TEST(GraphicTextRendering, StyledParagraphTextHonorsWrapWidth)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer("one two three four");
    text->setFontSize(72.0f);
    TextStyleRun run;
    run.start = 4;
    run.length = 9;
    run.fontFamily = "Arial";
    run.fontSize = 96.0f;
    run.fontWeight = 700;
    text->setStyleRuns({run});

    const auto pointText = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(pointText, nullptr);
    text->setUseParagraphBox(true);
    text->setBoxWidth(220.0f);
    const auto paragraph = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(paragraph, nullptr);
    EXPECT_NE(pointText->pixels, paragraph->pixels);
}

TEST(GraphicTextRendering, CharacterSpacingAndBaselineOverridesChangePixels)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer("range style");
    text->setFontFamily("Arial");
    text->setFontSize(72.0f);
    const auto plain = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(plain, nullptr);

    TextStyleRun run;
    run.start = 0;
    run.length = 5;
    run.fontFamily = "Arial";
    run.fontSize = 72.0f;
    run.fontWeight = 400;
    run.tracking = 14.0f;
    run.baselineShift = 16.0f;
    run.overrideMask = TextOverrideTracking | TextOverrideBaseline;
    text->setStyleRuns({run});
    const auto ranged = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(ranged, nullptr);
    EXPECT_NE(plain->pixels, ranged->pixels);
}

TEST(GraphicTextRendering, CharacterLeadingOverrideChangesMultilineLayout)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer("first line\nsecond line");
    text->setFontFamily("Arial");
    text->setFontSize(54.0f);
    const auto plain = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(plain, nullptr);

    TextStyleRun run;
    run.start = 0;
    run.length = 10;
    run.fontFamily = "Arial";
    run.fontSize = 54.0f;
    run.fontWeight = 400;
    run.leading = 40.0f;
    run.overrideMask = TextOverrideLeading;
    text->setStyleRuns({run});
    const auto ranged = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(ranged, nullptr);
    EXPECT_NE(plain->pixels, ranged->pixels);
}

TEST(GraphicTextRendering, PointTextAddsNewLinesBelowTheFirstLine)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer("Anchor");
    text->setFontFamily("Arial");
    text->setFontSize(54.0f);
    const auto single = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(single, nullptr);

    int left = static_cast<int>(single->width);
    int top = static_cast<int>(single->height);
    int right = -1;
    int bottom = -1;
    for (int y = 0; y < static_cast<int>(single->height); ++y) {
        for (int x = 0; x < static_cast<int>(single->width); ++x) {
            const size_t offset = static_cast<size_t>(y) * single->stride
                + static_cast<size_t>(x) * 4;
            if (single->pixels[offset + 3] == 0) continue;
            left = std::min(left, x);
            top = std::min(top, y);
            right = std::max(right, x);
            bottom = std::max(bottom, y);
        }
    }
    ASSERT_GE(right, left);
    ASSERT_GE(bottom, top);

    text->setText("Anchor\nBelow");
    const auto multiline = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(multiline, nullptr);
    for (int y = top; y <= bottom; ++y) {
        for (int x = left; x <= right; ++x) {
            const size_t offset = static_cast<size_t>(y) * single->stride
                + static_cast<size_t>(x) * 4;
            for (int channel = 0; channel < 4; ++channel)
                EXPECT_EQ(multiline->pixels[offset + channel],
                          single->pixels[offset + channel]);
        }
    }
}

TEST(GraphicTextRendering, AugustTitleOuterTransformKeepsAddedLinesUnclipped)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer(
        "I like to count the\nnumber of times\n\"...\" appears.\nFOURTH LINE\nFIFTH LINE");
    clip.positionX().setDefaultValue(-192.0f);
    clip.positionY().setDefaultValue(-554.182f);
    clip.scaleX().setDefaultValue(0.782339f);
    clip.scaleY().setDefaultValue(0.782339f);
    text->setFontFamily("impact");
    text->setFontSize(72.0f);
    text->transform().posX.setDefaultValue(-633.506f);
    text->transform().posY.setDefaultValue(207.795f);
    text->transform().scaleX.setDefaultValue(0.876575f);
    text->transform().scaleY.setDefaultValue(0.876575f);

    const auto frame = renderGraphicClip(&clip, 0, 1920, 1080, 1920, 1080);
    ASSERT_NE(frame, nullptr);

    // Count separated horizontal ink bands. This exact nested layer/clip
    // transform from the August sequence must retain lines added below the
    // original title. Before the outer transform was baked, lines four and
    // five fell below the intermediate 1080p canvas and were discarded even
    // though the clip transform moved them into the final visible frame.
    int bands = 0;
    bool inBand = false;
    for (int y = 0; y < static_cast<int>(frame->height); ++y) {
        bool rowHasInk = false;
        for (int x = 0; x < static_cast<int>(frame->width); ++x) {
            const size_t offset = static_cast<size_t>(y) * frame->stride
                + static_cast<size_t>(x) * 4;
            if (frame->pixels[offset + 3] != 0) {
                rowHasInk = true;
                break;
            }
        }
        if (rowHasInk && !inBand) ++bands;
        inBand = rowHasInk;
    }
    EXPECT_EQ(bands, 5);
}

TEST(GraphicTextRendering, AugustTitleCaretMatchesRenderedImpactPrefix)
{
    GraphicClip clip;
    const QString value = QStringLiteral(
        "I like to count the\nnumber of times\n\"...\" appears.");
    auto* text = clip.addTextLayer(value.toStdString());
    text->setFontFamily("impact");
    text->setFontSize(72.0f);

    const auto measured = measureGraphicTextLayout(
        text, 0, 960.0, 540.0, Qt::AlignHCenter, Qt::AlignVCenter);
    const int position = value.indexOf(QStringLiteral("times")) + 3;
    ASSERT_GE(position, 3);
    ASSERT_LT(position, static_cast<int>(measured.carets.size()));
    ASSERT_TRUE(measured.carets[static_cast<size_t>(position)].valid);

    const QString line = QStringLiteral("number of times");
    const QString prefix = QStringLiteral("number of tim");
    QFont rendererFont(QStringLiteral("impact"), 72);
    rendererFont.setWeight(static_cast<QFont::Weight>(text->fontWeight()));
    rendererFont.setItalic(text->isItalic());
    rendererFont.setLetterSpacing(QFont::AbsoluteSpacing, 0.0);
    const QFontMetricsF metrics(rendererFont);
    const double expected = 960.0 - metrics.horizontalAdvance(line) * 0.5
        + metrics.horizontalAdvance(prefix);
    EXPECT_NEAR(measured.carets[static_cast<size_t>(position)].x,
                expected, 0.25);
}

TEST(GraphicTextRendering, ParagraphBoxHeightControlsVerticalAlignment)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer("vertical");
    text->setFontSize(48.0f);
    text->setUseParagraphBox(true);
    text->setBoxWidth(400.0f);
    text->setBoxHeight(200.0f);
    text->setVAlignment(GTextVAlign::Top);
    const auto top = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(top, nullptr);

    text->setVAlignment(GTextVAlign::Bottom);
    const auto bottom = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(bottom, nullptr);
    EXPECT_NE(top->pixels, bottom->pixels);
}

TEST(GraphicTextRendering, MaskWithTextClearsPixelsOutsideGlyphs)
{
    GraphicClip clip;
    auto* shape = clip.addShapeLayer(ShapeType::Rectangle);
    shape->setShapeWidth(500.0f);
    shape->setShapeHeight(280.0f);
    shape->setFillColor(0xFFFF0000u);
    auto* text = clip.addTextLayer("MASK");
    text->setFontFamily("Arial");
    text->setFontSize(96.0f);

    const auto unmasked = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(unmasked, nullptr);
    text->setMaskWithText(true);
    const auto masked = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(masked, nullptr);

    const auto opaquePixels = [](const std::shared_ptr<CachedFrame>& frame) {
        size_t count = 0;
        for (size_t i = 3; i < frame->pixels.size(); i += 4)
            if (frame->pixels[i] != 0) ++count;
        return count;
    };
    EXPECT_LT(opaquePixels(masked), opaquePixels(unmasked) / 2);
}

TEST(GraphicTextRendering, RightToLeftReordersDifferentlyStyledRuns)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer("RED BLUE");
    text->setFontFamily("Arial");
    text->setFontSize(72.0f);
    TextStyleRun red;
    red.start = 0;
    red.length = 3;
    red.appearance.fillEnabled = true;
    red.appearance.fillColor = 0xFFFF0000u;
    red.overrideMask = TextOverrideFill;
    TextStyleRun blue = red;
    blue.start = 4;
    blue.length = 4;
    blue.appearance.fillColor = 0xFF0000FFu;
    text->setStyleRuns({red, blue});

    const auto leftToRight = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(leftToRight, nullptr);
    text->setRightToLeft(true);
    const auto rightToLeft = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(rightToLeft, nullptr);
    EXPECT_NE(leftToRight->pixels, rightToLeft->pixels);
}

TEST(GraphicTextRendering, ShadowSoftnessChangesRenderedFalloff)
{
    GraphicClip clip;
    auto* text = clip.addTextLayer("soft shadow");
    text->setFontFamily("Arial");
    text->setFontSize(72.0f);
    text->setShadowForAll(true, 0xCC000000u, 8.0f, 45.0f, 0.0f, 0.8f);
    const auto hard = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(hard, nullptr);

    text->setShadowForAll(true, 0xCC000000u, 8.0f, 45.0f, 18.0f, 0.8f);
    const auto soft = renderGraphicClip(&clip, 0, 640, 360, 640, 360);
    ASSERT_NE(soft, nullptr);
    EXPECT_NE(hard->pixels, soft->pixels);
}

TEST(CaptionTextRendering, CharacterStyleRunChangesCompositePixels)
{
    CaptionClip caption;
    caption.setText("mixed caption");
    caption.setBgColor(0x00000000);
    const auto plain = renderCaptionClip(&caption, 0, 640, 360, 640, 360);
    ASSERT_NE(plain, nullptr);

    TextStyleRun run;
    run.start = 6;
    run.length = 7;
    run.fontFamily = "Arial";
    run.fontSize = 58.0f;
    run.fontWeight = 900;
    run.italic = true;
    caption.setStyleRuns({run});
    const auto mixed = renderCaptionClip(&caption, 0, 640, 360, 640, 360);
    ASSERT_NE(mixed, nullptr);
    EXPECT_NE(plain->pixels, mixed->pixels);
}

TEST(CaptionTextRendering, CharacterLeadingOverrideChangesMultilineLayout)
{
    CaptionClip caption;
    caption.setText("first line\nsecond line");
    caption.setBgColor(0x00000000);
    const auto plain = renderCaptionClip(&caption, 0, 640, 360, 640, 360);
    ASSERT_NE(plain, nullptr);

    TextStyleRun run;
    run.start = 0;
    run.length = 10;
    run.fontFamily = caption.fontFamily();
    run.fontSize = caption.fontSize();
    run.fontWeight = caption.isBold() ? 700 : 400;
    run.leading = 32.0f;
    run.overrideMask = TextOverrideLeading;
    caption.setStyleRuns({run});
    const auto ranged = renderCaptionClip(&caption, 0, 640, 360, 640, 360);
    ASSERT_NE(ranged, nullptr);
    EXPECT_NE(plain->pixels, ranged->pixels);
}

namespace {
class TestableTransformOverlay final : public TransformOverlayWidget
{
public:
    using TransformOverlayWidget::TransformOverlayWidget;

    void pressAt(const QPointF& pos)
    {
        QMouseEvent event(QEvent::MouseButtonPress, pos, pos, pos,
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        mousePressEvent(&event);
    }

    void hoverAt(const QPointF& pos, Qt::KeyboardModifiers modifiers = Qt::NoModifier)
    {
        QMouseEvent event(QEvent::MouseMove, pos, pos, pos,
                          Qt::NoButton, Qt::NoButton, modifiers);
        mouseMoveEvent(&event);
    }

    void moveTo(const QPointF& pos)
    {
        QMouseEvent event(QEvent::MouseMove, pos, pos, pos,
                          Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        mouseMoveEvent(&event);
    }

    void releaseAt(const QPointF& pos)
    {
        QMouseEvent event(QEvent::MouseButtonRelease, pos, pos, pos,
                          Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        mouseReleaseEvent(&event);
    }
};
}

TEST(TransformOverlayInput, PenHoverDistinguishesDrawingClosingAndAdding)
{
    using ToolCursors::Kind;
    VulkanViewport viewport;
    viewport.resize(640, 360);
    std::vector<OpacityMask> masks;
    TestableTransformOverlay overlay(&viewport);
    overlay.setGeometry(viewport.rect());
    overlay.show();
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    overlay.setTransformOverlay(info);
    overlay.setMaskOwnerOverlay(info, true);
    overlay.setMasks(&masks);
    overlay.setEditTool(9);
    auto expectPen = [&](Kind kind) {
        const auto cursor = ToolCursors::get(kind, overlay.devicePixelRatioF());
        EXPECT_EQ(overlay.cursor(), cursor);
        EXPECT_EQ(viewport.cursor(), cursor);
    };
    const QPointF start(140, 90);
    auto click = [&](QPointF position) {
        overlay.pressAt(position);
        overlay.releaseAt(position);
    };
    click(start);
    click({500, 90});
    overlay.hoverAt(start);
    expectPen(Kind::Pen);
    click({320, 270});
    overlay.hoverAt(start + QPointF(8, 5));
    expectPen(Kind::PenClose);
    EXPECT_TRUE(masks.empty());
    click(start);
    ASSERT_EQ(masks.size(), 1u);
    overlay.hoverAt(start);
    expectPen(Kind::Pen);
    overlay.hoverAt({320, 90});
    expectPen(Kind::PenAdd);
    overlay.setEditTool(0);
    overlay.hoverAt({320, 90}, Qt::ControlModifier);
    expectPen(Kind::PenAdd);
    EXPECT_EQ(masks.front().base.vertices.size(), 3u);
}

TEST(TransformOverlayInput, TransformCursorsFollowHitTargetsAndDrag)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    TestableTransformOverlay overlay(&viewport);
    overlay.setGeometry(viewport.rect());
    overlay.show();
    overlay.setSequenceResolution(1920, 1080);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.useContentRect = true;
    info.contentCanvasW = 1920;
    info.contentCanvasH = 1080;
    info.contentL = 480;
    info.contentR = 1440;
    info.contentT = 270;
    info.contentB = 810;
    info.cropEnabled = true;
    overlay.setTransformOverlay(info);

    // At this zoom the transform box spans (160, 90) to (480, 270).
    overlay.hoverAt({320, 180});
    EXPECT_EQ(overlay.cursor().shape(), Qt::SizeAllCursor);
    overlay.hoverAt({160, 180}, Qt::ControlModifier);
    EXPECT_EQ(overlay.cursor().shape(), Qt::SizeHorCursor);
    overlay.hoverAt({320, 90}, Qt::ControlModifier);
    EXPECT_EQ(overlay.cursor().shape(), Qt::SizeVerCursor);
    overlay.hoverAt({155, 85});
    EXPECT_EQ(overlay.cursor().shape(), Qt::SizeFDiagCursor);
    overlay.hoverAt({485, 85});
    EXPECT_EQ(overlay.cursor().shape(), Qt::SizeBDiagCursor);
    overlay.hoverAt({130, 65});
    EXPECT_EQ(overlay.cursor(),
              ToolCursors::get(ToolCursors::Kind::Rotate, overlay.devicePixelRatioF()));
    overlay.hoverAt({40, 40});
    EXPECT_EQ(overlay.cursor().shape(), Qt::ArrowCursor);
    overlay.pressAt({485, 85});
    EXPECT_EQ(overlay.cursor().shape(), Qt::SizeBDiagCursor);
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(&overlay, &leave);
    EXPECT_EQ(overlay.cursor().shape(), Qt::SizeBDiagCursor);
    overlay.releaseAt({650, 80});
    EXPECT_EQ(overlay.cursor().shape(), Qt::ArrowCursor);
    EXPECT_EQ(viewport.cursor().shape(), Qt::ArrowCursor);
}

TEST(TransformOverlayInput, SelectedMaskBodyMovesWithoutMovingClip)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    viewport.show();
    QApplication::processEvents();
    TestableTransformOverlay overlay(&viewport);
    overlay.setGeometry(viewport.rect());
    overlay.show();
    QApplication::processEvents();
    overlay.setSequenceResolution(1920, 1080);

    TransformOverlayInfo clipOverlay;
    clipOverlay.visible = true;
    clipOverlay.srcW = 1920;
    clipOverlay.srcH = 1080;
    overlay.setTransformOverlay(clipOverlay);
    overlay.setMaskOwnerOverlay(clipOverlay, true);

    OpacityMask mask;
    mask.shape = MaskShape::Ellipse;
    mask.base.centerX = 0.5f;
    mask.base.centerY = 0.5f;
    mask.base.width = 0.4f;
    mask.base.height = 0.4f;
    std::vector<OpacityMask> masks{mask};
    overlay.setMasks(&masks);
    overlay.setActiveMaskIndex(0);
    overlay.setEditTool(0);

    QSignalSpy maskFinished(&overlay,
                            &TransformOverlayWidget::maskDragFinished);
    const QPointF start(320.0, 180.0);
    const QPointF end(384.0, 180.0);
    overlay.pressAt(start);
    overlay.moveTo(end);
    overlay.releaseAt(end);

    EXPECT_NEAR(masks[0].base.centerX, 0.6f, 0.001f);
    EXPECT_NEAR(masks[0].base.centerY, 0.5f, 0.001f);
    EXPECT_FLOAT_EQ(overlay.transformOverlay().posX, 0.0f);
    EXPECT_FLOAT_EQ(overlay.transformOverlay().posY, 0.0f);
    EXPECT_EQ(maskFinished.count(), 1);
}

TEST(TransformOverlayInput, SelectedFreeDrawMaskMovesAsOneShape)
{
    VulkanViewport viewport;
    viewport.resize(640, 360);
    viewport.show();
    QApplication::processEvents();
    TestableTransformOverlay overlay(&viewport);
    overlay.setGeometry(viewport.rect());
    overlay.show();
    QApplication::processEvents();
    overlay.setSequenceResolution(1920, 1080);

    TransformOverlayInfo clipOverlay;
    clipOverlay.visible = true;
    clipOverlay.srcW = 1920;
    clipOverlay.srcH = 1080;
    overlay.setTransformOverlay(clipOverlay);
    overlay.setMaskOwnerOverlay(clipOverlay, true);

    OpacityMask mask;
    mask.shape = MaskShape::FreeDrawBezier;
    mask.base.vertices = {
        {0.3f, 0.3f, 0.0f, 0.0f, 0.0f, 0.0f},
        {0.7f, 0.3f, 0.0f, 0.0f, 0.0f, 0.0f},
        {0.5f, 0.7f, 0.0f, 0.0f, 0.0f, 0.0f},
    };
    std::vector<OpacityMask> masks{mask};
    overlay.setMasks(&masks);
    overlay.setActiveMaskIndex(0);
    // This is the state transition performed when a Pen mask is closed.
    overlay.setEditTool(9);
    overlay.setEditTool(0);

    QSignalSpy maskFinished(&overlay,
                            &TransformOverlayWidget::maskDragFinished);
    const QPointF start(320.0, 180.0); // safely inside, away from vertices
    const QPointF end(384.0, 180.0);
    overlay.pressAt(start);
    overlay.moveTo(end);
    overlay.releaseAt(end);

    ASSERT_EQ(masks[0].base.vertices.size(), 3u);
    EXPECT_NEAR(masks[0].base.vertices[0].x, 0.4f, 0.001f);
    EXPECT_NEAR(masks[0].base.vertices[1].x, 0.8f, 0.001f);
    EXPECT_NEAR(masks[0].base.vertices[2].x, 0.6f, 0.001f);
    EXPECT_NEAR(masks[0].base.vertices[0].y, 0.3f, 0.001f);
    EXPECT_FLOAT_EQ(overlay.transformOverlay().posX, 0.0f);
    EXPECT_EQ(maskFinished.count(), 1);
}

TEST(OverlayMath, SourceQuarterTurnUsesDisplayedDimensions)
{
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 1920;
    info.srcH = 1080;
    info.containFit = true;
    const QRectF frameRect(0.0, 0.0, 1920.0, 1080.0);
    const auto identity = [](float x, float y) { return QPointF(x, y); };

    QPointF corners[4];
    computeOverlayCorners(info, 1920.0f, 1080.0f,
                          frameRect, identity, corners);
    EXPECT_NEAR(corners[1].x() - corners[0].x(), 1920.0, 0.01);
    EXPECT_NEAR(corners[3].y() - corners[0].y(), 1080.0, 0.01);

    info.srcRotation = 90;
    computeOverlayCorners(info, 1920.0f, 1080.0f,
                          frameRect, identity, corners);
    EXPECT_NEAR(corners[1].x() - corners[0].x(), 607.5, 0.01);
    EXPECT_NEAR(corners[3].y() - corners[0].y(), 1080.0, 0.01);
}

TEST(OverlayMath, MaskOwnerFollowsEditedOuterGraphicClipTransform)
{
    const QRectF frameRect(0.0, 0.0, 1920.0, 1080.0);
    const auto identity = [](float x, float y) { return QPointF(x, y); };

    TransformOverlayInfo edited;
    edited.visible = true;
    edited.useContentRect = true;
    edited.editOuterClipTransform = true;
    edited.contentCanvasW = 1920.0f;
    edited.contentCanvasH = 1080.0f;
    edited.contentL = 0.0f;
    edited.contentT = 0.0f;
    edited.contentR = 1920.0f;
    edited.contentB = 1080.0f;
    edited.clipPosX = 240.0f;
    edited.clipPosY = -90.0f;
    edited.clipScaleX = 1.3f;
    edited.clipScaleY = 0.75f;
    edited.clipRotation = 23.0f;
    edited.clipAnchorX = 110.0f;
    edited.clipAnchorY = -45.0f;

    TransformOverlayInfo maskOwner;
    maskOwner.visible = true;
    maskOwner.srcW = 1920;
    maskOwner.srcH = 1080;
    syncMaskOwnerFromOuterClip(edited, maskOwner);

    EXPECT_FLOAT_EQ(maskOwner.posX, edited.clipPosX);
    EXPECT_FLOAT_EQ(maskOwner.posY, edited.clipPosY);
    EXPECT_FLOAT_EQ(maskOwner.scaleX, edited.clipScaleX);
    EXPECT_FLOAT_EQ(maskOwner.scaleY, edited.clipScaleY);
    EXPECT_FLOAT_EQ(maskOwner.rotation, edited.clipRotation);
    EXPECT_FLOAT_EQ(maskOwner.anchorX, edited.clipAnchorX);
    EXPECT_FLOAT_EQ(maskOwner.anchorY, edited.clipAnchorY);

    QPointF contentCorners[4];
    QPointF maskOwnerCorners[4];
    computeOverlayCorners(edited, 1920.0f, 1080.0f,
                          frameRect, identity, contentCorners);
    computeOverlayCorners(maskOwner, 1920.0f, 1080.0f,
                          frameRect, identity, maskOwnerCorners);
    for (int i = 0; i < 4; ++i) {
        EXPECT_NEAR(contentCorners[i].x(), maskOwnerCorners[i].x(), 0.01);
        EXPECT_NEAR(contentCorners[i].y(), maskOwnerCorners[i].y(), 0.01);
    }

    // A local mask point uses the same two axes as its owner, so it stays at
    // the same relative point within the transformed clip.
    const auto mapUv = [](const QPointF corners[4], double u, double v) {
        return corners[0] + (corners[1] - corners[0]) * u
                          + (corners[3] - corners[0]) * v;
    };
    const QPointF contentPoint = mapUv(contentCorners, 0.27, 0.63);
    const QPointF maskPoint = mapUv(maskOwnerCorners, 0.27, 0.63);
    EXPECT_NEAR(contentPoint.x(), maskPoint.x(), 0.01);
    EXPECT_NEAR(contentPoint.y(), maskPoint.y(), 0.01);
}

// ═════════════════════════════════════════════════════════════════════════════
//  QApplication fixture
// ═════════════════════════════════════════════════════════════════════════════

static QApplication* g_app = nullptr;

class MonitorTestEnv : public ::testing::Environment
{
public:
    void SetUp() override
    {
        if (!g_app)
        {
            static int    argc = 1;
            static char   arg0[] = "test_monitors";
            static char*  argv[] = { arg0, nullptr };
            g_app = new QApplication(argc, argv);
        }
    }
};

static auto* g_env = ::testing::AddGlobalTestEnvironment(new MonitorTestEnv);

TEST(ExportSettingsTest, QualitySurvivesPanelRecreation)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto previousFormat = QSettings::defaultFormat();
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
    struct RestoreFormat {
        QSettings::Format format;
        ~RestoreFormat() { QSettings::setDefaultFormat(format); }
    } restore{previousFormat};
    {
        ExportPanel panel;
        auto* quality = panel.findChild<QSlider*>();
        ASSERT_NE(quality, nullptr);
        quality->setValue(93);
        QSettings saved(QSettings::IniFormat, QSettings::UserScope,
                        QStringLiteral("RoundtableMedia"), QStringLiteral("RoundtableNLE"));
        EXPECT_EQ(saved.value(QStringLiteral("export/lastSettings/quality")).toInt(), 93);
    }
    {
        ExportPanel panel;
        auto* quality = panel.findChild<QSlider*>();
        ASSERT_NE(quality, nullptr);
        EXPECT_EQ(quality->value(), 93);
        quality->setValue(61);
    }
    ExportPanel panel;
    ASSERT_NE(panel.findChild<QSlider*>(), nullptr);
    EXPECT_EQ(panel.findChild<QSlider*>()->value(), 61);
}

TEST(ExportSettingsTest, FrameRateIsExactlyTheSequencesAndIsRemembered)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto previousFormat = QSettings::defaultFormat();
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
    struct RestoreFormat {
        QSettings::Format format;
        ~RestoreFormat() { QSettings::setDefaultFormat(format); }
    } restore{previousFormat};
    const auto matchSequence = [](ExportPanel& panel) -> QCheckBox* {
        for (auto* check : panel.findChildren<QCheckBox*>())
            if (check->text() == QStringLiteral("Match Sequence Settings")) return check;
        return nullptr;
    };
    const struct { double fps; int numerator, denominator; } rates[] = {
        {23.976, 24000, 1001}, {24.0, 24, 1}, {25.0, 25, 1}, {29.97, 30000, 1001},
        {30.0, 30, 1}, {50.0, 50, 1}, {59.94, 60000, 1001}, {60.0, 60, 1},
        {48.0, 48, 1}, {120.0, 120, 1}, {48.0, 48, 1}};
    std::vector<std::unique_ptr<Project>> projects;
    {
        ExportPanel panel;
        ASSERT_NE(matchSequence(panel), nullptr);
        matchSequence(panel)->setChecked(true);
        const int offered = panel.fpsCombo()->count();
        for (const auto& rate : rates) {
            projects.push_back(Project::createNew("Rate"));
            projects.back()->settings().setFrameRate(rate.fps);
            panel.setProject(projects.back().get());
            const auto job = panel.buildJobConfig();
            EXPECT_EQ(job.encoderConfig.fpsNum, rate.numerator) << rate.fps;
            EXPECT_EQ(job.encoderConfig.fpsDen, rate.denominator) << rate.fps;
        }
        EXPECT_EQ(panel.fpsCombo()->count(), offered + 2) << "48 and 120 are added once";
        matchSequence(panel)->setChecked(false);
        panel.fpsCombo()->setCurrentIndex(panel.fpsCombo()->findText(QStringLiteral("59.94")));
    }
    ExportPanel panel;
    EXPECT_FALSE(matchSequence(panel)->isChecked());
    EXPECT_EQ(panel.fpsCombo()->currentText(), QStringLiteral("59.94"));
}

TEST(ExportSafetyTest, ManualEntireSequenceSurvivesHiddenPreviewAndUnchangedMarks)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto previousFormat = QSettings::defaultFormat();
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
    struct RestoreFormat {
        QSettings::Format format;
        ~RestoreFormat() { QSettings::setDefaultFormat(format); }
    } restore{previousFormat};
    Timeline timeline;
    timeline.setInPoint(3203);
    timeline.setOutPoint(48000);
    int previews = 0;
    ExportPanel panel;
    panel.setPreviewCallback([&](int64_t, uint32_t, uint32_t, bool) {
        ++previews;
        return std::shared_ptr<CachedFrame>{};
    });
    panel.setTimeline(&timeline);
    QCheckBox* range = nullptr;
    for (auto* check : panel.findChildren<QCheckBox*>())
        if (check->text().startsWith(QStringLiteral("Export in "))) range = check;
    ASSERT_NE(range, nullptr);
    EXPECT_TRUE(range->isChecked());
    range->setChecked(false);
    panel.refreshPreview();
    timeline.setOutPoint(48000);
    panel.refreshPreview();
    EXPECT_FALSE(range->isChecked());
    timeline.setOutPoint(72000);
    EXPECT_TRUE(range->isChecked());
    timeline.clearInOutPoints();
    EXPECT_FALSE(range->isChecked());
    timeline.setOutPoint(72000);
    EXPECT_TRUE(range->isChecked());
    EXPECT_EQ(previews, 0);
}

namespace {

/// Stands in for the renderer behind the export page's preview. Every picture
/// has one colour, which tells its tick, and rendering can be held back.
class PreviewRenderer
{
public:
    std::atomic<int>  running{0};
    std::atomic<bool> onWindowThread{false};
    std::atomic<bool> nothingToShow{false};

    void hold(bool on)
    {
        { std::lock_guard lock(m_mutex); m_held = on; }
        m_wake.notify_all();
    }
    std::vector<int64_t> ticks()
    {
        std::lock_guard lock(m_mutex);
        return m_ticks;
    }
    static QRgb colorOf(int64_t tick)
    {
        return QColor::fromHsv(static_cast<int>(tick / 100 % 360), 255, 255).rgb();
    }

    ExportPanel::PreviewCallback callback()
    {
        return [this](int64_t tick, uint32_t, uint32_t, bool) -> std::shared_ptr<CachedFrame> {
            ++running;
            const auto done = qScopeGuard([this] { --running; });
            if (QThread::currentThread() == qApp->thread()) onWindowThread = true;
            {
                std::unique_lock lock(m_mutex);
                m_ticks.push_back(tick);
                m_wake.wait(lock, [this] { return !m_held; });
            }
            if (nothingToShow) return {};
            auto frame = std::make_shared<CachedFrame>();
            frame->width = 64;
            frame->height = 36;
            frame->stride = 64 * 4;
            const QRgb color = colorOf(tick);
            frame->pixels.resize(size_t(frame->stride) * frame->height);
            auto* pixel = reinterpret_cast<QRgb*>(frame->pixels.data());
            std::fill_n(pixel, frame->pixels.size() / 4, color);
            return frame;
        };
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_wake;
    bool m_held{false};
    std::vector<int64_t> m_ticks;
};

struct ExportPreviewTest : ::testing::Test
{
    void SetUp() override
    {
        auto clip = std::make_unique<GraphicClip>();
        clip->setDuration(10 * kTicksPerSecond);
        ASSERT_NE(timeline.addVideoTrack("V1")->addClip(std::move(clip)), nullptr);
        panel = std::make_unique<ExportPanel>();
        panel->setPreviewCallback(renderer.callback());
        panel->setTimeline(&timeline);
        panel->resize(1200, 900);
        label = panel->findChild<QLabel*>(QStringLiteral("PreviewLabel"));
        ASSERT_NE(label, nullptr);
    }
    void TearDown() override
    {
        renderer.hold(false);
        panel.reset();
    }

    [[nodiscard]] bool shows(int64_t tick) const
    {
        const QImage picture = label->pixmap().toImage();
        return !picture.isNull() &&
            picture.pixel(picture.width() / 2, picture.height() / 2) ==
                PreviewRenderer::colorOf(tick);
    }
    void press(const char* slot)
    {
        ASSERT_TRUE(QMetaObject::invokeMethod(panel.get(), slot, Qt::DirectConnection));
    }
    void step(int frames = 1)
    {
        for (int i = 0; i < frames; ++i) press("onStepForward");
    }
    [[nodiscard]] int64_t playhead() const
    {
        return panel->findChild<ExportMiniTimeline*>()->playhead();
    }

    Timeline timeline;
    PreviewRenderer renderer;
    std::unique_ptr<ExportPanel> panel;
    QLabel* label{nullptr};
};

} // namespace

TEST_F(ExportPreviewTest, RendersAsideAndGoesStraightToTheNewestPicture)
{
    renderer.hold(true);
    panel->show();
    ASSERT_TRUE(QTest::qWaitFor([&] { return renderer.running == 1; }));
    step(5);   // comes back at once, though a picture is still being rendered
    ASSERT_GT(playhead(), 0);
    renderer.hold(false);
    ASSERT_TRUE(QTest::qWaitFor([&] { return shows(playhead()); }));
    EXPECT_EQ(renderer.ticks(), (std::vector<int64_t>{0, playhead()}));
    EXPECT_FALSE(renderer.onWindowThread);
}

TEST_F(ExportPreviewTest, SaysWhenThereIsNothingAtThePlayhead)
{
    renderer.nothingToShow = true;
    panel->show();
    ASSERT_TRUE(QTest::qWaitFor([&] { return label->text() == QStringLiteral("No clips at playhead"); }));
    renderer.nothingToShow = false;
    step();
    ASSERT_TRUE(QTest::qWaitFor([&] { return shows(playhead()); }));
}

TEST_F(ExportPreviewTest, ClosingTheSequenceOrThePanelWaitsForTheRender)
{
    for (const bool closePanel : {false, true}) {
        renderer.hold(true);
        panel->show();
        panel->refreshPreview();
        ASSERT_TRUE(QTest::qWaitFor([&] { return renderer.running == 1; }));
        std::jthread release([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            renderer.hold(false);
        });
        if (closePanel)
            panel.reset();
        else
            panel->setTimeline(nullptr);
        EXPECT_EQ(renderer.running, 0);
        if (closePanel) break;
        QTest::qWait(20);
        EXPECT_TRUE(label->pixmap().isNull()) << "a picture of the closed sequence";
        panel->setTimeline(&timeline);
    }
}

TEST_F(ExportPreviewTest, PlaybackFitsThePaneAndPausingRestoresOutputSize)
{
    std::atomic<uint32_t> width{0}, height{0};
    panel->setPreviewCallback([&](int64_t, uint32_t w, uint32_t h, bool) {
        width = w;
        height = h;
        return std::shared_ptr<CachedFrame>{};
    });
    const auto stop = qScopeGuard([&] { panel.reset(); });
    panel->show();
    panel->widthSpin()->setValue(3840);
    panel->heightSpin()->setValue(2160);
    label->setFixedSize(640, 360);
    press("onPlayPause");
    ASSERT_TRUE(QTest::qWaitFor([&] { return width > 0 && width < 3840 && height > 0; }));
    EXPECT_EQ(width.load() * 9, height.load() * 16);
    EXPECT_GE(width.load(), 640);
    press("onPlayPause");
    EXPECT_TRUE(QTest::qWaitFor([&] { return width == 3840 && height == 2160; }));
}

TEST_F(ExportPreviewTest, PlaysWithTheSoundAtEveryFrameRate)
{
    AVSyncClock sound;
    PlaybackController transport;
    transport.setTimeline(&timeline);
    transport.setSyncClock(&sound);
    transport.setFrameRate(24.0);
    transport.setLoopEnabled(true);
    transport.seekTo(4 * kTicksPerSecond);
    for (auto* rate : panel->findChildren<QComboBox*>()) {
        if (rate->toolTip() != QStringLiteral("Output frame rate")) continue;
        rate->addItem(QStringLiteral("120"), 120.0);   // from a sequence of that rate
        rate->setCurrentIndex(rate->count() - 1);
    }
    panel->show();
    for (const bool withSound : {true, false}) {
        SCOPED_TRACE(withSound ? "with the shared transport" : "without one");
        panel->setPlaybackController(withSound ? &transport : nullptr);
        press("onSkipToStart");
        press("onPlayPause");
        QElapsedTimer time;
        time.start();
        ASSERT_TRUE(QTest::qWaitFor([&] { return playhead() >= kTicksPerSecond / 2; }));
        const int64_t due = withSound ? sound.currentTick() : time.elapsed() * kTicksPerSecond / 1000;
        EXPECT_NEAR(static_cast<double>(playhead()), static_cast<double>(due), kTicksPerSecond / 5.0);
        press("onPlayPause");
        const int64_t parked = playhead();
        QTest::qWait(30);
        EXPECT_EQ(playhead(), parked);
    }
    // The main timeline finds its transport as it left it.
    EXPECT_FALSE(transport.isPlaying());
    EXPECT_DOUBLE_EQ(transport.frameRate(), 24.0);
    EXPECT_TRUE(transport.isLoopEnabled());
    EXPECT_EQ(timeline.playheadPosition(), 4 * kTicksPerSecond);
}

TEST_F(ExportPreviewTest, StopsAtTheEndWithTheTransportAndWithThePage)
{
    AVSyncClock sound;
    PlaybackController transport;
    transport.setTimeline(&timeline);
    transport.setSyncClock(&sound);
    panel->setPlaybackController(&transport);
    panel->show();
    QSignalSpy toggled(panel.get(), &ExportPanel::previewPlaybackToggled);
    const auto stopped = [&] { return !toggled.isEmpty() && !toggled.last()[0].toBool(); };

    timeline.setOutPoint(kTicksPerSecond / 5);
    press("onPlayPause");
    ASSERT_TRUE(QTest::qWaitFor(stopped));
    EXPECT_EQ(playhead(), timeline.outPoint());

    timeline.clearInOutPoints();
    press("onSkipToStart");
    press("onPlayPause");
    ASSERT_FALSE(stopped());
    transport.pause();
    ASSERT_TRUE(QTest::qWaitFor(stopped));
    EXPECT_LT(playhead(), kTicksPerSecond);

    press("onPlayPause");
    ASSERT_FALSE(stopped());
    panel->hide();
    EXPECT_TRUE(stopped());
    EXPECT_FALSE(transport.isPlaying());
    EXPECT_EQ(toggled.count(), 6);
}

TEST(ExportSafetyTest, SequenceTitleIsSafeInTheChosenFolder)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto project = Project::createNew("Episode");
    project->setFilePath(QFileInfo(directory.filePath("Episode.rtp")).filesystemFilePath());
    const std::string title = "GACHA IS SUFFERING: WINTER 2026";
    project->timeline()->setName(title);
    ExportPanel panel;
    panel.setTimeline(project->timeline());
    panel.setProject(project.get());
    const QFileInfo output(panel.outputPath()->text());
    EXPECT_EQ(output.fileName(), QStringLiteral("GACHA IS SUFFERING - WINTER 2026.mp4"));
    EXPECT_TRUE(output.isAbsolute());
    EXPECT_TRUE(output.dir().exists());
    EXPECT_EQ(panel.buildJobConfig().outputPath, output.filesystemFilePath());
    EXPECT_EQ(project->timeline()->name(), title);
    EXPECT_EQ(rt::exportFileName("A/B\\C?*<>\"|\n"), QStringLiteral("A_B_C______"));
    EXPECT_EQ(rt::exportFileName("CON.mp4"), QStringLiteral("_CON.mp4"));
    EXPECT_EQ(rt::exportFileName("..."), QStringLiteral("export"));
    EXPECT_EQ(rt::exportFileName("Take 1.2 - final.mp4"), QStringLiteral("Take 1.2 - final.mp4"));
}

TEST(ExportSafetyTest, CancelProtectsDirectAndQueuedDestinations)
{
    const rt::test::KeepSetting folder(QStringLiteral("export/lastOutputDir"));   // queueing saves it
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto previousFormat = QSettings::defaultFormat();
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
    struct RestoreFormat {
        QSettings::Format format;
        ~RestoreFormat() { QSettings::setDefaultFormat(format); }
    } restore{previousFormat};

    for (int mode = 0; mode < 3; ++mode) {
        auto project = Project::createNew("Overwrite test");
        ExportPanel panel;
        panel.setProject(project.get());
        panel.setTimeline(project->timeline());
        for (auto* combo : panel.findChildren<QComboBox*>()) {
            const int wav = combo->findText(QStringLiteral("Waveform / WAV (audio only)"));
            if (wav >= 0) combo->setCurrentIndex(wav);
        }
        auto* output = panel.findChild<QLineEdit*>(QStringLiteral("ExportOutputPath"));
        ASSERT_NE(output, nullptr);
        const QString path = directory.filePath(QStringLiteral("export-%1.wav").arg(mode));
        output->setText(path);
        if (mode > 0) {
            ASSERT_TRUE(QMetaObject::invokeMethod(&panel, "onAddToQueue", Qt::DirectConnection));
            if (mode == 2)
                ASSERT_TRUE(QMetaObject::invokeMethod(&panel, "onAddToQueue", Qt::DirectConnection));
        }
        // Mode 1 creates the file only AFTER enqueueing; mode 2 tests two jobs
        // sharing a path even when that file does not exist yet.
        if (mode != 2) {
            QFile file(path);
            ASSERT_TRUE(file.open(QIODevice::WriteOnly));
            file.write("original export");
        }
        QSignalSpy started(&panel, &ExportPanel::exportStarted);
        bool prompted = false;
        QTimer::singleShot(0, &panel, [&] {
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            EXPECT_NE(box, nullptr);
            if (!box) return;
            prompted = box->windowTitle() == QStringLiteral("Replace existing export?");
            EXPECT_TRUE(box->informativeText().contains(QDir::toNativeSeparators(path)));
            EXPECT_EQ(box->defaultButton(), box->button(QMessageBox::Cancel));
            box->reject();
        });
        ASSERT_TRUE(QMetaObject::invokeMethod(&panel, mode == 0 ? "onStartExport" : "onStartQueue",
                                             Qt::DirectConnection));
        EXPECT_TRUE(prompted);
        EXPECT_EQ(started.count(), 0);
        EXPECT_FALSE(panel.isExporting());
        if (mode != 2) {
            QFile file(path);
            ASSERT_TRUE(file.open(QIODevice::ReadOnly));
            EXPECT_EQ(file.readAll(), QByteArray("original export"));
        } else {
            EXPECT_FALSE(QFileInfo::exists(path));
        }
    }
}

TEST(TierListThumbnailTest, EvictsByBytesAndReleasesOldArtOnInvalidation)
{
    rt::TierListThumbnailCache cache(2 * 16 * 16 * 4);
    QPixmap icon(16, 16);
    icon.fill(Qt::red);
    cache.insert("a", icon);
    cache.insert("b", icon);
    EXPECT_FALSE(cache.lookup("a").isNull());
    cache.insert("c", icon);
    EXPECT_TRUE(cache.lookup("b").isNull());
    EXPECT_LE(cache.bytes(), 2 * 16 * 16 * 4);
    cache.insert("huge", QPixmap(128, 128));
    EXPECT_TRUE(cache.lookup("huge").isNull());
    cache.clear();
    EXPECT_TRUE(cache.lookup("a").isNull());
    icon.fill(Qt::blue);
    cache.insert("a", icon);
    EXPECT_EQ(cache.lookup("a").toImage().pixelColor(0, 0), QColor(Qt::blue));
}

// Stage 12 stop-stress (see tests/core/test_worker_shutdown.cpp): the
// panel's worker starts in the constructor and stops in the destructor.
TEST(ScopesPanelTest, WorkerStopsRightAfterStartAndAfterAFeed)
{
    std::vector<uint8_t> pixels(16 * 16 * 4, 90);
    rt::test::StallGuard guard("ScopesPanel stop");
    for (int i = 0; i < 300; ++i) {
        {
            ScopesPanel panel;
            if (i % 2) panel.feedFrame(pixels.data(), 16, 16);
        }
        guard.tick();
    }
}

TEST(ScopesPanelTest, HiddenAndThrottledFramesDoNotTriggerReadback)
{
    ScopesPanel panel;
    int reads = 0;
    auto display = [&] {
        auto frame = std::make_shared<CachedFrame>();
        frame->width = frame->height = 8;
        frame->stride = 40;
        frame->lazyReadback = [&](std::vector<uint8_t>& pixels) {
            ++reads;
            pixels.assign(8 * 40, 42);
            return true;
        };
        panel.feedDisplayedFrame(frame);
    };
    display();
    EXPECT_EQ(reads, 0);
    panel.show();
    QApplication::processEvents();
    display();
    display();
    EXPECT_EQ(reads, 1);
    panel.setScopeMode(ScopesPanel::Histogram);
    display();
    EXPECT_EQ(reads, 2);
    panel.hide();
    panel.setScopeMode(ScopesPanel::Waveform);
    display();
    EXPECT_EQ(reads, 2);
}

TEST(ScopesPanelTest, BackgroundFeedUsesCapturedModeAndRenderSize)
{
    ScopesPanel panel;
    panel.resize(480, 300);
    panel.setScopeMode(ScopesPanel::Histogram);

    QSignalSpy imageSpy(&panel, &ScopesPanel::scopeImageReady);
    std::vector<uint8_t> pixels(64 * 48 * 4, 128);
    std::thread feeder([&] {
        panel.feedFrame(pixels.data(), 64, 48);
    });
    feeder.join();

    ASSERT_TRUE(imageSpy.wait(3000));
    const QList<QVariant> arguments = imageSpy.takeFirst();
    ASSERT_EQ(arguments.size(), 2);
    const QImage image = qvariant_cast<QImage>(arguments.at(0));
    EXPECT_EQ(image.size(), QSize(480, 300));
    EXPECT_GT(arguments.at(1).toULongLong(), 0u);
    EXPECT_EQ(panel.scopeMode(), ScopesPanel::Histogram);
}

TEST(ScopesPanelTest, ConcurrentFeedsAndConfigurationChangesRemainUsable)
{
    ScopesPanel panel;
    QSignalSpy imageSpy(&panel, &ScopesPanel::scopeImageReady);
    std::vector<uint8_t> pixels(96 * 54 * 4, 96);

    std::thread first([&] { panel.feedFrame(pixels.data(), 96, 54); });
    std::thread second([&] { panel.feedFrame(pixels.data(), 96, 54); });
    panel.resize(640, 360);
    panel.setScopeMode(ScopesPanel::Vectorscope);
    first.join();
    second.join();

    QTest::qWait(75);
    imageSpy.clear();
    panel.feedFrame(pixels.data(), 96, 54);
    ASSERT_TRUE(imageSpy.wait(3000));
    const QImage image = qvariant_cast<QImage>(imageSpy.takeFirst().at(0));
    EXPECT_EQ(image.size(), QSize(640, 360));
    EXPECT_EQ(panel.scopeMode(), ScopesPanel::Vectorscope);
}

// ═════════════════════════════════════════════════════════════════════════════
//  MiniTimeline tests
// ═════════════════════════════════════════════════════════════════════════════

class MiniTimelineTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        mt = std::make_unique<MiniTimeline>();
        // Give it a known width for predictable coordinate mapping.
        // Derive from kMarginH so a margin change can't silently rot
        // the coordinate expectations below: barWidth is always 400.
        mt->resize(400 + 2 * MiniTimeline::kMarginH, MiniTimeline::kBarHeight);
    }

    std::unique_ptr<MiniTimeline> mt;
};

TEST_F(MiniTimelineTest, DefaultState)
{
    EXPECT_EQ(mt->duration(), 0);
    EXPECT_EQ(mt->playhead(), 0);
    EXPECT_EQ(mt->inPoint(), -1);
    EXPECT_EQ(mt->outPoint(), -1);
    EXPECT_FALSE(mt->hasInPoint());
    EXPECT_FALSE(mt->hasOutPoint());
    EXPECT_DOUBLE_EQ(mt->frameRate(), 24.0);
}

TEST_F(MiniTimelineTest, SetDuration)
{
    mt->setDuration(48000);  // 1 second
    EXPECT_EQ(mt->duration(), 48000);

    // Negative duration clamped to 0
    mt->setDuration(-100);
    EXPECT_EQ(mt->duration(), 0);
}

TEST_F(MiniTimelineTest, SetPlayhead)
{
    mt->setDuration(48000);
    mt->setPlayhead(24000);
    EXPECT_EQ(mt->playhead(), 24000);

    // Clamped to duration
    mt->setPlayhead(96000);
    EXPECT_EQ(mt->playhead(), 48000);

    // Clamped to 0
    mt->setPlayhead(-100);
    EXPECT_EQ(mt->playhead(), 0);
}

TEST_F(MiniTimelineTest, ClampTick)
{
    mt->setDuration(48000);
    EXPECT_EQ(mt->clampTick(-100), 0);
    EXPECT_EQ(mt->clampTick(0), 0);
    EXPECT_EQ(mt->clampTick(24000), 24000);
    EXPECT_EQ(mt->clampTick(48000), 48000);
    EXPECT_EQ(mt->clampTick(96000), 48000);
}

TEST_F(MiniTimelineTest, ClampTickZeroDuration)
{
    mt->setDuration(0);
    EXPECT_EQ(mt->clampTick(-100), 0);
    EXPECT_EQ(mt->clampTick(0), 0);
    EXPECT_EQ(mt->clampTick(100), 0);
}

TEST_F(MiniTimelineTest, PositionToTick)
{
    mt->setDuration(48000);  // 1 second, barWidth=400
    const double m = MiniTimeline::kMarginH;

    // Left edge (x = margin) → tick 0
    EXPECT_EQ(mt->positionToTick(m), 0);

    // Right edge (margin + barWidth) → tick 48000
    EXPECT_EQ(mt->positionToTick(m + 400.0), 48000);

    // Middle → tick 24000
    EXPECT_EQ(mt->positionToTick(m + 200.0), 24000);

    // Before left edge → clamped to 0
    EXPECT_EQ(mt->positionToTick(-10.0), 0);

    // After right edge → clamped to 48000
    EXPECT_EQ(mt->positionToTick(m + 500.0), 48000);
}

TEST_F(MiniTimelineTest, TickToPosition)
{
    mt->setDuration(48000);  // barWidth=400
    const double m = MiniTimeline::kMarginH;

    // Tick 0 → left edge
    EXPECT_DOUBLE_EQ(mt->tickToPosition(0), m);

    // Tick 48000 → right edge
    EXPECT_DOUBLE_EQ(mt->tickToPosition(48000), m + 400.0);

    // Tick 24000 → middle
    EXPECT_DOUBLE_EQ(mt->tickToPosition(24000), m + 200.0);
}

TEST_F(MiniTimelineTest, PositionToTickRoundtrip)
{
    mt->setDuration(96000);

    for (int64_t tick = 0; tick <= 96000; tick += 4800)
    {
        double pos = mt->tickToPosition(tick);
        int64_t recovered = mt->positionToTick(pos);
        // Allow 1 tick tolerance due to integer rounding
        EXPECT_NEAR(recovered, tick, 1) << "Roundtrip failed for tick=" << tick;
    }
}

TEST_F(MiniTimelineTest, InOutPoints)
{
    mt->setDuration(48000);

    mt->setInPoint(10000);
    EXPECT_TRUE(mt->hasInPoint());
    EXPECT_EQ(mt->inPoint(), 10000);

    mt->setOutPoint(40000);
    EXPECT_TRUE(mt->hasOutPoint());
    EXPECT_EQ(mt->outPoint(), 40000);

    // Negative input means "not set" (the -1 sentinel) — the widget
    // deliberately does NOT clamp negatives to 0 (see setInPoint).
    mt->setInPoint(-100);
    EXPECT_EQ(mt->inPoint(), -1);
    EXPECT_FALSE(mt->hasInPoint());

    // Positive overshoot IS clamped to the duration.
    mt->setOutPoint(99000);
    EXPECT_EQ(mt->outPoint(), 48000);
}

TEST_F(MiniTimelineTest, ClearInOutPoints)
{
    mt->setDuration(48000);
    mt->setInPoint(10000);
    mt->setOutPoint(40000);

    mt->clearInOutPoints();
    EXPECT_FALSE(mt->hasInPoint());
    EXPECT_FALSE(mt->hasOutPoint());
    EXPECT_EQ(mt->inPoint(), -1);
    EXPECT_EQ(mt->outPoint(), -1);
}

TEST_F(MiniTimelineTest, SelectedDuration)
{
    mt->setDuration(48000);

    // No in/out → full duration
    EXPECT_EQ(mt->selectedDuration(), 48000);

    // With in/out
    mt->setInPoint(10000);
    mt->setOutPoint(40000);
    EXPECT_EQ(mt->selectedDuration(), 30000);

    // In > Out → returns full duration
    mt->setInPoint(40000);
    mt->setOutPoint(10000);
    EXPECT_EQ(mt->selectedDuration(), 48000);
}

TEST_F(MiniTimelineTest, FrameRate)
{
    mt->setFrameRate(30.0);
    EXPECT_DOUBLE_EQ(mt->frameRate(), 30.0);

    mt->setFrameRate(60.0);
    EXPECT_DOUBLE_EQ(mt->frameRate(), 60.0);

    // Invalid FPS → default to 24
    mt->setFrameRate(0.0);
    EXPECT_DOUBLE_EQ(mt->frameRate(), 24.0);

    mt->setFrameRate(-10.0);
    EXPECT_DOUBLE_EQ(mt->frameRate(), 24.0);
}

TEST_F(MiniTimelineTest, ZeroDurationMapping)
{
    mt->setDuration(0);

    // positionToTick should return 0 for any position
    EXPECT_EQ(mt->positionToTick(0.0), 0);
    EXPECT_EQ(mt->positionToTick(200.0), 0);

    // tickToPosition should return margin for any tick
    EXPECT_DOUBLE_EQ(mt->tickToPosition(0), MiniTimeline::kMarginH);
    EXPECT_DOUBLE_EQ(mt->tickToPosition(48000), MiniTimeline::kMarginH);
}

TEST_F(MiniTimelineTest, SizeHints)
{
    QSize sh = mt->sizeHint();
    EXPECT_GE(sh.width(), 100);
    EXPECT_EQ(sh.height(), MiniTimeline::kBarHeight);

    QSize msh = mt->minimumSizeHint();
    EXPECT_GE(msh.width(), 100);
    EXPECT_EQ(msh.height(), MiniTimeline::kBarHeight);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Viewport tests
// ═════════════════════════════════════════════════════════════════════════════

class ViewportTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        vp = std::make_unique<Viewport>();
        vp->resize(640, 360);
    }

    std::unique_ptr<Viewport> vp;
};

TEST_F(ViewportTest, DefaultState)
{
    EXPECT_FALSE(vp->hasFrame());
    EXPECT_EQ(vp->frameWidth(), 0u);
    EXPECT_EQ(vp->frameHeight(), 0u);
    EXPECT_EQ(vp->fitMode(), ViewportFitMode::Fit);
    EXPECT_FALSE(vp->safeAreasVisible());
}

TEST_F(ViewportTest, SoftwareTransformCursorsFollowTheDisplayedBox)
{
    std::vector<uint8_t> pixels(640 * 360 * 4, 128);
    vp->displayRaw(pixels.data(), 640, 360);
    vp->setMouseTracking(true);
    TransformOverlayInfo info;
    info.visible = true;
    info.srcW = 640;
    info.srcH = 360;
    info.useContentRect = true;
    info.contentCanvasW = 640;
    info.contentCanvasH = 360;
    info.contentL = 160;
    info.contentR = 480;
    info.contentT = 90;
    info.contentB = 270;
    vp->setTransformOverlay(info);
    auto hover = [&](QPointF pos) {
        QMouseEvent event(QEvent::MouseMove, pos, pos, pos, Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(vp.get(), &event);
        return vp->cursor();
    };
    for (auto mode : {ViewportFitMode::Fit, ViewportFitMode::Actual}) {
        vp->setFitMode(mode);
        // Fit reserves a margin around the image. Hover relative to the
        // displayed corners rather than assuming a 1:1 pixel mapping.
        const auto left = vp->frameToWidget({160, 90});
        const auto right = vp->frameToWidget({480, 90});
        EXPECT_EQ(hover({320, 180}).shape(), Qt::SizeAllCursor);
        EXPECT_EQ(hover(left + QPointF(-5, -5)).shape(), Qt::SizeFDiagCursor);
        EXPECT_EQ(hover(right + QPointF(5, -5)).shape(), Qt::SizeBDiagCursor);
        EXPECT_EQ(hover(left + QPointF(-30, -25)),
                  ToolCursors::get(ToolCursors::Kind::Rotate, vp->devicePixelRatioF()));
    }
    vp->clearTransformOverlay();
    EXPECT_EQ(vp->cursor().shape(), Qt::ArrowCursor);
}

TEST_F(ViewportTest, DisplayRawFrame)
{
    // Create a 4x4 BGRA test frame
    std::vector<uint8_t> pixels(4 * 4 * 4, 128);
    vp->displayRaw(pixels.data(), 4, 4);

    EXPECT_TRUE(vp->hasFrame());
    EXPECT_EQ(vp->frameWidth(), 4u);
    EXPECT_EQ(vp->frameHeight(), 4u);
}

TEST_F(ViewportTest, DisplayCachedFrame)
{
    auto frame = std::make_shared<CachedFrame>();
    frame->width  = 8;
    frame->height = 6;
    frame->stride = 8 * 4;
    frame->pixels.resize(8 * 6 * 4, 200);

    vp->displayFrame(frame);

    EXPECT_TRUE(vp->hasFrame());
    EXPECT_EQ(vp->frameWidth(), 8u);
    EXPECT_EQ(vp->frameHeight(), 6u);
}

TEST_F(ViewportTest, ClearFrame)
{
    // Display a frame first
    std::vector<uint8_t> pixels(4 * 4 * 4, 128);
    vp->displayRaw(pixels.data(), 4, 4);
    EXPECT_TRUE(vp->hasFrame());

    // Clear
    vp->clearFrame();
    EXPECT_FALSE(vp->hasFrame());
    EXPECT_EQ(vp->frameWidth(), 0u);
    EXPECT_EQ(vp->frameHeight(), 0u);
}

TEST_F(ViewportTest, DisplayEmptyFrame)
{
    vp->displayFrame(std::make_shared<CachedFrame>());
    EXPECT_FALSE(vp->hasFrame());
}

TEST_F(ViewportTest, DisplayNullData)
{
    vp->displayRaw(nullptr, 100, 100);
    EXPECT_FALSE(vp->hasFrame());
}

TEST_F(ViewportTest, FitModeSwitch)
{
    vp->setFitMode(ViewportFitMode::Fill);
    EXPECT_EQ(vp->fitMode(), ViewportFitMode::Fill);

    vp->setFitMode(ViewportFitMode::Actual);
    EXPECT_EQ(vp->fitMode(), ViewportFitMode::Actual);

    vp->setFitMode(ViewportFitMode::Fit);
    EXPECT_EQ(vp->fitMode(), ViewportFitMode::Fit);
}

// Fit mode reserves a 5% margin on EVERY side (kFitPadding = 0.90 in
// Viewport.cpp) so the frame never touches the monitor edges — matching
// Premiere's monitor styling.  The expectations below bake that in.
TEST_F(ViewportTest, FrameRectFitMode)
{
    constexpr double kFitPadding = 0.90;  // mirrors Viewport.cpp Fit mode

    // 640x360 widget, 1920x1080 frame (same aspect ratio 16:9)
    std::vector<uint8_t> pixels(1920 * 1080 * 4, 100);
    vp->displayRaw(pixels.data(), 1920, 1080);

    vp->setFitMode(ViewportFitMode::Fit);
    QRectF fr = vp->frameRect();

    // Aspect matches the widget, so the frame fills the padded box:
    // 640*0.9 = 576 wide, 360*0.9 = 324 tall, centered.
    EXPECT_NEAR(fr.width(), 640.0 * kFitPadding, 1.0);
    EXPECT_NEAR(fr.height(), 360.0 * kFitPadding, 1.0);
    EXPECT_NEAR(fr.x(), (640.0 - 640.0 * kFitPadding) / 2.0, 1.0);
    EXPECT_NEAR(fr.y(), (360.0 - 360.0 * kFitPadding) / 2.0, 1.0);
}

TEST_F(ViewportTest, FrameRectFitModeLetterbox)
{
    constexpr double kFitPadding = 0.90;  // mirrors Viewport.cpp Fit mode
    vp->resize(640, 640);  // Square widget

    // 1920x1080 frame in square widget → letterbox (horizontal bars).
    std::vector<uint8_t> pixels(1920 * 1080 * 4, 100);
    vp->displayRaw(pixels.data(), 1920, 1080);

    vp->setFitMode(ViewportFitMode::Fit);
    QRectF fr = vp->frameRect();

    // Width limited: 640*0.9 = 576, height = 576 * (1080/1920) = 324.
    EXPECT_NEAR(fr.width(), 640.0 * kFitPadding, 1.0);
    EXPECT_NEAR(fr.height(), 640.0 * kFitPadding * (1080.0 / 1920.0), 1.0);
    // Centered vertically: y = (640 - 324) / 2 = 158
    EXPECT_NEAR(fr.y(), (640.0 - 640.0 * kFitPadding * (1080.0 / 1920.0)) / 2.0, 1.0);
}

TEST_F(ViewportTest, FrameRectFitModePillarbox)
{
    vp->resize(640, 640);  // Square widget

    // 1080x1920 frame in square widget → pillarbox (vertical bars)
    std::vector<uint8_t> pixels(1080 * 1920 * 4, 100);
    vp->displayRaw(pixels.data(), 1080, 1920);

    vp->setFitMode(ViewportFitMode::Fit);
    QRectF fr = vp->frameRect();

    // Height limited: 640*0.9 = 576, width = 576 * (1080/1920) = 324.
    constexpr double kFitPadding = 0.90;  // mirrors Viewport.cpp Fit mode
    EXPECT_NEAR(fr.height(), 640.0 * kFitPadding, 1.0);
    EXPECT_NEAR(fr.width(), 640.0 * kFitPadding * (1080.0 / 1920.0), 1.0);
    // Centered horizontally: x = (640 - 324) / 2 = 158
    EXPECT_NEAR(fr.x(), (640.0 - 640.0 * kFitPadding * (1080.0 / 1920.0)) / 2.0, 1.0);
}

TEST_F(ViewportTest, FrameRectFillMode)
{
    vp->resize(640, 640);  // Square widget

    // 1920x1080 frame in square widget with Fill → should more than fill
    std::vector<uint8_t> pixels(1920 * 1080 * 4, 100);
    vp->displayRaw(pixels.data(), 1920, 1080);

    vp->setFitMode(ViewportFitMode::Fill);
    QRectF fr = vp->frameRect();

    // Height fills 640, width = 640 * (1920/1080) ≈ 1137.8
    EXPECT_NEAR(fr.height(), 640.0, 1.0);
    EXPECT_GT(fr.width(), 640.0);
}

TEST_F(ViewportTest, FrameRectActualMode)
{
    vp->resize(640, 360);

    std::vector<uint8_t> pixels(320 * 240 * 4, 100);
    vp->displayRaw(pixels.data(), 320, 240);

    vp->setFitMode(ViewportFitMode::Actual);
    QRectF fr = vp->frameRect();

    // Frame should be at 1:1 pixel size, centered
    EXPECT_NEAR(fr.width(), 320.0, 0.1);
    EXPECT_NEAR(fr.height(), 240.0, 0.1);
    EXPECT_NEAR(fr.x(), (640.0 - 320.0) / 2.0, 0.1);
    EXPECT_NEAR(fr.y(), (360.0 - 240.0) / 2.0, 0.1);
}

TEST_F(ViewportTest, CoordinateMappingNoFrame)
{
    QPointF fp = vp->widgetToFrame(QPointF(100, 100));
    EXPECT_LT(fp.x(), 0);  // Should return (-1,-1)
    EXPECT_LT(fp.y(), 0);
}

TEST_F(ViewportTest, CoordinateMappingWithFrame)
{
    vp->resize(640, 360);

    // 640x360 frame in 640x360 widget → perfect fit
    std::vector<uint8_t> pixels(640 * 360 * 4, 100);
    vp->displayRaw(pixels.data(), 640, 360);

    vp->setFitMode(ViewportFitMode::Fit);

    // Center of widget → center of frame
    QPointF fp = vp->widgetToFrame(QPointF(320, 180));
    EXPECT_NEAR(fp.x(), 320.0, 2.0);
    EXPECT_NEAR(fp.y(), 180.0, 2.0);

    // Top-left → (0,0) in frame
    QPointF tl = vp->widgetToFrame(QPointF(0, 0));
    EXPECT_NEAR(tl.x(), 0.0, 2.0);
    EXPECT_NEAR(tl.y(), 0.0, 2.0);
}

TEST_F(ViewportTest, CoordinateRoundtrip)
{
    vp->resize(640, 360);

    std::vector<uint8_t> pixels(1920 * 1080 * 4, 100);
    vp->displayRaw(pixels.data(), 1920, 1080);

    vp->setFitMode(ViewportFitMode::Fit);

    QPointF framePos(960.0, 540.0);  // Center of frame
    QPointF widgetPos = vp->frameToWidget(framePos);
    QPointF recovered = vp->widgetToFrame(widgetPos);

    EXPECT_NEAR(recovered.x(), framePos.x(), 2.0);
    EXPECT_NEAR(recovered.y(), framePos.y(), 2.0);
}

TEST_F(ViewportTest, SafeAreas)
{
    EXPECT_FALSE(vp->safeAreasVisible());
    vp->setSafeAreasVisible(true);
    EXPECT_TRUE(vp->safeAreasVisible());
    vp->setSafeAreasVisible(false);
    EXPECT_FALSE(vp->safeAreasVisible());
}

TEST_F(ViewportTest, SizeHints)
{
    QSize sh = vp->sizeHint();
    EXPECT_GE(sh.width(), 160);
    EXPECT_GE(sh.height(), 90);

    QSize msh = vp->minimumSizeHint();
    EXPECT_EQ(msh.width(), 160);
    EXPECT_EQ(msh.height(), 90);
}

TEST_F(ViewportTest, FrameRectEmptyWhenNoFrame)
{
    QRectF fr = vp->frameRect();
    EXPECT_TRUE(fr.isEmpty() || fr.isNull());
}

TEST_F(ViewportTest, OverlayText)
{
    // Should not crash, overlay text is purely visual
    vp->setOverlayText(QStringLiteral("00:00:01:00"));
    // No assertion needed — just verify no crash
}

TEST_F(ViewportTest, DisplayWithCustomStride)
{
    // Stride > width * 4 (padding at end of each row)
    uint32_t w = 10, h = 10;
    uint32_t stride = 48; // 10*4=40, plus 8 padding
    std::vector<uint8_t> pixels(stride * h, 128);
    vp->displayRaw(pixels.data(), w, h, stride);

    EXPECT_TRUE(vp->hasFrame());
    EXPECT_EQ(vp->frameWidth(), 10u);
    EXPECT_EQ(vp->frameHeight(), 10u);
}

// ═════════════════════════════════════════════════════════════════════════════
//  SourceMonitor tests
// ═════════════════════════════════════════════════════════════════════════════

class SourceMonitorTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        sm = std::make_unique<SourceMonitor>();
    }

    std::unique_ptr<SourceMonitor> sm;
};

TEST_F(SourceMonitorTest, DefaultState)
{
    EXPECT_FALSE(sm->hasClip());
    EXPECT_EQ(sm->mediaHandle(), 0u);
    EXPECT_EQ(sm->currentTick(), 0);
    EXPECT_FALSE(sm->hasInPoint());
    EXPECT_FALSE(sm->hasOutPoint());
    EXPECT_EQ(sm->frameCount(), 0);
    EXPECT_EQ(sm->clipDuration(), 0);
}

TEST_F(SourceMonitorTest, ControllerExists)
{
    EXPECT_NE(sm->controller(), nullptr);
}

TEST_F(SourceMonitorTest, SourceRegionDefault)
{
    auto region = sm->sourceRegion();
    EXPECT_EQ(region.mediaHandle, 0u);
    EXPECT_EQ(region.sourceIn, 0);
    EXPECT_EQ(region.sourceOut, 0);
    EXPECT_EQ(region.duration, 0);
}

TEST_F(SourceMonitorTest, ClearClipResets)
{
    sm->clearClip();
    EXPECT_FALSE(sm->hasClip());
    EXPECT_EQ(sm->mediaHandle(), 0u);
    EXPECT_EQ(sm->frameCount(), 0);
    EXPECT_EQ(sm->clipDuration(), 0);
}

TEST_F(SourceMonitorTest, LoadClipNullPool)
{
    sm->loadClip(1, nullptr);
    EXPECT_FALSE(sm->hasClip());
}

TEST_F(SourceMonitorTest, PlayImmediatelyAfterScrubUsesLatestTarget)
{
    sm->loadSequence(0, QStringLiteral("Scrub resume"), 480000, 30.0,
                     1920, 1080,
                     [](int64_t, uint32_t, uint32_t, bool, ResolutionTier, bool)
                         -> SourceMonitor::PictureJob { return {}; });
    auto* ruler = sm->findChild<MiniTimeline*>();
    ASSERT_NE(ruler, nullptr);
    ruler->scrubbed(240000);
    // No event-loop/timer delivery between the gesture and Play.
    EXPECT_EQ(sm->controller()->currentTick(), 240000);
    sm->controller()->play();
    ASSERT_TRUE(QMetaObject::invokeMethod(sm.get(), "onPollTimer", Qt::DirectConnection));
    EXPECT_GE(sm->controller()->currentTick(), 240000);
    EXPECT_DOUBLE_EQ(sm->controller()->shuttleSpeed(), 1.0);
    sm->controller()->pause();
}

TEST_F(SourceMonitorTest, SizeHint)
{
    QSize sh = sm->sizeHint();
    EXPECT_GE(sh.width(), 200);
    EXPECT_GE(sh.height(), 200);
}

TEST_F(SourceMonitorTest, FullSequencePreviewRequestsFullCanvasAndTier)
{
    sm->setPlaybackResolutionIndex(0);

    uint32_t capturedW = 0;
    uint32_t capturedH = 0;
    ResolutionTier capturedTier = ResolutionTier::Quarter;
    bool capturedScrub = true;
    bool capturedStill = false;

    sm->loadSequence(
        0, QStringLiteral("1080p sequence"), 48000, 30.0,
        1920, 1080,
        [&](int64_t, uint32_t w, uint32_t h, bool scrub,
            ResolutionTier tier, bool still) -> SourceMonitor::PictureJob {
            capturedW = w;
            capturedH = h;
            capturedTier = tier;
            capturedScrub = scrub;
            capturedStill = still;
            return {};
        });

    EXPECT_EQ(capturedW, 1920u);
    EXPECT_EQ(capturedH, 1080u);
    EXPECT_EQ(capturedTier, ResolutionTier::Full);
    EXPECT_FALSE(capturedScrub);
    EXPECT_TRUE(capturedStill);
}

TEST_F(SourceMonitorTest, SequencePicturesAreDrawnBesideTheWindow)
{
    std::promise<void> gate;
    const auto opened = gate.get_future().share();
    std::atomic<int> started{0};
    std::atomic<int> tries{0};
    std::vector<int64_t> drawn;   // the monitor's thread; read after finishDrawing()
    std::set<std::thread::id> threads;
    const auto provider = [&](int64_t tick, uint32_t w, uint32_t h, bool, ResolutionTier, bool) {
        return [&, opened, tick, w, h] {
            ++started;
            opened.wait();
            drawn.push_back(tick);
            threads.insert(std::this_thread::get_id());
            auto frame = std::make_shared<CachedFrame>();
            frame->width = w;
            frame->height = h;
            frame->pixels.assign(size_t{w} * h * 4, 128);
            // The media of the last position is late, as heavy footage is.
            const bool complete = tick != 240000 || ++tries > 120;
            return SourceMonitor::Picture{frame, complete};
        };
    };
    auto* viewport = sm->findChild<Viewport*>();
    ASSERT_NE(viewport, nullptr);
    sm->setPlaybackResolutionIndex(3);
    sm->loadSequence(0, QStringLiteral("Heavy"), 480000, 30.0, 1920, 1080, provider);
    ASSERT_TRUE(QTest::qWaitFor([&] { return started == 1; }, 5000));
    // Nobody waits while the first is being drawn, and only the newest stays.
    sm->scrubTo(48000);
    sm->scrubTo(96000);
    sm->scrubTo(240000);
    EXPECT_FALSE(viewport->hasFrame());
    gate.set_value();

    // Once asked for again only for a set time, which such media outlasted.
    ASSERT_TRUE(QTest::qWaitFor([&] { return tries > 120; }, 10000));
    EXPECT_TRUE(viewport->hasFrame());
    QTest::qWait(100);   // complete now: no more
    EXPECT_EQ(tries, 121);
    sm->finishDrawing();
    EXPECT_FALSE(threads.contains(std::this_thread::get_id()));
    ASSERT_EQ(drawn.size(), 122u);
    EXPECT_EQ(drawn[0], 0);
    EXPECT_EQ(drawn[1], 240000);
}

#ifdef ROUNDTABLE_HAS_FFMPEG
TEST_F(SourceMonitorTest, AJumpInAParkedFileShowsTheNewPictureAtFullSize)
{
    const auto path = std::filesystem::temp_directory_path() / "rt_source_monitor_jump.mp4";
    if (!rt_test::writeIndexedVideo(path.string()))
        GTEST_SKIP() << "no MPEG-4 encoder in this FFmpeg";
    MediaPool pool(std::make_shared<FrameCache>(64ull * 1024 * 1024));
    const uint64_t handle = pool.open(path);
    ASSERT_NE(handle, 0u);
    auto* viewport = sm->findChild<Viewport*>();
    auto* ruler = sm->findChild<MiniTimeline*>();
    ASSERT_TRUE(viewport && ruler);
    viewport->resize(rt_test::kW, rt_test::kH);
    // The frame on screen, from its stripes; -1 unless it is at full size.
    const auto shown = [&] {
        if (viewport->frameWidth() != static_cast<uint32_t>(rt_test::kW)) return -1;
        const QImage picture = viewport->grab().toImage();
        const QRectF rect = viewport->frameRect();
        int index = 0;
        for (int bit = 0; bit < rt_test::kBits; ++bit) {
            const QPointF at(rect.left() + rect.width() * (bit + 0.5) / rt_test::kBits, rect.center().y());
            const qreal ratio = picture.devicePixelRatio();
            if (qGreen(picture.pixel((at * ratio).toPoint())) > 128) index |= 1 << bit;
        }
        return index;
    };
    const auto tickOf = [](int64_t frame) { return frame * 48000 / rt_test::kFps; };

    sm->setPlaybackResolutionIndex(0);
    sm->loadClip(handle, &pool);
    ASSERT_TRUE(QTest::qWaitFor([&] { return shown() == 0; }, 5000));
    QTest::qWait(100);   // nothing left to ask for: the poll timer has stopped
    sm->scrubToFrame(100);
    EXPECT_TRUE(QTest::qWaitFor([&] { return shown() == 100; }, 5000)) << shown();
    ruler->scrubbed(tickOf(20));   // a drag shows small pictures; then it rests
    ruler->scrubbed(tickOf(55));
    EXPECT_TRUE(QTest::qWaitFor([&] { return shown() == 55; }, 5000)) << shown();

    sm.reset();
    std::error_code ec;
    std::filesystem::remove(path, ec);
}
#endif

// ── Premiere's monitor layout (see MonitorUiKit.h) ──────────────────────────

namespace {

using B = TransportButton;

/// The button-row icons of a monitor, left to right.
std::vector<int> buttonRowIcons(QWidget* monitor)
{
    std::vector<int> icons;
    auto* row = monitor->findChild<QWidget*>(QStringLiteral("MonitorButtonRow"));
    if (!row || !row->layout()) return icons;
    for (int i = 0; i < row->layout()->count(); ++i)
        if (auto* b = dynamic_cast<TransportButton*>(row->layout()->itemAt(i)->widget()))
            icons.push_back(b->transportIcon());
    return icons;
}

TransportButton* monitorButton(QWidget* monitor, TransportButton::Icon icon)
{
    for (auto* w : monitor->findChildren<QPushButton*>())
        if (auto* b = dynamic_cast<TransportButton*>(w); b && b->transportIcon() == icon)
            return b;
    return nullptr;
}

/// Under the picture: info row, then the ruler, then the button row.
void expectPremiereRowOrder(QWidget* monitor)
{
    auto* layout = monitor->layout();
    ASSERT_NE(layout, nullptr);
    const int info = layout->indexOf(monitor->findChild<QWidget*>(QStringLiteral("MonitorInfoRow")));
    const int ruler = layout->indexOf(monitor->findChild<MiniTimeline*>());
    const int buttons = layout->indexOf(monitor->findChild<QWidget*>(QStringLiteral("MonitorButtonRow")));
    EXPECT_GE(info, 0);
    EXPECT_EQ(ruler, info + 1);
    EXPECT_EQ(buttons, ruler + 1);
}

/// The info row's widgets, left to right.
std::vector<QWidget*> infoRowWidgets(QWidget* monitor)
{
    std::vector<QWidget*> widgets;
    auto* row = monitor->findChild<QWidget*>(QStringLiteral("MonitorInfoRow"));
    if (!row || !row->layout()) return widgets;
    for (int i = 0; i < row->layout()->count(); ++i)
        if (QWidget* w = row->layout()->itemAt(i)->widget()) widgets.push_back(w);
    return widgets;
}

int indexIn(const std::vector<QWidget*>& widgets, const QWidget* w)
{
    const auto it = std::find(widgets.begin(), widgets.end(), w);
    return it == widgets.end() ? -1 : static_cast<int>(it - widgets.begin());
}

QComboBox* comboStartingWith(QWidget* monitor, const QString& firstItem)
{
    for (auto* c : monitor->findChildren<QComboBox*>())
        if (c->count() > 0 && c->itemText(0) == firstItem) return c;
    return nullptr;
}

/// Info row: timecode, zoom (Fit) ... resolution (Full), wrench, duration.
void expectPremiereInfoRow(QWidget* monitor)
{
    const auto widgets = infoRowWidgets(monitor);
    const int fit = indexIn(widgets, comboStartingWith(monitor, QStringLiteral("Fit")));
    const int full = indexIn(widgets, comboStartingWith(monitor, QStringLiteral("Full")));
    const int wrench = indexIn(widgets, monitorButton(monitor, B::Settings));
    ASSERT_GE(fit, 1);   // the playhead timecode comes first
    EXPECT_GT(full, fit);
    EXPECT_EQ(wrench, full + 1);
    EXPECT_EQ(static_cast<int>(widgets.size()) - 1, wrench + 1);   // duration last
}

SourceMonitor::PictureJob noFrame(int64_t, uint32_t, uint32_t, bool, ResolutionTier, bool)
{
    return {};
}

} // namespace

TEST_F(SourceMonitorTest, ControlsAreLaidOutLikePremiere)
{
    expectPremiereRowOrder(sm.get());
    expectPremiereInfoRow(sm.get());
    const std::vector<int> expected = {B::AddMarker, B::MarkIn, B::MarkOut,
                                       B::GoToIn, B::StepBack, B::Play, B::StepForward, B::GoToOut,
                                       B::Screenshot, B::Speaker};
    EXPECT_EQ(buttonRowIcons(sm.get()), expected);
}

TEST_F(SourceMonitorTest, TabTitleNamesTheLoadedClip)
{
    QSignalSpy changed(sm.get(), &SourceMonitor::clipChanged);
    EXPECT_EQ(sm->panelTitle(), QStringLiteral("Source Monitor"));

    sm->loadSequence(0, QStringLiteral("Seq A"), 48000, 30.0, 1920, 1080, noFrame);
    EXPECT_EQ(sm->panelTitle(), QStringLiteral("Source: Seq A"));
    EXPECT_TRUE(sm->mediaPath().empty());   // a sequence holds no clip markers

    sm->clearClip();
    EXPECT_EQ(sm->panelTitle(), QStringLiteral("Source Monitor"));
    EXPECT_GE(changed.count(), 2);
}

TEST_F(SourceMonitorTest, AddMarkerNeedsAMediaFile)
{
    QSignalSpy add(sm.get(), &SourceMonitor::addMarkerRequested);
    sm->requestAddMarker();   // nothing loaded
    sm->loadSequence(0, QStringLiteral("Seq A"), 48000, 30.0, 1920, 1080, noFrame);
    sm->requestAddMarker();   // a sequence, not a file
    EXPECT_EQ(add.count(), 0);
}

TEST_F(SourceMonitorTest, PlayButtonShowsStopWhilePlaying)
{
    sm->loadSequence(0, QStringLiteral("Seq A"), 480000, 30.0, 1920, 1080, noFrame);
    auto* play = monitorButton(sm.get(), B::Play);
    ASSERT_NE(play, nullptr);
    sm->controller()->play();
    EXPECT_EQ(play->transportIcon(), B::Stop);
    sm->controller()->pause();
    EXPECT_EQ(play->transportIcon(), B::Play);
}

TEST_F(SourceMonitorTest, MuteButtonMutesTheSourceMonitor)
{
    auto* mute = monitorButton(sm.get(), B::Speaker);
    ASSERT_NE(mute, nullptr);
    ASSERT_TRUE(mute->isCheckable());
    mute->click();
    EXPECT_TRUE(sm->isMuted());
    sm->setMuted(false);
    EXPECT_FALSE(mute->isChecked());
}

TEST_F(SourceMonitorTest, WrenchMenuHoldsLoopAndSafeMargins)
{
    auto* wrench = monitorButton(sm.get(), B::Settings);
    ASSERT_NE(wrench, nullptr);
    ASSERT_NE(wrench->menu(), nullptr);
    QStringList names;
    for (QAction* a : wrench->menu()->actions()) names << a->text();
    EXPECT_EQ(names, (QStringList{QStringLiteral("Loop"), QStringLiteral("Safe Margins")}));

    wrench->menu()->actions().at(0)->trigger();
    EXPECT_TRUE(sm->controller()->isLoopEnabled());
}

TEST_F(SourceMonitorTest, ButtonTooltipsShowTheUsersCurrentKeys)
{
    ShortcutManager shortcuts;
    shortcuts.registerNLEDefaults();
    sm->setShortcutManager(&shortcuts);

    // I is a fixed key; Go to In is rebindable and follows the binding.
    auto* markIn = monitorButton(sm.get(), B::MarkIn);
    auto* goToIn = monitorButton(sm.get(), B::GoToIn);
    ASSERT_NE(markIn, nullptr);
    ASSERT_NE(goToIn, nullptr);
    EXPECT_EQ(markIn->toolTip(), QStringLiteral("Mark In (I)"));
    const QString key = shortcuts.action(QString::fromLatin1(ShortcutManager::kGoIn))
                            ->currentKey.toString(QKeySequence::NativeText);
    EXPECT_EQ(goToIn->toolTip(), QStringLiteral("Go to In (%1)").arg(key));

    const QKeySequence rebound(Qt::CTRL | Qt::ALT | Qt::Key_F12);
    shortcuts.setShortcut(QString::fromLatin1(ShortcutManager::kGoIn), rebound);
    EXPECT_EQ(goToIn->toolTip(), QStringLiteral("Go to In (%1)")
                                     .arg(rebound.toString(QKeySequence::NativeText)));
}

// ═════════════════════════════════════════════════════════════════════════════
//  ProgramMonitor tests
// ═════════════════════════════════════════════════════════════════════════════

class ProgramMonitorTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        pm = std::make_unique<ProgramMonitor>();
    }

    /// Runs `fn` when the scope exits, early ASSERT returns included.
    struct ScopeExit
    {
        std::function<void()> fn;
        ~ScopeExit() { if (fn) fn(); }
    };

    /// The monitor outlives the test body, but its producer thread calls
    /// callbacks that capture the body's locals, and it keeps pointers to
    /// the body's controller/timeline. Declare this after those locals so
    /// the monitor is destroyed while they still exist.
    ScopeExit destroyMonitorOnExit() { return {[this] { pm.reset(); }}; }

    std::unique_ptr<ProgramMonitor> pm;
};

TEST_F(ProgramMonitorTest, ControlsAreLaidOutLikePremiere)
{
    expectPremiereRowOrder(pm.get());
    expectPremiereInfoRow(pm.get());
    const std::vector<int> expected = {B::AddMarker, B::MarkIn, B::MarkOut,
                                       B::GoToIn, B::StepBack, B::Play, B::StepForward, B::GoToOut,
                                       B::Lift, B::Extract, B::Screenshot};
    EXPECT_EQ(buttonRowIcons(pm.get()), expected);
}

TEST_F(ProgramMonitorTest, EditButtonsAskTheWorkspace)
{
    QSignalSpy marker(pm.get(), &ProgramMonitor::addMarkerRequested);
    QSignalSpy in(pm.get(), &ProgramMonitor::inPointRequested);
    QSignalSpy out(pm.get(), &ProgramMonitor::outPointRequested);
    QSignalSpy lift(pm.get(), &ProgramMonitor::liftRequested);
    QSignalSpy extract(pm.get(), &ProgramMonitor::extractRequested);
    QSignalSpy frame(pm.get(), &ProgramMonitor::exportFrameRequested);
    for (auto icon : {B::AddMarker, B::MarkIn, B::MarkOut, B::Lift, B::Extract, B::Screenshot}) {
        auto* button = monitorButton(pm.get(), icon);
        ASSERT_NE(button, nullptr) << icon;
        button->click();
    }
    EXPECT_EQ(marker.count(), 1);
    EXPECT_EQ(in.count(), 1);
    EXPECT_EQ(out.count(), 1);
    EXPECT_EQ(lift.count(), 1);
    EXPECT_EQ(extract.count(), 1);
    EXPECT_EQ(frame.count(), 1);
}

TEST_F(ProgramMonitorTest, DefaultState)
{
    EXPECT_EQ(pm->controller(), nullptr);
    EXPECT_EQ(pm->timeline(), nullptr);
    EXPECT_EQ(pm->outputWidth(), 1920u);
    EXPECT_EQ(pm->outputHeight(), 1080u);
}

TEST_F(ProgramMonitorTest, SetOutputResolution)
{
    pm->setOutputResolution(3840, 2160);
    EXPECT_EQ(pm->outputWidth(), 3840u);
    EXPECT_EQ(pm->outputHeight(), 2160u);
}

TEST_F(ProgramMonitorTest, SetController)
{
    PlaybackController ctrl;
    const auto monitorGuard = destroyMonitorOnExit();
    pm->setController(&ctrl);
    EXPECT_EQ(pm->controller(), &ctrl);
}

TEST_F(ProgramMonitorTest, SetTimeline)
{
    Timeline tl;
    const auto monitorGuard = destroyMonitorOnExit();
    pm->setTimeline(&tl);
    EXPECT_EQ(pm->timeline(), &tl);
}

TEST_F(ProgramMonitorTest, ViewportAccess)
{
    EXPECT_NE(pm->viewport(), nullptr);
}

TEST_F(ProgramMonitorTest, MiniTimelineAccess)
{
    EXPECT_NE(pm->miniTimeline(), nullptr);
}

TEST_F(ProgramMonitorTest, SetCompositeCallback)
{
    bool called = false;
    const auto monitorGuard = destroyMonitorOnExit();
    pm->setCompositeCallback([&](int64_t /*tick*/, uint32_t /*w*/, uint32_t /*h*/,
                                 bool /*scrub*/, bool /*still*/) -> std::shared_ptr<CachedFrame> {
        called = true;
        return nullptr;
    });

    // The callback is stored but not called without a controller
    EXPECT_FALSE(called);
}

// refresh() is ASYNCHRONOUS: it posts a frame request to the playback
// pipeline (PlaybackScheduler → FrameProducer thread), which invokes the
// composite callback on the PRODUCER thread — never synchronously on the
// UI thread (see the "SYNC PATH" comment in ProgramMonitor::updateDisplay
// and PLAYBACK_ARCHITECTURE.md).  These tests poll with a timeout.
// Request coalescing/scheduling policy itself is covered by
// test_playback_scheduler.
namespace {
bool pollUntil(const std::function<bool()>& done, int timeoutMs = 3000)
{
    for (int elapsed = 0; elapsed < timeoutMs; elapsed += 10) {
        if (done()) return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(10);
    }
    return done();
}
} // namespace

TEST_F(ProgramMonitorTest, RefreshInvokesCallbackAsync)
{
    PlaybackController ctrl;
    pm->setController(&ctrl);

    std::atomic<int64_t> capturedTick{-100};
    const auto monitorGuard = destroyMonitorOnExit();
    pm->setCompositeCallback([&](int64_t tick, uint32_t /*w*/, uint32_t /*h*/,
                                 bool /*scrub*/, bool /*still*/) -> std::shared_ptr<CachedFrame> {
        capturedTick.store(tick);
        return nullptr;
    });

    pm->refresh();
    ASSERT_TRUE(pollUntil([&] { return capturedTick.load() != -100; }))
        << "composite callback never invoked by the producer thread";
    EXPECT_EQ(capturedTick.load(), 0);  // Controller starts at tick 0
}

TEST_F(ProgramMonitorTest, PausedFullRequests1080pStillQuality)
{
    PlaybackController ctrl;
    pm->setController(&ctrl);
    pm->setOutputResolution(1920, 1080);
    pm->setPlaybackResolutionIndex(0);

    std::atomic<uint32_t> capturedW{0};
    std::atomic<uint32_t> capturedH{0};
    std::atomic<bool> capturedScrub{true};
    std::atomic<bool> capturedStill{false};
    const auto monitorGuard = destroyMonitorOnExit();
    pm->setCompositeCallback(
        [&](int64_t, uint32_t w, uint32_t h, bool scrub,
            bool still) -> std::shared_ptr<CachedFrame> {
            capturedW.store(w);
            capturedH.store(h);
            capturedScrub.store(scrub);
            capturedStill.store(still);
            return nullptr;
        });

    pm->refresh();
    ASSERT_TRUE(pollUntil([&] { return capturedW.load() != 0; }));
    EXPECT_EQ(capturedW.load(), 1920u);
    EXPECT_EQ(capturedH.load(), 1080u);
    EXPECT_FALSE(capturedScrub.load());
    EXPECT_TRUE(capturedStill.load());
}

TEST_F(ProgramMonitorTest, RefreshWithFrameData)
{
    PlaybackController ctrl;
    pm->setController(&ctrl);

    // Create a test frame
    auto testFrame = std::make_shared<CachedFrame>();
    testFrame->width  = 320;
    testFrame->height = 240;
    testFrame->stride = 320 * 4;
    testFrame->pixels.resize(320 * 240 * 4, 128);
    const auto monitorGuard = destroyMonitorOnExit();

    pm->setCompositeCallback([&](int64_t /*tick*/, uint32_t /*w*/, uint32_t /*h*/,
                                 bool /*scrub*/, bool /*still*/) -> std::shared_ptr<CachedFrame> {
        return testFrame;
    });

    pm->refresh();

    // The produced frame travels producer → presenter → present callback
    // → viewport, with the poll timer marshalling onto the UI thread —
    // poll the event loop until it lands.
    ASSERT_TRUE(pollUntil([&] { return pm->viewport()->hasFrame(); }))
        << "frame never reached the viewport through the async pipeline";
    EXPECT_EQ(pm->viewport()->frameWidth(), 320u);
    EXPECT_EQ(pm->viewport()->frameHeight(), 240u);
}

TEST_F(ProgramMonitorTest, PausedFrameWaitsForModalDialogToClose)
{
    PlaybackController ctrl;
    pm->setController(&ctrl);

    auto testFrame = std::make_shared<CachedFrame>();
    testFrame->width  = 320;
    testFrame->height = 240;
    testFrame->stride = 320 * 4;
    testFrame->pixels.resize(320 * 240 * 4, 128);

    std::atomic<bool> compositeReady{false};
    std::atomic<bool> releaseComposite{false};
    const auto monitorGuard = destroyMonitorOnExit();
    // Runs first: a callback still blocked in the producer would otherwise
    // keep the monitor's destructor waiting forever.
    const ScopeExit releaseOnExit{[&] { releaseComposite.store(true); }};
    pm->setCompositeCallback(
        [&](int64_t, uint32_t, uint32_t, bool, bool)
            -> std::shared_ptr<CachedFrame> {
            compositeReady.store(true);
            while (!releaseComposite.load())
                QThread::msleep(1);
            return testFrame;
        });

    QDialog dialog;
    dialog.setModal(true);
    pm->refresh();
    ASSERT_TRUE(pollUntil([&] { return compositeReady.load(); }));

    dialog.show();
    QApplication::processEvents();
    const bool dialogIsActiveModal =
        QApplication::activeModalWidget() == &dialog;

    // The producer returns the completed frame while the dialog owns the
    // modal event loop. Its queued GUI-thread presentation must wait.
    releaseComposite.store(true);
    ASSERT_TRUE(dialogIsActiveModal);
    QTest::qWait(150);
    EXPECT_FALSE(pm->viewport()->hasFrame());

    dialog.close();
    QApplication::processEvents();
    ASSERT_TRUE(pollUntil([&] { return pm->viewport()->hasFrame(); }))
        << "paused frame was discarded while the modal dialog was active";
}

TEST_F(ProgramMonitorTest, QueuedPresentDistinguishesSupersessionFailureAndTeardown)
{
    const auto enqueue = [&](const std::shared_ptr<CachedFrame>& frame) {
        return ProgramMonitorQueueTestAccess::enqueue(*pm, frame);
    };
    const auto makeFrame = [] {
        auto frame = std::make_shared<CachedFrame>();
        frame->width = frame->height = 16;
        frame->stride = 64;
        frame->pixels.resize(16 * 64, 128);
        return frame;
    };
    const std::weak_ptr<CachedFrame> old = [&] {
        auto first = makeFrame();
        EXPECT_TRUE(enqueue(first));
        return std::weak_ptr<CachedFrame>(first);
    }();
    const auto second = makeFrame();
    EXPECT_TRUE(enqueue(second));
    EXPECT_TRUE(old.expired());
    EXPECT_EQ(pm->queuedPresentStats().superseded, 1u);
    EXPECT_EQ(pm->queuedPresentStats().handoffs, 0u);
    QApplication::processEvents();
    EXPECT_EQ(pm->queuedPresentStats().handoffs, 1u);
    EXPECT_EQ(pm->lastDisplayedFrame(), second);

    auto failed = makeFrame();
    failed->pixels.clear();
    EXPECT_TRUE(enqueue(failed));
    QApplication::processEvents();
    EXPECT_EQ(pm->queuedPresentStats().failed, 1u);
    EXPECT_EQ(pm->lastDisplayedFrame(), second);
    EXPECT_TRUE(enqueue(makeFrame()));
    pm->stopPolling();
    QApplication::processEvents();
    const auto stats = pm->queuedPresentStats();
    EXPECT_EQ(stats.cancelled, 1u);
    EXPECT_EQ(stats.handoffs, 1u);
    EXPECT_EQ(stats.requests, stats.cancelled + stats.failed + stats.handoffs + stats.superseded);
    EXPECT_TRUE(enqueue(makeFrame()));
    pm->stopPlaybackPipeline();
    EXPECT_EQ(pm->queuedPresentStats().cancelled, 2u);
    EXPECT_FALSE(enqueue(makeFrame()));
    pm.reset();
    QApplication::processEvents();
}

// Explicit refresh() FORCES a re-render even at an unchanged tick (it
// resets m_lastRenderedTick — that is its purpose after edits).  The
// same-tick dedup only applies to passive poll cycles.
TEST_F(ProgramMonitorTest, RefreshForcesRerenderAtSameTick)
{
    PlaybackController ctrl;
    pm->setController(&ctrl);

    std::atomic<int> callCount{0};
    const auto monitorGuard = destroyMonitorOnExit();
    pm->setCompositeCallback([&](int64_t /*tick*/, uint32_t /*w*/, uint32_t /*h*/,
                                 bool /*scrub*/, bool /*still*/) -> std::shared_ptr<CachedFrame> {
        callCount.fetch_add(1);
        return nullptr;
    });

    pm->refresh();
    ASSERT_TRUE(pollUntil([&] { return callCount.load() >= 1; }));
    const int afterFirst = callCount.load();

    // The playhead hasn't moved, but an explicit refresh still forces a
    // re-render (that's what makes edits show up immediately).
    pm->refresh();
    ASSERT_TRUE(pollUntil([&] { return callCount.load() > afterFirst; }))
        << "explicit refresh at the same tick did not force a re-render";
}

// The safety re-renders after an edit or a scrub are a handful spread over
// the settle window. One per 16 ms poll kept the GPU busy for a second after
// every scrub on a heavy frame (Optical Flow).
TEST_F(ProgramMonitorTest, SettlingDoesNotRenderTheSameFrameOverAndOver)
{
    PlaybackController ctrl;
    pm->setController(&ctrl);
    std::atomic<int> calls{0};
    const auto monitorGuard = destroyMonitorOnExit();
    pm->setCompositeCallback([&](int64_t, uint32_t, uint32_t, bool, bool)
                                 -> std::shared_ptr<CachedFrame> {
        calls.fetch_add(1);
        auto frame = std::make_shared<CachedFrame>();
        frame->width = 64;
        frame->height = 36;
        frame->stride = 64 * 4;
        frame->pixels.resize(64 * 36 * 4, 128);
        return frame;
    });

    pm->startPolling();
    pm->requestRefresh();
    ASSERT_TRUE(pollUntil([&] { return calls.load() >= 2; }));
    QTest::qWait(1500);
    EXPECT_GE(calls.load(), 3) << "no safety re-render";
    EXPECT_LE(calls.load(), 8);
    const int settled = calls.load();
    QTest::qWait(300);
    EXPECT_EQ(calls.load(), settled) << "still rendering an unchanged paused frame";
}

TEST_F(ProgramMonitorTest, StoppingPlaybackRendersTheExactFrame)
{
    PlaybackController ctrl;
    Timeline timeline;
    ctrl.setTimeline(&timeline);
    pm->setController(&ctrl);
    std::atomic<int> playbackCalls{0};
    std::atomic<int> stillCalls{0};
    std::atomic<int64_t> stillTick{-1};
    const auto monitorGuard = destroyMonitorOnExit();
    pm->setCompositeCallback([&](int64_t tick, uint32_t, uint32_t, bool scrub, bool still)
                                 -> std::shared_ptr<CachedFrame> {
        if (still && !scrub) {
            stillTick.store(tick);
            stillCalls.fetch_add(1);
        } else if (!still) {
            playbackCalls.fetch_add(1);
        }
        return nullptr;
    });

    pm->startPolling();
    ctrl.play();
    ASSERT_TRUE(pollUntil([&] { return playbackCalls.load() >= 3; }));
    stillCalls.store(0);
    ctrl.pause();
    ASSERT_TRUE(pollUntil([&] { return stillCalls.load() >= 1; }))
        << "pausing left the last playback picture on screen";
    EXPECT_EQ(stillTick.load(), ctrl.currentTick());
}

TEST_F(ProgramMonitorTest, SizeHint)
{
    QSize sh = pm->sizeHint();
    EXPECT_GE(sh.width(), 200);
    EXPECT_GE(sh.height(), 200);
}

TEST_F(ProgramMonitorTest, TimelineUpdatesMinitimeline)
{
    Timeline tl;
    (void)tl.addVideoTrack("V1");
    const auto monitorGuard = destroyMonitorOnExit();
    // (Can't add clips easily without full Clip creation, but duration should be 0 initially)
    pm->setTimeline(&tl);

    // Mini-timeline should reflect timeline duration
    EXPECT_EQ(pm->miniTimeline()->duration(), tl.duration());
}

TEST_F(ProgramMonitorTest, PollStartStop)
{
    // Should not crash
    pm->startPolling(32);
    pm->stopPolling();
}

// ═════════════════════════════════════════════════════════════════════════════
//  Integration tests
// ═════════════════════════════════════════════════════════════════════════════

TEST(MonitorIntegration, MiniTimelineVariousWidths)
{
    MiniTimeline mt;
    mt.setDuration(96000); // 2 seconds

    // Test at various widget widths
    int widths[] = { 100, 200, 400, 800, 1600 };
    for (int w : widths)
    {
        mt.resize(w, MiniTimeline::kBarHeight);

        // Tick 0 → position at margin
        double pos0 = mt.tickToPosition(0);
        EXPECT_DOUBLE_EQ(pos0, MiniTimeline::kMarginH)
            << "Width=" << w;

        // Full duration → position at widget_width - margin
        double posEnd = mt.tickToPosition(96000);
        EXPECT_NEAR(posEnd, w - MiniTimeline::kMarginH, 0.1)
            << "Width=" << w;

        // Roundtrip at mid-point
        double posMid = mt.tickToPosition(48000);
        int64_t tickMid = mt.positionToTick(posMid);
        EXPECT_NEAR(tickMid, 48000, 1) << "Width=" << w;
    }
}

TEST(MonitorIntegration, ViewportMultipleFrameSizes)
{
    Viewport vp;
    vp.resize(640, 360);

    struct Case { uint32_t w, h; };
    Case cases[] = {
        {1920, 1080}, {1280, 720}, {3840, 2160},
        {100, 100}, {4, 4}, {1, 1}
    };

    for (const auto& c : cases)
    {
        std::vector<uint8_t> px(c.w * c.h * 4, 100);
        vp.displayRaw(px.data(), c.w, c.h);

        EXPECT_TRUE(vp.hasFrame()) << c.w << "x" << c.h;
        EXPECT_EQ(vp.frameWidth(), c.w);
        EXPECT_EQ(vp.frameHeight(), c.h);

        QRectF fr = vp.frameRect();
        EXPECT_GT(fr.width(), 0) << c.w << "x" << c.h;
        EXPECT_GT(fr.height(), 0) << c.w << "x" << c.h;
    }
}

TEST(MonitorIntegration, ProgramMonitorWithTimelineInOut)
{
    ProgramMonitor pm;
    Timeline tl;

    tl.setInPoint(10000);
    tl.setOutPoint(40000);

    pm.setTimeline(&tl);

    // Timeline has no clips, so duration=0. The in/out points from the timeline
    // are clamped by MiniTimeline to [0, duration]. Since duration=0, they become 0.
    // This test verifies the wiring: setTimeline propagates in/out to MiniTimeline.
    // The clamping is correct behavior.
    EXPECT_EQ(pm.miniTimeline()->inPoint(), pm.miniTimeline()->clampTick(10000));
    EXPECT_EQ(pm.miniTimeline()->outPoint(), pm.miniTimeline()->clampTick(40000));
}


// PNG puppets show one of only 4 face images, so each face must be prepared
// once and handed out as the SAME frame, with a stable non-zero mediaId and
// pinned, so the GPU uploader caches its texture instead of re-uploading the
// full PNG every frame (~100 ms/frame for a 1824x3072 face before).
TEST(ClipRenderers, PngPuppetReusesPreparedFacesAcrossFrames)
{
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "rt_puppet_face_cache_test";
    fs::create_directories(dir);
    auto writeFace = [&](const char* name, QColor color) {
        const auto path = dir / name;
        QImage img(64, 96, QImage::Format_ARGB32);
        img.fill(color);
        EXPECT_TRUE(img.save(QString::fromStdWString(path.wstring()), "PNG"));
        return path.string();
    };
    const std::string closed = writeFace("closed.png", QColor(200, 40, 40));
    const std::string open   = writeFace("open.png", QColor(40, 200, 40));

    rt::PngPuppetClip clip;
    clip.setFacePath(rt::PngPuppetClip::MouthClosedEyesOpen, closed);
    clip.setFacePath(rt::PngPuppetClip::MouthClosedEyesClosed, closed);
    clip.setFacePath(rt::PngPuppetClip::MouthOpenEyesOpen, open);
    clip.setFacePath(rt::PngPuppetClip::MouthOpenEyesClosed, open);
    clip.setTalking(true);

    // Idle face twice: identical frame object, cache-eligible identity.
    const auto first = rt::renderPngPuppetClip(&clip, 0, 1920, 1080);
    ASSERT_NE(first, nullptr);
    EXPECT_NE(first->mediaId, 0u);
    EXPECT_TRUE(first->pinned);
    EXPECT_EQ(first->width, 64u);

    // Across a second of talking the mouth flaps, yet only the two prepared
    // face frames are ever returned.
    std::set<const rt::CachedFrame*> distinct;
    for (int64_t tick = 0; tick < 48000; tick += 1600) {
        const auto f = rt::renderPngPuppetClip(&clip, tick, 1920, 1080);
        ASSERT_NE(f, nullptr);
        distinct.insert(f.get());
    }
    EXPECT_EQ(distinct.size(), 2u);

    // A missing face falls back to the resting face's prepared frame.
    rt::PngPuppetClip broken;
    broken.setFacePath(rt::PngPuppetClip::MouthClosedEyesOpen, closed);
    broken.setFacePath(rt::PngPuppetClip::MouthOpenEyesOpen,
                       (dir / "missing.png").string());
    broken.setTalking(true);
    for (int64_t tick = 0; tick < 48000; tick += 1600) {
        const auto f = rt::renderPngPuppetClip(&broken, tick, 1920, 1080);
        ASSERT_NE(f, nullptr);
        EXPECT_EQ(f->mediaId, first->mediaId);
    }
}

// The first render of a puppet decodes its other faces in the background, so
// the first talk/blink frame doesn't stall playback on a PNG decode.
TEST(ClipRenderers, PngPuppetPrewarmsOtherFacesOnFirstRender)
{
    namespace fs = std::filesystem;
    // Fresh paths per run: the face cache is process-wide and keyed by path.
    static int s_run = 0;
    const auto dir = fs::temp_directory_path() /
        ("rt_puppet_face_prewarm_test_" + std::to_string(++s_run));
    fs::create_directories(dir);
    auto writeFace = [&](const char* name, QColor color) {
        const auto path = dir / name;
        QImage img(64, 96, QImage::Format_ARGB32);
        img.fill(color);
        EXPECT_TRUE(img.save(QString::fromStdWString(path.wstring()), "PNG"));
        return path.string();
    };
    const std::string closed = writeFace("closed.png", QColor(200, 40, 40));
    const std::string blink  = writeFace("blink.png", QColor(40, 40, 200));
    const std::string open   = writeFace("open.png", QColor(40, 200, 40));

    rt::PngPuppetClip clip;
    clip.setFacePath(rt::PngPuppetClip::MouthClosedEyesOpen, closed);
    clip.setFacePath(rt::PngPuppetClip::MouthClosedEyesClosed, blink);
    clip.setFacePath(rt::PngPuppetClip::MouthOpenEyesOpen, open);
    clip.setFacePath(rt::PngPuppetClip::MouthOpenEyesClosed, open);
    ASSERT_FALSE(rt::isPngPuppetFaceCached(open));

    // Not talking, so this renders one face (resting, or blink if t=0 falls
    // in a blink) — never the open-mouth face.
    ASSERT_NE(rt::renderPngPuppetClip(&clip, 0, 1920, 1080), nullptr);

    // The faces it didn't show become cached without ever being rendered.
    auto allCached = [&] {
        return rt::isPngPuppetFaceCached(closed) && rt::isPngPuppetFaceCached(blink) &&
               rt::isPngPuppetFaceCached(open);
    };
    for (int i = 0; i < 500 && !allCached(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_TRUE(rt::isPngPuppetFaceCached(closed));
    EXPECT_TRUE(rt::isPngPuppetFaceCached(open));
    EXPECT_TRUE(rt::isPngPuppetFaceCached(blink));
}


#include "panels/monitors/SourceAudioData.h"
#include "PathUtils.h"
#include <QDataStream>

TEST(SourceSamples, MappedAndHeapAuditionsMatchIncludingChannelsAndCleanup)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QFile wave(dir.filePath("stereo.wav"));
    ASSERT_TRUE(wave.open(QIODevice::WriteOnly));
    QDataStream stream(&wave);
    stream.setByteOrder(QDataStream::LittleEndian);
    constexpr int frames = 16384;
    stream.writeRawData("RIFF", 4);
    stream << quint32(36 + frames * 4);
    stream.writeRawData("WAVEfmt ", 8);
    stream << quint32(16) << quint16(1) << quint16(2) << quint32(44100)
           << quint32(44100 * 4) << quint16(4) << quint16(16);
    stream.writeRawData("data", 4);
    stream << quint32(frames * 4);
    for (int i = 0; i < frames; ++i) stream << qint16(i) << qint16(-i);
    wave.close();
    const auto path = rt::utf8ToPath(wave.fileName().toStdString());
    rt::SourceAudioResult heap;
    ASSERT_TRUE(rt::loadSourceAudioSamples(path, heap, {}));
    ASSERT_EQ(heap.channels, 2u);
    ASSERT_FALSE(heap.samples.isMapped());
    QString scratch;
    {
        rt::SourceAudioResult mapped;
        ASSERT_TRUE(rt::loadSourceAudioSamples(path, mapped, {}, 8192));
        ASSERT_TRUE(mapped.samples.isMapped());
        ASSERT_TRUE(mapped.scratch);
        scratch = mapped.scratch->path();
        EXPECT_TRUE(QDir(scratch).exists());
        EXPECT_EQ(heap.channels, mapped.channels);
        ASSERT_EQ(heap.samples.size(), mapped.samples.size());
        EXPECT_TRUE(std::equal(heap.samples.begin(), heap.samples.end(), mapped.samples.begin()));
    }
    EXPECT_FALSE(QDir(scratch).exists());
    std::stop_source cancel;
    cancel.request_stop();
    rt::SourceAudioResult canceled;
    EXPECT_FALSE(rt::loadSourceAudioSamples(path, canceled, cancel.get_token(), 16));
    EXPECT_FALSE(canceled.scratch);
}
