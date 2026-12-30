/*
 * test_properties.cpp — Tests for Step 17: Properties Panel
 *
 * Tests ScrubbySpinBox and PropertiesPanel with all clip types.
 */

#include <gtest/gtest.h>

#include "widgets/ScrubbySpinBox.h"
#include "widgets/ScrubGesture.h"
#include "widgets/FontFamilyCombo.h"
#include "widgets/KeyboardFocusUtils.h"
#include "panels/properties/PropertiesPanel.h"
#include "panels/effects/EffectControlsPanel.h"
#include "panels/effects/ColorGradingPanel.h"
#include "panels/effects/EffectsPanel.h"
#include "effects/EffectRegistry.h"
#include "effects/LUT.h"
#include "panels/effects/GraphicsEditorPanel.h"
#include "panels/effects/KeyframeEditor.h"
#include "panels/timeline/TimelinePanel.h"
#include "widgets/TimelineTrackWidget.h"

#include "timeline/Clip.h"
#include "timeline/SpineClip.h"
#include "timeline/VideoClip.h"
#include "timeline/AudioClip.h"
#include "audiofx/FxChain.h"
#include "audiofx/ParamProcessor.h"
#include "timeline/GraphicClip.h"
#include "timeline/ClipVisibleRange.h"
#include "timeline/TitleClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "command/CommandStack.h"
#include "effects/Blur.h"
#include "effects/Effect.h"
#include "effects/Tint.h"
#include "effects/Ots.h"

#include <QApplication>
#include <QSignalSpy>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDialog>
#include <QFile>
#include <QFileDialog>
#include <QTemporaryDir>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QToolButton>
#include <QTreeWidget>
#include <QWheelEvent>

#include <functional>
#include <map>
#include <QTest>
#include <QTimer>

#include <algorithm>
#include <memory>

// Panels only edit a clip that is bound together with its owning, unlocked
// track (rt::canMutateClip), so edit tests put the clip on a real track.
template <class ClipT>
static ClipT& addToTrack(rt::Track& track)
{
    auto owned = std::make_unique<ClipT>();
    ClipT& ref = *owned;
    track.addClip(std::move(owned));
    return ref;
}

TEST(ColorGradingPanel, BrowseImportsReplacesAndRemovesLutWithUndo)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString first = dir.filePath(QString::fromUtf8("first-\xc3\xa9.cube"));
    const QString second = dir.filePath("second.cube");
    for (const auto& path : {first, second}) {
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("LUT_3D_SIZE 2\n0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n");
    }
    rt::Track track(rt::TrackType::Video, "V1");
    auto& clip = addToTrack<rt::VideoClip>(track);
    clip.effects().addEffect(std::make_unique<rt::Tint>());
    clip.effects().addEffect(std::make_unique<rt::ColorGrading>());
    rt::CommandStack stack;
    rt::ColorGradingPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip, &track);
    auto* combo = panel.findChild<QComboBox*>("colorInputLutCombo");
    auto* browse = panel.findChild<QToolButton*>("colorInputLutBrowse");
    ASSERT_NE(combo, nullptr);
    ASSERT_NE(browse, nullptr);
    EXPECT_EQ(combo->currentText(), "None");
    EXPECT_GE(combo->findText("Browse..."), 0);
    // Exercise the actual Browse button and file picker.
    const bool nativeDisabled = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, true);
    QTimer::singleShot(0, [&]() {
        auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(dialog, nullptr);
        dialog->selectFile(first);
        QMetaObject::invokeMethod(dialog, "accept", Qt::DirectConnection);
    });
    browse->click();
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, nativeDisabled);
    ASSERT_EQ(clip.effects().effectCount(), 3u);
    EXPECT_EQ(clip.effects().effect(0).effectType(), rt::EffectType::Tint);
    EXPECT_EQ(clip.effects().effect(2).effectType(), rt::EffectType::ColorGrading);
    auto* lut = dynamic_cast<rt::LUT*>(&clip.effects().effect(1));
    ASSERT_NE(lut, nullptr);
    ASSERT_TRUE(lut->hasLUT());
    const auto originalCube = lut->cube();
    const auto id = lut->id();
    lut->param(rt::LUT::Intensity).track.addKeyframe(100, 0.4f);
    EXPECT_EQ(combo->currentData().toString(), first);
    EXPECT_EQ(clip.effects().evaluate(0)[1].lut, originalCube);
    QString error;
    ASSERT_TRUE(panel.loadInputLut(second, &error)) << error.toStdString();
    EXPECT_EQ(lut->id(), id);
    EXPECT_FLOAT_EQ(lut->evalParam(rt::LUT::Intensity, 100), 0.4f);
    EXPECT_NE(lut->cube(), originalCube);
    EXPECT_EQ(combo->currentData().toString(), second);
    EXPECT_FALSE(panel.loadInputLut(dir.filePath("missing.cube"), &error));
    EXPECT_FALSE(error.isEmpty());
    EXPECT_EQ(stack.undoCount(), 2u);
    EXPECT_EQ(combo->currentData().toString(), second);
    ASSERT_TRUE(QFile::remove(first));
    ASSERT_TRUE(QFile::remove(second));
    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(lut->cube(), originalCube);
    EXPECT_EQ(combo->currentData().toString(), first);
    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.effects().effectCount(), 2u);
    EXPECT_EQ(combo->currentText(), "None");
    ASSERT_TRUE(stack.redo());
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(combo->currentData().toString(), second);
    combo->setCurrentIndex(0);
    emit combo->activated(0);
    EXPECT_EQ(clip.effects().effectCount(), 2u);
    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.effects().effectCount(), 3u);
    EXPECT_EQ(combo->currentData().toString(), second);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, true);
    QTimer::singleShot(0, [&]() {
        auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(dialog, nullptr);
        dialog->reject();
    });
    combo->setCurrentIndex(combo->count() - 1);
    emit combo->activated(combo->currentIndex());
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, nativeDisabled);
    EXPECT_EQ(combo->currentData().toString(), second);
    EXPECT_EQ(clip.effects().effectCount(), 3u);
    track.setLocked(true);
    panel.setClip(&clip, &track);
    EXPECT_FALSE(browse->isEnabled());
    EXPECT_FALSE(panel.loadInputLut(first, &error));
    panel.clearClip();
    EXPECT_EQ(combo->currentText(), "None");
}

TEST(GraphicsEditorPanel, TextRowsAreMultilineAndFontFamilyIsSearchable)
{
    rt::GraphicClip clip;
    clip.setDuration(48000);
    auto* layer = clip.addTextLayer("alpha");
    ASSERT_NE(layer, nullptr);

    rt::GraphicsEditorPanel panel;
    panel.setClip(&clip);

    QPlainTextEdit* textEdit = nullptr;
    for (auto* candidate : panel.findChildren<QPlainTextEdit*>()) {
        if (candidate->toPlainText() == QStringLiteral("alpha")) {
            textEdit = candidate;
            break;
        }
    }
    ASSERT_NE(textEdit, nullptr);
    textEdit->setReadOnly(false);
    textEdit->setTextInteractionFlags(Qt::TextEditorInteraction);
    QTextCursor cursor = textEdit->textCursor();
    cursor.movePosition(QTextCursor::End);
    textEdit->setTextCursor(cursor);
    QKeyEvent returnPress(QEvent::KeyPress, Qt::Key_Return,
                          Qt::NoModifier);
    QApplication::sendEvent(textEdit, &returnPress);
    EXPECT_EQ(textEdit->toPlainText(), QStringLiteral("alpha\n"));
    EXPECT_EQ(layer->text(), "alpha\n");

    auto* fontCombo = panel.findChild<QComboBox*>(
        QStringLiteral("graphicsFontFamilyCombo"));
    ASSERT_NE(fontCombo, nullptr);
    EXPECT_TRUE(fontCombo->isEditable());
    ASSERT_NE(fontCombo->completer(), nullptr);
    EXPECT_EQ(fontCombo->completer()->caseSensitivity(),
              Qt::CaseInsensitive);
    EXPECT_EQ(fontCombo->completer()->filterMode(), Qt::MatchContains);

    // Keep one real face/style selector; the generic weight dropdown used to
    // duplicate choices such as Regular and Bold.
    auto* styleCombo = panel.findChild<QComboBox*>(
        QStringLiteral("graphicsFontStyleCombo"));
    ASSERT_NE(styleCombo, nullptr);
    for (auto* combo : panel.findChildren<QComboBox*>()) {
        const bool isOldWeightMenu = combo->findText(QStringLiteral("Thin")) >= 0
            && combo->findText(QStringLiteral("Semi-Bold")) >= 0
            && combo->findText(QStringLiteral("Black")) >= 0;
        EXPECT_FALSE(isOldWeightMenu);
    }
    EXPECT_TRUE(rt::widgetConsumesTextKeys(fontCombo));
    EXPECT_TRUE(rt::widgetConsumesTextKeys(fontCombo->lineEdit()));
}

TEST(PropertiesPanel, GraphicFontFamilyIsSearchableDropdown)
{
    rt::Track track(rt::TrackType::Video, "V1");
    auto ownedClip = std::make_unique<rt::GraphicClip>();
    ownedClip->setDuration(48000);
    auto* layer = ownedClip->addTextLayer("font search");
    ASSERT_NE(layer, nullptr);
    auto* clip = static_cast<rt::GraphicClip*>(
        track.addClip(std::move(ownedClip)));
    ASSERT_NE(clip, nullptr);

    rt::PropertiesPanel panel;
    panel.setClip(clip, &track);

    auto* fontCombo = panel.findChild<QComboBox*>(
        QStringLiteral("propertiesGraphicFontFamilyCombo"));
    ASSERT_NE(fontCombo, nullptr);
    EXPECT_TRUE(fontCombo->isEditable());
    EXPECT_GT(fontCombo->count(), 0);
    ASSERT_NE(fontCombo->lineEdit(), nullptr);
    ASSERT_NE(fontCombo->completer(), nullptr);
    EXPECT_EQ(fontCombo->completer()->caseSensitivity(),
              Qt::CaseInsensitive);
    EXPECT_EQ(fontCombo->completer()->filterMode(), Qt::MatchContains);
    EXPECT_EQ(fontCombo->completer()->completionMode(),
              QCompleter::PopupCompletion);

    QString family;
    for (int i = 0; i < fontCombo->count(); ++i) {
        if (fontCombo->itemText(i).size() >= 5) {
            family = fontCombo->itemText(i);
            break;
        }
    }
    ASSERT_FALSE(family.isEmpty());
    const QString fragment = family.mid(1, 3).toLower();
    fontCombo->completer()->setCompletionPrefix(fragment);
    bool foundTypedMatch = false;
    auto* matches = fontCombo->completer()->completionModel();
    for (int row = 0; row < matches->rowCount(); ++row) {
        if (matches->index(row, 0).data().toString().compare(
                family, Qt::CaseInsensitive) == 0) {
            foundTypedMatch = true;
            break;
        }
    }
    EXPECT_TRUE(foundTypedMatch);

    fontCombo->setCurrentText(family);
    emit fontCombo->textActivated(family);
    EXPECT_EQ(layer->fontFamily(), family.toStdString());
}

TEST(PropertiesPanel, GraphicTextEditsUndoOneAtATimeAndFontPreviewReverts)
{
    rt::Track track(rt::TrackType::Video, "V1");
    auto ownedClip = std::make_unique<rt::GraphicClip>();
    ownedClip->setDuration(48000);
    auto* layer = ownedClip->addTextLayer("undo me");
    ASSERT_NE(layer, nullptr);
    layer->setFontSize(40.0f);
    layer->setFontFamily("Arial");
    auto* clip = static_cast<rt::GraphicClip*>(
        track.addClip(std::move(ownedClip)));
    ASSERT_NE(clip, nullptr);

    rt::CommandStack stack;
    rt::PropertiesPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(clip, &track);

    // Two separate edits are two history steps. They used to record none,
    // so Ctrl+Z reverted whatever had been recorded before them instead.
    auto* size = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("propertiesGraphicFontSizeSpin"));
    ASSERT_NE(size, nullptr);
    size->setValue(50.0);
    emit size->editingFinished();
    size->setValue(60.0);
    emit size->editingFinished();
    EXPECT_FLOAT_EQ(layer->fontSize(), 60.0f);
    ASSERT_EQ(stack.undoCount(), 2u);
    ASSERT_TRUE(stack.undo());
    EXPECT_FLOAT_EQ(layer->fontSize(), 50.0f);
    ASSERT_TRUE(stack.undo());
    EXPECT_FLOAT_EQ(layer->fontSize(), 40.0f);
    stack.clear();

    auto* fonts = panel.findChild<rt::FontFamilyCombo*>(
        QStringLiteral("propertiesGraphicFontFamilyCombo"));
    ASSERT_NE(fonts, nullptr);
    QString other;
    for (int row = 0; row < fonts->count() && other.isEmpty(); ++row)
        if (fonts->itemText(row) != QStringLiteral("Arial"))
            other = fonts->itemText(row);
    ASSERT_FALSE(other.isEmpty());

    // Hovering a font previews it on the text; closing the menu reverts it
    // and nothing reaches the history (Premiere's "interactive" change).
    emit fonts->familyPreviewRequested(other);
    EXPECT_EQ(layer->fontFamily(), other.toStdString());
    EXPECT_EQ(stack.undoCount(), 0u);
    emit fonts->familyPreviewEnded();
    EXPECT_EQ(layer->fontFamily(), "Arial");
    EXPECT_EQ(stack.undoCount(), 0u);

    // Preview, then choose it: exactly one step, which undoes to the
    // original font (not to the previewed one).
    emit fonts->familyPreviewRequested(other);
    fonts->setCurrentFamily(other);
    emit fonts->textActivated(other);
    EXPECT_EQ(layer->fontFamily(), other.toStdString());
    ASSERT_EQ(stack.undoCount(), 1u);
    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(layer->fontFamily(), "Arial");
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(layer->fontFamily(), other.toStdString());
}

TEST(PropertiesPanel, MultiSelectedTextClipsTakeEveryChangeAsOneStep)
{
    rt::Timeline timeline;
    rt::Track* v1 = timeline.addVideoTrack("V1");
    ASSERT_NE(v1, nullptr);
    auto addText = [&](int64_t start, const char* words) {
        auto owned = std::make_unique<rt::GraphicClip>();
        owned->setTimelineIn(start);
        owned->setDuration(48000);
        auto* layer = owned->addTextLayer(words);
        layer->setFontSize(40.0f);
        v1->addClip(std::move(owned));
        return layer;
    };
    rt::TextLayer* first = addText(0, "first");
    rt::TextLayer* second = addText(96000, "second");
    ASSERT_TRUE(first && second);
    std::vector<rt::Clip*> clips{v1->clip(0), v1->clip(1)};

    rt::CommandStack stack;
    rt::PropertiesPanel panel;
    panel.setCommandStack(&stack);
    panel.setTimeline(&timeline);
    panel.setMultiSelection(clips);

    // The words are per clip; the styling is shared.
    auto* text = panel.findChild<QLineEdit*>(
        QStringLiteral("propertiesGraphicTextEdit"));
    ASSERT_NE(text, nullptr);
    EXPECT_FALSE(text->isEnabled());

    QCheckBox* allCaps = nullptr;
    for (auto* check : panel.findChildren<QCheckBox*>())
        if (check->text() == QStringLiteral("All Caps")) allCaps = check;
    ASSERT_NE(allCaps, nullptr);
    allCaps->setChecked(true);
    EXPECT_TRUE(first->allCaps());
    EXPECT_TRUE(second->allCaps());
    ASSERT_EQ(stack.undoCount(), 1u);

    auto* size = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("propertiesGraphicFontSizeSpin"));
    ASSERT_NE(size, nullptr);
    size->setValue(72.0);
    emit size->editingFinished();
    EXPECT_FLOAT_EQ(first->fontSize(), 72.0f);
    EXPECT_FLOAT_EQ(second->fontSize(), 72.0f);
    ASSERT_EQ(stack.undoCount(), 2u);

    ASSERT_TRUE(stack.undo());
    EXPECT_FLOAT_EQ(first->fontSize(), 40.0f);
    EXPECT_FLOAT_EQ(second->fontSize(), 40.0f);
    ASSERT_TRUE(stack.undo());
    EXPECT_FALSE(first->allCaps());
    EXPECT_FALSE(second->allCaps());
    ASSERT_TRUE(stack.redo());
    EXPECT_TRUE(first->allCaps());
    EXPECT_TRUE(second->allCaps());
}

TEST(PropertiesPanel, GraphicClipCanAddAndDuplicateIndependentTextObjects)
{
    rt::Track track(rt::TrackType::Video, "V1");
    auto ownedClip = std::make_unique<rt::GraphicClip>();
    ownedClip->setDuration(48000);
    auto* original = ownedClip->addTextLayer("Original");
    ASSERT_NE(original, nullptr);
    original->setFontSize(42.0f);
    const uint64_t originalId = original->layerId();
    auto* clip = static_cast<rt::GraphicClip*>(
        track.addClip(std::move(ownedClip)));
    ASSERT_NE(clip, nullptr);

    rt::CommandStack stack;
    rt::PropertiesPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(clip, &track);

    auto* objects = panel.findChild<QComboBox*>(
        QStringLiteral("propertiesGraphicTextObjectCombo"));
    auto* add = panel.findChild<QPushButton*>(
        QStringLiteral("propertiesGraphicAddTextButton"));
    auto* duplicate = panel.findChild<QPushButton*>(
        QStringLiteral("propertiesGraphicDuplicateTextButton"));
    auto* text = panel.findChild<QLineEdit*>(
        QStringLiteral("propertiesGraphicTextEdit"));
    ASSERT_NE(objects, nullptr);
    ASSERT_NE(add, nullptr);
    ASSERT_NE(duplicate, nullptr);
    ASSERT_NE(text, nullptr);
    ASSERT_EQ(objects->count(), 1);

    duplicate->click();
    ASSERT_EQ(clip->layerCount(), 2u);
    ASSERT_EQ(objects->count(), 2);
    auto* copy = static_cast<rt::TextLayer*>(clip->layer(1));
    ASSERT_NE(copy, nullptr);
    EXPECT_NE(copy->layerId(), originalId);
    EXPECT_EQ(copy->text(), "Original");
    EXPECT_FLOAT_EQ(copy->fontSize(), 42.0f);
    EXPECT_FLOAT_EQ(copy->transform().posX.evaluate(0), 20.0f);
    EXPECT_EQ(panel.selectedGraphicTextObjectId(), copy->layerId());

    // Editing the duplicate must not mutate the source text object.
    text->setText(QStringLiteral("Independent copy"));
    text->editingFinished();
    EXPECT_EQ(original->text(), "Original");
    EXPECT_EQ(copy->text(), "Independent copy");

    add->click();
    ASSERT_EQ(clip->layerCount(), 3u);
    EXPECT_EQ(static_cast<rt::TextLayer*>(clip->layer(2))->text(), "Title");
    // Duplicate, the text edit and Add Text are three separate steps (the
    // text edit used to record nothing, so Ctrl+Z skipped past it).
    ASSERT_EQ(stack.undoCount(), 3u);

    ASSERT_TRUE(stack.undo()); // Add Text
    EXPECT_EQ(clip->layerCount(), 2u);
    ASSERT_TRUE(stack.undo()); // Edit Text
    EXPECT_EQ(static_cast<rt::TextLayer*>(clip->layer(1))->text(), "Original");
    ASSERT_TRUE(stack.undo()); // Duplicate
    EXPECT_EQ(clip->layerCount(), 1u);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip->layerCount(), 2u);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(static_cast<rt::TextLayer*>(clip->layer(1))->text(),
              "Independent copy");
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip->layerCount(), 3u);
}

TEST(PropertiesPanel, GraphicFormattingTargetsObjectOrMonitorSelection)
{
    rt::Track track(rt::TrackType::Video, "V1");
    auto ownedClip = std::make_unique<rt::GraphicClip>();
    ownedClip->setDuration(48000);
    auto* bottom = ownedClip->addTextLayer("Bottom");
    auto* top = ownedClip->addTextLayer("Top selection text");
    ASSERT_NE(bottom, nullptr);
    ASSERT_NE(top, nullptr);
    bottom->setFontSize(20.0f);
    top->setFontSize(40.0f);
    bottom->setLeadingForAll(6.0f);
    top->setLeadingForAll(12.0f);
    bottom->setKerningForAll(-2.0f);
    top->setKerningForAll(3.0f);
    auto* clip = static_cast<rt::GraphicClip*>(
        track.addClip(std::move(ownedClip)));

    rt::PropertiesPanel panel;
    panel.setClip(clip, &track);
    auto* objects = panel.findChild<QComboBox*>(
        QStringLiteral("propertiesGraphicTextObjectCombo"));
    auto* size = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("propertiesGraphicFontSizeSpin"));
    auto* leading = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("propertiesGraphicLeadingSpin"));
    auto* kerning = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("propertiesGraphicKerningSpin"));
    ASSERT_NE(objects, nullptr);
    ASSERT_NE(size, nullptr);
    ASSERT_NE(leading, nullptr);
    ASSERT_NE(kerning, nullptr);
    ASSERT_EQ(objects->count(), 2);

    // The topmost object is active by default; whole-object edits affect it
    // without changing its sibling.
    size->setValue(55.0);
    size->editingFinished();
    EXPECT_FLOAT_EQ(top->fontSize(), 55.0f);
    EXPECT_FLOAT_EQ(bottom->fontSize(), 20.0f);
    leading->setValue(24.0);
    leading->editingFinished();
    kerning->setValue(8.0);
    kerning->editingFinished();
    EXPECT_FLOAT_EQ(top->leading().evaluate(0), 24.0f);
    EXPECT_FLOAT_EQ(top->kerning(), 8.0f);
    EXPECT_FLOAT_EQ(bottom->leading().evaluate(0), 6.0f);
    EXPECT_FLOAT_EQ(bottom->kerning(), -2.0f);

    // During Program Monitor text editing, Properties emits a range-format
    // request and leaves the TextLayer-wide default untouched.
    QSignalSpy rangeRequest(&panel,
        &rt::PropertiesPanel::inlineFontSizeRequested);
    QSignalSpy leadingRequest(&panel,
        &rt::PropertiesPanel::inlineLeadingRequested);
    QSignalSpy kerningRequest(&panel,
        &rt::PropertiesPanel::inlineKerningRequested);
    panel.setMonitorTextEditing(true);
    panel.setInlineTextSelectionFormat(
        QStringLiteral("Arial"), 55.0f, 400, false, false, false,
        0.0f, 0.0f, 31.0f, 0);
    panel.setInlineTextAdvancedFormat(
        QString(), -9.0f, 48.0f, 0.0f, false, false, false, false,
        false, 0);
    EXPECT_DOUBLE_EQ(leading->value(), 31.0);
    EXPECT_DOUBLE_EQ(kerning->value(), -9.0);
    size->setValue(88.0);
    size->editingFinished();
    EXPECT_GE(rangeRequest.count(), 1);
    EXPECT_FLOAT_EQ(rangeRequest.last().at(0).toFloat(), 88.0f);
    EXPECT_FLOAT_EQ(top->fontSize(), 55.0f);
    leading->setValue(36.0);
    leading->editingFinished();
    kerning->setValue(-14.0);
    kerning->editingFinished();
    EXPECT_GE(leadingRequest.count(), 1);
    EXPECT_GE(kerningRequest.count(), 1);
    EXPECT_FLOAT_EQ(leadingRequest.last().at(0).toFloat(), 36.0f);
    EXPECT_FLOAT_EQ(kerningRequest.last().at(0).toFloat(), -14.0f);
    EXPECT_FLOAT_EQ(top->leading().evaluate(0), 24.0f);
    EXPECT_FLOAT_EQ(top->kerning(), 8.0f);

    panel.setMonitorTextEditing(false);
    objects->setCurrentIndex(1); // bottom object (list is topmost-first)
    size->setValue(66.0);
    size->editingFinished();
    EXPECT_FLOAT_EQ(bottom->fontSize(), 66.0f);
    EXPECT_FLOAT_EQ(top->fontSize(), 55.0f);
}

TEST(PropertiesPanel, MultiSelectionShotChangeSurvivesClearedBinding)
{
    rt::Timeline timeline;
    rt::Track* videoTrack = timeline.addVideoTrack("V1");
    rt::Track* upperVideoTrack = timeline.addVideoTrack("V2");
    ASSERT_NE(videoTrack, nullptr);
    ASSERT_NE(upperVideoTrack, nullptr);

    auto firstOwned = std::make_unique<rt::VideoClip>();
    firstOwned->setDuration(48000);
    firstOwned->setGroupId(42);
    firstOwned->setShotName("Old Shot");
    auto* first = static_cast<rt::VideoClip*>(
        videoTrack->addClip(std::move(firstOwned)));
    ASSERT_NE(first, nullptr);

    auto secondOwned = std::make_unique<rt::VideoClip>();
    secondOwned->setDuration(48000);
    secondOwned->setGroupId(42);
    secondOwned->setShotName("Old Shot");
    auto* second = static_cast<rt::VideoClip*>(
        upperVideoTrack->addClip(std::move(secondOwned)));
    ASSERT_NE(second, nullptr);

    rt::PropertiesPanel panel;
    panel.setTimeline(&timeline);
    panel.clearClip(); // Reproduces marquee/select-all after an empty selection.
    panel.setMultiSelection({first, second});

    QComboBox* shotCombo = nullptr;
    for (auto* combo : panel.findChildren<QComboBox*>()) {
        if (combo->toolTip() == QStringLiteral("Select a camera shot preset")) {
            shotCombo = combo;
            break;
        }
    }
    ASSERT_NE(shotCombo, nullptr);
    shotCombo->addItem(QStringLiteral("New Shot"));
    shotCombo->setCurrentIndex(shotCombo->count() - 1);

    uint64_t requestedGroup = 0;
    std::string requestedShot;
    QObject::connect(&panel, &rt::PropertiesPanel::shotSwitchRequested,
                     [&requestedGroup, &requestedShot](
                         uint64_t groupId, const std::string& shotName) {
        requestedGroup = groupId;
        requestedShot = shotName;
    });

    emit shotCombo->activated(shotCombo->currentIndex());

    EXPECT_EQ(requestedGroup, 42u);
    EXPECT_EQ(requestedShot, "New Shot");
}

TEST(PropertiesPanel, DiscontinuousShotSelectionRequestsIndependentSwitches)
{
    rt::Timeline timeline;
    rt::Track* backTrack = timeline.addVideoTrack("V1");
    rt::Track* frontTrack = timeline.addVideoTrack("V2");
    ASSERT_NE(backTrack, nullptr);
    ASSERT_NE(frontTrack, nullptr);

    auto addShotLayer = [](rt::Track* track, int64_t start, uint64_t groupId) {
        auto owned = std::make_unique<rt::VideoClip>();
        owned->setTimelineIn(start);
        owned->setDuration(48000);
        owned->setGroupId(groupId);
        owned->setShotName("Old Shot");
        return static_cast<rt::VideoClip*>(track->addClip(std::move(owned)));
    };

    auto* firstBack  = addShotLayer(backTrack, 0, 11);
    auto* firstFront = addShotLayer(frontTrack, 0, 11);
    auto* middle     = addShotLayer(backTrack, 48000, 22);
    auto* lastBack   = addShotLayer(backTrack, 96000, 33);
    auto* lastFront  = addShotLayer(frontTrack, 96000, 33);
    ASSERT_NE(firstBack, nullptr);
    ASSERT_NE(firstFront, nullptr);
    ASSERT_NE(middle, nullptr);
    ASSERT_NE(lastBack, nullptr);
    ASSERT_NE(lastFront, nullptr);

    rt::PropertiesPanel panel;
    panel.setTimeline(&timeline);
    panel.setMultiSelection({firstBack, firstFront, lastBack, lastFront});

    QComboBox* shotCombo = nullptr;
    for (auto* combo : panel.findChildren<QComboBox*>()) {
        if (combo->toolTip() == QStringLiteral("Select a camera shot preset")) {
            shotCombo = combo;
            break;
        }
    }
    ASSERT_NE(shotCombo, nullptr);
    shotCombo->addItem(QStringLiteral("New Shot"));
    shotCombo->setCurrentIndex(shotCombo->count() - 1);

    std::vector<uint64_t> requestedGroups;
    QObject::connect(&panel, &rt::PropertiesPanel::shotSwitchRequested,
                     [&requestedGroups](uint64_t groupId, const std::string&) {
        requestedGroups.push_back(groupId);
    });

    emit shotCombo->activated(shotCombo->currentIndex());

    ASSERT_EQ(requestedGroups.size(), 2u);
    EXPECT_EQ(requestedGroups[0], 11u);
    EXPECT_EQ(requestedGroups[1], 33u);
    EXPECT_EQ(middle->groupId(), 22u);
}

TEST(PropertiesPanel, OverlappingSyncedShotInstancesRemainIndependent)
{
    rt::Timeline timeline;
    rt::Track* backTrack = timeline.addVideoTrack("V1");
    rt::Track* frontTrack = timeline.addVideoTrack("V2");
    ASSERT_NE(backTrack, nullptr);
    ASSERT_NE(frontTrack, nullptr);

    auto addLayer = [](rt::Track* track, int64_t start, int32_t syncLine) {
        auto owned = std::make_unique<rt::VideoClip>();
        owned->setTimelineIn(start);
        owned->setDuration(96000); // deliberately overlaps the next instance
        owned->setGroupId(11);     // reproduces a legacy shared group ID
        owned->setSyncLine(syncLine);
        owned->setShotName("Only One (Close)");
        return static_cast<rt::VideoClip*>(track->addClip(std::move(owned)));
    };

    auto* firstBack  = addLayer(backTrack, 0, 10);
    auto* firstFront = addLayer(frontTrack, 0, 10);
    auto* laterBack  = addLayer(backTrack, 48000, 30);
    auto* laterFront = addLayer(frontTrack, 48000, 30);
    ASSERT_NE(firstBack, nullptr);
    ASSERT_NE(firstFront, nullptr);
    ASSERT_NE(laterBack, nullptr);
    ASSERT_NE(laterFront, nullptr);

    rt::PropertiesPanel panel;
    panel.setTimeline(&timeline);
    panel.setMultiSelection({firstBack, firstFront, laterBack, laterFront});

    QComboBox* shotCombo = nullptr;
    for (auto* combo : panel.findChildren<QComboBox*>()) {
        if (combo->toolTip() == QStringLiteral("Select a camera shot preset")) {
            shotCombo = combo;
            break;
        }
    }
    ASSERT_NE(shotCombo, nullptr);
    shotCombo->addItem(QStringLiteral("Only One (Forecast)"));
    shotCombo->setCurrentIndex(shotCombo->count() - 1);

    std::vector<uint64_t> requestedGroups;
    QObject::connect(&panel, &rt::PropertiesPanel::shotSwitchRequested,
                     [&requestedGroups](uint64_t groupId, const std::string&) {
        requestedGroups.push_back(groupId);
    });

    emit shotCombo->activated(shotCombo->currentIndex());

    ASSERT_EQ(requestedGroups.size(), 2u);
    EXPECT_NE(requestedGroups[0], requestedGroups[1]);
    EXPECT_NE(requestedGroups[0], 11u);
    EXPECT_NE(requestedGroups[1], 11u);
    EXPECT_EQ(firstBack->groupId(), requestedGroups[0]);
    EXPECT_EQ(firstFront->groupId(), requestedGroups[0]);
    EXPECT_EQ(laterBack->groupId(), requestedGroups[1]);
    EXPECT_EQ(laterFront->groupId(), requestedGroups[1]);
}

TEST(PropertiesPanel, ShotLayersWithIncompleteIdentityRequestOneSwitch)
{
    // Older/manual edits can leave a background without its character's
    // sync backlink, or give the two layers separate group IDs.
    for (int scenario = 0; scenario < 6; ++scenario) {
        for (bool backgroundFirst : {false, true}) {
            rt::Timeline timeline;
            auto* backTrack = timeline.addVideoTrack("V1");
            auto* frontTrack = timeline.addVideoTrack("V2");
            auto addLayer = [](rt::Track* track, const char* layer,
                               uint64_t group, int32_t sync) {
                auto clip = std::make_unique<rt::VideoClip>();
                clip->setDuration(48000);
                clip->setShotName("MARIAN (Default)");
                clip->setLayerId(layer);
                clip->setGroupId(group);
                clip->setSyncLine(sync);
                return track->addClip(std::move(clip));
            };
            auto* back = addLayer(backTrack, "background_0", 42,
                                  scenario == 3 ? 11 : -1);
            auto* front = addLayer(frontTrack, "char_0",
                                   scenario == 0 ? 42 : 43,
                                   scenario == 0 || scenario == 2 || scenario == 3
                                       ? 10 : -1);
            if (scenario == 4) front->setLayerId("background_0");
            if (scenario == 5) front->setShotName("Another Shot");
            rt::PropertiesPanel panel;
            panel.setTimeline(&timeline);
            panel.setMultiSelection(backgroundFirst
                ? std::vector<rt::Clip*>{back, front}
                : std::vector<rt::Clip*>{front, back});
            QComboBox* shotCombo = nullptr;
            for (auto* combo : panel.findChildren<QComboBox*>())
                if (combo->toolTip() == QStringLiteral("Select a camera shot preset"))
                    shotCombo = combo;
            ASSERT_NE(shotCombo, nullptr);
            shotCombo->addItem(QStringLiteral("TRONY (Close-Up)"));
            shotCombo->setCurrentIndex(shotCombo->count() - 1);
            std::vector<uint64_t> requests;
            QObject::connect(&panel, &rt::PropertiesPanel::shotSwitchRequested,
                             [&requests](uint64_t group, const std::string&) {
                requests.push_back(group);
            });
            emit shotCombo->activated(shotCombo->currentIndex());
            ASSERT_EQ(requests.size(), scenario < 3 ? 1u : 2u)
                << "scenario=" << scenario
                << " backgroundFirst=" << backgroundFirst;
            if (scenario < 3) {
                EXPECT_EQ(back->groupId(), requests.front());
                EXPECT_EQ(front->groupId(), requests.front());
            } else {
                EXPECT_NE(back->groupId(), front->groupId());
            }
        }
    }
}

TEST(GraphicsEditorPanel, TextAppearanceAppliesWithoutShadowEnabled)
{
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::GraphicClip>(track);
    clip.setDuration(48000);
    auto* layer = clip.addTextLayer("appearance");
    ASSERT_NE(layer, nullptr);

    rt::GraphicsEditorPanel panel;
    panel.setClip(&clip, &track);

    auto* shadow = panel.findChild<QCheckBox*>(
        QStringLiteral("graphicsShadowCheck"));
    auto* stroke = panel.findChild<QCheckBox*>(
        QStringLiteral("graphicsStrokeCheck"));
    auto* background = panel.findChild<QCheckBox*>(
        QStringLiteral("graphicsBackgroundCheck"));
    auto* backgroundSize = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("graphicsBackgroundSize"));
    auto* backgroundOpacity = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("graphicsBackgroundOpacity"));
    ASSERT_NE(shadow, nullptr);
    ASSERT_NE(stroke, nullptr);
    ASSERT_NE(background, nullptr);
    ASSERT_NE(backgroundSize, nullptr);
    ASSERT_NE(backgroundOpacity, nullptr);
    EXPECT_FALSE(shadow->isChecked());

    stroke->setChecked(true);
    background->setChecked(true);

    EXPECT_TRUE(layer->backgroundEnabled());
    EXPECT_GT(layer->backgroundPadding(), 0.0f);
    EXPECT_GT((layer->backgroundColor() >> 24) & 0xFFu, 0u);
    // Whole-layer edits land on the layer appearance; style runs exist only
    // for character-range overrides, and the renderer falls back to the
    // layer appearance for unstyled text (ClipRenderers resolved fallback).
    const auto& app = layer->appearance();
    ASSERT_FALSE(app.strokes.empty());
    EXPECT_TRUE(app.strokes.front().enabled);
    EXPECT_TRUE(app.shadows.empty() || !app.shadows.front().enabled);
    for (const auto& run : layer->styleRuns()) {
        EXPECT_TRUE(run.appearance.strokeEnabled);
        EXPECT_TRUE(run.appearance.backgroundEnabled);
        EXPECT_FALSE(run.appearance.shadowEnabled);
    }
}

TEST(GraphicsEditorPanel, TextLayerEyeTogglesRenderedVisibility)
{
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::GraphicClip>(track);
    clip.setDuration(48000);
    auto* layer = clip.addTextLayer("toggle me");
    ASSERT_NE(layer, nullptr);

    rt::GraphicsEditorPanel panel;
    panel.setClip(&clip, &track);
    auto* eye = panel.findChild<QToolButton*>(
        QStringLiteral("graphicsLayerVisibilityButton"));
    ASSERT_NE(eye, nullptr);

    QSignalSpy changed(&panel, &rt::GraphicsEditorPanel::propertyChanged);
    EXPECT_TRUE(layer->isVisible());
    eye->click();
    EXPECT_FALSE(layer->isVisible());
    EXPECT_EQ(changed.count(), 1);
    eye->click();
    EXPECT_TRUE(layer->isVisible());
    EXPECT_EQ(changed.count(), 2);
}

TEST(GraphicsEditorPanel, StaticTextEditsDoNotCreateHiddenKeyframes)
{
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::GraphicClip>(track);
    clip.setDuration(48000);
    auto* layer = clip.addTextLayer("static");
    ASSERT_NE(layer, nullptr);

    rt::GraphicsEditorPanel panel;
    panel.setClip(&clip, &track);
    auto* tracking = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("graphicsTrackingSpin"));
    auto* positionX = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("graphicsPositionXSpin"));
    ASSERT_NE(tracking, nullptr);
    ASSERT_NE(positionX, nullptr);

    tracking->setValue(25.0);
    tracking->valueScrubbed(25.0);
    positionX->setValue(640.0);
    positionX->valueScrubbed(640.0);

    EXPECT_EQ(layer->tracking().keyframeCount(), 0u);
    EXPECT_FLOAT_EQ(layer->tracking().defaultValue(), 25.0f);
    EXPECT_EQ(layer->transform().posX.keyframeCount(), 0u);
    EXPECT_FLOAT_EQ(layer->transform().posX.defaultValue(), 640.0f);
}

// ═══════════════════════════════════════════════════════════════════════════
//  QApplication fixture
// ═══════════════════════════════════════════════════════════════════════════

static int    s_argc = 1;
static char   s_arg0[] = "test_properties";
static char*  s_argv[] = { s_arg0, nullptr };

class PropertiesTestEnv : public ::testing::Environment
{
public:
    void SetUp() override
    {
        if (!QApplication::instance())
            m_app = new QApplication(s_argc, s_argv);
    }
    void TearDown() override {}
private:
    QApplication* m_app{nullptr};
};

static auto* g_env = ::testing::AddGlobalTestEnvironment(new PropertiesTestEnv);

class DeleteProbeWidget : public QWidget
{
public:
    int deletePresses{0};

protected:
    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Delete
            || event->key() == Qt::Key_Backspace) {
            ++deletePresses;
        }
        QWidget::keyPressEvent(event);
    }
};

static rt::PropertyRow* findEffectPropertyRow(rt::EffectControlsPanel& panel,
                                              const QString& name)
{
    for (auto* row : panel.propertyRows())
        if (row && row->propertyName() == name) return row;
    return nullptr;
}

static QToolButton* findKeyframeDiamond(rt::PropertyRow* row)
{
    if (!row) return nullptr;
    for (auto* button : row->findChildren<QToolButton*>())
        if (button->text() == QStringLiteral("\u25C6")) return button;
    return nullptr;
}

// ═══════════════════════════════════════════════════════════════════════════
//  ScrubbySpinBox tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(ScrubbySpinBox, DefaultConstruction)
{
    rt::ScrubbySpinBox spin;
    EXPECT_FALSE(spin.isScrubbing());
    EXPECT_DOUBLE_EQ(spin.scrubStep(), 0.01);
    EXPECT_DOUBLE_EQ(spin.fineMultiplier(), 0.1);
    EXPECT_DOUBLE_EQ(spin.coarseMultiplier(), 10.0);
}

TEST(ScrubbySpinBox, SetScrubStep)
{
    rt::ScrubbySpinBox spin;
    spin.setScrubStep(0.5);
    EXPECT_DOUBLE_EQ(spin.scrubStep(), 0.5);
}

TEST(ScrubbySpinBox, SetMultipliers)
{
    rt::ScrubbySpinBox spin;
    spin.setFineMultiplier(0.05);
    spin.setCoarseMultiplier(20.0);
    EXPECT_DOUBLE_EQ(spin.fineMultiplier(), 0.05);
    EXPECT_DOUBLE_EQ(spin.coarseMultiplier(), 20.0);
}

TEST(ScrubbySpinBox, ShiftScrubsInBigStepsAndCtrlInFineOnes)
{
    // Premiere's hot text: Shift-drag = bigger steps, Ctrl-drag = finer.
    auto scrub = [](Qt::KeyboardModifiers modifiers) {
        rt::ScrubbySpinBox spin;
        spin.setRange(-100000.0, 100000.0);
        spin.setDecimals(3);
        spin.setScrubStep(1.0);
        spin.setValue(0.0);
        auto send = [&](QEvent::Type type, int x, Qt::MouseButtons buttons) {
            const QPointF global(400 + x, 400);
            QMouseEvent event(type, QPointF(10 + x, 10), global, Qt::LeftButton,
                              buttons, modifiers);
            QApplication::sendEvent(&spin, &event);
        };
        send(QEvent::MouseButtonPress, 0, Qt::LeftButton);
        send(QEvent::MouseMove, 5, Qt::LeftButton);    // past the drag threshold
        send(QEvent::MouseMove, 25, Qt::LeftButton);   // 20 px of scrub
        send(QEvent::MouseButtonRelease, 25, Qt::NoButton);
        return spin.value();
    };

    const double plain = scrub(Qt::NoModifier);
    ASSERT_GT(plain, 0.0);
    EXPECT_NEAR(scrub(Qt::ShiftModifier), plain * 10.0, 1e-6);
    EXPECT_NEAR(scrub(Qt::ControlModifier), plain * 0.1, 1e-6);
}

// Weight: slow, careful drags move the value a quarter as far as the same
// distance flicked quickly (Premiere's hot text barely moves on slow nudges).
TEST(ScrubGesture, SpeedGainRampsFromSlowToFull)
{
    using G = rt::ScrubGesture;
    EXPECT_DOUBLE_EQ(G::speedGain(0.0), G::kSlowGain);
    EXPECT_DOUBLE_EQ(G::speedGain(G::kSlowSpeed), G::kSlowGain);
    EXPECT_DOUBLE_EQ(G::speedGain(G::kFastSpeed), 1.0);
    EXPECT_DOUBLE_EQ(G::speedGain(5000.0), 1.0);
    double last = G::speedGain(G::kSlowSpeed);
    for (double v = G::kSlowSpeed + 50.0; v <= G::kFastSpeed; v += 50.0) {
        EXPECT_GT(G::speedGain(v), last);
        last = G::speedGain(v);
    }
}

TEST(ScrubbySpinBox, SlowDragsMoveLessThanFastOnesOverTheSameDistance)
{
    // 200 px in 10 px moves, `msPerMove` apart.
    auto scrub = [](quint64 msPerMove) {
        rt::ScrubbySpinBox spin;
        spin.setRange(-100000.0, 100000.0);
        spin.setDecimals(3);
        spin.setScrubStep(1.0);
        spin.setValue(0.0);
        quint64 t = 1000;
        auto send = [&](QEvent::Type type, int x, Qt::MouseButtons buttons) {
            const QPointF global(400 + x, 400);
            QMouseEvent event(type, QPointF(10 + x, 10), global, Qt::LeftButton,
                              buttons, Qt::NoModifier);
            event.setTimestamp(t);
            QApplication::sendEvent(&spin, &event);
        };
        send(QEvent::MouseButtonPress, 0, Qt::LeftButton);
        send(QEvent::MouseMove, 5, Qt::LeftButton);   // engages
        for (int x = 15; x <= 205; x += 10) {
            t += msPerMove;
            send(QEvent::MouseMove, x, Qt::LeftButton);
        }
        send(QEvent::MouseButtonRelease, 205, Qt::NoButton);
        return spin.value();
    };
    const double slow = scrub(200);   // 50 px/s: careful nudging
    const double fast = scrub(8);     // 1250 px/s: a flick
    EXPECT_NEAR(slow, 200.0 * rt::ScrubGesture::kSlowGain, 1.0);
    EXPECT_GT(fast, 150.0);           // full rate once up to speed
    EXPECT_LE(fast, 200.0);
}

TEST(ScrubbySpinBox, IntegerMode)
{
    rt::ScrubbySpinBox spin;
    spin.setIntegerMode();
    EXPECT_EQ(spin.decimals(), 0);
    EXPECT_DOUBLE_EQ(spin.scrubStep(), 1.0);
    EXPECT_DOUBLE_EQ(spin.singleStep(), 1.0);
}

TEST(ScrubbySpinBox, IntValueConvenience)
{
    rt::ScrubbySpinBox spin;
    spin.setIntegerMode();
    spin.setRange(0, 100);
    spin.setIntValue(42);
    EXPECT_EQ(spin.intValue(), 42);
}

TEST(ScrubbySpinBox, RangeAndValue)
{
    rt::ScrubbySpinBox spin;
    spin.setRange(-100.0, 100.0);
    spin.setValue(50.5);
    EXPECT_DOUBLE_EQ(spin.value(), 50.5);
    EXPECT_DOUBLE_EQ(spin.minimum(), -100.0);
    EXPECT_DOUBLE_EQ(spin.maximum(), 100.0);
}

TEST(ScrubbySpinBox, Decimals)
{
    rt::ScrubbySpinBox spin;
    spin.setDecimals(4);
    EXPECT_EQ(spin.decimals(), 4);
}

TEST(ScrubbySpinBox, Suffix)
{
    rt::ScrubbySpinBox spin;
    spin.setSuffix(" px");
    EXPECT_EQ(spin.suffix(), QString(" px"));
}

TEST(ScrubbySpinBox, ScrubStartValueInitial)
{
    rt::ScrubbySpinBox spin;
    EXPECT_DOUBLE_EQ(spin.scrubStartValue(), 0.0);
}

// ═══════════════════════════════════════════════════════════════════════════
//  PropertiesPanel — construction
// ═══════════════════════════════════════════════════════════════════════════

TEST(PropertiesPanel, DefaultConstruction)
{
    rt::PropertiesPanel panel;
    EXPECT_EQ(panel.clip(), nullptr);
    EXPECT_EQ(panel.track(), nullptr);
    EXPECT_EQ(panel.commandStack(), nullptr);

    // All widget accessors should return non-null
    EXPECT_NE(panel.labelEdit(), nullptr);
    EXPECT_NE(panel.enabledCheck(), nullptr);
    EXPECT_NE(panel.speedSpin(), nullptr);
    EXPECT_NE(panel.posXSpin(), nullptr);
    EXPECT_NE(panel.posYSpin(), nullptr);
    EXPECT_NE(panel.scaleXSpin(), nullptr);
    EXPECT_NE(panel.scaleYSpin(), nullptr);
    EXPECT_NE(panel.rotationSpin(), nullptr);
    EXPECT_NE(panel.opacitySpin(), nullptr);
}

TEST(PropertiesPanel, SizeHint)
{
    rt::PropertiesPanel panel;
    QSize hint = panel.sizeHint();
    EXPECT_GT(hint.width(), 0);
    EXPECT_GT(hint.height(), 0);
}

// ═══════════════════════════════════════════════════════════════════════════
//  PropertiesPanel — SpineClip binding
// ═══════════════════════════════════════════════════════════════════════════

TEST(PropertiesPanel, BindSpineClip)
{
    rt::PropertiesPanel panel;
    rt::SpineClip clip;
    clip.setLabel("TestCharacter");
    clip.setCharacterName("Modernia");
    clip.setOutfit("outfit_01");
    clip.setStance(rt::CharacterStance::Aim);
    clip.setAnimationName("walk");
    clip.setLooping(false);
    clip.setTalking(true);
    clip.setAnimationSpeed(1.5f);
    clip.setSpeed(2.0);
    clip.setEnabled(false);

    panel.setClip(&clip);

    // Identity
    EXPECT_EQ(panel.labelEdit()->text().toStdString(), "TestCharacter");
    EXPECT_FALSE(panel.enabledCheck()->isChecked());
    EXPECT_DOUBLE_EQ(panel.speedSpin()->value(), 200.0);

    // Spine-specific
    EXPECT_EQ(panel.characterCombo()->currentText().toStdString(), "Modernia");
    EXPECT_EQ(panel.outfitCombo()->currentText().toStdString(), "outfit_01");
    EXPECT_EQ(panel.stanceCombo()->currentIndex(), 1); // Aim
    EXPECT_EQ(panel.animationCombo()->currentText().toStdString(), "walk");
    EXPECT_FALSE(panel.loopingCheck()->isChecked());
    EXPECT_TRUE(panel.talkingCheck()->isChecked());
    EXPECT_FLOAT_EQ(static_cast<float>(panel.animSpeedSpin()->value()), 1.5f);
}

TEST(PropertiesPanel, SpinePropertyChanges)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::SpineClip>(track);
    clip.setCharacterName("Crown");

    panel.setClip(&clip, &track);
    QSignalSpy spy(&panel, &rt::PropertiesPanel::propertyChanged);

    // Change character name via the combo box
    panel.characterCombo()->addItem("Dorothy");
    panel.characterCombo()->setCurrentText("Dorothy");
    EXPECT_EQ(clip.characterName(), "Dorothy");
    EXPECT_GE(spy.count(), 1);

    // Change animation
    panel.animationCombo()->addItem("run");
    panel.animationCombo()->setCurrentText("run");
    EXPECT_EQ(clip.animationName(), "run");

    // Change stance
    panel.stanceCombo()->setCurrentIndex(2); // Cover
    EXPECT_EQ(clip.stance(), rt::CharacterStance::Cover);

    // Change looping
    panel.loopingCheck()->setChecked(true);
    EXPECT_TRUE(clip.isLooping());

    // Change talking
    panel.talkingCheck()->setChecked(false);
    EXPECT_FALSE(clip.isTalking());
}

// Selecting several clips of the same character (e.g. across shots) shows the
// Animation section, and one expression change applies to all of them as a
// single undoable step.  Non-character clips in the selection don't block it.
TEST(PropertiesPanel, MultiSelectSameCharacterChangesAllExpressions)
{
    rt::Timeline timeline;
    rt::Track* v1 = timeline.addVideoTrack("V1");
    rt::Track* v2 = timeline.addVideoTrack("V2");
    ASSERT_NE(v1, nullptr);
    ASSERT_NE(v2, nullptr);

    auto addSpine = [](rt::Track* track, int64_t start, const char* character) {
        auto owned = std::make_unique<rt::SpineClip>();
        owned->setCharacterName(character);
        owned->setAnimationName("idle");
        owned->setTimelineIn(start);
        owned->setDuration(48000);
        return static_cast<rt::SpineClip*>(track->addClip(std::move(owned)));
    };
    rt::SpineClip* sinA = addSpine(v2, 0, "Sin");
    rt::SpineClip* sinB = addSpine(v2, 96000, "Sin");
    rt::SpineClip* sinC = addSpine(v2, 192000, "Sin");
    auto bgOwned = std::make_unique<rt::VideoClip>();
    bgOwned->setDuration(48000);
    auto* background = v1->addClip(std::move(bgOwned));
    ASSERT_TRUE(sinA && sinB && sinC && background);

    rt::PropertiesPanel panel;
    rt::CommandStack stack;
    panel.setCommandStack(&stack);
    panel.setTimeline(&timeline);
    panel.setMultiSelection({sinA, background, sinB, sinC});

    ASSERT_TRUE(panel.animationCombo()->isVisibleTo(&panel));
    panel.animationCombo()->addItem("angry");
    panel.animationCombo()->setCurrentText("angry");
    EXPECT_EQ(sinA->animationName(), "angry");
    EXPECT_EQ(sinB->animationName(), "angry");
    EXPECT_EQ(sinC->animationName(), "angry");
    EXPECT_EQ(sinB->label(), "Sin - angry");

    panel.talkingCheck()->setChecked(!sinA->isTalking());
    EXPECT_EQ(sinB->isTalking(), sinA->isTalking());
    EXPECT_EQ(sinC->isTalking(), sinA->isTalking());

    ASSERT_TRUE(stack.undo());   // talking
    ASSERT_TRUE(stack.undo());   // expression, all three in one step
    EXPECT_EQ(sinA->animationName(), "idle");
    EXPECT_EQ(sinB->animationName(), "idle");
    EXPECT_EQ(sinC->animationName(), "idle");

    // Two different characters: no shared expression to set.
    rt::SpineClip* sugar = addSpine(v2, 288000, "Sugar");
    ASSERT_NE(sugar, nullptr);
    panel.clearClip();
    panel.setMultiSelection({sinA, sugar});
    EXPECT_FALSE(panel.animationCombo()->isVisibleTo(&panel));
}

// Clips of different characters: the settings they share (Talking, Loop,
// Flip) show for all of them, a mix as a partial check, and one click sets
// every clip in one undo step.  It used to show one clip's full properties,
// and edits reached only that character.
TEST(PropertiesPanel, DifferentCharactersShareTalkingLoopAndFlip)
{
    rt::Timeline timeline;
    rt::Track* v1 = timeline.addVideoTrack("V1");
    auto add = [v1](int64_t start, const char* character, bool talking) {
        auto owned = std::make_unique<rt::SpineClip>();
        owned->setCharacterName(character);
        owned->setAnimationName("idle");
        owned->setTimelineIn(start);
        owned->setDuration(48000);
        owned->setTalking(talking);
        return static_cast<rt::SpineClip*>(v1->addClip(std::move(owned)));
    };
    rt::SpineClip* sin = add(0, "Sin", true);
    rt::SpineClip* sugar = add(96000, "Sugar", false);
    ASSERT_TRUE(sin && sugar);

    rt::PropertiesPanel panel;
    rt::CommandStack stack;
    panel.setCommandStack(&stack);
    panel.setTimeline(&timeline);
    panel.setMultiSelection({sin, sugar});

    EXPECT_FALSE(panel.animationCombo()->isVisibleTo(&panel));   // per character
    ASSERT_TRUE(panel.talkingCheck()->isVisibleTo(&panel));
    ASSERT_TRUE(panel.loopingCheck()->isVisibleTo(&panel));
    ASSERT_TRUE(panel.flipHCheck()->isVisibleTo(&panel));
    EXPECT_EQ(panel.talkingCheck()->checkState(), Qt::PartiallyChecked);

    panel.talkingCheck()->click();   // mixed -> Checked: both talk
    EXPECT_TRUE(sin->isTalking());
    EXPECT_TRUE(sugar->isTalking());
    EXPECT_EQ(panel.talkingCheck()->checkState(), Qt::Checked);

    const bool loop = sin->isLooping();
    panel.loopingCheck()->setChecked(!loop);
    EXPECT_EQ(sin->isLooping(), !loop);
    EXPECT_EQ(sugar->isLooping(), !loop);

    panel.flipHCheck()->setChecked(true);
    EXPECT_LT(sin->scaleX().evaluate(0), 0.0f);
    EXPECT_LT(sugar->scaleX().evaluate(0), 0.0f);

    ASSERT_TRUE(stack.undo());   // flip, both in one step
    EXPECT_GT(sin->scaleX().evaluate(0), 0.0f);
    EXPECT_GT(sugar->scaleX().evaluate(0), 0.0f);
    ASSERT_TRUE(stack.undo());   // loop
    ASSERT_TRUE(stack.undo());   // talking
    EXPECT_TRUE(sin->isTalking());
    EXPECT_FALSE(sugar->isTalking());
    EXPECT_EQ(panel.talkingCheck()->checkState(), Qt::PartiallyChecked);

    // One clip again: its full controls are back, no mixed state.
    panel.setClip(sin, v1);
    EXPECT_TRUE(panel.animationCombo()->isVisibleTo(&panel));
    EXPECT_TRUE(panel.scaleXSpin()->isVisibleTo(&panel));
    EXPECT_FALSE(panel.talkingCheck()->isTristate());
}

// ═══════════════════════════════════════════════════════════════════════════
//  PropertiesPanel — VideoClip binding
// ═══════════════════════════════════════════════════════════════════════════

TEST(PropertiesPanel, BindVideoClip)
{
    rt::PropertiesPanel panel;
    rt::VideoClip clip;
    clip.setLabel("MyVideo");
    clip.setMediaPath("/path/to/video.mp4");
    clip.setVolume(0.75f);
    clip.setSpeed(1.5);

    panel.setClip(&clip);

    EXPECT_EQ(panel.labelEdit()->text().toStdString(), "MyVideo");
    EXPECT_DOUBLE_EQ(panel.speedSpin()->value(), 150.0);
    EXPECT_EQ(panel.mediaPathLabel()->text().toStdString(), "/path/to/video.mp4");
    EXPECT_FLOAT_EQ(static_cast<float>(panel.volumeSpin()->value()), 0.75f);
}

TEST(PropertiesPanel, VideoVolumeChange)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::VideoClip>(track);
    clip.setVolume(1.0f);

    panel.setClip(&clip, &track);
    QSignalSpy spy(&panel, &rt::PropertiesPanel::propertyChanged);

    panel.volumeSpin()->setValue(0.5);
    panel.volumeSpin()->editingFinished();

    EXPECT_FLOAT_EQ(clip.volume(), 0.5f);
    EXPECT_GE(spy.count(), 1);
}

// ═══════════════════════════════════════════════════════════════════════════
//  PropertiesPanel — AudioClip binding
// ═══════════════════════════════════════════════════════════════════════════

TEST(PropertiesPanel, BindAudioClip)
{
    rt::PropertiesPanel panel;
    rt::AudioClip clip;
    clip.setLabel("BGM");
    clip.setFadeInDuration(4800);
    clip.setFadeOutDuration(9600);

    panel.setClip(&clip);

    EXPECT_EQ(panel.labelEdit()->text().toStdString(), "BGM");
    EXPECT_NE(panel.audioVolumeSpin(), nullptr);
    EXPECT_NE(panel.panSpin(), nullptr);
    EXPECT_DOUBLE_EQ(panel.fadeInSpin()->value(), 4800.0);
    EXPECT_DOUBLE_EQ(panel.fadeOutSpin()->value(), 9600.0);
}

namespace {
/// Live audio-effect headers in Effect Controls, in order, by title.
QStringList audioFxHeaderTitles(QWidget& panel)
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QStringList out;
    for (auto* h : panel.findChildren<QWidget*>(QStringLiteral("audioFxHeader")))
        out << h->property("audioFxTitle").toString();
    return out;
}
QWidget* audioFxHeader(QWidget& panel, int index)
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    const auto all = panel.findChildren<QWidget*>(QStringLiteral("audioFxHeader"));
    return index < all.size() ? all[index] : nullptr;
}
} // namespace

// Premiere: each audio effect is its own entry in Effect Controls (as well as
// in Properties). A chain change made elsewhere shows after refreshAudioFx().
TEST(EffectControlsPanel, ListsEachAudioEffectUnderItsOwnHeader)
{
    rt::Track track(rt::TrackType::Audio, "A1");
    auto& clip = addToTrack<rt::AudioClip>(track);
    clip.audioFx().add(rt::audiofx::ProcessorKind::HologramVoice);

    rt::EffectControlsPanel panel;
    panel.setClip(&clip, &track);
    EXPECT_EQ(audioFxHeaderTitles(panel), QStringList{QStringLiteral("Hologram Voice")});
    EXPECT_EQ(panel.findChildren<QWidget*>(QStringLiteral("audioFxBody")).size(), 1);

    // Added from somewhere else (a drop, the Properties panel).
    clip.audioFx().add(rt::audiofx::ProcessorKind::Reverb);
    panel.refreshAudioFx();
    EXPECT_EQ(audioFxHeaderTitles(panel),
              (QStringList{QStringLiteral("Hologram Voice"), QStringLiteral("Studio Reverb")}));

    // Video clips have no audio effect chain to show.
    rt::Track vtrack(rt::TrackType::Video, "V1");
    auto& video = addToTrack<rt::VideoClip>(vtrack);
    panel.setClip(&video, &vtrack);
    EXPECT_TRUE(audioFxHeaderTitles(panel).isEmpty());
}

// Premiere: click an audio effect's header to select it, Ctrl+C, select
// another audio clip, Ctrl+V — the effect arrives with its settings.
TEST(EffectControlsPanel, AudioEffectSelectsCopiesPastesTogglesAndDeletes)
{
    rt::CommandStack stack;
    rt::Track track(rt::TrackType::Audio, "A1");
    auto& source = addToTrack<rt::AudioClip>(track);
    auto& target = addToTrack<rt::AudioClip>(track);
    target.setTimelineIn(rt::kTicksPerSecond * 10);
    auto* hv = static_cast<rt::audiofx::ParamProcessor*>(
        source.audioFx().add(rt::audiofx::ProcessorKind::HologramVoice));
    hv->setParam(0, 35.0f);   // Mix

    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.resize(500, 700);
    panel.show();
    panel.setClip(&source, &track);
    QApplication::processEvents();

    QWidget* header = audioFxHeader(panel, 0);
    ASSERT_NE(header, nullptr);
    QTest::mouseClick(header, Qt::LeftButton, Qt::NoModifier, QPoint(120, 14));
    EXPECT_TRUE(panel.hasSelectedEffect());
    EXPECT_EQ(panel.selectedAudioFxIndex(), 0);

    panel.copySelectedEffect();
    EXPECT_TRUE(panel.hasCopiedEffect());

    panel.setClip(&target, &track);
    panel.pasteEffect();
    ASSERT_EQ(target.audioFx().size(), 1u);
    EXPECT_EQ(rt::audiofx::processorKindOf(target.audioFx().at(0)),
              rt::audiofx::ProcessorKind::HologramVoice);
    EXPECT_FLOAT_EQ(static_cast<const rt::audiofx::ParamProcessor&>(target.audioFx().at(0)).param(0),
                    35.0f);
    EXPECT_EQ(audioFxHeaderTitles(panel), QStringList{QStringLiteral("Hologram Voice")});
    EXPECT_EQ(panel.selectedAudioFxIndex(), 0);   // the pasted effect is selected
    ASSERT_TRUE(stack.undo());
    EXPECT_TRUE(target.audioFx().empty());
    ASSERT_TRUE(stack.redo());
    ASSERT_EQ(target.audioFx().size(), 1u);

    // A copied audio effect never lands on a video clip.
    rt::Track vtrack(rt::TrackType::Video, "V1");
    auto& video = addToTrack<rt::VideoClip>(vtrack);
    panel.setClip(&video, &vtrack);
    panel.pasteEffect();
    EXPECT_EQ(video.effects().effectCount(), 0u);

    // fx toggle turns it off; Delete removes it.
    panel.setClip(&target, &track);
    auto* fxToggle = audioFxHeader(panel, 0)->findChild<QToolButton*>(QStringLiteral("audioFxEnable"));
    ASSERT_NE(fxToggle, nullptr);
    fxToggle->click();
    EXPECT_FALSE(target.audioFx().at(0).isEnabled());

    QTest::mouseClick(audioFxHeader(panel, 0), Qt::LeftButton, Qt::NoModifier, QPoint(120, 14));
    QTest::keyClick(&panel, Qt::Key_Delete);
    EXPECT_TRUE(target.audioFx().empty());
    EXPECT_FALSE(panel.hasSelectedEffect());
}

TEST(PropertiesPanel, AudioFadeChanges)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Audio, "T1");
    auto& clip = addToTrack<rt::AudioClip>(track);
    clip.setFadeInDuration(0);
    clip.setFadeOutDuration(0);

    panel.setClip(&clip, &track);

    panel.fadeInSpin()->setValue(2400);
    panel.fadeInSpin()->editingFinished();
    EXPECT_EQ(clip.fadeInDuration(), 2400);

    panel.fadeOutSpin()->setValue(4800);
    panel.fadeOutSpin()->editingFinished();
    EXPECT_EQ(clip.fadeOutDuration(), 4800);
}

TEST(TimelinePanel, PasteAudioAttributesCopiesTracksAndUndoRestoresThem)
{
    rt::Timeline timeline;
    rt::Track* audioTrack = timeline.addAudioTrack("A1");

    auto source = std::make_unique<rt::AudioClip>();
    source->setTimelineIn(0);
    source->setDuration(48000);
    source->volume().addKeyframe(0, 0.25f);
    source->volume().addKeyframe(24000, 0.75f);
    source->pan().setDefaultValue(-0.4f);
    rt::AudioClip* sourcePtr = source.get();
    const uint64_t sourceId = source->id();
    ASSERT_NE(audioTrack->addClip(std::move(source)), nullptr);

    auto target = std::make_unique<rt::AudioClip>();
    target->setTimelineIn(48000);
    target->setDuration(48000);
    target->volume().addKeyframe(0, 0.9f);
    target->volume().addKeyframe(12000, 0.7f);
    target->pan().setDefaultValue(0.2f);
    rt::AudioClip* targetPtr = target.get();
    const uint64_t targetId = target->id();
    ASSERT_NE(audioTrack->addClip(std::move(target)), nullptr);

    rt::CommandStack stack;
    rt::TimelinePanel panel;
    panel.setCommandStack(&stack);
    panel.setTimeline(&timeline);

    size_t audioTrackIndex = SIZE_MAX;
    for (size_t i = 0; i < timeline.trackCount(); ++i) {
        if (timeline.track(i)->findClipIndexById(sourceId)
            < timeline.track(i)->clipCount()) {
            audioTrackIndex = i;
            break;
        }
    }
    ASSERT_NE(audioTrackIndex, SIZE_MAX);

    panel.selection().selectClip({audioTrackIndex, sourceId});
    panel.copyAttributesFromSelection();
    panel.selection().selectClip({audioTrackIndex, targetId});

    bool acceptedPasteDialog = false;
    QTimer::singleShot(0, [&acceptedPasteDialog]() {
        if (auto* dialog = qobject_cast<QDialog*>(
                QApplication::activeModalWidget())) {
            acceptedPasteDialog = true;
            dialog->accept();
        }
    });
    panel.showPasteAttributesDialog();
    ASSERT_TRUE(acceptedPasteDialog);

    ASSERT_EQ(targetPtr->volume().keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(targetPtr->volume().keyframe(0).value, 0.25f);
    EXPECT_FLOAT_EQ(targetPtr->volume().keyframe(1).value, 0.75f);
    EXPECT_EQ(targetPtr->pan().keyframeCount(), 0u);
    EXPECT_FLOAT_EQ(targetPtr->pan().defaultValue(), -0.4f);

    // The inspector reads the pasted model value shown to the user.
    rt::PropertiesPanel inspector;
    inspector.setClip(targetPtr);
    EXPECT_FLOAT_EQ(static_cast<float>(inspector.audioVolumeSpin()->value()),
                    0.25f);

    // A later copy must not change what redo applies for this command.
    sourcePtr->volume() = rt::KeyframeTrack<float>(0.1f);
    panel.selection().selectClip({audioTrackIndex, sourceId});
    panel.copyAttributesFromSelection();

    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(targetPtr->volume().keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(targetPtr->volume().keyframe(0).value, 0.9f);
    EXPECT_FLOAT_EQ(targetPtr->volume().keyframe(1).value, 0.7f);
    EXPECT_FLOAT_EQ(targetPtr->pan().defaultValue(), 0.2f);

    ASSERT_TRUE(stack.redo());
    ASSERT_EQ(targetPtr->volume().keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(targetPtr->volume().keyframe(0).value, 0.25f);
    EXPECT_FLOAT_EQ(targetPtr->volume().keyframe(1).value, 0.75f);
    EXPECT_FLOAT_EQ(targetPtr->pan().defaultValue(), -0.4f);
}

// Premiere: Paste Attributes lists the copied clip's audio effects, one
// checkbox each; the checked ones are appended to the target. Undo restores
// the target's own chain.
TEST(TimelinePanel, PasteAttributesOffersAndPastesAudioEffects)
{
    rt::Timeline timeline;
    rt::Track* audioTrack = timeline.addAudioTrack("A1");

    auto source = std::make_unique<rt::AudioClip>();
    source->setDuration(48000);
    auto* hv = static_cast<rt::audiofx::ParamProcessor*>(
        source->audioFx().add(rt::audiofx::ProcessorKind::HologramVoice));
    hv->setParam(0, 40.0f);
    source->audioFx().add(rt::audiofx::ProcessorKind::Reverb);
    const uint64_t sourceId = source->id();
    ASSERT_NE(audioTrack->addClip(std::move(source)), nullptr);

    auto target = std::make_unique<rt::AudioClip>();
    target->setTimelineIn(48000);
    target->setDuration(48000);
    target->audioFx().add(rt::audiofx::ProcessorKind::Delay);   // its own
    rt::AudioClip* targetPtr = target.get();
    const uint64_t targetId = target->id();
    ASSERT_NE(audioTrack->addClip(std::move(target)), nullptr);

    rt::CommandStack stack;
    rt::TimelinePanel panel;
    panel.setCommandStack(&stack);
    panel.setTimeline(&timeline);
    size_t ti = SIZE_MAX;
    for (size_t i = 0; i < timeline.trackCount(); ++i)
        if (timeline.track(i)->findClipIndexById(sourceId) < timeline.track(i)->clipCount()) ti = i;
    ASSERT_NE(ti, SIZE_MAX);

    panel.selection().selectClip({ti, sourceId});
    panel.copyAttributesFromSelection();
    panel.selection().selectClip({ti, targetId});

    QStringList offered;
    QTimer::singleShot(0, [&offered]() {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        for (int i = 0;; ++i) {
            auto* chk = dialog->findChild<QCheckBox*>(QStringLiteral("pasteAttrAudioFx_%1").arg(i));
            if (!chk) break;
            offered << chk->text();
            if (i == 1) chk->setChecked(false);   // leave the Reverb out
        }
        dialog->accept();
    });
    panel.showPasteAttributesDialog();
    EXPECT_EQ(offered, (QStringList{QStringLiteral("Hologram Voice"), QStringLiteral("Studio Reverb")}));

    // Its own Delay first, then the pasted Hologram Voice with its settings.
    ASSERT_EQ(targetPtr->audioFx().size(), 2u);
    EXPECT_EQ(rt::audiofx::processorKindOf(targetPtr->audioFx().at(0)), rt::audiofx::ProcessorKind::Delay);
    EXPECT_EQ(rt::audiofx::processorKindOf(targetPtr->audioFx().at(1)), rt::audiofx::ProcessorKind::HologramVoice);
    EXPECT_FLOAT_EQ(static_cast<const rt::audiofx::ParamProcessor&>(targetPtr->audioFx().at(1)).param(0), 40.0f);

    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(targetPtr->audioFx().size(), 1u);
    EXPECT_EQ(rt::audiofx::processorKindOf(targetPtr->audioFx().at(0)), rt::audiofx::ProcessorKind::Delay);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(targetPtr->audioFx().size(), 2u);
}

// Paste Attributes lists the copied clip's effects (filters) one per
// checkbox; the checked ones are appended after the target's own effects,
// and undo removes exactly those, leaving the target's originals intact.
TEST(TimelinePanel, PasteAttributesPastesCheckedEffects)
{
    rt::Timeline timeline;
    rt::Track* v1 = timeline.addVideoTrack("V1");
    auto src = std::make_unique<rt::VideoClip>();
    src->setTimelineIn(0);
    src->setDuration(48000);
    src->effects().addEffect(rt::createEffect(rt::EffectType::Blur));
    src->effects().addEffect(rt::createEffect(rt::EffectType::Tint));
    const uint64_t srcId = v1->addClip(std::move(src))->id();
    auto dst = std::make_unique<rt::VideoClip>();
    dst->setTimelineIn(96000);
    dst->setDuration(48000);
    dst->effects().addEffect(rt::createEffect(rt::EffectType::Vignette));
    const uint64_t dstId = v1->addClip(std::move(dst))->id();
    auto target = [&]() -> rt::Clip* { return v1->clip(v1->findClipIndexById(dstId)); };
    const uint64_t vignetteId = target()->effects().effect(0).id();

    rt::CommandStack stack;
    rt::TimelinePanel panel;
    panel.setCommandStack(&stack);
    panel.setTimeline(&timeline);
    panel.selection().selectClip({0, srcId});
    panel.copyAttributesFromSelection();
    panel.selection().selectClip({0, dstId});

    int effectBoxes = 0;
    QTimer::singleShot(0, [&effectBoxes]() {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        for (auto* box : dialog->findChildren<QCheckBox*>())
            if (box->objectName().startsWith(QStringLiteral("pasteAttrEffect_"))) {
                ++effectBoxes;
                if (box->objectName().endsWith(QStringLiteral("_1")))
                    box->setChecked(false);   // skip the Tint
            }
        dialog->accept();
    });
    panel.showPasteAttributesDialog();

    EXPECT_EQ(effectBoxes, 2);
    ASSERT_EQ(target()->effects().effectCount(), 2u);   // Vignette + Blur
    EXPECT_EQ(target()->effects().effect(0).id(), vignetteId);
    EXPECT_EQ(target()->effects().effect(1).effectType(), rt::EffectType::Blur);

    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(target()->effects().effectCount(), 1u);
    EXPECT_EQ(target()->effects().effect(0).id(), vignetteId);

    ASSERT_TRUE(stack.redo());
    ASSERT_EQ(target()->effects().effectCount(), 2u);
    EXPECT_EQ(target()->effects().effect(1).effectType(), rt::EffectType::Blur);
}

// Paste Attributes with Opacity checked also pastes the source's Opacity
// masks (Premiere: masks are part of Opacity); unassigned masks stay behind,
// and undo removes only the pasted masks.
TEST(TimelinePanel, PasteAttributesOpacityPastesOpacityMasks)
{
    rt::Timeline timeline;
    rt::Track* v1 = timeline.addVideoTrack("V1");
    auto src = std::make_unique<rt::VideoClip>();
    src->setTimelineIn(0);
    src->setDuration(48000);
    rt::OpacityMask assigned;
    assigned.name = "Mask 1";
    assigned.inverted = true;
    src->addMask(assigned);
    rt::OpacityMask loose;
    loose.name = "Mask 2";
    loose.unassigned = true;
    src->addMask(loose);
    const uint64_t srcMaskId = src->masks()[0].maskId;
    const uint64_t srcId = v1->addClip(std::move(src))->id();
    auto dst = std::make_unique<rt::VideoClip>();
    dst->setTimelineIn(96000);
    dst->setDuration(48000);
    rt::OpacityMask own;
    dst->addMask(own);
    const uint64_t ownId = dst->masks()[0].maskId;
    const uint64_t dstId = v1->addClip(std::move(dst))->id();
    auto target = [&]() -> rt::Clip* { return v1->clip(v1->findClipIndexById(dstId)); };

    rt::CommandStack stack;
    rt::TimelinePanel panel;
    panel.setCommandStack(&stack);
    panel.setTimeline(&timeline);
    panel.selection().selectClip({0, srcId});
    panel.copyAttributesFromSelection();
    panel.selection().selectClip({0, dstId});

    QString opacityLabel;
    QTimer::singleShot(0, [&opacityLabel]() {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        for (auto* box : dialog->findChildren<QCheckBox*>())
            if (box->text().startsWith(QStringLiteral("Opacity"))) {
                opacityLabel = box->text();
                box->setChecked(true);
            }
        dialog->accept();
    });
    panel.showPasteAttributesDialog();

    EXPECT_EQ(opacityLabel, QStringLiteral("Opacity (+ 1 mask)"));
    ASSERT_EQ(target()->masks().size(), 2u);
    EXPECT_EQ(target()->masks()[0].maskId, ownId);
    EXPECT_NE(target()->masks()[1].maskId, srcMaskId);
    EXPECT_TRUE(target()->masks()[1].inverted);
    EXPECT_FALSE(target()->masks()[1].unassigned);

    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(target()->masks().size(), 1u);
    EXPECT_EQ(target()->masks()[0].maskId, ownId);

    ASSERT_TRUE(stack.redo());
    ASSERT_EQ(target()->masks().size(), 2u);
    EXPECT_TRUE(target()->masks()[1].inverted);
}

TEST(TimelinePanel, RemoveAttributesRemovesChosenTypesAcrossSelectionAndUndoesExactly)
{
    rt::Timeline timeline;
    auto* track = timeline.addVideoTrack("V1");
    auto& first = addToTrack<rt::VideoClip>(*track);
    first.setDuration(48000);
    first.positionX().setDefaultValue(123.0f);
    first.effects().addEffect(rt::createEffect(rt::EffectType::Blur));
    first.effects().addEffect(rt::createEffect(rt::EffectType::Tint));
    first.effects().addEffect(rt::createEffect(rt::EffectType::Blur));
    first.effects().effect(0).param(0).track.addKeyframe(12000, 7.0f);
    rt::OpacityMask mask;
    const uint64_t maskId = mask.maskId;
    first.effects().effect(0).addMask(mask);
    auto& second = addToTrack<rt::VideoClip>(*track);
    second.setTimelineIn(48000);
    second.setDuration(48000);
    second.effects().addEffect(rt::createEffect(rt::EffectType::Blur));
    auto& unselected = addToTrack<rt::VideoClip>(*track);
    unselected.setTimelineIn(96000);
    unselected.setDuration(48000);
    unselected.effects().addEffect(rt::createEffect(rt::EffectType::Blur));
    const uint64_t ids[] = {first.effects().effect(0).id(), first.effects().effect(1).id(),
                            first.effects().effect(2).id(), second.effects().effect(0).id()};
    rt::CommandStack stack;
    rt::TimelinePanel panel;
    panel.setCommandStack(&stack);
    panel.setTimeline(&timeline);
    panel.selection().selectClip({0, first.id()});
    panel.selection().selectClip({0, second.id()}, true);
    int types = 0;
    QTimer::singleShot(0, [&]() {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        for (auto* box : dialog->findChildren<QCheckBox*>()) {
            if (!box->objectName().startsWith("removeAttrEffect_")) continue;
            ++types;
            box->setChecked(box->objectName() == QStringLiteral("removeAttrEffect_%1")
                .arg(static_cast<int>(rt::EffectType::Blur)));
        }
        dialog->accept();
    });
    panel.showRemoveAttributesDialog();
    EXPECT_EQ(types, 2);
    ASSERT_EQ(first.effects().effectCount(), 1u);
    EXPECT_EQ(first.effects().effect(0).id(), ids[1]);
    EXPECT_TRUE(second.effects().isEmpty());
    EXPECT_EQ(unselected.effects().effectCount(), 1u);
    EXPECT_FLOAT_EQ(first.positionX().defaultValue(), 123.0f);
    EXPECT_EQ(first.duration(), 48000);
    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(first.effects().effectCount(), 3u);
    for (size_t i = 0; i < 3; ++i) EXPECT_EQ(first.effects().effect(i).id(), ids[i]);
    EXPECT_EQ(second.effects().effect(0).id(), ids[3]);
    EXPECT_EQ(first.effects().effect(0).param(0).track.keyframeCount(), 1u);
    EXPECT_FLOAT_EQ(first.effects().effect(0).param(0).track.keyframe(0).value, 7.0f);
    ASSERT_EQ(first.effects().effect(0).masks().size(), 1u);
    EXPECT_EQ(first.effects().effect(0).masks()[0].maskId, maskId);
    EXPECT_FALSE(stack.canUndo()); // one history entry for the whole selection
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(first.effects().effectCount(), 1u);
    EXPECT_TRUE(second.effects().isEmpty());

    QTimer::singleShot(0, []() {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) dialog->reject();
    });
    panel.showRemoveAttributesDialog();
    EXPECT_EQ(first.effects().effectCount(), 1u); // Cancel preserves remaining Tint

    track->setLocked(true);
    panel.showRemoveAttributesDialog(); // no dialog, no mutation on locked tracks
    EXPECT_EQ(first.effects().effectCount(), 1u);
}

TEST(TimelinePanel, NarrowGapWinsOverAdjacentClipEdgeHalos)
{
    constexpr int64_t kTicksPerSecond = 48000;
    constexpr int64_t kGapDuration = 1920; // 40 ms / 4 px at this zoom

    rt::Timeline timeline;
    rt::Track* videoTrack = timeline.addVideoTrack("V1");

    auto left = std::make_unique<rt::VideoClip>();
    left->setTimelineIn(0);
    left->setDuration(kTicksPerSecond);
    ASSERT_NE(videoTrack->addClip(std::move(left)), nullptr);

    auto right = std::make_unique<rt::VideoClip>();
    right->setTimelineIn(kTicksPerSecond + kGapDuration);
    right->setDuration(kTicksPerSecond);
    ASSERT_NE(videoTrack->addClip(std::move(right)), nullptr);

    rt::TimelinePanel panel;
    panel.resize(900, 400);
    panel.setTimeline(&timeline);
    panel.show();
    QApplication::processEvents(); // allow setTimeline's deferred zoom/layout

    panel.layoutEngine().setPixelsPerSecond(100.0);
    panel.layoutEngine().setScrollX(0.0);
    panel.notifyZoomChanged();
    QApplication::processEvents();

    rt::TimelineTrackWidget* videoWidget = nullptr;
    for (auto* widget : panel.findChildren<rt::TimelineTrackWidget*>()) {
        if (widget->trackIndex() == 0) {
            videoWidget = widget;
            break;
        }
    }
    ASSERT_NE(videoWidget, nullptr);

    const int64_t gapMidpoint = kTicksPerSecond + kGapDuration / 2;
    const int clickX = qRound(panel.layoutEngine().timeToPixelX(gapMidpoint));
    QTest::mouseClick(videoWidget, Qt::LeftButton, Qt::NoModifier,
                      QPoint(clickX, videoWidget->height() / 2));

    const auto& gap = panel.gapSelection();
    ASSERT_TRUE(gap.active);
    EXPECT_EQ(gap.trackIndex, 0u);
    EXPECT_EQ(gap.startTick, kTicksPerSecond);
    EXPECT_EQ(gap.endTick, kTicksPerSecond + kGapDuration);
    EXPECT_TRUE(panel.selection().empty());
}

namespace {

// Timeline drag helpers: press, move with the left button held, release —
// all on a track widget, the way a real drag arrives.
rt::TimelineTrackWidget* trackWidgetFor(rt::TimelinePanel& panel, size_t trackIndex)
{
    for (auto* widget : panel.findChildren<rt::TimelineTrackWidget*>())
        if (widget->trackIndex() == trackIndex) return widget;
    return nullptr;
}

void dragOnWidget(QWidget* widget, QPoint from, QPoint to)
{
    QTest::mousePress(widget, Qt::LeftButton, Qt::NoModifier, from);
    for (int step = 1; step <= 4; ++step) {
        const QPoint p = from + (to - from) * step / 4;
        QMouseEvent move(QEvent::MouseMove, QPointF(p), QPointF(widget->mapToGlobal(p)),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(widget, &move);
    }
    QTest::mouseRelease(widget, Qt::LeftButton, Qt::NoModifier, to);
}

void showAtHundredPixelsPerSecond(rt::TimelinePanel& panel, rt::Timeline& timeline)
{
    panel.resize(900, 400);
    panel.setTimeline(&timeline);
    panel.show();
    QApplication::processEvents();
    panel.layoutEngine().setPixelsPerSecond(100.0);
    panel.layoutEngine().setScrollX(0.0);
    panel.notifyZoomChanged();
    QApplication::processEvents();
}

} // namespace

// Pressing just OUTSIDE a clip's tail, with empty space (not a neighbour)
// after it, must grab the edge the trim cursor shows, not select the gap.
TEST(TimelinePanel, PressBesideClipEdgeTrimsInsteadOfSelectingGap)
{
    constexpr int64_t kSec = 48000;
    rt::Timeline timeline;
    rt::Track* v1 = timeline.addVideoTrack("V1");
    auto a = std::make_unique<rt::VideoClip>();
    a->setTimelineIn(0);
    a->setDuration(kSec);
    auto* clipA = v1->addClip(std::move(a));
    auto b = std::make_unique<rt::VideoClip>();
    b->setTimelineIn(3 * kSec);   // 2 s (200 px) of empty space after A
    b->setDuration(kSec);
    ASSERT_NE(v1->addClip(std::move(b)), nullptr);
    ASSERT_NE(clipA, nullptr);

    rt::CommandStack stack;
    rt::TimelinePanel panel;
    panel.setCommandStack(&stack);
    showAtHundredPixelsPerSecond(panel, timeline);
    auto* widget = trackWidgetFor(panel, 0);
    ASSERT_NE(widget, nullptr);

    const int tailX = qRound(panel.layoutEngine().timeToPixelX(kSec));
    const int y = widget->height() / 2;
    const uint64_t aId = clipA->id();
    dragOnWidget(widget, QPoint(tailX + 3, y), QPoint(tailX - 37, y));

    EXPECT_FALSE(panel.gapSelection().active);
    const size_t ai = v1->findClipIndexById(aId);
    ASSERT_LT(ai, v1->clipCount());
    EXPECT_LT(v1->clip(ai)->duration(), kSec);   // tail trimmed left ~0.4 s
}

// Premiere: with clips selected on several tracks, the Rolling tool rolls
// the matching cut on every one of those tracks together, as one undo step.
TEST(TimelinePanel, RollingToolRollsSelectedCutsOnAllTracks)
{
    constexpr int64_t kSec = 48000;
    rt::Timeline timeline;
    rt::Track* v1 = timeline.addVideoTrack("V1");
    rt::Track* v2 = timeline.addVideoTrack("V2");
    auto addClip = [](rt::Track* t, int64_t in) {
        auto c = std::make_unique<rt::VideoClip>();
        c->setTimelineIn(in);
        c->setDuration(kSec);
        return t->addClip(std::move(c));
    };
    rt::Clip* a1 = addClip(v1, 0);
    rt::Clip* b1 = addClip(v1, kSec);
    rt::Clip* a2 = addClip(v2, 0);
    rt::Clip* b2 = addClip(v2, kSec);
    ASSERT_TRUE(a1 && b1 && a2 && b2);

    rt::CommandStack stack;
    rt::TimelinePanel panel;
    panel.setCommandStack(&stack);
    showAtHundredPixelsPerSecond(panel, timeline);

    size_t t1 = SIZE_MAX, t2 = SIZE_MAX;
    for (size_t i = 0; i < timeline.trackCount(); ++i) {
        if (timeline.track(i) == v1) t1 = i;
        if (timeline.track(i) == v2) t2 = i;
    }
    ASSERT_NE(t1, SIZE_MAX);
    ASSERT_NE(t2, SIZE_MAX);
    panel.selection().selectClip({t1, a1->id()});
    panel.selection().selectClip({t2, a2->id()}, true);
    panel.setActiveTool(rt::EditTool::Rolling);

    auto* widget = trackWidgetFor(panel, t1);
    ASSERT_NE(widget, nullptr);
    const int cutX = qRound(panel.layoutEngine().timeToPixelX(kSec));
    const int y = widget->height() / 2;
    const uint64_t a1Id = a1->id(), b1Id = b1->id(), a2Id = a2->id(), b2Id = b2->id();
    dragOnWidget(widget, QPoint(cutX, y), QPoint(cutX + 30, y));

    // Commands may replace clip objects: always look clips up by id.
    auto clipOf = [](rt::Track* t, uint64_t id) -> const rt::Clip* {
        const size_t i = t->findClipIndexById(id);
        return i < t->clipCount() ? t->clip(i) : nullptr;
    };
    ASSERT_TRUE(clipOf(v1, a1Id) && clipOf(v1, b1Id) && clipOf(v2, a2Id) && clipOf(v2, b2Id));
    const int64_t rolled = clipOf(v1, a1Id)->timelineOut();
    EXPECT_GT(rolled, kSec);
    EXPECT_EQ(clipOf(v2, a2Id)->timelineOut(), rolled);
    EXPECT_EQ(clipOf(v1, b1Id)->timelineIn(), rolled);
    EXPECT_EQ(clipOf(v2, b2Id)->timelineIn(), rolled);

    ASSERT_TRUE(stack.undo());   // both tracks in ONE step
    EXPECT_EQ(clipOf(v1, a1Id)->timelineOut(), kSec);
    EXPECT_EQ(clipOf(v2, a2Id)->timelineOut(), kSec);
}

namespace {
// Press and move with the button held, but DON'T release.
void pressAndDrag(QWidget* widget, QPoint from, QPoint to)
{
    QTest::mousePress(widget, Qt::LeftButton, Qt::NoModifier, from);
    for (int step = 1; step <= 4; ++step) {
        const QPoint p = from + (to - from) * step / 4;
        QMouseEvent move(QEvent::MouseMove, QPointF(p), QPointF(widget->mapToGlobal(p)),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(widget, &move);
    }
}

void pressEscapeAndRelease(QWidget* widget, QPoint at)
{
    // Wherever focus is: the app-level filter owns Esc during a drag.
    QWidget* target = QApplication::focusWidget() ? QApplication::focusWidget() : widget;
    QTest::keyClick(target, Qt::Key_Escape);
    QTest::mouseRelease(widget, Qt::LeftButton, Qt::NoModifier, at);
}
} // namespace

// Premiere: Esc during a drag puts everything back and records nothing.
TEST(TimelinePanel, EscapeCancelsClipMoveTrimAndRollDrags)
{
    constexpr int64_t kSec = 48000;
    rt::Timeline timeline;
    rt::Track* v1 = timeline.addVideoTrack("V1");
    auto addClip = [&](int64_t in) {
        auto c = std::make_unique<rt::VideoClip>();
        c->setTimelineIn(in);
        c->setDuration(kSec);
        return v1->addClip(std::move(c));
    };
    rt::Clip* a = addClip(0);
    rt::Clip* b = addClip(kSec);
    rt::Clip* c = addClip(4 * kSec);
    ASSERT_TRUE(a && b && c);
    const uint64_t aId = a->id(), bId = b->id(), cId = c->id();

    rt::CommandStack stack;
    rt::TimelinePanel panel;
    panel.setCommandStack(&stack);
    showAtHundredPixelsPerSecond(panel, timeline);
    auto* widget = trackWidgetFor(panel, 0);
    ASSERT_NE(widget, nullptr);
    const int y = widget->height() / 2;
    auto clipOf = [&](uint64_t id) -> const rt::Clip* {
        const size_t i = v1->findClipIndexById(id);
        return i < v1->clipCount() ? v1->clip(i) : nullptr;
    };
    const auto px = [&](int64_t tick) {
        return qRound(panel.layoutEngine().timeToPixelX(tick));
    };

    // Move clip C by its body.
    const QPoint cBody(px(4 * kSec + kSec / 2), y);
    pressAndDrag(widget, cBody, cBody + QPoint(80, 0));
    ASSERT_TRUE(panel.isDragInProgress());
    ASSERT_NE(clipOf(cId)->timelineIn(), 4 * kSec);   // live preview moved it
    pressEscapeAndRelease(widget, cBody + QPoint(80, 0));
    EXPECT_FALSE(panel.isDragInProgress());
    EXPECT_EQ(clipOf(cId)->timelineIn(), 4 * kSec);
    EXPECT_EQ(stack.undoCount(), 0u);

    // Trim C's tail (trims execute real commands mid-drag).
    const QPoint cTail(px(5 * kSec) - 2, y);
    pressAndDrag(widget, cTail, cTail - QPoint(40, 0));
    ASSERT_TRUE(panel.isDragInProgress());
    pressEscapeAndRelease(widget, cTail - QPoint(40, 0));
    EXPECT_EQ(clipOf(cId)->duration(), kSec);
    EXPECT_EQ(stack.undoCount(), 0u);
    EXPECT_FALSE(stack.isMacroActive());

    // Roll the A|B cut.
    panel.setActiveTool(rt::EditTool::Rolling);
    const QPoint cut(px(kSec), y);
    pressAndDrag(widget, cut, cut + QPoint(30, 0));
    ASSERT_TRUE(panel.isDragInProgress());
    pressEscapeAndRelease(widget, cut + QPoint(30, 0));
    EXPECT_EQ(clipOf(aId)->timelineOut(), kSec);
    EXPECT_EQ(clipOf(bId)->timelineIn(), kSec);
    EXPECT_EQ(stack.undoCount(), 0u);

    // Esc with no drag in progress is not swallowed by the timeline.
    EXPECT_FALSE(panel.cancelActiveDrag());
}

// ═══════════════════════════════════════════════════════════════════════════
//  PropertiesPanel — TitleClip binding
// ═══════════════════════════════════════════════════════════════════════════

TEST(PropertiesPanel, BindTitleClip)
{
    rt::PropertiesPanel panel;
    rt::TitleClip clip;
    clip.setLabel("Title Card");
    clip.setText("Hello World");
    clip.setFontFamily("Helvetica");
    clip.setFontSize(48.0f);
    clip.setBold(true);
    clip.setItalic(false);
    clip.setAlignment(rt::TextAlign::Right);

    panel.setClip(&clip);

    EXPECT_EQ(panel.labelEdit()->text().toStdString(), "Title Card");
    EXPECT_EQ(panel.textEdit()->text().toStdString(), "Hello World");
    EXPECT_EQ(panel.fontFamilyEdit()->text().toStdString(), "Helvetica");
    EXPECT_FLOAT_EQ(static_cast<float>(panel.fontSizeSpin()->value()), 48.0f);
    EXPECT_TRUE(panel.boldCheck()->isChecked());
    EXPECT_FALSE(panel.italicCheck()->isChecked());
    EXPECT_EQ(panel.alignCombo()->currentIndex(), 2); // Right
}

TEST(PropertiesPanel, TitleTextChange)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::TitleClip>(track);
    clip.setText("Old Text");

    panel.setClip(&clip, &track);
    QSignalSpy spy(&panel, &rt::PropertiesPanel::propertyChanged);

    panel.textEdit()->setText("New Text");
    panel.textEdit()->editingFinished();

    EXPECT_EQ(clip.text(), "New Text");
    EXPECT_GE(spy.count(), 1);
}

TEST(PropertiesPanel, TitleFontChange)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::TitleClip>(track);

    panel.setClip(&clip, &track);

    panel.fontFamilyEdit()->setText("Comic Sans MS");
    panel.fontFamilyEdit()->editingFinished();
    EXPECT_EQ(clip.fontFamily(), "Comic Sans MS");

    panel.fontSizeSpin()->setValue(24.0);
    panel.fontSizeSpin()->editingFinished();
    EXPECT_FLOAT_EQ(clip.fontSize(), 24.0f);
}

TEST(PropertiesPanel, TitleBoldItalicChange)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::TitleClip>(track);
    clip.setBold(false);
    clip.setItalic(false);

    panel.setClip(&clip, &track);

    panel.boldCheck()->setChecked(true);
    EXPECT_TRUE(clip.isBold());

    panel.italicCheck()->setChecked(true);
    EXPECT_TRUE(clip.isItalic());
}

TEST(PropertiesPanel, TitleAlignChange)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::TitleClip>(track);
    clip.setAlignment(rt::TextAlign::Left);

    panel.setClip(&clip, &track);

    panel.alignCombo()->setCurrentIndex(1); // Center
    EXPECT_EQ(clip.alignment(), rt::TextAlign::Center);

    panel.alignCombo()->setCurrentIndex(2); // Right
    EXPECT_EQ(clip.alignment(), rt::TextAlign::Right);
}

// ═══════════════════════════════════════════════════════════════════════════
//  PropertiesPanel — common property changes
// ═══════════════════════════════════════════════════════════════════════════

TEST(PropertiesPanel, LabelChange)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::SpineClip>(track);
    clip.setLabel("Original");

    panel.setClip(&clip, &track);
    QSignalSpy spy(&panel, &rt::PropertiesPanel::propertyChanged);

    panel.labelEdit()->setText("Renamed");
    panel.labelEdit()->editingFinished();

    EXPECT_EQ(clip.label(), "Renamed");
    EXPECT_GE(spy.count(), 1);
}

TEST(PropertiesPanel, EnabledChange)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::SpineClip>(track);
    clip.setEnabled(true);

    panel.setClip(&clip, &track);

    panel.enabledCheck()->setChecked(false);
    EXPECT_FALSE(clip.isEnabled());

    panel.enabledCheck()->setChecked(true);
    EXPECT_TRUE(clip.isEnabled());
}

TEST(PropertiesPanel, SpeedChange)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::VideoClip>(track);
    clip.setSpeed(1.0);

    panel.setClip(&clip, &track);

    panel.speedSpin()->setValue(250.0);
    panel.speedSpin()->editingFinished();

    EXPECT_DOUBLE_EQ(clip.speed(), 2.5);
}

TEST(PropertiesPanel, TransformChange)
{
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::VideoClip>(track);

    panel.setClip(&clip, &track);

    auto scrubCommit = [](rt::ScrubbySpinBox* spin,
                          double oldValue, double newValue) {
        spin->setValue(newValue);
        emit spin->valueScrubbed(newValue);
        emit spin->valueCommitted(oldValue, newValue);
    };
    scrubCommit(panel.posXSpin(), 0.0, 100.0);
    scrubCommit(panel.posYSpin(), 0.0, 200.0);
    scrubCommit(panel.scaleXSpin(), 100.0, 150.0); // internal 1.5
    scrubCommit(panel.scaleYSpin(), 100.0, 80.0);  // internal 0.8
    scrubCommit(panel.rotationSpin(), 0.0, 45.0);
    scrubCommit(panel.opacitySpin(), 100.0, 70.0); // internal 0.7

    EXPECT_FLOAT_EQ(clip.positionX().evaluate(0), 100.0f);
    EXPECT_FLOAT_EQ(clip.positionY().evaluate(0), 200.0f);
    EXPECT_FLOAT_EQ(clip.scaleX().evaluate(0), 1.5f);
    EXPECT_FLOAT_EQ(clip.scaleY().evaluate(0), 0.8f);
    EXPECT_FLOAT_EQ(clip.rotation().evaluate(0), 45.0f);
    EXPECT_FLOAT_EQ(clip.opacity().evaluate(0), 0.7f);
}

// Repro: flip horizontal, then change scale; one undo must revert ONLY the
// scale change, leaving the flip intact (separate undo steps).
TEST(PropertiesPanel, FlipThenScaleUndoIsSeparate)
{
    rt::CommandStack stack;
    rt::PropertiesPanel panel;
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::VideoClip>(track);

    panel.setCommandStack(&stack);
    panel.setClip(&clip, &track);

    // 1) Flip horizontal via the checkbox.
    panel.flipHCheck()->setChecked(true);
    EXPECT_LT(clip.scaleX().evaluate(0), 0.0f) << "flip should make scaleX negative";
    EXPECT_EQ(stack.undoCount(), 1u) << "flip should be one undo command";

    // 2) Change the scale magnitude. The spinbox now shows the flipped
    //    (negative) value; user scrubs it to a larger magnitude.
    const double flippedUi = panel.scaleXSpin()->value(); // ~ -100
    panel.scaleXSpin()->setValue(flippedUi * 2.0);         // ~ -200
    emit panel.scaleXSpin()->valueScrubbed(panel.scaleXSpin()->value());     // live write
    emit panel.scaleXSpin()->valueCommitted(flippedUi, panel.scaleXSpin()->value());

    EXPECT_EQ(stack.undoCount(), 2u) << "flip + scale = two undo commands";
    EXPECT_FLOAT_EQ(clip.scaleX().evaluate(0), -2.0f);

    // 3) One undo: scale reverts, flip stays.
    stack.undo();
    EXPECT_LT(clip.scaleX().evaluate(0), 0.0f) << "flip must survive the scale undo";
    EXPECT_FLOAT_EQ(clip.scaleX().evaluate(0), -1.0f);

    // 4) Second undo: flip reverts.
    stack.undo();
    EXPECT_FLOAT_EQ(clip.scaleX().evaluate(0), 1.0f);
}

TEST(EffectControlsPanel, BlendModeChangeIsUndoable)
{
    rt::VideoClip clip;
    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);

    auto* blendMode = panel.findChild<QComboBox*>(QStringLiteral("blendModeCombo"));
    ASSERT_NE(blendMode, nullptr);
    EXPECT_EQ(blendMode->currentIndex(), 0);

    blendMode->setCurrentIndex(2); // Screen
    EXPECT_EQ(clip.blendMode(), 2);
    ASSERT_EQ(stack.undoCount(), 1u);
    EXPECT_EQ(stack.undoDescription(), "Blend Mode");

    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.blendMode(), 0);
    EXPECT_EQ(blendMode->currentIndex(), 0);

    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.blendMode(), 2);
    EXPECT_EQ(blendMode->currentIndex(), 2);
}

TEST(EffectControlsPanel, ShutterAngleIsKeyframeableAndUndoable)
{
    rt::VideoClip clip;
    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);

    auto* shutter = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("shutterAngleSpin"));
    ASSERT_NE(shutter, nullptr);
    EXPECT_DOUBLE_EQ(shutter->value(), 0.0);

    panel.show();
    shutter->setFocus(Qt::OtherFocusReason);
    QApplication::processEvents();
    ASSERT_TRUE(shutter->hasFocus());
    shutter->setValue(180.0);
    emit shutter->editingFinished();
    EXPECT_FLOAT_EQ(clip.shutterAngle().evaluate(0), 180.0f);
    ASSERT_EQ(stack.undoCount(), 1u);

    ASSERT_TRUE(stack.undo());
    EXPECT_FLOAT_EQ(clip.shutterAngle().evaluate(0), 0.0f);
    ASSERT_TRUE(stack.redo());
    EXPECT_FLOAT_EQ(clip.shutterAngle().evaluate(0), 180.0f);
}

TEST(EffectControlsPanel, MotionPositionUsesAbsoluteSequenceCoordinates)
{
    for (int factor : {1, 2}) {
        rt::VideoClip clip;
        clip.setDuration(48000);
        // The background already assembled by ComfyUI.
        clip.positionX().setDefaultValue(-3.6f);
        clip.positionY().setDefaultValue(-1.7f);
        rt::CommandStack stack;
        rt::EffectControlsPanel panel;
        panel.setCommandStack(&stack);
        panel.setSequenceResolution(1920 * factor, 1080 * factor);
        panel.setClip(&clip);
        auto* row = findEffectPropertyRow(panel, QStringLiteral("Position"));
        ASSERT_NE(row, nullptr);
        const auto spins = row->findChildren<rt::ScrubbySpinBox*>();
        ASSERT_EQ(spins.size(), 2);
        EXPECT_NEAR(spins[0]->value(), 956.4 * factor, 0.001);
        EXPECT_NEAR(spins[1]->value(), 538.3 * factor, 0.001);

        const double oldX = spins[0]->value();
        spins[0]->setValue(950.0 * factor);
        emit spins[0]->valueScrubbed(spins[0]->value());
        emit spins[0]->valueCommitted(oldX, spins[0]->value());
        EXPECT_FLOAT_EQ(clip.positionX().defaultValue(), -10.0f);
        EXPECT_FLOAT_EQ(clip.positionY().defaultValue(), -1.7f);
        ASSERT_TRUE(stack.undo());
        EXPECT_FLOAT_EQ(clip.positionX().defaultValue(), -3.6f);
        EXPECT_NEAR(spins[0]->value(), 956.4 * factor, 0.001);
        ASSERT_TRUE(stack.redo());
        EXPECT_NEAR(spins[0]->value(), 950.0 * factor, 0.001);

        const double oldY = spins[1]->value();
        spins[1]->setValue(530.0 * factor);
        emit spins[1]->valueScrubbed(spins[1]->value());
        emit spins[1]->valueCommitted(oldY, spins[1]->value());
        EXPECT_FLOAT_EQ(clip.positionY().defaultValue(), -10.0f);
        emit row->resetRequested();
        EXPECT_FLOAT_EQ(clip.positionX().defaultValue(), 0.0f);
        EXPECT_FLOAT_EQ(clip.positionY().defaultValue(), 0.0f);
        EXPECT_DOUBLE_EQ(spins[0]->value(), 960.0 * factor);
        EXPECT_DOUBLE_EQ(spins[1]->value(), 540.0 * factor);
        ASSERT_TRUE(stack.undo());
        EXPECT_DOUBLE_EQ(spins[0]->value(), 950.0 * factor);
        EXPECT_DOUBLE_EQ(spins[1]->value(), 530.0 * factor);
    }
}

TEST(EffectControlsPanel, MotionGraphicLayerPositionStaysInProjectPixels)
{
    rt::GraphicClip clip;
    auto* layer = clip.addTextLayer("Layer");
    layer->transform().posX.setDefaultValue(320.0f);
    layer->transform().posY.setDefaultValue(240.0f);
    rt::EffectControlsPanel panel;
    panel.setSequenceResolution(3840, 2160);
    panel.setClip(&clip);
    panel.setSelectedGraphicLayer(layer);
    auto* row = findEffectPropertyRow(panel, QStringLiteral("Position"));
    ASSERT_NE(row, nullptr);
    const auto spins = row->findChildren<rt::ScrubbySpinBox*>();
    ASSERT_EQ(spins.size(), 2);
    EXPECT_DOUBLE_EQ(spins[0]->value(), 320.0);
    EXPECT_DOUBLE_EQ(spins[1]->value(), 240.0);
    spins[0]->setValue(400.0);
    emit spins[0]->valueScrubbed(400.0);
    emit spins[0]->valueCommitted(320.0, 400.0);
    EXPECT_FLOAT_EQ(layer->transform().posX.defaultValue(), 400.0f);
}

TEST(EffectControlsPanel, KeyframeAreaReachesIntoCrossDissolveHandles)
{
    using Range = std::pair<int64_t, int64_t>;
    rt::Timeline timeline;
    rt::Track* v1 = timeline.addVideoTrack("V1");
    ASSERT_NE(v1, nullptr);
    auto addVideo = [&](int64_t start) {
        auto owned = std::make_unique<rt::VideoClip>();
        owned->setTimelineIn(start);
        owned->setDuration(96000);
        return v1->addClip(std::move(owned));
    };
    rt::Clip* outgoing = addVideo(0);
    rt::Clip* incoming = addVideo(96000);
    ASSERT_TRUE(outgoing && incoming);

    rt::EffectControlsPanel panel;
    panel.setTimeline(&timeline);
    panel.setClip(outgoing, v1);
    auto* area = panel.findChild<rt::KeyframeTimeline*>();
    ASSERT_NE(area, nullptr);
    EXPECT_EQ(area->clipRange(), Range(0, 96000));

    // Add a one-second cross-dissolve AFTER the clip is shown: the outgoing
    // clip is now seen until half a second past its cut, so its keyframe
    // area reaches there (and the incoming one starts half a second early).
    rt::Transition dissolve;
    dissolve.duration = 48000;
    dissolve.leftClipId = outgoing->id();
    dissolve.rightClipId = incoming->id();
    dissolve.editPointTick = 96000;
    v1->addTransition(dissolve);
    EXPECT_EQ(area->clipRange(), Range(0, 120000));
    EXPECT_EQ(rt::clipVisibleLocalRange(v1, *incoming),
              Range(-24000, 96000));

    // A key set with the playhead inside the dissolve, past the cut, lands
    // there instead of being pinned to the clip's last tick.
    timeline.setPlayheadPosition(110000);
    auto* positionRow = findEffectPropertyRow(panel, QStringLiteral("Position"));
    auto* diamond = findKeyframeDiamond(positionRow);
    ASSERT_NE(diamond, nullptr);
    diamond->click();
    ASSERT_EQ(outgoing->positionX().keyframeCount(), 1u);
    EXPECT_EQ(outgoing->positionX().keyframe(0).time, 110000);
}

TEST(EffectControlsPanel, OutPointAndLastFrameToggleOnePositionDiamond)
{
    rt::VideoClip clip;
    clip.setTimelineIn(123);
    rt::Timeline timeline;
    timeline.settings().setFrameRate(29.97);
    const auto grid = timeline.settings().frameGrid();
    const auto out = rt::frameIndexToTick(90, grid);
    const auto last = rt::frameIndexToTick(89, grid);
    clip.setDuration(out - clip.timelineIn());
    rt::EffectControlsPanel panel;
    panel.setTimeline(&timeline);
    panel.setClip(&clip);
    auto* row = findEffectPropertyRow(panel, QStringLiteral("Position"));
    ASSERT_NE(row, nullptr);
    auto* diamond = findKeyframeDiamond(row);
    ASSERT_NE(diamond, nullptr);
    timeline.setPlayheadPosition(out);
    diamond->click();
    ASSERT_EQ(clip.positionX().keyframeCount(), 1u);
    ASSERT_EQ(clip.positionY().keyframeCount(), 1u);
    EXPECT_EQ(clip.positionX().keyframe(0).time, last - clip.timelineIn());
    EXPECT_EQ(clip.positionY().keyframe(0).time, last - clip.timelineIn());
    timeline.setPlayheadPosition(last);
    diamond->click();
    EXPECT_EQ(clip.positionX().keyframeCount(), 0u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 0u);

    // Opening an older project with keys on the cut must not create a
    // second pair when the user toggles the final frame.
    clip.positionX().addKeyframe(clip.duration(), 10.0f);
    clip.positionY().addKeyframe(clip.duration(), 20.0f);
    diamond->click();
    EXPECT_EQ(clip.positionX().keyframeCount(), 0u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 0u);
}

TEST(EffectControlsPanel, PositionDiamondUsesLivePlayheadInsteadOfPaintedTime)
{
    rt::VideoClip clip;
    clip.setTimelineIn(10000);
    clip.setDuration(48000);

    rt::Timeline timeline;
    timeline.setPlayheadPosition(16000);

    rt::EffectControlsPanel panel;
    panel.setTimeline(&timeline);
    panel.setClip(&clip);

    auto* positionRow = findEffectPropertyRow(
        panel, QStringLiteral("Position"));
    auto* diamond = findKeyframeDiamond(positionRow);
    ASSERT_NE(positionRow, nullptr);
    ASSERT_NE(diamond, nullptr);

    diamond->click();
    ASSERT_EQ(clip.positionX().keyframeCount(), 1u);
    ASSERT_EQ(clip.positionY().keyframeCount(), 1u);
    EXPECT_EQ(clip.positionX().keyframe(0).time, 6000);
    EXPECT_EQ(clip.positionY().keyframe(0).time, 6000);
    EXPECT_TRUE(positionRow->stopwatchButton()->isChecked());

    // Deliberately advance only the model playhead. This is the state seen
    // between throttled Effect Controls paints during playback. The old
    // click handler still believed it was at 6000 and deleted the first key.
    timeline.setPlayheadPosition(34000);
    diamond->click();

    ASSERT_EQ(clip.positionX().keyframeCount(), 2u);
    ASSERT_EQ(clip.positionY().keyframeCount(), 2u);
    EXPECT_EQ(clip.positionX().keyframe(0).time, 6000);
    EXPECT_EQ(clip.positionY().keyframe(0).time, 6000);
    EXPECT_EQ(clip.positionX().keyframe(1).time, 24000);
    EXPECT_EQ(clip.positionY().keyframe(1).time, 24000);
}

TEST(EffectControlsPanel, PositionDiamondUndoRedoIsOneAtomicAction)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);
    panel.setPlayheadTick(12000);

    auto* row = findEffectPropertyRow(panel, QStringLiteral("Position"));
    auto* diamond = findKeyframeDiamond(row);
    ASSERT_NE(diamond, nullptr);
    diamond->click();

    ASSERT_EQ(stack.undoCount(), 1u);
    ASSERT_EQ(clip.positionX().keyframeCount(), 1u);
    ASSERT_EQ(clip.positionY().keyframeCount(), 1u);
    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 0u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 0u);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 1u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 1u);

    // Deleting the compound diamond is one action as well.
    diamond->click();
    ASSERT_EQ(stack.undoCount(), 2u);
    EXPECT_EQ(clip.positionX().keyframeCount(), 0u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 0u);
    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 1u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 1u);
}

TEST(EffectControlsPanel, UniformScaleDiamondUndoRedoIsOneAtomicAction)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);
    panel.setPlayheadTick(18000);

    auto* row = findEffectPropertyRow(panel, QStringLiteral("Scale"));
    auto* diamond = findKeyframeDiamond(row);
    ASSERT_NE(diamond, nullptr);
    diamond->click();

    ASSERT_EQ(stack.undoCount(), 1u);
    ASSERT_EQ(clip.scaleX().keyframeCount(), 1u);
    ASSERT_EQ(clip.scaleY().keyframeCount(), 1u);
    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.scaleX().keyframeCount(), 0u);
    EXPECT_EQ(clip.scaleY().keyframeCount(), 0u);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.scaleX().keyframeCount(), 1u);
    EXPECT_EQ(clip.scaleY().keyframeCount(), 1u);
}

TEST(EffectControlsPanel, PositionStopwatchSeedsBothAxes)
{
    rt::VideoClip clip;
    clip.setDuration(48000);

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);
    panel.setPlayheadTick(12000);

    auto* positionRow = findEffectPropertyRow(
        panel, QStringLiteral("Position"));
    ASSERT_NE(positionRow, nullptr);
    ASSERT_NE(positionRow->stopwatchButton(), nullptr);

    positionRow->stopwatchButton()->click();

    ASSERT_EQ(clip.positionX().keyframeCount(), 1u);
    ASSERT_EQ(clip.positionY().keyframeCount(), 1u);
    EXPECT_EQ(clip.positionX().keyframe(0).time, 12000);
    EXPECT_EQ(clip.positionY().keyframe(0).time, 12000);
    ASSERT_EQ(stack.undoCount(), 1u);
    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 0u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 0u);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 1u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 1u);
}

TEST(EffectControlsPanel, PositionValueUndoRemovesAutoCreatedSiblingKey)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    clip.positionX().addKeyframe(0, 0.0f);
    clip.positionX().addKeyframe(48000, 480.0f);
    clip.positionY().addKeyframe(0, 10.0f);
    clip.positionY().addKeyframe(48000, 20.0f);

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);
    panel.setPlayheadTick(24000);

    auto* row = findEffectPropertyRow(panel, QStringLiteral("Position"));
    ASSERT_NE(row, nullptr);
    const auto spins = row->findChildren<rt::ScrubbySpinBox*>();
    ASSERT_GE(spins.size(), 2);
    auto* xSpin = spins[0];
    const double oldValue = xSpin->value();
    xSpin->setValue(300.0);
    emit xSpin->valueScrubbed(300.0);
    emit xSpin->valueCommitted(oldValue, 300.0);

    ASSERT_EQ(stack.undoCount(), 1u);
    ASSERT_EQ(clip.positionX().keyframeCount(), 3u);
    ASSERT_EQ(clip.positionY().keyframeCount(), 3u);
    EXPECT_TRUE(clip.positionX().hasKeyframeAt(24000));
    EXPECT_TRUE(clip.positionY().hasKeyframeAt(24000));

    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 2u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 2u);
    EXPECT_FALSE(clip.positionX().hasKeyframeAt(24000));
    EXPECT_FALSE(clip.positionY().hasKeyframeAt(24000));

    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 3u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 3u);
    EXPECT_TRUE(clip.positionX().hasKeyframeAt(24000));
    EXPECT_TRUE(clip.positionY().hasKeyframeAt(24000));
}

TEST(EffectControlsPanel, GraphicLayerPositionDiamondRetargetsBothAxes)
{
    rt::GraphicClip clip;
    clip.setDuration(48000);
    auto* layer = clip.addTextLayer("Layer");
    ASSERT_NE(layer, nullptr);

    rt::EffectControlsPanel panel;
    panel.setClip(&clip);
    panel.setSelectedGraphicLayer(layer);
    panel.setPlayheadTick(12000);

    auto* positionRow = findEffectPropertyRow(
        panel, QStringLiteral("Position"));
    auto* diamond = findKeyframeDiamond(positionRow);
    ASSERT_NE(positionRow, nullptr);
    ASSERT_NE(diamond, nullptr);

    diamond->click();

    ASSERT_EQ(layer->transform().posX.keyframeCount(), 1u);
    ASSERT_EQ(layer->transform().posY.keyframeCount(), 1u);
    EXPECT_EQ(layer->transform().posX.keyframe(0).time, 12000);
    EXPECT_EQ(layer->transform().posY.keyframe(0).time, 12000);
    EXPECT_EQ(clip.positionX().keyframeCount(), 0u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 0u);
}

TEST(KeyframeEditor, BatchDeleteAndInterpolationUseSingleUndoStep)
{
    rt::VideoClip clip;
    clip.positionX().addKeyframe(10000, 10.0f);
    clip.positionY().addKeyframe(10000, 20.0f);
    rt::CommandStack stack;
    rt::KeyframeEditor editor;
    editor.setCommandStack(&stack);
    editor.setClip(&clip);

    editor.selectKey(1, 0);
    editor.selectKey(2, 0, true);
    editor.setInterpolation(static_cast<int>(rt::InterpMode::Bezier));
    ASSERT_EQ(stack.undoCount(), 1u);
    EXPECT_EQ(clip.positionX().keyframe(0).interp, rt::InterpMode::Bezier);
    EXPECT_EQ(clip.positionY().keyframe(0).interp, rt::InterpMode::Bezier);
    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.positionX().keyframe(0).interp, rt::InterpMode::Linear);
    EXPECT_EQ(clip.positionY().keyframe(0).interp, rt::InterpMode::Linear);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.positionX().keyframe(0).interp, rt::InterpMode::Bezier);
    EXPECT_EQ(clip.positionY().keyframe(0).interp, rt::InterpMode::Bezier);

    editor.deleteSelectedKeyframes();
    ASSERT_EQ(stack.undoCount(), 2u);
    EXPECT_EQ(clip.positionX().keyframeCount(), 0u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 0u);
    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 1u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 1u);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 0u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 0u);
}

TEST(KeyframeEditor, BatchPasteIsAtomicAndPreservesHandles)
{
    rt::VideoClip clip;
    clip.positionX().addKeyframe(10000, 10.0f, rt::InterpMode::Bezier);
    clip.positionY().addKeyframe(10000, 20.0f, rt::InterpMode::Bezier);
    clip.positionX().keyframe(0).bezierOutX = 0.21f;
    clip.positionX().keyframe(0).bezierOutY = 0.37f;
    clip.positionY().keyframe(0).spatialOutX = 14.0f;
    clip.positionY().keyframe(0).spatialOutY = -8.0f;

    rt::CommandStack stack;
    rt::KeyframeEditor editor;
    editor.setCommandStack(&stack);
    editor.setClip(&clip);
    editor.selectKey(1, 0);
    editor.selectKey(2, 0, true);
    editor.copySelectedKeyframes();
    editor.pasteKeyframes(30000);

    ASSERT_EQ(stack.undoCount(), 1u);
    ASSERT_EQ(clip.positionX().keyframeCount(), 2u);
    ASSERT_EQ(clip.positionY().keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(clip.positionX().keyframe(1).bezierOutX, 0.21f);
    EXPECT_FLOAT_EQ(clip.positionX().keyframe(1).bezierOutY, 0.37f);
    EXPECT_FLOAT_EQ(clip.positionY().keyframe(1).spatialOutX, 14.0f);
    EXPECT_FLOAT_EQ(clip.positionY().keyframe(1).spatialOutY, -8.0f);

    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 1u);
    EXPECT_EQ(clip.positionY().keyframeCount(), 1u);
    ASSERT_TRUE(stack.redo());
    ASSERT_EQ(clip.positionX().keyframeCount(), 2u);
    ASSERT_EQ(clip.positionY().keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(clip.positionX().keyframe(1).bezierOutX, 0.21f);
    EXPECT_FLOAT_EQ(clip.positionY().keyframe(1).spatialOutX, 14.0f);
}

TEST(KeyframeEditor, TangentDragUndoRedoRestoresExactHandle)
{
    rt::VideoClip clip;
    clip.positionX().addKeyframe(0, 0.0f, rt::InterpMode::Bezier);
    clip.positionX().addKeyframe(100, 100.0f, rt::InterpMode::Bezier);

    rt::CommandStack stack;
    rt::KeyframeEditor editor;
    editor.setCommandStack(&stack);
    editor.setClip(&clip);
    editor.resize(800, 400);
    editor.setViewRange(0.0, 100.0, 0.0, 100.0);
    editor.selectKey(1, 0);
    editor.show();
    QApplication::processEvents();

    const float oldX = clip.positionX().keyframe(0).bezierOutX;
    const float oldY = clip.positionX().keyframe(0).bezierOutY;
    const QPoint start = editor.graphToPixel(oldX * 100.0, oldY * 100.0)
                             .toPoint();
    const QPoint finish = editor.graphToPixel(40.0, 30.0).toPoint();
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, start);
    QTest::mouseMove(&editor, finish);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, finish);

    ASSERT_EQ(stack.undoCount(), 1u);
    const float changedX = clip.positionX().keyframe(0).bezierOutX;
    const float changedY = clip.positionX().keyframe(0).bezierOutY;
    EXPECT_NE(changedX, oldX);
    EXPECT_NE(changedY, oldY);
    ASSERT_TRUE(stack.undo());
    EXPECT_FLOAT_EQ(clip.positionX().keyframe(0).bezierOutX, oldX);
    EXPECT_FLOAT_EQ(clip.positionX().keyframe(0).bezierOutY, oldY);
    ASSERT_TRUE(stack.redo());
    EXPECT_FLOAT_EQ(clip.positionX().keyframe(0).bezierOutX, changedX);
    EXPECT_FLOAT_EQ(clip.positionX().keyframe(0).bezierOutY, changedY);
}

// The Effects browser lists every offered effect once, under its table
// category; hidden ones (legacy Lumetri) never appear.
TEST(EffectsPanel, BrowserListsEveryRegisteredEffectOnce)
{
    rt::EffectsPanel panel;
    auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("EffectBrowserTree"));
    ASSERT_NE(tree, nullptr);

    // Folder path of each listed effect: "Video Effects/Stylize" for an
    // effect in the Stylize sub-folder, matching the table's category.
    std::map<int, QString> listedUnder;
    std::function<void(QTreeWidgetItem*, const QString&)> walk =
        [&](QTreeWidgetItem* folder, const QString& path) {
        for (int i = 0; i < folder->childCount(); ++i) {
            auto* child = folder->child(i);
            const QVariant type = child->data(0, Qt::UserRole);
            if (type.isValid()) {
                EXPECT_TRUE(listedUnder.emplace(type.toInt(), path).second)
                    << "listed twice: " << type.toInt();
            } else if (child->childCount() > 0) {
                walk(child, path + QLatin1Char('/') + child->text(0));
            }
        }
    };
    for (int c = 0; c < tree->topLevelItemCount(); ++c) {
        auto* category = tree->topLevelItem(c);
        if (category->text(0).contains(QStringLiteral("Preset")))
            continue;   // multi-effect macros reuse the effect types
        walk(category, category->text(0));
    }
    for (const auto& def : rt::allEffectDefs()) {
        const auto it = listedUnder.find(static_cast<int>(def.type));
        if (!def.category || def.has(rt::EffectFlag::Hidden)) {
            EXPECT_EQ(it, listedUnder.end()) << def.key << " should not be listed";
            continue;
        }
        ASSERT_NE(it, listedUnder.end()) << def.key << " is missing";
        EXPECT_EQ(it->second, QString::fromUtf8(def.category)) << def.key;
    }
}

// Generic rows follow the effect table: a Choice parameter is a combo box
// whose change is one undo step, a colour group is one swatch, and hidden
// parameters get no row.
TEST(EffectControlsPanel, GenericRowsFollowParameterKinds)
{
    rt::VideoClip clip;
    clip.effects().addEffect(rt::createEffect(rt::EffectType::OtsLeft));
    clip.effects().addEffect(rt::createEffect(rt::EffectType::Scanlines));
    clip.effects().addEffect(rt::createEffect(rt::EffectType::FlipHorizontal));

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);

    QComboBox* aspect = nullptr;
    for (auto* combo : panel.findChildren<QComboBox*>())
        if (combo->count() == 2 && combo->itemText(0) == QStringLiteral("Crop to 16:9"))
            aspect = combo;
    ASSERT_NE(aspect, nullptr) << "OTS Aspect Mode is not a combo box";
    auto& ots = clip.effects().effect(0);
    const float before = ots.evalParam(rt::Ots::AspectMode, 0);
    aspect->setCurrentIndex(before < 0.5f ? 1 : 0);
    EXPECT_FLOAT_EQ(ots.evalParam(rt::Ots::AspectMode, 0), before < 0.5f ? 1.0f : 0.0f);
    ASSERT_EQ(stack.undoCount(), 1u);
    ASSERT_TRUE(stack.undo());
    EXPECT_FLOAT_EQ(ots.evalParam(rt::Ots::AspectMode, 0), before);
    EXPECT_EQ(aspect->currentIndex(), before < 0.5f ? 0 : 1) << "combo not re-synced on undo";

    bool tintSwatch = false;
    for (auto* button : panel.findChildren<QPushButton*>())
        tintSwatch |= button->toolTip() == QStringLiteral("Choose Tint");
    EXPECT_TRUE(tintSwatch) << "Scanlines tint is not one colour swatch";

    for (auto* label : panel.findChildren<QLabel*>())
        EXPECT_NE(label->text(), QStringLiteral("Axis")) << "hidden Flip axis shown";
    for (auto* check : panel.findChildren<QCheckBox*>())
        EXPECT_NE(check->text(), QStringLiteral("Axis"));
}

TEST(EffectControlsPanel, TintUsesPremiereStyleColorAndAmountControls)
{
    rt::VideoClip clip;
    clip.effects().addEffect(std::make_unique<rt::Tint>());

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);

    EXPECT_NE(panel.findChild<QPushButton*>(
                  QStringLiteral("tintMapBlackButton")), nullptr);
    EXPECT_NE(panel.findChild<QPushButton*>(
                  QStringLiteral("tintMapWhiteButton")), nullptr);

    auto* amount = panel.findChild<rt::ScrubbySpinBox*>(
        QStringLiteral("tintAmountSpin"));
    ASSERT_NE(amount, nullptr);
    EXPECT_DOUBLE_EQ(amount->value(), 100.0);

    amount->setValue(35.0);
    emit amount->valueScrubbed(35.0);
    emit amount->valueCommitted(100.0, 35.0);

    auto& tint = clip.effects().effect(0);
    EXPECT_FLOAT_EQ(tint.evalParam(rt::Tint::AmountToTint, 0), 35.0f);
    ASSERT_EQ(stack.undoCount(), 1u);
    ASSERT_TRUE(stack.undo());
    EXPECT_FLOAT_EQ(tint.evalParam(rt::Tint::AmountToTint, 0), 100.0f);
}

TEST(EffectControlsPanel, BlurRepeatEdgePixelsIsCheckedAndUndoable)
{
    rt::VideoClip clip;
    clip.effects().addEffect(std::make_unique<rt::Blur>());

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);

    auto* check = panel.findChild<QCheckBox*>(
        QStringLiteral("blurRepeatEdgePixelsCheck"));
    ASSERT_NE(check, nullptr);
    EXPECT_TRUE(check->isChecked());

    check->click();
    auto& blur = clip.effects().effect(0);
    EXPECT_FLOAT_EQ(blur.evalParam(rt::Blur::RepeatEdgePixels, 0), 0.0f);
    ASSERT_EQ(stack.undoCount(), 1u);

    ASSERT_TRUE(stack.undo());
    EXPECT_FLOAT_EQ(blur.evalParam(rt::Blur::RepeatEdgePixels, 0), 1.0f);
    EXPECT_TRUE(check->isChecked());

    ASSERT_TRUE(stack.redo());
    EXPECT_FLOAT_EQ(blur.evalParam(rt::Blur::RepeatEdgePixels, 0), 0.0f);
    EXPECT_FALSE(check->isChecked());
}

TEST(EffectControlsPanel, PenMaskButtonArmsToolWithoutCreatingPlaceholder)
{
    rt::VideoClip clip;
    rt::EffectControlsPanel panel;
    panel.setClip(&clip);

    QSignalSpy spy(&panel, &rt::EffectControlsPanel::penMaskToolRequested);
    auto* penButton = panel.findChild<QToolButton*>(
        QStringLiteral("clipPenMaskButton"));
    ASSERT_NE(penButton, nullptr);

    penButton->click();

    ASSERT_EQ(spy.count(), 1);
    EXPECT_EQ(spy.at(0).at(0).toULongLong(), 0u);
    EXPECT_TRUE(clip.masks().empty());
}

TEST(EffectControlsPanel, UnassignedMaskAssignsToOpacityAndEffectsWithUndo)
{
    rt::VideoClip clip;
    clip.effects().addEffect(rt::createEffect(rt::EffectType::Blur));
    const uint64_t blurId = clip.effects().effect(0).id();
    rt::OpacityMask mask;
    mask.name = "Mask 1";
    mask.unassigned = true;
    clip.addMask(mask);
    const uint64_t maskId = clip.masks()[0].maskId;

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.resize(900, 600);
    panel.setClip(&clip);

    // Listed under Unassigned Masks, rendering nothing.
    EXPECT_NE(panel.findChild<QWidget*>(QStringLiteral("unassignedMasksHeader")),
              nullptr);
    EXPECT_FALSE(clip.hasAssignedMasks());

    // Nothing selected: a newly drawn mask is unassigned.
    auto target = panel.newMaskTarget();
    EXPECT_EQ(target.effectId, 0u);
    EXPECT_TRUE(target.unassigned);

    ASSERT_TRUE(panel.assignMask(0, maskId, 0, false));   // → Opacity
    ASSERT_EQ(clip.masks().size(), 1u);
    EXPECT_FALSE(clip.masks()[0].unassigned);
    EXPECT_TRUE(clip.hasAssignedMasks());
    // The moved mask is selected, so the next mask joins its owner.
    target = panel.newMaskTarget();
    EXPECT_EQ(target.effectId, 0u);
    EXPECT_FALSE(target.unassigned);

    ASSERT_TRUE(panel.assignMask(0, maskId, blurId, false)); // → Blur
    EXPECT_TRUE(clip.masks().empty());
    ASSERT_EQ(clip.effects().effect(0).maskCount(), 1u);
    EXPECT_EQ(clip.effects().effect(0).masks()[0].maskId, maskId);
    EXPECT_FALSE(panel.assignMask(blurId, maskId, blurId, false)); // no-op

    ASSERT_TRUE(stack.undo());   // back to Opacity
    ASSERT_EQ(clip.masks().size(), 1u);
    EXPECT_FALSE(clip.masks()[0].unassigned);
    EXPECT_EQ(clip.effects().effect(0).maskCount(), 0u);
    ASSERT_TRUE(stack.undo());   // back to Unassigned
    ASSERT_EQ(clip.masks().size(), 1u);
    EXPECT_TRUE(clip.masks()[0].unassigned);
    EXPECT_EQ(clip.masks()[0].maskId, maskId);
}

// Premiere: select a mask, Ctrl+C, show another clip, Ctrl+V → the mask is
// added to that clip's Opacity as a new mask (own id, keyframes kept), and
// undo removes exactly that mask.
TEST(EffectControlsPanel, CopiedMaskPastesOntoAnotherClipsOpacity)
{
    rt::VideoClip source;
    rt::OpacityMask mask;
    mask.name = "Face";
    mask.shape = rt::MaskShape::Rectangle;
    mask.base.centerX = 0.3f;
    mask.feather.addKeyframe(0, 4.0f);
    mask.feather.addKeyframe(24000, 12.0f);
    source.addMask(mask);
    const uint64_t sourceMaskId = source.masks()[0].maskId;

    rt::VideoClip target;
    rt::OpacityMask existing;
    existing.name = "Face";   // same name → the paste gets renumbered
    target.addMask(existing);
    const uint64_t existingId = target.masks()[0].maskId;

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.resize(900, 600);
    panel.setClip(&source);
    EXPECT_FALSE(panel.copySelectedMask());   // nothing selected yet
    ASSERT_TRUE(panel.selectMaskById(0, sourceMaskId));
    ASSERT_TRUE(panel.copySelectedMask());
    EXPECT_TRUE(panel.hasCopiedMask());
    EXPECT_FALSE(panel.hasCopiedEffect());

    panel.setClip(&target);
    ASSERT_TRUE(panel.pasteMask());
    ASSERT_EQ(target.masks().size(), 2u);
    EXPECT_EQ(target.masks()[0].maskId, existingId);
    const rt::OpacityMask& pasted = target.masks()[1];
    EXPECT_NE(pasted.maskId, sourceMaskId);
    EXPECT_FALSE(pasted.unassigned);
    EXPECT_EQ(pasted.shape, rt::MaskShape::Rectangle);
    EXPECT_FLOAT_EQ(pasted.base.centerX, 0.3f);
    EXPECT_EQ(pasted.feather.keyframeCount(), 2u);
    EXPECT_EQ(pasted.name, "Mask 2");
    EXPECT_TRUE(panel.hasSelectedMask());   // the new mask is selected
    EXPECT_EQ(source.masks().size(), 1u);   // source untouched

    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(target.masks().size(), 1u);
    EXPECT_EQ(target.masks()[0].maskId, existingId);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(target.masks().size(), 2u);

    // Copying a clip elsewhere clears the mask clipboard.
    panel.clearCopiedEffect();
    EXPECT_FALSE(panel.hasCopiedMask());
    EXPECT_FALSE(panel.pasteMask());
}

TEST(EffectControlsPanel, InPlaceCreatedPenMaskAppearsAndCanBeSelected)
{
    rt::VideoClip clip;
    rt::EffectControlsPanel panel;
    panel.resize(900, 600);
    panel.setClip(&clip);

    rt::OpacityMask mask;
    mask.shape = rt::MaskShape::FreeDrawBezier;
    mask.name = "Mask 1";
    mask.base.vertices = {
        {0.2f, 0.2f, 0.0f, 0.0f, 0.0f, 0.0f},
        {0.8f, 0.2f, 0.0f, 0.0f, 0.0f, 0.0f},
        {0.5f, 0.8f, 0.0f, 0.0f, 0.0f, 0.0f},
    };
    clip.addMask(mask); // same in-place mutation used by the Program Monitor
    const uint64_t maskId = clip.masks()[0].maskId;

    panel.refresh();
    QSignalSpy selectedSpy(&panel, &rt::EffectControlsPanel::maskSelected);
    EXPECT_TRUE(panel.selectMaskById(0, maskId));
    EXPECT_TRUE(panel.hasSelectedMask());
    EXPECT_NE(panel.findChild<QWidget*>(QStringLiteral("maskHeader")), nullptr);
    ASSERT_EQ(selectedSpy.count(), 1);
    EXPECT_EQ(selectedSpy.at(0).at(0).toInt(), 0);
    EXPECT_EQ(selectedSpy.at(0).at(1).toULongLong(), 0u);
}

TEST(EffectControlsPanel, DeleteOnSelectedClipMaskHeaderIsUndoable)
{
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::VideoClip>(track);
    rt::OpacityMask mask;
    mask.name = "Clip Mask";
    clip.addMask(mask);
    const uint64_t maskId = clip.masks()[0].maskId;

    rt::CommandStack stack;
    DeleteProbeWidget workspace;
    rt::EffectControlsPanel panel(&workspace);
    panel.setCommandStack(&stack);
    panel.resize(900, 600);
    panel.setClip(&clip, &track);
    workspace.resize(900, 600);
    workspace.show();
    panel.show();
    QApplication::processEvents();

    QWidget* header = nullptr;
    for (auto* candidate : panel.findChildren<QWidget*>(
             QStringLiteral("maskHeader"))) {
        if (candidate->property("maskEffectId").toULongLong() == 0
            && candidate->property("maskId").toULongLong() == maskId) {
            header = candidate;
            break;
        }
    }
    ASSERT_NE(header, nullptr);

    auto* titleLabel = header->findChild<QLabel*>(
        QStringLiteral("maskTitleLabel"));
    ASSERT_NE(titleLabel, nullptr);
    const QPoint titleCenterGlobal =
        titleLabel->mapToGlobal(titleLabel->rect().center());
    // Resolve the hit through the header itself (childAt skips mouse-
    // transparent children) rather than QApplication::widgetAt, which
    // depends on which windows happen to cover that screen point.
    QWidget* labelHitTarget = header->childAt(header->mapFromGlobal(titleCenterGlobal));
    if (!labelHitTarget) labelHitTarget = header;
    ASSERT_EQ(labelHitTarget, header);
    QTest::mouseClick(labelHitTarget, Qt::LeftButton, Qt::NoModifier,
                      labelHitTarget->mapFromGlobal(titleCenterGlobal));
    EXPECT_TRUE(panel.hasFocus());
    EXPECT_TRUE(panel.hasSelectedMask());
    QTest::keyClick(&panel, Qt::Key_Delete);

    EXPECT_TRUE(clip.masks().empty());
    EXPECT_FALSE(panel.hasSelectedMask());
    EXPECT_EQ(workspace.deletePresses, 0)
        << "handled mask Delete must not reach workspace clip deletion";
    ASSERT_EQ(stack.undoCount(), 1u);
    EXPECT_EQ(stack.undoDescription(), "Delete Mask");
    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(clip.masks().size(), 1u);
    EXPECT_EQ(clip.masks()[0].maskId, maskId);
    ASSERT_TRUE(stack.redo());
    EXPECT_TRUE(clip.masks().empty());
}

TEST(EffectControlsPanel, DeleteOnSelectedEffectMaskRowKeepsEffect)
{
    rt::Track track(rt::TrackType::Video, "T1");
    auto& clip = addToTrack<rt::VideoClip>(track);
    auto blur = std::make_unique<rt::Blur>();
    rt::OpacityMask mask;
    mask.name = "Effect Mask";
    blur->addMask(mask);
    const uint64_t effectId = blur->id();
    const uint64_t maskId = blur->masks()[0].maskId;
    clip.effects().addEffect(std::move(blur));

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.resize(900, 600);
    panel.setClip(&clip, &track);
    panel.show();
    QApplication::processEvents();

    QWidget* maskRow = nullptr;
    for (auto* candidate : panel.findChildren<QWidget*>(
             QStringLiteral("maskPathRow"))) {
        if (candidate->property("maskEffectId").toULongLong() == effectId
            && candidate->property("maskId").toULongLong() == maskId) {
            maskRow = candidate;
            break;
        }
    }
    ASSERT_NE(maskRow, nullptr);

    auto* pathLabel = maskRow->findChild<QLabel*>(
        QStringLiteral("maskPathLabel"));
    ASSERT_NE(pathLabel, nullptr);
    const QPoint pathCenterGlobal =
        pathLabel->mapToGlobal(pathLabel->rect().center());
    // See DeleteOnSelectedClipMaskHeaderIsUndoable: hit-test via the row.
    QWidget* labelHitTarget = maskRow->childAt(maskRow->mapFromGlobal(pathCenterGlobal));
    if (!labelHitTarget) labelHitTarget = maskRow;
    ASSERT_EQ(labelHitTarget, maskRow);
    QTest::mouseClick(labelHitTarget, Qt::LeftButton, Qt::NoModifier,
                      labelHitTarget->mapFromGlobal(pathCenterGlobal));
    EXPECT_TRUE(panel.hasFocus());
    QTest::keyClick(&panel, Qt::Key_Backspace);

    ASSERT_EQ(clip.effects().effectCount(), 1u)
        << "mask Delete must not bubble into effect/layer deletion";
    auto* effect = clip.effects().effectById(effectId);
    ASSERT_NE(effect, nullptr);
    EXPECT_TRUE(effect->masks().empty());
    EXPECT_EQ(stack.undoDescription(), "Delete Mask");

    ASSERT_TRUE(stack.undo());
    effect = clip.effects().effectById(effectId);
    ASSERT_NE(effect, nullptr);
    ASSERT_EQ(effect->masks().size(), 1u);
    EXPECT_EQ(effect->masks()[0].maskId, maskId);
}

TEST(EffectControlsPanel, MaskHeaderArrowClickSelectsBeforeItsAction)
{
    rt::VideoClip clip;
    rt::OpacityMask mask;
    mask.name = "Clip Mask";
    clip.addMask(mask);

    rt::CommandStack stack;
    DeleteProbeWidget workspace;
    rt::EffectControlsPanel panel(&workspace);
    panel.setCommandStack(&stack);
    panel.resize(900, 600);
    panel.setClip(&clip);
    workspace.resize(900, 600);
    workspace.show();
    panel.show();
    QApplication::processEvents();

    auto* header = panel.findChild<QWidget*>(QStringLiteral("maskHeader"));
    ASSERT_NE(header, nullptr);
    auto* arrow = header->findChild<QToolButton*>(
        QStringLiteral("maskCollapseButton"));
    ASSERT_NE(arrow, nullptr);
    QSignalSpy selectedSpy(&panel, &rt::EffectControlsPanel::maskSelected);
    const QString arrowBefore = arrow->text();

    QTest::mouseClick(arrow, Qt::LeftButton);

    EXPECT_NE(arrow->text(), arrowBefore)
        << "selection filtering must preserve the arrow's collapse action";
    ASSERT_GE(selectedSpy.count(), 1);
    QWidget* focused = QApplication::focusWidget();
    ASSERT_NE(focused, nullptr);
    ASSERT_TRUE(focused == &panel || panel.isAncestorOf(focused));
    QTest::keyClick(focused, Qt::Key_Delete);

    EXPECT_TRUE(clip.masks().empty());
    EXPECT_EQ(stack.undoDescription(), "Delete Mask");
    EXPECT_EQ(workspace.deletePresses, 0);
}

TEST(EffectControlsPanel, MaskPathStopwatchClickSelectsBeforeItsAction)
{
    rt::VideoClip clip;
    auto blur = std::make_unique<rt::Blur>();
    rt::OpacityMask mask;
    mask.name = "Effect Mask";
    blur->addMask(mask);
    const uint64_t effectId = blur->id();
    clip.effects().addEffect(std::move(blur));

    rt::CommandStack stack;
    DeleteProbeWidget workspace;
    rt::EffectControlsPanel panel(&workspace);
    panel.setCommandStack(&stack);
    panel.resize(900, 600);
    panel.setClip(&clip);
    workspace.resize(900, 600);
    workspace.show();
    panel.show();
    QApplication::processEvents();

    QToolButton* stopwatch = nullptr;
    for (auto* candidate : panel.findChildren<QToolButton*>(
             QStringLiteral("maskPathStopwatch"))) {
        auto* row = candidate->parentWidget();
        if (row && row->property("maskEffectId").toULongLong() == effectId) {
            stopwatch = candidate;
            break;
        }
    }
    ASSERT_NE(stopwatch, nullptr);
    QSignalSpy selectedSpy(&panel, &rt::EffectControlsPanel::maskSelected);

    QTest::mouseClick(stopwatch, Qt::LeftButton);

    auto* effect = clip.effects().effectById(effectId);
    ASSERT_NE(effect, nullptr);
    ASSERT_EQ(effect->masks().size(), 1u);
    EXPECT_TRUE(effect->masks()[0].pathAnimated)
        << "selection filtering must preserve the stopwatch toggle";
    ASSERT_GE(selectedSpy.count(), 1);
    QWidget* focused = QApplication::focusWidget();
    ASSERT_NE(focused, nullptr);
    ASSERT_TRUE(focused == &panel || panel.isAncestorOf(focused));
    QTest::keyClick(focused, Qt::Key_Delete);

    ASSERT_EQ(clip.effects().effectCount(), 1u);
    effect = clip.effects().effectById(effectId);
    ASSERT_NE(effect, nullptr);
    EXPECT_TRUE(effect->masks().empty());
    EXPECT_EQ(stack.undoDescription(), "Delete Mask");
    EXPECT_EQ(workspace.deletePresses, 0);
}

TEST(EffectControlsPanel, MaskPathStopwatchMatchesPropertyRowExactly)
{
    rt::VideoClip clip;
    rt::OpacityMask mask;
    mask.name = "Mask 1";
    clip.addMask(mask);

    rt::EffectControlsPanel panel;
    panel.resize(900, 600);
    panel.setClip(&clip);
    panel.show();
    QApplication::processEvents();

    auto* maskPathRow = panel.findChild<QWidget*>(
        QStringLiteral("maskPathRow"));
    auto* maskStopwatch = panel.findChild<QToolButton*>(
        QStringLiteral("maskPathStopwatch"));
    rt::PropertyRow* featherRow = nullptr;
    for (auto* row : panel.findChildren<rt::PropertyRow*>()) {
        if (row->propertyName() == QStringLiteral("Mask Feather")) {
            featherRow = row;
            break;
        }
    }
    ASSERT_NE(maskPathRow, nullptr);
    ASSERT_NE(maskStopwatch, nullptr);
    ASSERT_NE(featherRow, nullptr);
    auto* propertyStopwatch = featherRow->stopwatchButton();
    ASSERT_NE(propertyStopwatch, nullptr);

    EXPECT_EQ(maskStopwatch->size(), propertyStopwatch->size());
    EXPECT_EQ(maskStopwatch->size(), QSize(18, 18));
    EXPECT_EQ(maskStopwatch->iconSize(), propertyStopwatch->iconSize());
    EXPECT_EQ(maskStopwatch->iconSize(), QSize(14, 14));
    EXPECT_EQ(maskStopwatch->styleSheet(), propertyStopwatch->styleSheet());

    const QImage maskOff = maskStopwatch->icon().pixmap(
        maskStopwatch->iconSize(), QIcon::Normal, QIcon::Off).toImage();
    const QImage propertyOff = propertyStopwatch->icon().pixmap(
        propertyStopwatch->iconSize(), QIcon::Normal, QIcon::Off).toImage();
    const QImage maskOn = maskStopwatch->icon().pixmap(
        maskStopwatch->iconSize(), QIcon::Normal, QIcon::On).toImage();
    const QImage propertyOn = propertyStopwatch->icon().pixmap(
        propertyStopwatch->iconSize(), QIcon::Normal, QIcon::On).toImage();
    EXPECT_TRUE(maskOff == propertyOff);
    EXPECT_TRUE(maskOn == propertyOn);

    ASSERT_NE(maskPathRow->layout(), nullptr);
    ASSERT_NE(featherRow->layout(), nullptr);
    const QMargins maskMargins = maskPathRow->layout()->contentsMargins();
    const QMargins propertyMargins = featherRow->layout()->contentsMargins();
    EXPECT_EQ(maskMargins.left(), propertyMargins.left());
    EXPECT_EQ(maskMargins.top(), propertyMargins.top());
    EXPECT_EQ(maskMargins.right(), propertyMargins.right());
    EXPECT_EQ(maskMargins.bottom(), propertyMargins.bottom());
    EXPECT_EQ(maskPathRow->layout()->spacing(), featherRow->layout()->spacing());

    ASSERT_EQ(maskPathRow->parentWidget(), featherRow->parentWidget());
    QWidget* commonParent = maskPathRow->parentWidget();
    const int maskX = maskStopwatch->mapTo(commonParent, QPoint()).x();
    const int propertyX = propertyStopwatch->mapTo(commonParent, QPoint()).x();
    EXPECT_EQ(maskX, propertyX);
    EXPECT_EQ(maskX, 26);
}

TEST(EffectControlsPanel, MaskPathStopwatchAndDiamondCreateUndoableKeys)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    rt::OpacityMask mask;
    mask.name = "Mask 1";
    mask.shape = rt::MaskShape::FreeDrawBezier;
    mask.base.vertices = {
        {0.2f, 0.2f, 0.0f, 0.0f, 0.0f, 0.0f},
        {0.8f, 0.2f, 0.0f, 0.0f, 0.0f, 0.0f},
        {0.5f, 0.8f, 0.0f, 0.0f, 0.0f, 0.0f}
    };
    clip.addMask(mask);

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);
    panel.setPlayheadTick(12000);

    auto* stopwatch = panel.findChild<QToolButton*>(
        QStringLiteral("maskPathStopwatch"));
    auto* diamond = panel.findChild<QToolButton*>(
        QStringLiteral("maskPathKeyButton"));
    ASSERT_NE(stopwatch, nullptr);
    ASSERT_NE(diamond, nullptr);
    EXPECT_FALSE(stopwatch->isChecked());
    EXPECT_FALSE(diamond->isEnabled());

    stopwatch->click();
    ASSERT_TRUE(clip.masks()[0].pathAnimated);
    ASSERT_EQ(clip.masks()[0].pathKeys.size(), 1u);
    EXPECT_EQ(clip.masks()[0].pathKeys[0].time, 12000);
    EXPECT_TRUE(diamond->isEnabled());
    EXPECT_TRUE(diamond->isChecked());

    panel.setPlayheadTick(24000);
    EXPECT_FALSE(diamond->isChecked());
    diamond->click();
    ASSERT_EQ(clip.masks()[0].pathKeys.size(), 2u);
    EXPECT_EQ(clip.masks()[0].pathKeys[1].time, 24000);
    EXPECT_TRUE(diamond->isChecked());

    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.masks()[0].pathKeys.size(), 1u);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.masks()[0].pathKeys.size(), 2u);
}

TEST(EffectControlsPanel, MaskScalarStopwatchCreatesUndoableKeyframe)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    rt::OpacityMask mask;
    mask.name = "Mask 1";
    clip.addMask(mask);

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);
    panel.setPlayheadTick(18000);

    rt::PropertyRow* featherRow = nullptr;
    for (auto* row : panel.findChildren<rt::PropertyRow*>()) {
        if (row->propertyName() == QStringLiteral("Mask Feather")) {
            featherRow = row;
            break;
        }
    }
    ASSERT_NE(featherRow, nullptr);
    ASSERT_NE(featherRow->stopwatchButton(), nullptr);

    featherRow->stopwatchButton()->click();
    ASSERT_EQ(clip.masks()[0].feather.keyframeCount(), 1u);
    EXPECT_EQ(clip.masks()[0].feather.keyframe(0).time, 18000);

    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.masks()[0].feather.keyframeCount(), 0u);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.masks()[0].feather.keyframeCount(), 1u);
}

TEST(EffectControlsPanel, MaskScalarTimelineUndoSurvivesMaskVectorReallocation)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    rt::OpacityMask mask;
    mask.name = "Mask 1";
    mask.feather.addKeyframe(10000, 10.0f);
    mask.feather.addKeyframe(30000, 30.0f);
    clip.addMask(mask);
    const uint64_t stableId = clip.masks()[0].maskId;

    rt::PropertyRow row(QStringLiteral("Mask Feather"),
                        &clip.masks()[0].feather);
    row.move(0, 100);
    row.resize(200, 28);
    row.show();

    rt::CommandStack stack;
    rt::KeyframeTimeline timeline;
    timeline.setCommandStack(&stack);
    timeline.resize(481, 240);
    timeline.setClip(&clip);
    timeline.setPropertyRows({&row});
    timeline.show();
    QApplication::processEvents();

    QTest::mousePress(&timeline, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 114));
    QTest::mouseMove(&timeline, QPoint(200, 114));
    QTest::mouseRelease(&timeline, Qt::LeftButton, Qt::NoModifier,
                        QPoint(200, 114));
    ASSERT_EQ(clip.masks()[0].feather.keyframe(0).time, 20000);

    // Force the OpacityMask vector to relocate after the command has captured
    // its target. Undo must resolve by maskId, never dereference the old row's
    // member pointer.
    for (int i = 0; i < 64; ++i) clip.addMask(rt::OpacityMask{});
    auto maskIt = std::find_if(clip.masks().begin(), clip.masks().end(),
        [stableId](const rt::OpacityMask& value) {
            return value.maskId == stableId;
        });
    ASSERT_NE(maskIt, clip.masks().end());
    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(maskIt->feather.keyframeCount(), 2u);
    EXPECT_EQ(maskIt->feather.keyframe(0).time, 10000);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(maskIt->feather.keyframe(0).time, 20000);
}

TEST(EffectControlsPanel, DragPicksNearestEndKeyAndDoesNotSnapToItsOwnPreviousPosition)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    auto& track = clip.positionX();
    track.addKeyframe(47500, 10.0f);
    track.addKeyframe(48000, 20.0f);
    track.keyframe(1).spatialInterp = rt::InterpMode::Bezier;
    track.keyframe(1).spatialInX = 12.0f;
    rt::PropertyRow row(QStringLiteral("Position X"), &track);
    row.move(0, 100);
    row.resize(200, 28);
    row.show();
    rt::CommandStack stack;
    rt::KeyframeTimeline timeline;
    timeline.setCommandStack(&stack);
    timeline.resize(481, 240);
    timeline.setClip(&clip);
    timeline.setPropertyRows({&row});
    timeline.show();
    QApplication::processEvents();

    QTest::mousePress(&timeline, Qt::LeftButton, Qt::NoModifier, QPoint(480, 114));
    QTest::mouseMove(&timeline, QPoint(304, 114));
    QTest::mouseMove(&timeline, QPoint(300, 114));
    QTest::mouseRelease(&timeline, Qt::LeftButton, Qt::NoModifier, QPoint(300, 114));
    ASSERT_EQ(track.keyframeCount(), 2u);
    EXPECT_EQ(track.keyframe(0).time, 30000);
    EXPECT_FLOAT_EQ(track.keyframe(0).value, 20.0f);
    EXPECT_EQ(track.keyframe(0).spatialInterp, rt::InterpMode::Bezier);
    EXPECT_FLOAT_EQ(track.keyframe(0).spatialInX, 12.0f);
    EXPECT_EQ(track.keyframe(1).time, 47500);
    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(track.keyframeCount(), 2u);
    EXPECT_EQ(track.keyframe(0).time, 47500);
    EXPECT_EQ(track.keyframe(1).time, 48000);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(track.keyframe(0).time, 30000);
}

TEST(EffectControlsPanel, DragToRightEdgeAndBackLeavesOnlyOneKey)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    auto& track = clip.positionX();
    track.addKeyframe(10000, 10.0f);
    rt::PropertyRow row(QStringLiteral("Position X"), &track);
    row.move(0, 100);
    row.resize(200, 28);
    row.show();
    rt::Timeline sequence;
    sequence.settings().setFrameRate(24.0);
    rt::KeyframeTimeline timeline;
    timeline.setTimeline(&sequence);
    timeline.resize(481, 240);
    timeline.setClip(&clip);
    timeline.setPropertyRows({&row});
    timeline.show();
    QApplication::processEvents();

    auto drag = [&](int from, int to) {
        QTest::mousePress(&timeline, Qt::LeftButton, Qt::NoModifier, QPoint(from, 114));
        QTest::mouseMove(&timeline, QPoint(to, 114));
        QTest::mouseRelease(&timeline, Qt::LeftButton, Qt::NoModifier, QPoint(to, 114));
    };
    drag(100, 480);
    ASSERT_EQ(track.keyframeCount(), 1u);
    EXPECT_EQ(track.keyframe(0).time, 46000);
    drag(460, 240);
    ASSERT_EQ(track.keyframeCount(), 1u);
    EXPECT_EQ(track.keyframe(0).time, 24000);
}

// Premiere: clicking or dragging a keyframe never moves the playhead. (It
// used to follow the drag; the playhead is a snap target, so keys stuck.)
TEST(EffectControlsPanel, DraggingOntoKeyframeMergesAndPlayheadStaysPut)
{
    rt::VideoClip clip;
    clip.setTimelineIn(5000);
    clip.setDuration(48000);
    clip.positionX().addKeyframe(10000, 10.0f);
    clip.positionX().addKeyframe(20000, 20.0f);

    rt::PropertyRow row(QStringLiteral("Position X"), &clip.positionX());
    row.move(0, 100);
    row.resize(200, 28);
    row.show();

    rt::CommandStack stack;
    rt::KeyframeTimeline timeline;
    timeline.setCommandStack(&stack);
    timeline.resize(481, 240); // 100 ticks per horizontal pixel
    timeline.setClip(&clip);
    timeline.setPropertyRows({&row});
    timeline.show();
    QApplication::processEvents();

    QSignalSpy seekSpy(&timeline, &rt::KeyframeTimeline::playheadScrubbed);
    QTest::mousePress(&timeline, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 114));
    QTest::mouseMove(&timeline, QPoint(150, 114));
    QTest::mouseMove(&timeline, QPoint(200, 114));
    QTest::mouseRelease(&timeline, Qt::LeftButton, Qt::NoModifier,
                        QPoint(200, 114));

    ASSERT_EQ(clip.positionX().keyframeCount(), 1u);
    EXPECT_EQ(clip.positionX().keyframe(0).time, 20000);
    EXPECT_FLOAT_EQ(clip.positionX().keyframe(0).value, 10.0f);
    EXPECT_EQ(seekSpy.count(), 0);

    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(clip.positionX().keyframeCount(), 2u);
    EXPECT_EQ(clip.positionX().keyframe(0).time, 10000);
    EXPECT_EQ(clip.positionX().keyframe(1).time, 20000);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.positionX().keyframeCount(), 1u);
}

// Premiere: the Effect Controls keyframe area zooms independently of the
// timeline. Alt/Ctrl+wheel zooms about the pointer, panel refreshes keep the
// zoom, and "\" fits the whole clip again.
TEST(EffectControlsPanel, KeyframeAreaZoomsAboutPointerAndKeepsZoom)
{
    rt::VideoClip clip;
    clip.setTimelineIn(0);
    clip.setDuration(480000);   // 10 s

    rt::KeyframeTimeline timeline;
    timeline.resize(1001, 240);   // 480 ticks per pixel when fitted
    timeline.setClip(&clip);
    timeline.show();
    QApplication::processEvents();

    QSignalSpy seekSpy(&timeline, &rt::KeyframeTimeline::playheadScrubbed);
    const auto tickAt = [&](int x) {
        QTest::mousePress(&timeline, Qt::LeftButton, Qt::NoModifier, QPoint(x, 4));
        QTest::mouseRelease(&timeline, Qt::LeftButton, Qt::NoModifier, QPoint(x, 4));
        return seekSpy.isEmpty() ? int64_t(-1) : seekSpy.last().at(0).toLongLong();
    };
    const int64_t fittedAt600 = tickAt(600);
    ASSERT_NEAR(static_cast<double>(fittedAt600), 288000.0, 600.0);

    QWheelEvent zoomIn(QPointF(500, 100), timeline.mapToGlobal(QPointF(500, 100)),
                       QPoint(), QPoint(0, 120), Qt::NoButton,
                       Qt::ControlModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(&timeline, &zoomIn);
    EXPECT_TRUE(zoomIn.isAccepted());
    EXPECT_NEAR(static_cast<double>(tickAt(500)), 240000.0, 600.0);   // anchor stays
    const int64_t zoomedAt600 = tickAt(600);
    EXPECT_LT(zoomedAt600, fittedAt600 - 5000);                     // finer scale
    EXPECT_GT(zoomedAt600, 240000);

    timeline.setClip(&clip);   // a panel refresh keeps the zoom
    EXPECT_EQ(tickAt(600), zoomedAt600);

    QTest::keyClick(&timeline, Qt::Key_Backslash);
    EXPECT_NEAR(static_cast<double>(tickAt(600)), 288000.0, 600.0);
}

TEST(EffectControlsPanel, FirstAudioLaneDiamondWinsOverClipBar)
{
    rt::AudioClip clip;
    clip.setDuration(48000);
    clip.volume().addKeyframe(24000, 0.5f);

    // Audio's first property row begins directly below its 24 px header.
    // Its centre is y=38, which used to fall inside the clip-bar scrub zone.
    rt::PropertyRow row(QStringLiteral("Volume"), &clip.volume());
    row.move(0, 24);
    row.resize(200, 28);
    row.show();

    rt::KeyframeTimeline timeline;
    timeline.resize(481, 160);
    timeline.setClip(&clip);
    timeline.setPropertyRows({&row});
    timeline.show();
    QApplication::processEvents();

    QTest::mouseClick(&timeline, Qt::LeftButton, Qt::NoModifier,
                      QPoint(240, 38));
    EXPECT_TRUE(timeline.hasSelectedKeyframes());
}

// The footer's "Remove All Keyframes" showed with no clip selected, where it
// has nothing to act on. It now appears only alongside a clip.
TEST(EffectControlsPanel, RemoveAllKeyframesShowsOnlyWithAClip)
{
    rt::EffectControlsPanel panel;
    panel.resize(400, 300);
    panel.show();
    QApplication::processEvents();

    QPushButton* removeAll = nullptr;
    for (auto* button : panel.findChildren<QPushButton*>())
        if (button->text() == QStringLiteral("Remove All Keyframes")) removeAll = button;
    ASSERT_NE(removeAll, nullptr);
    EXPECT_FALSE(removeAll->isVisible());

    rt::VideoClip clip;
    clip.setDuration(48000);
    panel.setClip(&clip);
    EXPECT_TRUE(removeAll->isVisible());

    panel.clearClip();
    EXPECT_FALSE(removeAll->isVisible());
}

TEST(EffectControlsPanel, RemoveAllKeyframesIncludesMaskPathAndScalars)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    rt::OpacityMask mask;
    mask.name = "Mask 1";
    mask.pathAnimated = true;
    rt::MaskGeometry a;
    a.centerX = 0.2f;
    rt::MaskGeometry b;
    b.centerX = 0.8f;
    mask.addPathKey(0, a);
    mask.addPathKey(48000, b);
    mask.feather.addKeyframe(0, 4.0f);
    mask.feather.addKeyframe(48000, 20.0f);
    clip.addMask(mask);

    rt::CommandStack stack;
    rt::EffectControlsPanel panel;
    panel.setCommandStack(&stack);
    panel.setClip(&clip);
    panel.setPlayheadTick(24000);
    panel.removeAllKeyframes();

    ASSERT_EQ(clip.masks().size(), 1u);
    EXPECT_FALSE(clip.masks()[0].pathAnimated);
    EXPECT_TRUE(clip.masks()[0].pathKeys.empty());
    EXPECT_FLOAT_EQ(clip.masks()[0].base.centerX, 0.5f);
    EXPECT_EQ(clip.masks()[0].feather.keyframeCount(), 0u);
    EXPECT_FLOAT_EQ(clip.masks()[0].feather.defaultValue(), 12.0f);

    ASSERT_TRUE(stack.undo());
    EXPECT_TRUE(clip.masks()[0].pathAnimated);
    EXPECT_EQ(clip.masks()[0].pathKeys.size(), 2u);
    EXPECT_EQ(clip.masks()[0].feather.keyframeCount(), 2u);
    ASSERT_TRUE(stack.redo());
    EXPECT_TRUE(clip.masks()[0].pathKeys.empty());
}

TEST(EffectControlsPanel, MaskPathTimelineDrawsAndDragsGeometryKeyUndoably)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    rt::OpacityMask mask;
    mask.name = "Mask 1";
    mask.pathAnimated = true;
    rt::MaskGeometry first;
    first.centerX = 0.2f;
    rt::MaskGeometry second;
    second.centerX = 0.8f;
    mask.addPathKey(10000, first);
    mask.addPathKey(30000, second);
    clip.addMask(mask);

    QWidget row;
    row.move(0, 100);
    row.resize(200, 28);
    row.show();

    rt::CommandStack stack;
    rt::KeyframeTimeline timeline;
    timeline.setCommandStack(&stack);
    timeline.resize(481, 240); // 100 ticks per horizontal pixel
    timeline.setClip(&clip);
    timeline.setMaskPathLanes({{&row, 0, clip.masks()[0].maskId}});
    timeline.show();
    QApplication::processEvents();

    // The geometry lane paints a visible diamond at its first path key.
    const QImage painted = timeline.grab().toImage();
    EXPECT_NE(painted.pixelColor(100, 114), painted.pixelColor(115, 114));

    QTest::mousePress(&timeline, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 114));
    QTest::mouseMove(&timeline, QPoint(200, 114));
    QTest::mouseRelease(&timeline, Qt::LeftButton, Qt::NoModifier,
                        QPoint(200, 114));

    ASSERT_EQ(clip.masks()[0].pathKeys.size(), 2u);
    EXPECT_EQ(clip.masks()[0].pathKeys[0].time, 20000);
    EXPECT_FLOAT_EQ(clip.masks()[0].pathKeys[0].geometry.centerX, 0.2f);
    ASSERT_EQ(stack.undoCount(), 1u);
    EXPECT_EQ(stack.undoDescription(), "Move Keyframes");

    ASSERT_TRUE(stack.undo());
    EXPECT_EQ(clip.masks()[0].pathKeys[0].time, 10000);
    ASSERT_TRUE(stack.redo());
    EXPECT_EQ(clip.masks()[0].pathKeys[0].time, 20000);
}

TEST(EffectControlsPanel, MaskPathTimelineClipboardDeleteAndUndoPreserveGeometry)
{
    rt::VideoClip clip;
    clip.setDuration(48000);
    rt::OpacityMask mask;
    mask.name = "Mask 1";
    mask.pathAnimated = true;
    rt::MaskGeometry geometry;
    geometry.centerX = 0.35f;
    geometry.centerY = 0.65f;
    geometry.vertices = {
        {0.1f, 0.2f, -0.05f, 0.0f, 0.05f, 0.0f},
        {0.8f, 0.2f,  0.0f, -0.1f, 0.0f, 0.1f},
        {0.5f, 0.9f,  0.1f, 0.0f, -0.1f, 0.0f}
    };
    mask.addPathKey(10000, geometry);
    clip.addMask(mask);

    QWidget row;
    row.move(0, 100);
    row.resize(200, 28);
    row.show();

    rt::CommandStack stack;
    rt::KeyframeTimeline timeline;
    timeline.setCommandStack(&stack);
    timeline.resize(481, 240);
    timeline.setClip(&clip);
    timeline.setMaskPathLanes({{&row, 0, clip.masks()[0].maskId}});
    timeline.show();
    QApplication::processEvents();

    QTest::mouseClick(&timeline, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 114));
    ASSERT_TRUE(timeline.hasSelectedKeyframes());
    QTest::keyClick(&timeline, Qt::Key_C, Qt::ControlModifier);
    ASSERT_TRUE(timeline.hasKfClipboardData());

    timeline.setPlayheadTick(40000);
    QTest::keyClick(&timeline, Qt::Key_V, Qt::ControlModifier);
    ASSERT_EQ(clip.masks()[0].pathKeys.size(), 2u);
    ASSERT_EQ(clip.masks()[0].pathKeys[1].time, 40000);
    EXPECT_FLOAT_EQ(clip.masks()[0].pathKeys[1].geometry.centerX, 0.35f);
    ASSERT_EQ(clip.masks()[0].pathKeys[1].geometry.vertices.size(), 3u);
    EXPECT_FLOAT_EQ(clip.masks()[0].pathKeys[1].geometry.vertices[1].outTanY,
                    0.1f);

    QTest::keyClick(&timeline, Qt::Key_Delete);
    ASSERT_EQ(clip.masks().size(), 1u)
        << "Delete on a selected Mask Path diamond must keep its mask";
    ASSERT_EQ(clip.masks()[0].pathKeys.size(), 1u);
    EXPECT_EQ(stack.undoDescription(), "Delete Keyframes");
    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(clip.masks()[0].pathKeys.size(), 2u);
    EXPECT_EQ(clip.masks()[0].pathKeys[1].time, 40000);

    ASSERT_TRUE(stack.undo()); // undo paste
    ASSERT_EQ(clip.masks()[0].pathKeys.size(), 1u);
    EXPECT_EQ(clip.masks()[0].pathKeys[0].time, 10000);
    ASSERT_TRUE(stack.redo());
    ASSERT_EQ(clip.masks()[0].pathKeys.size(), 2u);

    QTest::mouseClick(&timeline, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 114));
    QTest::keyClick(&timeline, Qt::Key_X, Qt::ControlModifier);
    ASSERT_EQ(clip.masks()[0].pathKeys.size(), 1u);
    EXPECT_EQ(clip.masks()[0].pathKeys[0].time, 40000);
    EXPECT_EQ(stack.undoDescription(), "Cut Keyframes");
    ASSERT_TRUE(stack.undo());
    ASSERT_EQ(clip.masks()[0].pathKeys.size(), 2u);
    EXPECT_EQ(clip.masks()[0].pathKeys[0].time, 10000);
}

// ═══════════════════════════════════════════════════════════════════════════
//  PropertiesPanel — clear and switch clips
// ═══════════════════════════════════════════════════════════════════════════

TEST(PropertiesPanel, ClearClip)
{
    rt::PropertiesPanel panel;
    rt::SpineClip clip;

    panel.setClip(&clip);
    EXPECT_NE(panel.clip(), nullptr);

    panel.clearClip();
    EXPECT_EQ(panel.clip(), nullptr);
    EXPECT_EQ(panel.track(), nullptr);
}

TEST(PropertiesPanel, SwitchClipType)
{
    rt::PropertiesPanel panel;

    // First set a Spine clip
    rt::SpineClip spineClip;
    spineClip.setLabel("Spine");
    panel.setClip(&spineClip);
    EXPECT_EQ(panel.clip()->clipType(), rt::ClipType::Spine);
    EXPECT_EQ(panel.labelEdit()->text().toStdString(), "Spine");

    // Switch to a Video clip
    rt::VideoClip videoClip;
    videoClip.setLabel("Video");
    panel.setClip(&videoClip);
    EXPECT_EQ(panel.clip()->clipType(), rt::ClipType::Video);
    EXPECT_EQ(panel.labelEdit()->text().toStdString(), "Video");
}

TEST(PropertiesPanel, ClipChangedSignal)
{
    rt::PropertiesPanel panel;
    QSignalSpy spy(&panel, &rt::PropertiesPanel::clipChanged);

    rt::SpineClip clip;
    panel.setClip(&clip);
    EXPECT_EQ(spy.count(), 1);

    panel.clearClip();
    EXPECT_EQ(spy.count(), 2);
}

TEST(PropertiesPanel, RefreshReloadsValues)
{
    rt::PropertiesPanel panel;
    rt::VideoClip clip;
    clip.setLabel("Before");
    clip.setSpeed(1.0);

    panel.setClip(&clip);
    EXPECT_EQ(panel.labelEdit()->text().toStdString(), "Before");

    // Externally change the clip
    clip.setLabel("After");
    clip.setSpeed(3.0);

    // Refresh should reload
    panel.refresh();
    EXPECT_EQ(panel.labelEdit()->text().toStdString(), "After");
    EXPECT_DOUBLE_EQ(panel.speedSpin()->value(), 300.0);
}

TEST(PropertiesPanel, NoSpuriousSignalOnLoad)
{
    rt::PropertiesPanel panel;
    rt::SpineClip clip;
    clip.setLabel("Test");
    clip.setLooping(true);
    clip.setTalking(false);

    QSignalSpy spy(&panel, &rt::PropertiesPanel::propertyChanged);

    panel.setClip(&clip);

    // Setting clip should NOT trigger propertyChanged
    // (m_updating flag should prevent it)
    EXPECT_EQ(spy.count(), 0);
}

// ═══════════════════════════════════════════════════════════════════════════
//  PropertiesPanel — widget existence per type
// ═══════════════════════════════════════════════════════════════════════════

TEST(PropertiesPanel, SpineWidgetsExist)
{
    rt::PropertiesPanel panel;
    EXPECT_NE(panel.characterCombo(), nullptr);
    EXPECT_NE(panel.outfitCombo(), nullptr);
    EXPECT_NE(panel.stanceCombo(), nullptr);
    EXPECT_NE(panel.animationCombo(), nullptr);
    EXPECT_NE(panel.loopingCheck(), nullptr);
    EXPECT_NE(panel.talkingCheck(), nullptr);
    EXPECT_NE(panel.animSpeedSpin(), nullptr);
}

TEST(PropertiesPanel, VideoWidgetsExist)
{
    rt::PropertiesPanel panel;
    EXPECT_NE(panel.mediaPathLabel(), nullptr);
    EXPECT_NE(panel.volumeSpin(), nullptr);
}

TEST(PropertiesPanel, AudioWidgetsExist)
{
    rt::PropertiesPanel panel;
    EXPECT_NE(panel.audioVolumeSpin(), nullptr);
    EXPECT_NE(panel.panSpin(), nullptr);
    EXPECT_NE(panel.fadeInSpin(), nullptr);
    EXPECT_NE(panel.fadeOutSpin(), nullptr);
}

TEST(PropertiesPanel, TitleWidgetsExist)
{
    rt::PropertiesPanel panel;
    EXPECT_NE(panel.textEdit(), nullptr);
    EXPECT_NE(panel.fontFamilyEdit(), nullptr);
    EXPECT_NE(panel.fontSizeSpin(), nullptr);
    EXPECT_NE(panel.boldCheck(), nullptr);
    EXPECT_NE(panel.italicCheck(), nullptr);
    EXPECT_NE(panel.alignCombo(), nullptr);
}
