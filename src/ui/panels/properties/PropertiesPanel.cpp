/*
 * PropertiesPanel.cpp - Premiere Pro-style clip properties panel.
 * Step 16 (modularized)
 */

#include "panels/properties/PropertiesPanel.h"
#include "widgets/ScrubbySpinBox.h"
#include "widgets/AudioFxSection.h"
#include "widgets/EssentialSoundSection.h"
#include "Theme.h"

#include "timeline/Clip.h"
#include "timeline/SpineClip.h"
#include "timeline/PngPuppetClip.h"
#include "timeline/VideoClip.h"
#include "timeline/AudioClip.h"
#include "timeline/TitleClip.h"
#include "timeline/GraphicClip.h"
#include "timeline/Track.h"
#include "timeline/ClipMutation.h"
#include "timeline/Timeline.h"
#include "timeline/Transition.h"
#include "spine/ShotPreset.h"
#include "command/CommandStack.h"
#include "command/LambdaCommand.h"
#include "command/commands/ClipCommands.h"
#include "effects/Effect.h"
#include "effects/EffectStack.h"
#include "command/commands/EffectCommands.h"

#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QListWidget>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QComboBox>
#include <QColorDialog>

#include <spdlog/spdlog.h>
#include <chrono>

namespace rt {


void PropertiesPanel::setClip(Clip* clip, Track* track)
{
    auto pp0 = std::chrono::steady_clock::now();
    const uint64_t previousClipId = m_clipId;
    m_clip  = clip;
    m_clipId = clip ? clip->id() : 0;
    if (m_clipId != previousClipId) m_gfxSelectedTextLayerId = 0;
    m_multiSelection.clear(); // single-clip path: no multi-selection in flight
    m_gfxMultiClipIds.clear();
    leaveSharedCharacterMode();
    m_track = track;
    const bool editable = rt::canMutateClip(clip, track);
    m_scrollArea->setEnabled(editable);
    m_transitionIndex = SIZE_MAX; // clear transition selection
    m_spineClip = (clip && clip->clipType() == ClipType::Spine)
                      ? static_cast<SpineClip*>(clip)
                      : nullptr;
    m_puppetClip = (clip && clip->clipType() == ClipType::PngPuppet)
                      ? static_cast<PngPuppetClip*>(clip)
                      : nullptr;

    // Toggle empty state vs. scroll area
    bool hasClip = (clip != nullptr);
    m_scrollArea->setVisible(hasClip);
    m_emptyLabel->setVisible(!hasClip);
    if (m_statusLabel)
        m_statusLabel->setText(hasClip && !editable
            ? QStringLiteral("Track locked — read only")
            : (hasClip ? QStringLiteral("Clip selected")
                       : QStringLiteral("No clip")));

    showSectionsForType();
    auto pp1 = std::chrono::steady_clock::now();
    populateFromClip();
    auto pp2 = std::chrono::steady_clock::now();
    emit clipChanged(clip);
    spdlog::info("PropertiesPanel::setClip  sections={:.1f}ms  populate={:.1f}ms  total={:.1f}ms",
        std::chrono::duration<double, std::milli>(pp1 - pp0).count(),
        std::chrono::duration<double, std::milli>(pp2 - pp1).count(),
        std::chrono::duration<double, std::milli>(pp2 - pp0).count());
}

void PropertiesPanel::clearClip()
{
    m_clip  = nullptr;
    m_clipId = 0;
    m_gfxSelectedTextLayerId = 0;
    m_monitorTextEditing = false;
    m_multiSelection.clear();
    m_gfxMultiClipIds.clear();
    leaveSharedCharacterMode();
    m_spineClip = nullptr;
    m_puppetClip = nullptr;
    m_track = nullptr;
    m_transitionIndex = SIZE_MAX;
    m_scrollArea->setEnabled(true);
    showSectionsForType();
    if (m_transitionSection) m_transitionSection->setVisible(false);
    m_headerLabel->setText("");
    m_typeLabel->clear();
    m_typeLabel->setStyleSheet(
        QStringLiteral("QLabel { background: transparent; border: none; }"));

    // Show empty state
    m_scrollArea->setVisible(false);
    m_emptyLabel->setVisible(true);
    if (m_statusLabel) m_statusLabel->setText(QStringLiteral("No clip"));

    emit clipChanged(nullptr);
}

void PropertiesPanel::setMultiSelection(const std::vector<Clip*>& clips,
                                        bool editable)
{
    if (clips.empty()) {
        clearClip();
        return;
    }
    if (clips.size() == 1) {
        setClip(clips.front());
        return;
    }

    m_scrollArea->setEnabled(editable);
    leaveSharedCharacterMode();

    // Retain the full selection so the Shot dropdown (and any other future
    // multi-clip action) can operate on every selected clip, not just the
    // single representative `m_clip` we pick below for the section bindings.
    m_multiSelection = clips;
    m_gfxMultiClipIds.clear();

    // Keep the stable binding in sync with whichever clip represents the
    // multi-selection.  Shot/caption edits call canMutateBoundClip(), which
    // resolves m_clipId back through the timeline before making a change.  If
    // this ID is left over from the previous single selection (or is zero
    // after clearClip()), a valid multi-selection is incorrectly treated as
    // stale and the edit is silently ignored.
    auto bindRepresentative = [this](Clip* representative) {
        m_clip = representative;
        m_clipId = representative ? representative->id() : 0;
        m_track = nullptr;

        // Resolve the owning track now when possible.  resolveBoundClip()
        // will repeat this validation immediately before an edit, so this is
        // primarily useful for keeping the panel's current binding coherent.
        if (m_timeline && m_clipId != 0) {
            Track* resolvedTrack = nullptr;
            if (Clip* resolved = rt::resolveClipById(
                    m_timeline, m_clipId, &resolvedTrack)) {
                m_clip = resolved;
                m_track = resolvedTrack;
            }
        }
    };

    // Check if all clips share the same non-zero groupId
    uint64_t commonGroup = clips.front()->groupId();
    bool allSameGroup = (commonGroup != 0);
    for (size_t i = 1; i < clips.size() && allSameGroup; ++i) {
        if (clips[i]->groupId() != commonGroup)
            allSameGroup = false;
    }

    // Hide all single-clip sections
    m_identitySection->setVisible(false);
    m_transformSection->setVisible(false);
    m_spineSection->setVisible(false);
    m_characterSection->setVisible(false);
    m_animationSection->setVisible(false);
    m_videoSection->setVisible(false);
    m_audioSection->setVisible(false);
    if (m_audioFxSection) m_audioFxSection->setVisible(false);
    if (m_essentialSoundSection) m_essentialSoundSection->setVisible(false);
    m_titleSection->setVisible(false);
    m_graphicSection->setVisible(false);
    if (m_captionSection) m_captionSection->setVisible(false);
    if (m_effectsSection) m_effectsSection->setVisible(false);
    if (m_transitionSection) m_transitionSection->setVisible(false);

    // All-captions selection → show the Caption styling section; edits apply
    // to every selected caption at once.
    bool allCaptions = true;
    for (auto* c : clips)
        if (!c || !c->isCaption()) { allCaptions = false; break; }
    if (allCaptions) {
        bindRepresentative(clips.front());
        m_spineClip = nullptr;
        if (m_captionSection) m_captionSection->setVisible(true);
        m_headerLabel->setText(QString("%1 captions selected").arg(clips.size()));
        m_typeLabel->setText("Captions");
        setTypeBadgeColor(QColor(70, 200, 170), 160, 220);
        m_scrollArea->setVisible(true);
        m_emptyLabel->setVisible(false);
        if (m_statusLabel) m_statusLabel->setText(QStringLiteral("Captions"));
        if (!editable && m_statusLabel)
            m_statusLabel->setText(QStringLiteral("Locked selection — read only"));
        populateFromCaption();
        emit clipChanged(m_clip);
        return;
    }

    // All-text selection (every clip a graphic clip, at least one holding
    // text) → show the Graphic text section; a change made there (font,
    // size, All Caps, fill, ...) applies to every selected text clip as one
    // undo step. See gfxEditTargets().
    bool allGraphics = true;
    Clip* textRep = nullptr;
    for (auto* c : clips) {
        if (!c || c->clipType() != ClipType::Graphic) { allGraphics = false; break; }
        if (textRep) continue;
        auto* gc = static_cast<GraphicClip*>(c);
        for (size_t i = 0; i < gc->layerCount(); ++i)
            if (gc->layer(i) && gc->layer(i)->layerType() == GraphicLayerType::Text) {
                textRep = c;
                break;
            }
    }
    if (allGraphics && textRep) {
        bindRepresentative(textRep);
        m_spineClip = nullptr;
        m_puppetClip = nullptr;
        m_gfxSelectedTextLayerId = 0;   // the topmost text object shows
        m_gfxMultiClipIds.push_back(textRep->id());
        for (auto* c : clips)
            if (c != textRep) m_gfxMultiClipIds.push_back(c->id());
        m_graphicSection->setVisible(true);
        m_headerLabel->setText(QString("%1 text clips selected").arg(clips.size()));
        m_typeLabel->setText("Graphic");
        setTypeBadgeColor(QColor(220, 140, 60));
        m_scrollArea->setVisible(true);
        m_emptyLabel->setVisible(false);
        if (m_statusLabel)
            m_statusLabel->setText(editable
                ? QString("Text edits apply to all %1").arg(clips.size())
                : QStringLiteral("Locked selection — read only"));
        repopulateGraphicSection();
        emit clipChanged(m_clip);
        return;
    }

    if (allSameGroup) {
        // Use the first clip as representative for shot name / group info
        bindRepresentative(clips.front());
        m_spineClip = nullptr;

        m_headerLabel->setText(QString("%1 clips selected")
                                   .arg(clips.size()));
        m_typeLabel->setText("Shot Group");
        // Purple badge for shot groups
        setTypeBadgeColor(QColor(160, 100, 220));
        m_scrollArea->setVisible(true);
        m_emptyLabel->setVisible(false);
        if (m_statusLabel) m_statusLabel->setText(QStringLiteral("Shot group"));
        if (!editable && m_statusLabel)
            m_statusLabel->setText(QStringLiteral("Locked selection — read only"));

        updateShotSection();

        // Different characters in the group: only their shared settings.
        // Otherwise show the character/animation controls of the (one)
        // character present (e.g. video character talking toggle).
        int sharedCount = 0;
        if (Clip* rep = sharedCharacterRepresentative(clips, sharedCount)) {
            bindRepresentative(rep);
            enterSharedCharacterMode(sharedCount);
        } else for (auto* c : clips) {
            if (c->clipType() == ClipType::Video) {
                auto* vc = static_cast<VideoClip*>(c);
                if (vc->isVideoCharacter()) {
                    bindRepresentative(c);
                    m_characterSection->setVisible(true);
                    m_animationSection->setVisible(true);
                    // Save group header — populateFromClip overwrites it
                    auto savedHeader = m_headerLabel->text();
                    auto savedType   = m_typeLabel->text();
                    populateFromClip();
                    m_headerLabel->setText(savedHeader);
                    m_typeLabel->setText(savedType);
                    break;
                }
            } else if (c->clipType() == ClipType::Spine) {
                bindRepresentative(c);
                m_spineClip = static_cast<SpineClip*>(c);
                m_characterSection->setVisible(true);
                m_animationSection->setVisible(true);
                auto savedHeader = m_headerLabel->text();
                auto savedType   = m_typeLabel->text();
                populateFromClip();
                m_headerLabel->setText(savedHeader);
                m_typeLabel->setText(savedType);
                break;
            }
        }
    } else {
        // Mixed selection (clips don't share a shot group). The Shot dropdown
        // is still useful here: picking a shot replaces the selection's visual
        // clips with the shot's assets. We need a representative `m_clip` so
        // updateShotSection() / onShotChanged() have a Clip* to anchor on —
        // use the first visual clip if there is one, otherwise leave m_clip
        // null and hide the Shot section (audio-only selection has nothing
        // visual to replace).
        Clip* visualRep = nullptr;
        for (auto* c : clips) {
            if (c && c->isVisual()) { visualRep = c; break; }
        }
        bindRepresentative(visualRep);
        m_spineClip = (visualRep && visualRep->clipType() == ClipType::Spine)
                          ? static_cast<SpineClip*>(visualRep)
                          : nullptr;

        m_headerLabel->setText(QString("%1 clips selected")
                                   .arg(clips.size()));
        m_typeLabel->setText("Mixed");
        m_typeLabel->setStyleSheet(
            QStringLiteral("QLabel { color: %1; font-size: 11px; padding: 1px 6px; "
                           "border-radius: %2px; background: transparent; border: none; }")
                .arg(Theme::hex(Theme::colors().textSecondary),
                     QString::number(Theme::metrics().radiusSm)));
        m_scrollArea->setVisible(true);
        m_emptyLabel->setVisible(false);
        if (m_statusLabel) m_statusLabel->setText(QStringLiteral("Mixed selection"));
        if (!editable && m_statusLabel)
            m_statusLabel->setText(QStringLiteral("Locked selection — read only"));

        if (visualRep) {
            m_shotSection->setVisible(true);
            updateShotSection();
        } else {
            m_shotSection->setVisible(false);
        }

        // Several clips of ONE character (Spine or video character), e.g. the
        // same person picked across shots: show the Animation section so an
        // expression / talking change applies to all of them at once (see
        // characterTargets()).  Other selected clips (backgrounds, audio)
        // don't block this; two different characters do.
        Clip* charRep = nullptr;
        std::string charName;
        ClipType charType = ClipType::Video;
        int charCount = 0;
        bool oneCharacter = true;
        for (auto* c : clips) {
            std::string name;
            if (c && c->clipType() == ClipType::Spine)
                name = static_cast<SpineClip*>(c)->characterName();
            else if (c && c->clipType() == ClipType::Video &&
                     static_cast<VideoClip*>(c)->isVideoCharacter())
                name = static_cast<VideoClip*>(c)->characterName();
            else
                continue;
            if (!charRep) {
                charRep = c;
                charName = name;
                charType = c->clipType();
            } else if (c->clipType() != charType || name != charName) {
                oneCharacter = false;
                break;
            }
            ++charCount;
        }
        if (charRep && oneCharacter && charCount > 1) {
            bindRepresentative(charRep);
            m_spineClip = charType == ClipType::Spine
                ? static_cast<SpineClip*>(m_clip) : nullptr;
            m_animationSection->setVisible(true);
            const auto savedHeader = m_headerLabel->text();
            populateFromClip();
            m_headerLabel->setText(savedHeader);
            m_typeLabel->setText(QString("%1 × %2").arg(charCount)
                                     .arg(QString::fromStdString(charName)));
            if (m_statusLabel && editable)
                m_statusLabel->setText(
                    QString("Animation edits apply to all %1").arg(charCount));
        } else {
            // Different characters: the settings they share.
            int sharedCount = 0;
            if (Clip* rep = sharedCharacterRepresentative(clips, sharedCount)) {
                bindRepresentative(rep);
                enterSharedCharacterMode(sharedCount);
            }
        }
    }

    emit clipChanged(m_clip);
}

void PropertiesPanel::refresh()
{
    populateFromClip();
}

// ═════════════════════════════════════════════════════════════════════════════
//  Section visibility
// ═════════════════════════════════════════════════════════════════════════════

void PropertiesPanel::showSectionsForType()
{
    bool hasClip = (m_clip != nullptr);
    bool isCaption = (hasClip && m_clip->isCaption());
    // Audio clips have no spatial representation, so the Transform section
    // (position / scale / rotation / anchor) does not apply to them.
    bool isAudio = (hasClip && m_clip->isAudio());
    // Identity section always hidden (data binding kept internally)
    m_identitySection->setVisible(false);
    // Captions are positioned via their own Position control, not the generic
    // transform/shot/effects sections — keep the panel focused.
    m_transformSection->setVisible(hasClip && !isCaption && !isAudio);
    if (m_effectsSection) m_effectsSection->setVisible(hasClip && !isCaption);
    if (m_captionSection) m_captionSection->setVisible(isCaption);
    if (m_transitionSection) m_transitionSection->setVisible(false); // hide when showing clip

    // Legacy spine section stays hidden
    m_spineSection->setVisible(false);

    // Character & Animation sections shown for Spine clips
    // and for video clips that represent video characters.
    bool isSpine = (hasClip && m_clip->clipType() == ClipType::Spine);
    bool isVideoChar = false;
    if (hasClip && m_clip->clipType() == ClipType::Video) {
        auto* vc = static_cast<VideoClip*>(m_clip);
        isVideoChar = vc->isVideoCharacter();
    }
    m_characterSection->setVisible(isSpine || isVideoChar);
    // Show animation section (talking toggle) for spine clips and video characters
    m_animationSection->setVisible(isSpine || isVideoChar);

    spdlog::info("showSectionsForType  hasClip={}  type={}  isSpine={}  isVideoChar={}  charVisible={}",
        hasClip,
        hasClip ? static_cast<int>(m_clip->clipType()) : -1,
        isSpine, isVideoChar,
        m_characterSection->isVisible());

    // Shot section: always show for any clip so the user can apply
    // a shot preset at any time, not just for pre-grouped clips.
    bool inShotGroup = hasClip && !isCaption;
    m_shotSection->setVisible(inShotGroup);
    if (inShotGroup)
        updateShotSection();

    m_videoSection->setVisible(hasClip && m_clip->clipType() == ClipType::Video);
    m_audioSection->setVisible(hasClip && m_clip->isAudio());
    if (m_audioFxSection)
        m_audioFxSection->setVisible(hasClip && m_clip->isAudio());
    // Shown by its own setClip() once it has an audio clip; hide otherwise.
    if (m_essentialSoundSection && !(hasClip && m_clip->isAudio()))
        m_essentialSoundSection->setVisible(false);
    m_titleSection->setVisible(hasClip && m_clip->clipType() == ClipType::Title);
    m_graphicSection->setVisible(hasClip && m_clip->clipType() == ClipType::Graphic);
    if (m_puppetSection)
        m_puppetSection->setVisible(hasClip && m_clip->clipType() == ClipType::PngPuppet);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Populate widgets from clip
// ═════════════════════════════════════════════════════════════════════════════

void PropertiesPanel::setTransition(Track* track, size_t transitionIndex)
{
    m_track = track;
    m_transitionIndex = transitionIndex;
    const bool editable = !track || !track->isLocked();
    m_scrollArea->setEnabled(editable);
    m_clip = nullptr; // clear clip selection
    m_multiSelection.clear();
    m_gfxMultiClipIds.clear();

    // Hide clip sections
    m_identitySection->setVisible(false);
    m_transformSection->setVisible(false);
    if (m_effectsSection) m_effectsSection->setVisible(false);
    m_spineSection->setVisible(false);
    m_characterSection->setVisible(false);
    m_animationSection->setVisible(false);
    m_shotSection->setVisible(false);
    m_videoSection->setVisible(false);
    m_audioSection->setVisible(false);
    if (m_audioFxSection) m_audioFxSection->setVisible(false);
    if (m_essentialSoundSection) m_essentialSoundSection->setVisible(false);
    m_titleSection->setVisible(false);
    m_graphicSection->setVisible(false);
    if (m_captionSection) m_captionSection->setVisible(false);

    m_transitionSection->setVisible(true);
    populateFromTransition();

    // Show scroll area for transition editing
    m_scrollArea->setVisible(true);
    m_emptyLabel->setVisible(false);
    if (m_statusLabel) m_statusLabel->setText(editable
        ? QStringLiteral("Transition")
        : QStringLiteral("Track locked — read only"));
}

void PropertiesPanel::setTimeline(Timeline* timeline) noexcept
{
    if (m_timeline != timeline) {
        m_widgetEdit.commit();   // outgoing sequence is still alive here
        clearClip();
    }
    m_timeline = timeline;
}

void PropertiesPanel::beginWidgetEdit()
{
    if (m_widgetEdit.active() || !m_timeline || !m_commandStack) return;
    if (EditSession* edits = m_commandStack->editSession())
        m_widgetEdit = EditGesture(*edits, "Properties", *m_timeline);
}

void PropertiesPanel::endWidgetEdit()
{
    // The widget's commit (absorbed or joined) names the step.
    m_widgetEdit.commit();
}

bool PropertiesPanel::resolveBoundClip() noexcept
{
    if (!m_timeline)
        return m_clip && m_track && rt::canMutateClip(m_clip, m_track);
    Track* track = nullptr;
    Clip* clip = rt::resolveClipById(m_timeline, m_clipId, &track);
    if (!clip) {
        m_clip = nullptr;
        m_track = nullptr;
        m_spineClip = nullptr;
        m_puppetClip = nullptr;
        return false;
    }
    m_clip = clip;
    m_track = track;
    m_spineClip = clip->clipType() == ClipType::Spine
        ? static_cast<SpineClip*>(clip) : nullptr;
    m_puppetClip = clip->clipType() == ClipType::PngPuppet
        ? static_cast<PngPuppetClip*>(clip) : nullptr;
    return true;
}

bool PropertiesPanel::canMutateBoundClip() noexcept
{
    return resolveBoundClip() && m_track && !m_track->isLocked();
}


QSize PropertiesPanel::sizeHint() const
{
    return QSize(280, 500);
}

} // namespace rt

