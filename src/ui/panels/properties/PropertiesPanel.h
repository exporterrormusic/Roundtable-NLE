/*
 * PropertiesPanel — Context-sensitive clip property editor.
 *
 * Step 17: Properties Panel
 *
 * Shows editable properties for the currently selected clip(s).
 * Adapts layout based on clip type:
 *
 *   Spine clip:  character, outfit, stance, animation, talking, speed, transform
 *   Video clip:  source file, speed, volume, transform, opacity
 *   Audio clip:  volume, pan, mute, fade in/out, speed
 *   Title clip:  text, font, size, bold/italic, alignment, colors, transform
 *
 * All property changes go through the Command system for undo/redo.
 * Uses ScrubbySpinBox for numeric values (Premiere-style drag adjustment).
 *
 * Layout:
 *   ┌─────────────────────────────────────────────┐
 *   │  Properties — [Clip Name] [Type badge]      │
 *   ├─────────────────────────────────────────────┤
 *   │  ▸ Identity                                  │
 *   │    Label:  [──────────────]                  │
 *   │    Enabled: ☑                                │
 *   ├─────────────────────────────────────────────┤
 *   │  ▸ Type-specific section                     │
 *   │    (varies by clip type)                     │
 *   ├─────────────────────────────────────────────┤
 *   │  ▸ Transform                                 │
 *   │    Position X: [←─ 0.000 ─→]                │
 *   │    Position Y: [←─ 0.000 ─→]                │
 *   │    Scale X:    [←─ 1.000 ─→]                │
 *   │    Scale Y:    [←─ 1.000 ─→]                │
 *   │    Rotation:   [←─ 0.000 ─→]                │
 *   │    Opacity:    [←─ 1.000 ─→]                │
 *   └─────────────────────────────────────────────┘
 */

#pragma once

#include <QCheckBox>
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QWidget>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "edit/EditSession.h"
#include "widgets/EditBracketHost.h"

class QGroupBox;
class QTimer;
class QFontComboBox;
class QPlainTextEdit;

namespace rt {

class Clip;
class SpineClip;
class PngPuppetClip;
class VideoClip;
class AudioClip;
class TitleClip;
class CaptionClip;
class GraphicClip;
class TextLayer;
class GraphicLayer;
class FontFamilyCombo;
class ScrubbySpinBox;
class AudioFxSection;
class EssentialSoundSection;
class CommandStack;
class ModelManager;
class ShotPresetManager;
class Timeline;
class Track;

/// Properties Panel — context-sensitive clip property editor.
class PropertiesPanel : public QWidget, public EditBracketHost
{
    Q_OBJECT

public:
    explicit PropertiesPanel(QWidget* parent = nullptr);
    ~PropertiesPanel() override;

    // ── EditBracketHost: a scrub or typed value in this panel is recorded
    //    as one undo step (EditSession.h) ─────────────────────────────────
    void beginWidgetEdit() override;
    void endWidgetEdit() override;

protected:
    bool eventFilter(QObject* obj, QEvent* event) override;

public:
    // ── Clip binding ────────────────────────────────────────────────────

    /// Set the clip to display/edit properties for.
    /// Pass nullptr to clear.
    void setClip(Clip* clip, Track* track = nullptr);

    /// Set a transition to display/edit properties for.
    void setTransition(Track* track, size_t transitionIndex);

    /// Get the currently bound clip.
    [[nodiscard]] Clip* clip() const noexcept { return m_clip; }

    /// Focus and select the graphic "Text:" field so the user can
    /// immediately type to change a text layer's content (used by the
    /// double-click-to-edit-text flow). No-op if the field is hidden.
    void focusGraphicTextField();

    /// Select which TextLayer inside the bound GraphicClip is edited by the
    /// Properties controls.  A graphic clip can contain multiple independent
    /// text objects, matching Premiere's single-graphic/multi-object model.
    void selectGraphicTextObject(uint64_t layerId);
    [[nodiscard]] uint64_t selectedGraphicTextObjectId() const noexcept {
        return m_gfxSelectedTextLayerId;
    }

    /// While the Program Monitor owns the live text editor, character and
    /// appearance controls must format its caret/selection rather than
    /// flattening the whole TextLayer.
    void setMonitorTextEditing(bool active) noexcept;
    [[nodiscard]] QWidget* graphicTextFormattingWidget() const noexcept {
        return m_graphicSection;
    }
    void setInlineTextSelectionFormat(const QString& family, float pointSize,
                                      int weight, bool italic,
                                      bool allCaps, bool smallCaps,
                                      float tracking, float baselineShift,
                                      float leading, uint32_t mixedFlags);
    void setInlineTextAdvancedFormat(
        const QString& fontStyle, float kerning, float tabWidth, float tsume,
        bool fauxBold, bool fauxItalic, bool underline, bool superscript,
        bool subscript, uint32_t mixedFlags);
    void setInlineTextSelectionAppearance(
        bool fillEnabled, uint32_t fillColor,
        bool strokeEnabled, uint32_t strokeColor, float strokeWidth,
        int strokePosition, bool shadowEnabled, uint32_t shadowColor,
        float shadowDistance, float shadowAngle, float shadowSoftness,
        float shadowOpacity, bool backgroundEnabled,
        uint32_t backgroundColor, float backgroundPadding,
        uint32_t mixedFlags);
    void setInlineParagraphFormat(int alignment, bool rightToLeft,
                                  uint32_t mixedFlags);

    /// Get the track containing the clip (for command creation).
    [[nodiscard]] Track* track() const noexcept { return m_track; }

    /// Refresh all widgets from the current clip's values.
    void refresh();

    /// Refresh only the effects section (after drag-drop add).
    void refreshEffects();
    /// Re-read the selected audio clip's effect chain (Effect Controls or a
    /// drop changed it).
    void refreshAudioFx();

    /// Clear the panel (no clip selected).
    void clearClip();

    /// Set multi-selection: shows shot section if all clips share a group.
    void setMultiSelection(const std::vector<Clip*>& clips,
                           bool editable = true);

    // ── Command system ──────────────────────────────────────────────────

    /// Set the command stack for undo/redo support.
    void setCommandStack(CommandStack* stack) noexcept { m_commandStack = stack; }
    [[nodiscard]] CommandStack* commandStack() const noexcept { return m_commandStack; }

    /// Set the shot preset manager for shot switching support.
    void setShotPresetManager(ShotPresetManager* mgr) noexcept { m_shotManager = mgr; }

    /// Refresh the shot dropdown (when COMPOSE saves a new/updated shot).
    void refreshShotDropdown();

    /// Set the timeline for shot switching (needed to find group clips).
    void setTimeline(Timeline* tl) noexcept;

    /// Set the model manager for character/outfit/stance dropdowns.
    void setModelManager(ModelManager* mgr) noexcept { m_modelManager = mgr; }

    /// Callback that returns animation names for a character identity.
    using AnimNamesProvider = std::function<std::vector<std::string>(
        const std::string& characterName, const std::string& outfit, int stance)>;
    void setAnimationNamesProvider(AnimNamesProvider provider) {
        m_animNamesProvider = std::move(provider);
    }

    /// Callback that returns animation names for a video character (from AnimationVideoCache).
    using VideoAnimNamesProvider = std::function<std::vector<std::string>(
        const std::string& characterName, const std::string& outfit)>;
    void setVideoAnimNamesProvider(VideoAnimNamesProvider provider) {
        m_videoAnimNamesProvider = std::move(provider);
    }

    // ── Accessors for test introspection ────────────────────────────────

    [[nodiscard]] QLineEdit* labelEdit() const noexcept { return m_labelEdit; }
    [[nodiscard]] QCheckBox* enabledCheck() const noexcept { return m_enabledCheck; }
    [[nodiscard]] ScrubbySpinBox* speedSpin() const noexcept { return m_speedSpin; }

    // Transform section
    [[nodiscard]] ScrubbySpinBox* posXSpin()    const noexcept { return m_posXSpin; }
    [[nodiscard]] ScrubbySpinBox* posYSpin()    const noexcept { return m_posYSpin; }
    [[nodiscard]] ScrubbySpinBox* scaleXSpin()  const noexcept { return m_scaleXSpin; }
    [[nodiscard]] ScrubbySpinBox* scaleYSpin()  const noexcept { return m_scaleYSpin; }
    [[nodiscard]] ScrubbySpinBox* rotationSpin() const noexcept { return m_rotationSpin; }
    [[nodiscard]] ScrubbySpinBox* opacitySpin() const noexcept { return m_opacitySpin; }
    [[nodiscard]] QCheckBox*      flipHCheck()  const noexcept { return m_flipHCheck; }
    [[nodiscard]] QCheckBox*      flipVCheck()  const noexcept { return m_flipVCheck; }

    // Spine-specific
    [[nodiscard]] QComboBox*  characterCombo()    const noexcept { return m_characterCombo; }
    [[nodiscard]] QComboBox*  outfitCombo()       const noexcept { return m_outfitCombo; }
    [[nodiscard]] QComboBox*  stanceCombo()       const noexcept { return m_stanceCombo; }
    [[nodiscard]] QComboBox*  animationCombo()    const noexcept { return m_animationCombo; }
    [[nodiscard]] QCheckBox*  loopingCheck()      const noexcept { return m_loopingCheck; }
    [[nodiscard]] QCheckBox*  talkingCheck()      const noexcept { return m_talkingCheck; }
    [[nodiscard]] ScrubbySpinBox* animSpeedSpin() const noexcept { return m_animSpeedSpin; }
    [[nodiscard]] QCheckBox*  continuityCheck()   const noexcept { return m_continuityCheck; }

    // Video-specific
    [[nodiscard]] QLabel*         mediaPathLabel() const noexcept { return m_mediaPathLabel; }
    [[nodiscard]] ScrubbySpinBox* volumeSpin()     const noexcept { return m_volumeSpin; }

    // Audio-specific
    [[nodiscard]] ScrubbySpinBox* audioVolumeSpin()  const noexcept { return m_audioVolumeSpin; }
    [[nodiscard]] ScrubbySpinBox* panSpin()          const noexcept { return m_panSpin; }
    [[nodiscard]] ScrubbySpinBox* fadeInSpin()       const noexcept { return m_fadeInSpin; }
    [[nodiscard]] ScrubbySpinBox* fadeOutSpin()      const noexcept { return m_fadeOutSpin; }
    [[nodiscard]] QComboBox*      audioStreamCombo() const noexcept { return m_audioStreamCombo; }

    // Title-specific
    [[nodiscard]] QLineEdit*      textEdit()         const noexcept { return m_textEdit; }
    [[nodiscard]] QLineEdit*      fontFamilyEdit()   const noexcept { return m_fontFamilyEdit; }
    [[nodiscard]] ScrubbySpinBox* fontSizeSpin()     const noexcept { return m_fontSizeSpin; }
    [[nodiscard]] QCheckBox*      boldCheck()        const noexcept { return m_boldCheck; }
    [[nodiscard]] QCheckBox*      italicCheck()      const noexcept { return m_italicCheck; }
    [[nodiscard]] QComboBox*      alignCombo()       const noexcept { return m_alignCombo; }

    // Section widgets (for reparenting into separate tabs)
    [[nodiscard]] QWidget* transformSection() const noexcept { return m_transformSection; }
    [[nodiscard]] QWidget* shotSection()      const noexcept { return m_shotSection; }

    QSize sizeHint() const override;

signals:
    /// Emitted when any property changes via the panel.
    void propertyChanged();
    /// The audio effect chain was edited in this panel (Effect Controls
    /// re-reads it).
    void audioFxChanged();

    /// Emitted specifically when an audio clip's chosen audio stream changes,
    /// so the timeline can re-decode that clip's waveform (the generic
    /// propertyChanged fires on every volume/pan nudge and must NOT trigger a
    /// waveform re-decode). Carries the affected clip id.
    void audioStreamChanged(quint64 clipId);

    /// Emitted when the bound clip changes (or is cleared).
    void clipChanged(Clip* clip);

    /// Emitted when a shot switch or rebuild is needed.
    void shotSwitchRequested(uint64_t groupId, const std::string& newShotName);

    /// Keeps the Graphics Editor and Program Monitor focused on the same text
    /// object selected in Properties.
    void graphicTextObjectSelected(quint64 layerId);
    /// Emitted after Add Text / Duplicate changes the GraphicClip layer stack.
    void graphicLayerStackChanged(quint64 selectedLayerId);

    void inlineFontFamilyRequested(const QString& family);
    /// Font-menu hover preview while editing text in the monitor: show
    /// `family` on the selection without committing (no history step).
    void inlineFontFamilyPreviewRequested(const QString& family);
    /// The font menu closed without a choice: drop the preview.
    void inlineFontPreviewEnded();
    void inlineFontStyleRequested(const QString& styleName);
    void inlineFontSizeRequested(float pointSize);
    void inlineFontWeightRequested(int weight);
    void inlineItalicRequested(bool italic);
    void inlineCapitalizationRequested(bool allCaps, bool smallCaps);
    void inlineLeadingRequested(float leading);
    void inlineKerningRequested(float kerning);
    void inlineFillRequested(bool enabled, uint32_t color);
    void inlineStrokeRequested(bool enabled, uint32_t color, float width,
                               int position);
    void inlineShadowRequested(bool enabled, uint32_t color, float distance,
                               float angle, float softness, float opacity);
    void inlineParagraphAlignmentRequested(int alignment);

private:
    [[nodiscard]] bool canMutateBoundClip() noexcept;
    [[nodiscard]] bool resolveBoundClip() noexcept;
    void setupUI();
    void changeEvent(QEvent* event) override;
    void syncInspectorAppearance();
    void setTypeBadgeColor(const QColor& color, int lighter = 180, int darker = 200);
    bool m_compactInspector{false};
    void setupIdentitySection(QWidget* container);
    void setupTransformSection(QWidget* container);
    void setupCharacterSection(QWidget* container);
    void setupAnimationSection(QWidget* container);
    void setupSpineSection(QWidget* container);
    void setupPuppetSection(QWidget* container);
    void setupVideoSection(QWidget* container);
    void setupAudioSection(QWidget* container);
    void setupTitleSection(QWidget* container);
    void setupGraphicSection(QWidget* container);
    void setupCaptionSection(QWidget* container);
    void setupShotSection(QWidget* container);
    void setupEffectsSection(QWidget* container);
    void setupTransitionSection(QWidget* container);

    void showSectionsForType();
    void populateFromClip();
    // Per-type section populate helpers, dispatched from populateFromClip()
    // (PngPuppet and Caption have theirs in their own TUs: populateFromPuppet
    // / populateFromCaption).
    void populateFromSpine();
    void populateFromVideo();
    void populateFromAudio();
    void populateFromTitle();
    void populateFromGraphic();
    void populateFromTransition();
    void updateShotSection();
    void onShotChanged(const std::string& newShotName);

    /// Repopulate the Shot dropdown honoring the Show/Character navigation
    /// filters. Selects `selectName` if present (else the clip's current shot).
    void populateShotCombo(const QString& selectName);

    // Spine dropdown population
    void populateCharacterDropdown();
    void populateOutfitDropdown();
    void populateStanceDropdown();
    void populateAnimationDropdown();

    // Helpers
    ScrubbySpinBox* createScrubby(double min, double max, double step,
                                   int decimals, const QString& suffix = {});
    void makeCollapsible(QGroupBox* box);

    /// Return the playhead tick relative to the current clip's timeline-in,
    /// or 0 if no timeline/clip is set.  Used to write keyframes at the
    /// correct time (instead of always at time 0).
    [[nodiscard]] int64_t clipRelativeTick() const noexcept;

    // ── Apply property changes ──────────────────────────────────────────
    void applyLabel();
    void applyEnabled();
    void applySpeed();
    /// Commit a single transform field (the spinbox that emitted
    /// valueCommitted) as one undoable command.  Per-field so undoing a
    /// scale change never clobbers an unrelated flip/position/etc.
    void applyTransform(ScrubbySpinBox* src, double oldUi, double newUi);
    /// Live preview during scrub drag — writes current spinbox values to
    /// clip properties without creating undo commands.
    void applyTransformLive();

    void applySpineCharacter();
    void applySpineOutfit();
    void applySpineStance();
    void applySpineAnimation();
    void applySpineLooping();
    void applySpineTalking();
    void applySpineAnimSpeed();
    void applySpineContinuity();

    /// Clips an Animation-section edit applies to: every clip in the
    /// multi-selection showing the same character as the bound clip (same
    /// Spine character, or same video character) on an unlocked track, else
    /// just the bound clip.  Lets one expression change hit all selected
    /// clips of that character.
    std::vector<Clip*> characterTargets();
    /// One per-clip change inside a multi-clip character edit.  The clip is
    /// re-resolved by id when the command runs (undo/redo may have replaced
    /// the Clip object); `clip` is only used when no timeline is attached.
    struct CharacterEdit {
        uint64_t id{0};
        Clip* clip{nullptr};
        std::function<void(Clip*)> redo;
        std::function<void(Clip*)> undo;
    };
    /// Run `edits` as ONE undoable command, then re-sync the panel widgets
    /// with `syncUi(true)` after redo and `syncUi(false)` after undo.
    void executeCharacterEdits(const char* name, std::vector<CharacterEdit> edits,
                               std::function<void(bool redo)> syncUi);

    /// Clips of two or more DIFFERENT characters selected: the panel shows
    /// only what they share (Talking, Loop, Seamless, Flip), as tri-state
    /// boxes where the clips disagree, and an edit applies to every selected
    /// character clip (characterTargets()).  Returns the clip to bind as the
    /// representative (a Spine clip when there is one), or nullptr when the
    /// selection is not such a mix.
    [[nodiscard]] Clip* sharedCharacterRepresentative(const std::vector<Clip*>& clips,
                                                      int& count) const;
    void enterSharedCharacterMode(int count);
    void leaveSharedCharacterMode();
    void refreshSharedCharacterControls();
    void hideForSharedMode(QWidget* widget);
    /// Flip the bound clip, or every target in shared-character mode.
    void applyFlip(bool vertical, bool on);

    // PNG puppet
    void populateFromPuppet();
    void applyPuppetTalking();
    void applyPuppetOutfit();
    void applyPuppetAction();
    void applyPuppetFloat(const char* cmdName,
                          const std::function<void(PngPuppetClip*, float)>& setter,
                          float newVal, float oldVal);

    void applyVideoVolume();

    void applyAudioVolume();
    void applyAudioPan();
    void applyAudioFadeIn();
    void applyAudioFadeOut();
    void applyAudioStream();

    void applyTitleText();
    void applyTitleFontFamily();
    void applyTitleFontSize();
    void applyTitleBold();
    void applyTitleItalic();
    void applyTitleAlign();

    void applyGfxText();
    void applyGfxFontFamily();
    void applyGfxFontSize();
    void applyGfxFontWeight();
    void applyGfxLeading();
    void applyGfxKerning();
    void applyGfxItalic();
    void applyGfxAllCaps();
    void applyGfxSmallCaps();
    void applyGfxAlign();
    void applyGfxFillColor();
    void applyGfxStrokeEnabled();
    void applyGfxStrokeWidth();
    void applyGfxStrokeColor();
    void applyGfxShadowEnabled();
    void applyGfxFontStyle();
    void rebuildGfxFontStyleCombo(const QString& family);
    void previewGfxFontFamily(const QString& family);
    void endGfxFontPreview();
    // Undo for the Graphic section: snapshot the target text layers when an
    // edit starts (first live change), push ONE restore command when the
    // control commits — one history step per finished gesture, however many
    // text clips it touched.
    void beginGfxLayerEdit();
    void commitGfxLayerEdit(const char* description);
    /// A text layer a Graphic-section change applies to, with its clip's id.
    struct GfxTarget { uint64_t clipId; TextLayer* layer; };
    /// Every layer a Graphic-section change applies to: the active text
    /// object of the bound clip, or, with several text clips selected, every
    /// text object of every selected (unlocked) graphic clip. The first entry
    /// is the one the section shows.
    [[nodiscard]] std::vector<GfxTarget> gfxEditTargets() const;
    /// True while several text clips are selected (edits go to all of them).
    [[nodiscard]] bool gfxMultiEdit() const noexcept { return m_gfxMultiClipIds.size() > 1; }
    /// Re-read the Graphic section after an undo/redo without clobbering the
    /// multi-selection header.
    void repopulateGraphicSection();
    /// Undo record for a layer just added at `index` (keeps its id on redo).
    void pushGfxLayerAddedCommand(const char* description, GraphicClip* gc,
                                  size_t index, uint64_t layerId);
    void addGfxTextObject();
    void duplicateGfxTextObject();
    void rebuildGfxTextObjectCombo();
    [[nodiscard]] TextLayer* selectedGraphicTextLayer() const noexcept;

    // Caption styling — applies to ALL selected caption clips at once.
    void applyCaptionText();
    void applyCaptionSpeaker();
    void applyCaptionFontFamily();
    void applyCaptionFontSize();
    void applyCaptionPosition();
    void applyCaptionTextColor();
    void applyCaptionBgColor();
    void applyCaptionBold();
    void applyCaptionOutlineWidth();
    void applyCaptionOutlineColor();
    void applyCaptionShowSpeaker();
    void populateFromCaption();
    // Universal text appearance presets — shared by Caption, Title, and
    // Graphic text sections. Apply/save dispatch on the current clip type.
    void applyTextPreset(int index);
    void saveTextPresetAs();
    void loadTextPresets();
    void saveTextPresetsToDisk() const;
    void rebuildPresetCombos();
    /// Collect every selected caption clip (single or multi-selection) so a
    /// style change can be applied to all of them in one undoable command.
    std::vector<CaptionClip*> captionTargets() const;

    void applyTransitionType();
    void applyTransitionDuration();
    void applyTransitionSoftness();
    void applyTransitionAlignment();

    // State
    Clip*              m_clip{nullptr};
    /// Full multi-clip selection (empty for single-clip / transition / empty
    /// states). Retained so the Shot dropdown can apply across every selected
    /// clip rather than just the single representative `m_clip`.
    std::vector<Clip*> m_multiSelection;
    bool               m_sharedCharacterMode{false};
    /// Widgets shared-character mode hid; shown again when it ends.
    std::vector<QWidget*> m_sharedModeHidden;
    SpineClip*         m_spineClip{nullptr};
    Track*             m_track{nullptr};
    size_t             m_transitionIndex{SIZE_MAX};
    CommandStack*      m_commandStack{nullptr};
    ModelManager*      m_modelManager{nullptr};
    ShotPresetManager* m_shotManager{nullptr};
    Timeline*          m_timeline{nullptr};
    EditGesture        m_widgetEdit;   // open between beginWidgetEdit/endWidgetEdit
    uint64_t           m_clipId{0};
    bool               m_updating{false};
    bool               m_monitorTextEditing{false};
    AnimNamesProvider  m_animNamesProvider;
    VideoAnimNamesProvider m_videoAnimNamesProvider;

    // Header
    QLabel*       m_headerLabel{nullptr};
    QLabel*       m_typeLabel{nullptr};

    // Search + empty state + status
    QLineEdit*    m_searchField{nullptr};
    QTimer*       m_searchDebounce{nullptr};
    QLabel*       m_emptyLabel{nullptr};
    QLabel*       m_statusLabel{nullptr};
    QScrollArea*  m_scrollArea{nullptr};
    QWidget*      m_scrollContainer{nullptr};

    // Identity section
    QWidget*      m_identitySection{nullptr};
    QLineEdit*    m_labelEdit{nullptr};
    QCheckBox*    m_enabledCheck{nullptr};
    ScrubbySpinBox* m_speedSpin{nullptr};

    // Transform section
    QWidget*        m_transformSection{nullptr};
    ScrubbySpinBox* m_posXSpin{nullptr};
    ScrubbySpinBox* m_posYSpin{nullptr};
    ScrubbySpinBox* m_scaleXSpin{nullptr};
    ScrubbySpinBox* m_scaleYSpin{nullptr};
    QCheckBox*      m_flipHCheck{nullptr};   // negates scaleX
    QCheckBox*      m_flipVCheck{nullptr};   // negates scaleY
    ScrubbySpinBox* m_rotationSpin{nullptr};
    ScrubbySpinBox* m_opacitySpin{nullptr};
    // Crop spinboxes (percentage 0-100)
    QWidget*        m_cropGroup{nullptr};
    ScrubbySpinBox* m_tfCropLeftSpin{nullptr};
    ScrubbySpinBox* m_tfCropRightSpin{nullptr};
    ScrubbySpinBox* m_tfCropTopSpin{nullptr};
    ScrubbySpinBox* m_tfCropBottomSpin{nullptr};

    // Character section (Spine clips)
    QGroupBox*      m_characterSection{nullptr};
    QComboBox*      m_characterCombo{nullptr};
    QComboBox*      m_outfitCombo{nullptr};
    QComboBox*      m_stanceCombo{nullptr};

    // Animation section (Spine clips)
    QGroupBox*      m_animationSection{nullptr};
    QComboBox*      m_animationCombo{nullptr};
    QCheckBox*      m_loopingCheck{nullptr};
    QCheckBox*      m_talkingCheck{nullptr};
    ScrubbySpinBox* m_animSpeedSpin{nullptr};
    QCheckBox*      m_continuityCheck{nullptr};

    // Legacy spine section pointer (hidden, kept for backward compat)
    QWidget*        m_spineSection{nullptr};

    // PNG puppet section
    QGroupBox*      m_puppetSection{nullptr};
    PngPuppetClip*  m_puppetClip{nullptr};
    QComboBox*      m_puppetOutfitCombo{nullptr};
    QComboBox*      m_puppetActionCombo{nullptr};
    QCheckBox*      m_puppetTalkingCheck{nullptr};
    QCheckBox*      m_puppetNoMoveCheck{nullptr};
    ScrubbySpinBox* m_puppetTalkSwapSpin{nullptr};
    ScrubbySpinBox* m_puppetBlinkIntervalSpin{nullptr};
    ScrubbySpinBox* m_puppetBlinkDurSpin{nullptr};
    ScrubbySpinBox* m_puppetBreathAmpSpin{nullptr};
    ScrubbySpinBox* m_puppetBreathSpeedSpin{nullptr};
    ScrubbySpinBox* m_puppetSwaySpin{nullptr};

    // Video section
    QWidget*        m_videoSection{nullptr};
    QLabel*         m_mediaPathLabel{nullptr};
    ScrubbySpinBox* m_volumeSpin{nullptr};

    // Audio section
    QWidget*        m_audioSection{nullptr};
    QComboBox*      m_audioStreamCombo{nullptr};
    ScrubbySpinBox* m_audioVolumeSpin{nullptr};
    ScrubbySpinBox* m_panSpin{nullptr};
    ScrubbySpinBox* m_fadeInSpin{nullptr};
    ScrubbySpinBox* m_fadeOutSpin{nullptr};

    // Audio effect chain editor (EQ / Dynamics) — shown for audio clips
    AudioFxSection* m_audioFxSection{nullptr};
    EssentialSoundSection* m_essentialSoundSection{nullptr};

    // Title section
    QWidget*        m_titleSection{nullptr};
    QLineEdit*      m_textEdit{nullptr};
    QLineEdit*      m_fontFamilyEdit{nullptr};
    ScrubbySpinBox* m_fontSizeSpin{nullptr};
    QCheckBox*      m_boldCheck{nullptr};
    QCheckBox*      m_italicCheck{nullptr};
    QComboBox*      m_alignCombo{nullptr};
    QComboBox*      m_titlePresetCombo{nullptr};
    QPushButton*    m_titleSavePresetBtn{nullptr};

    // Graphic section
    QWidget*        m_graphicSection{nullptr};
    QComboBox*      m_gfxTextObjectCombo{nullptr};
    QPushButton*    m_gfxAddTextObjectBtn{nullptr};
    QPushButton*    m_gfxDuplicateTextObjectBtn{nullptr};
    uint64_t        m_gfxSelectedTextLayerId{0};
    QLineEdit*      m_gfxTextEdit{nullptr};
    FontFamilyCombo* m_gfxFontFamilyCombo{nullptr};
    QComboBox*      m_gfxFontStyleCombo{nullptr};
    /// State of each target layer before the open edit (empty = no edit open).
    struct GfxBaseline {
        uint64_t clipId{0};
        uint64_t layerId{0};
        std::shared_ptr<GraphicLayer> state;
    };
    std::vector<GfxBaseline> m_gfxEditBaselines;
    /// Graphic clips of a multi-selection whose text edits apply together
    /// (representative first); empty for a single clip.
    std::vector<uint64_t> m_gfxMultiClipIds;
    bool            m_gfxFontPreviewActive{false};
    ScrubbySpinBox* m_gfxFontSizeSpin{nullptr};
    ScrubbySpinBox* m_gfxFontWeightSpin{nullptr};
    ScrubbySpinBox* m_gfxLeadingSpin{nullptr};
    ScrubbySpinBox* m_gfxKerningSpin{nullptr};
    QCheckBox*      m_gfxItalicCheck{nullptr};
    QCheckBox*      m_gfxAllCapsCheck{nullptr};
    QCheckBox*      m_gfxSmallCapsCheck{nullptr};
    QComboBox*      m_gfxAlignCombo{nullptr};
    QPushButton*    m_gfxFillColorBtn{nullptr};
    QCheckBox*      m_gfxStrokeCheck{nullptr};
    ScrubbySpinBox* m_gfxStrokeWidthSpin{nullptr};
    QPushButton*    m_gfxStrokeColorBtn{nullptr};
    QCheckBox*      m_gfxShadowCheck{nullptr};
    QComboBox*      m_gfxPresetCombo{nullptr};
    QPushButton*    m_gfxSavePresetBtn{nullptr};

    // Caption section (shown for CaptionClip — single or multi-selection)
    QWidget*        m_captionSection{nullptr};
    QPlainTextEdit* m_capTextEdit{nullptr};
    QLineEdit*      m_capSpeakerEdit{nullptr};
    QFontComboBox*  m_capFontCombo{nullptr};
    ScrubbySpinBox* m_capFontSizeSpin{nullptr};
    QComboBox*      m_capPositionCombo{nullptr};
    QPushButton*    m_capTextColorBtn{nullptr};
    QPushButton*    m_capBgColorBtn{nullptr};
    QCheckBox*      m_capBoldCheck{nullptr};
    ScrubbySpinBox* m_capOutlineWidthSpin{nullptr};
    QPushButton*    m_capOutlineColorBtn{nullptr};
    QCheckBox*      m_capShowSpeakerCheck{nullptr};
    QComboBox*      m_capPresetCombo{nullptr};
    QPushButton*    m_capSavePresetBtn{nullptr};

    /// A saved text appearance, shared across caption/title/graphic text.
    /// Each clip type applies the subset of fields it supports.
    struct TextStylePreset {
        std::string name;
        std::string fontFamily{"Arial"};
        std::string fontStyle;
        float       fontSize{32.0f};
        int         fontWeight{400};
        uint32_t    textColor{0xFFFFFFFFu};
        uint32_t    bgColor{0xCC000000u};
        int         position{0};   // caption only
        bool        bold{false};
        bool        italic{false};
        int         alignment{1};  // 0=left 1=center 2=right
        int         verticalAlignment{1};
        bool        allCaps{false};
        bool        smallCaps{false};
        bool        underline{false};
        bool        superscript{false};
        bool        subscript{false};
        bool        fauxBold{false};
        bool        fauxItalic{false};
        bool        rightToLeft{false};
        float       tracking{0.0f};
        float       leading{0.0f};
        float       baselineShift{0.0f};
        float       kerning{0.0f};
        float       tabWidth{48.0f};
        float       tsume{0.0f};
        bool        backgroundEnabled{false};
        float       backgroundPadding{4.0f};
        bool        maskWithText{false};
        bool        showSpeaker{false};
        // Stroke + shadow (graphic text only; absent in pre-existing presets)
        bool        strokeEnabled{false};
        uint32_t    strokeColor{0xFF000000u};
        float       strokeWidth{2.0f};
        int         strokePosition{2}; // StrokePosition: 0=center 1=inner 2=outer
        bool        shadowEnabled{false};
        uint32_t    shadowColor{0x80000000u};
        float       shadowDistance{4.0f};
        float       shadowAngle{135.0f};
        float       shadowSoftness{4.0f};
        float       shadowOpacity{0.6f};
    };
    std::vector<TextStylePreset> m_textPresets;

    // Transition section
    QWidget*        m_transitionSection{nullptr};
    QComboBox*      m_transTypeCombo{nullptr};
    ScrubbySpinBox* m_transDurationSpin{nullptr};
    ScrubbySpinBox* m_transSoftnessSpin{nullptr};
    QComboBox*      m_transAlignCombo{nullptr};
    QLabel*         m_transClipALabel{nullptr};
    QLabel*         m_transClipBLabel{nullptr};

    // Shot section (shown when clip belongs to a shot group)
    QWidget*        m_shotSection{nullptr};
    QComboBox*      m_shotShowCombo{nullptr};   ///< Navigation filter: show
    QComboBox*      m_shotCharCombo{nullptr};   ///< Navigation filter: character
    QComboBox*      m_shotCombo{nullptr};
    QLabel*         m_shotInfoLabel{nullptr};

    // Effects section (Premiere Pro–style collapsible effect controls)
    QWidget*        m_effectsSection{nullptr};
    QVBoxLayout*    m_fxParamsLayout{nullptr};   ///< Dynamic layout for per-effect groups
    QListWidget*    m_fxList{nullptr};            // kept for programmatic access
    QPushButton*    m_fxRemoveBtn{nullptr};

    std::atomic<bool> m_destroying{false};
};

} // namespace rt
