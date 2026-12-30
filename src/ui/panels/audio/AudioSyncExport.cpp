#include "AppendDialog.h"
/*
 * AudioSyncExport.cpp - Timeline export for AudioSync: one undoable step
 * around core audiosync/ExportPlan (what goes where, full export vs
 * in-place re-export), plus the default-shot layers of each visual group.
 */
#include "panels/audio/AudioSync.h"
#include "panels/audio/RoundtableTalk.h"
#include "audiosync/ExportPlan.h"
#include "PathUtils.h"
#include "ai/ScriptMatcher.h"
#include "spine/ShotPreset.h"
#include "command/CommandStack.h"
#include "edit/EditSession.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/AudioClip.h"
#include "timeline/SpineClip.h"
#include "timeline/VideoClip.h"
#include "timeline/PngPuppetClip.h"
#include "panels/characters/PuppetLibrary.h"
#include "Theme.h"
#include "command/LambdaCommand.h"

#include <spdlog/spdlog.h>

#include <functional>

#include <map>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <limits>
#include <filesystem>

namespace rt {

// Creates AudioClips AND visual clips (SpineClip/VideoClip) from default shots
// for each character, matching the old Python behavior.

int AudioSync::exportToTimeline(Timeline* timeline, const talk::Options* layout)
{
    if (!timeline) return 0;
    m_lastExportError.clear();

    // Build and apply against a detached deep clone first. Nothing visible is
    // mutated until every validation and placement step has succeeded. The
    // before/after snapshots then form one history entry.
    if (m_commandStack && !m_exportTransactionActive) {
        // Exact copies (cloneForSnapshot): the staged edit must keep every
        // existing clip id, or links and transitions break when applied.
        auto before = timeline->cloneForSnapshot();
        auto staged = timeline->cloneForSnapshot();
        m_exportTransactionActive = true;
        const int result = exportToTimeline(staged.get(), layout);
        m_exportTransactionActive = false;
        if (result <= 0) return result;

        // Apply in place as one recorded step: existing clips keep their
        // objects, removed ones are kept alive by the step.
        if (EditSession* edits = m_commandStack->editSession()) {
            edits->assignSequence("Audio Sync Export", *timeline, *staged);
            return result;
        }

        auto after = staged->cloneForSnapshot();
        timeline->restoreFrom(*staged);
        auto beforeShared = std::shared_ptr<Timeline>(std::move(before));
        auto afterShared = std::shared_ptr<Timeline>(std::move(after));
        m_commandStack->pushWithoutExecute(std::make_unique<LambdaCommand>(
            "Audio Sync Export",
            [timeline, afterShared]() { timeline->restoreFrom(*afterShared); },
            [timeline, beforeShared]() { timeline->restoreFrom(*beforeShared); }));
        return result;
    }

    // The MATCH tab's clip for each script line, in script order.
    std::vector<const SyncClip*> confirmed =
        audiosync::exportedClips(session().script.get(), session().clips);

    const auto timing=property(studio2::TimingRole);
    SyncClip localVoice;
    if(timing.isValid()) {
        const auto request=timing.toMap();
        const auto line=request.value("line",-1).toInt();
        if(!session().script || line<0 || studio2::linkedLines(*timeline).contains(line)) return 0;
        const auto &lines=session().script->lines;
        auto found=std::find_if(lines.begin(),lines.end(),[&](const auto &l){return l.lineNumber==line;});
        if(found==lines.end() || QString::fromStdString(found->dialogue)!=request.value("text").toString()) return 0;
        for(const auto &c:session().clips) if(c.scriptLineNumber==line && c.matchState>0) return 0;
        localVoice.scriptLineNumber=line;
        localVoice.character=found->character;
        localVoice.end=request.value("seconds").toDouble();
        localVoice.sourceFile=request.value("file").toString().toStdString();
        if(!std::isfinite(localVoice.end) || localVoice.end<0.05 || localVoice.end>3600 ||
           !QFileInfo(request.value("file").toString()).isFile()) return 0;
        confirmed={&localVoice};
    }
    const auto selected = property(studio2::AppendRole).toList();
    if (!selected.empty()) {
        std::set<int> wanted;
        for(const auto &value : selected) wanted.insert(value.toInt());
        std::erase_if(confirmed,[&](const auto *clip){return !wanted.contains(clip->scriptLineNumber);});
        if(confirmed.size()!=wanted.size()) return 0;
    }

    if (confirmed.empty()) {
        spdlog::warn("AudioSync::exportToTimeline — no confirmed clips");
        return 0;
    }

    spdlog::info("AudioSync::exportToTimeline — exporting {} confirmed clips",
                 confirmed.size());

    auto plan = audiosync::planExport(session().script.get(), confirmed);
    talk::Layout episode;
    std::unordered_set<const Track*> productionTracks;
    for (size_t i = 0; i < timeline->trackCount(); ++i) {
        auto* track = timeline->track(i);
        if (talk::productionTrack(*track)) productionTracks.insert(track);
    }
    if (selected.empty() && !timing.isValid()) {
        if (talk::eligible(m_currentShow, session().script.get())) {
            m_lastExportError = episode.prepare(*timeline, *session().script, plan, layout);
            if (!m_lastExportError.isEmpty()) return 0;
            if (episode.chimeLine >= 0 && m_shotPresetManager
                && !m_shotPresetManager->hasPreset("ROUNDTABLE TALK", "Chime (Intro)")) {
                m_lastExportError = tr("The Chime (Intro) shot is missing from ROUNDTABLE TALK.");
                return 0;
            }
        } else if (!productionTracks.empty()) {
            m_lastExportError = tr("This is a ROUNDTABLE TALK episode. Select that show and a script with section headings, or sync into a new sequence.");
            return 0;
        }
    }

    // ── Default-shot layers of a visual group ───────────────────────────

    // New shot groups must not collide with groupIds already present in
    // the timeline (the incremental path KEEPS existing groups, and the
    // session-static counter resets every app run).
    static uint64_t s_nextGroupId = 1;
    {
        uint64_t maxExisting = 0;
        for (size_t ti = 0; ti < timeline->trackCount(); ++ti) {
            Track* t = timeline->track(ti);
            if (!t) continue;
            for (size_t ci = 0; ci < t->clipCount(); ++ci)
                if (const Clip* c = t->clip(ci))
                    maxExisting = std::max(maxExisting, c->groupId());
        }
        s_nextGroupId = std::max(s_nextGroupId, maxExisting + 1);
    }

    // Place the default-shot visual layers for one group.  Returns the
    // number of clips placed (0 when the character has no default shot).
    // Layer order: layerOrder[0] is FRONT (top V#), layerOrder[last] is
    // BACK (V1).
    auto placeGroupVisuals = [&](const audiosync::PlannedGroup& group) -> int {
        if (!m_shotPresetManager) return 0;
        if (group.character.empty() || group.totalDuration <= 0) return 0;

        auto preset = group.firstLine == episode.chimeLine
            ? m_shotPresetManager->load("ROUNDTABLE TALK", "Chime (Intro)")
            : m_shotPresetManager->resolveDefaultShot(group.character, m_currentShow);
        if (!preset) {
            spdlog::debug("  No default shot for '{}', skipping visual clips",
                          group.character);
            return 0;
        }
        // Store the full (show/name) key so the clip re-resolves to the
        // correct per-show shot later (the Properties Shot dropdown).
        const std::string shotName =
            ShotPresetManager::makeKey(preset->show(), preset->name());

        const uint64_t groupId = s_nextGroupId++;

        const auto& layerOrder = preset->layerOrder();
        const int layerCount = static_cast<int>(layerOrder.size());

        // Count visible layers to ensure enough video tracks exist
        int visibleCount = 0;
        for (int cli = 0; cli < layerCount; ++cli) {
            const auto& lr = layerOrder[cli];
            bool vis = false;
            if (lr.type == LayerType::Background) {
                auto* bg = preset->background(lr.index);
                vis = (bg && bg->visible);
            } else {
                auto* ch = preset->character(lr.index);
                vis = (ch && ch->visible);
            }
            if (vis) ++visibleCount;
        }

        // Collect real video track indices. Dividers are TrackType::Video
        // but reject clips; the caption track is pinned/user-owned — both
        // would silently swallow or pollute placements.
        std::vector<size_t> videoIndices;
        for (size_t vi = 0; vi < timeline->trackCount(); ++vi) {
            Track* tk = timeline->track(vi);
            if (tk && tk->type() == TrackType::Video && !tk->isDivider()
                && !tk->isCaptionTrack() && !tk->isLocked() && !productionTracks.contains(tk))
                videoIndices.push_back(vi);
        }

        while (static_cast<int>(videoIndices.size()) < visibleCount) {
            Track* t = timeline->addVideoTrack("");
            videoIndices.clear();
            for (size_t i=0; i<timeline->trackCount(); ++i) {
                const auto *candidate = timeline->track(i);
                if (candidate->type()==TrackType::Video && !candidate->isDivider()
                    && !candidate->isCaptionTrack() && !candidate->isLocked()
                    && !productionTracks.contains(candidate)) videoIndices.push_back(i);
            }
            if(!t) return 0;
        }

        int placedCount = 0;

        // Iterate back-to-front: layerOrder[last] = BACK -> highest video index (V1)
        int placedIdx = 0;
        for (int li = layerCount - 1; li >= 0; --li) {
            const auto& layerRef = layerOrder[li];
            std::string layerIdStr;

            size_t trackPos = videoIndices.size() - 1 - static_cast<size_t>(placedIdx);
            Track* vTrack = (trackPos < videoIndices.size())
                ? timeline->track(videoIndices[trackPos])
                : timeline->track(videoIndices.back());

            if (layerRef.type == LayerType::Background) {
                layerIdStr = "background_" + std::to_string(layerRef.index);

                const BackgroundState* bg = preset->background(layerRef.index);
                if (!bg || !bg->visible) continue;

                auto vClip = std::make_unique<VideoClip>(bg->path);
                vClip->setTimelineIn(group.timelineStart);
                vClip->setDuration(group.totalDuration);
                // Use original filename (no extension) as label
                std::string bgLabel = pathToUtf8(utf8ToPath(bg->path).stem());
                vClip->setLabel(bgLabel);
                vClip->setShotName(shotName);
                vClip->setGroupId(groupId);
                vClip->setLayerId(layerIdStr);
                vClip->setSyncLine(group.firstLine);
                constexpr float outW = 1920.0f;
                constexpr float outH = 1080.0f;
                vClip->positionX().setDefaultValue((bg->posX - 0.5f) * outW);
                vClip->positionY().setDefaultValue((bg->posY - 0.5f) * outH);
                vClip->scaleX().setDefaultValue(bg->scale);
                vClip->scaleY().setDefaultValue(bg->scale);
                vClip->opacity().setDefaultValue(bg->opacity);
                if (bg->cropLeft > 0 || bg->cropRight > 0 || bg->cropTop > 0 || bg->cropBottom > 0)
                    vClip->setCrop(bg->cropLeft, bg->cropRight, bg->cropTop, bg->cropBottom);

                vTrack->addClip(std::move(vClip));
                ++placedCount;

            } else if (layerRef.type == LayerType::Character) {
                layerIdStr = "char_" + std::to_string(layerRef.index);

                const CharacterState* ch = preset->character(layerRef.index);
                if (!ch || !ch->visible) continue;

                if (ch->isPuppet()) {
                    // ── PNG puppet → PngPuppetClip ──────────────────────
                    PuppetManifest man;
                    if (!puppetlib::load(
                            QString::fromStdString(ch->puppetFolder), man)) {
                        spdlog::warn("exportToTimeline: cannot load puppet "
                                     "manifest '{}'", ch->puppetFolder);
                        continue;
                    }
                    std::string variant = ch->puppetVariant.empty()
                        ? "default" : ch->puppetVariant;
                    auto vit = man.variants.find(QString::fromStdString(variant));
                    if (vit == man.variants.end() && !man.variantOrder.isEmpty())
                        vit = man.variants.find(man.variantOrder.first());
                    if (vit == man.variants.end()) continue;

                    auto pc = std::make_unique<PngPuppetClip>(
                        ch->characterName, variant);
                    for (int f = 0; f < puppetlib::kFaceCount; ++f)
                        pc->setFacePath(f, vit->faces[static_cast<size_t>(f)]
                                              .toStdString());
                    pc->setTimelineIn(group.timelineStart);
                    pc->setDuration(group.totalDuration);
                    pc->setTalking(ch->isTalking);
                    pc->setNoMove(ch->puppetNoMove);
                    pc->setLabel(ch->characterName);
                    pc->setShotName(shotName);
                    pc->setGroupId(groupId);
                    pc->setLayerId(layerIdStr);
                    pc->setSyncLine(group.firstLine);
                    // Seed from the puppet folder (NOT the clip id) so two
                    // clips of the same character cut together in phase —
                    // matches the timeline drop handler.
                    pc->setSeed(static_cast<uint32_t>(
                        std::hash<std::string>{}(ch->puppetFolder) & 0xFFFFFFFFu));

                    constexpr float ppOutW = 1920.0f;
                    constexpr float ppOutH = 1080.0f;
                    pc->positionX().setDefaultValue((ch->posX - 0.5f) * ppOutW);
                    pc->positionY().setDefaultValue((ch->posY - 0.5f) * ppOutH);
                    pc->scaleX().setDefaultValue(ch->flipX ? -ch->scale : ch->scale);
                    pc->scaleY().setDefaultValue(ch->flipY ? -ch->scale : ch->scale);
                    pc->opacity().setDefaultValue(ch->opacity);
                    // (PngPuppetClip has no crop support — crop is a
                    //  Video/Spine-only clip feature.)

                    vTrack->addClip(std::move(pc));
                    ++placedCount;
                } else if (ch->isVideoCharacter()) {
                    const std::string& videoPath = ch->activeVideoPath();
                    if (videoPath.empty()) continue;

                    auto vClip = std::make_unique<VideoClip>(videoPath);
                    vClip->setTimelineIn(group.timelineStart);
                    vClip->setDuration(group.totalDuration);
                    // Use "CHARACTER - ANIMATION" as label
                    std::string animLabel = ch->characterName;
                    if (!ch->animation.empty())
                        animLabel += " - " + ch->animation;
                    vClip->setLabel(animLabel);
                    vClip->setShotName(shotName);
                    vClip->setGroupId(groupId);
                    vClip->setLayerId(layerIdStr);
                    vClip->setSyncLine(group.firstLine);

                    vClip->setCharacterName(ch->characterName);
                    vClip->setTalking(ch->isTalking);
                    vClip->setVideoMutePath(ch->videoMutePath);
                    vClip->setVideoTalkPath(ch->videoTalkPath);

                    constexpr float chOutW = 1920.0f;
                    constexpr float chOutH = 1080.0f;
                    // Raw preset scale — the compositor applies the 0.85×
                    // COMPOSE character-fit dynamically (containFit + kComposeFit).
                    // Do NOT bake 0.85 into the clip scale — that would
                    // double-compensate (0.85² = 0.7225) and cause the
                    // character to render ~15% undersized, forcing the user
                    // to zoom in and lose sharpness.
                    vClip->positionX().setDefaultValue((ch->posX - 0.5f) * chOutW);
                    vClip->positionY().setDefaultValue((ch->posY - 0.5f) * chOutH);
                    const float charScaleX = ch->flipX ? -ch->scale : ch->scale;
                    const float charScaleY = ch->flipY ? -ch->scale : ch->scale;
                    vClip->scaleX().setDefaultValue(charScaleX);
                    vClip->scaleY().setDefaultValue(charScaleY);
                    vClip->opacity().setDefaultValue(ch->opacity);
                    if (ch->cropLeft > 0 || ch->cropRight > 0 || ch->cropTop > 0 || ch->cropBottom > 0)
                        vClip->setCrop(ch->cropLeft, ch->cropRight, ch->cropTop, ch->cropBottom);

                    vTrack->addClip(std::move(vClip));
                    ++placedCount;
                } else {
                    auto spClip = std::make_unique<SpineClip>(ch->characterName, ch->outfit);
                    spClip->setTimelineIn(group.timelineStart);
                    spClip->setDuration(group.totalDuration);
                    spClip->setAnimationName(ch->animation);
                    spClip->setTalking(ch->isTalking);
                    spClip->setLooping(true);
                    // Use "CHARACTER - ANIMATION" as label
                    std::string animLabel = ch->characterName;
                    if (!ch->animation.empty())
                        animLabel += " - " + ch->animation;
                    spClip->setLabel(animLabel);
                    spClip->setShotName(shotName);
                    spClip->setGroupId(groupId);
                    spClip->setLayerId(layerIdStr);
                    spClip->setSyncLine(group.firstLine);

                    constexpr float spOutW = 1920.0f;
                    constexpr float spOutH = 1080.0f;
                    spClip->positionX().setDefaultValue((ch->posX - 0.5f) * spOutW);
                    spClip->positionY().setDefaultValue((ch->posY - 0.5f) * spOutH);
                    spClip->scaleX().setDefaultValue(ch->flipX ? -ch->scale : ch->scale);
                    spClip->scaleY().setDefaultValue(ch->flipY ? -ch->scale : ch->scale);
                    spClip->opacity().setDefaultValue(ch->opacity);
                    if (ch->cropLeft > 0 || ch->cropRight > 0 || ch->cropTop > 0 || ch->cropBottom > 0)
                        spClip->setCrop(ch->cropLeft, ch->cropRight, ch->cropTop, ch->cropBottom);

                    vTrack->addClip(std::move(spClip));
                    ++placedCount;
                }
            }
            ++placedIdx;
        }

        spdlog::info("  Created {} visual layers for '{}' (shot '{}')",
                     layerCount, group.character, preset->name());
        return placedCount;
    };

    if (!selected.empty()) {
        // A confirmed line can have no playable ranges left after trimming.
        std::set<int> kept;
        for (auto &range : plan.audio) kept.insert(range.line);
        if(kept.size()!=confirmed.size()) return 0;
        if(property(studio2::RetakeRole).toBool()) {
            auto report=studio2::retake(*timeline,plan,true,session().script.get());
            if(!report) m_lastExportError=report.conflict;
            return report.replaced;
        }
        if(property(studio2::NewLinesRole).toBool()) {
            const auto additions=studio2::newLineLinks(*timeline,session().script.get(),confirmed);
            if(additions.size()!=confirmed.size()) {
                m_lastExportError=tr("Some selected lines are already linked or ambiguous. Review the new lines again.");
                return 0;
            }
            for(const auto *take:confirmed) {
                if(!QFileInfo(QString::fromStdString(take->sourceFile)).isFile()) {
                    m_lastExportError=tr("The recording for line %1 is missing. Relink it before adding these lines.").arg(take->scriptLineNumber);
                    return 0;
                }
            }
            return studio2::append(*timeline,plan,placeGroupVisuals,false,&additions);
        }
        return studio2::append(*timeline,plan,placeGroupVisuals);
    }
    if(timing.isValid()) {
        int added=studio2::append(*timeline,plan,placeGroupVisuals,true);
        if(added>0) studio2::markDialogue(*timeline,session().script.get(),plan);
        return added;
    }
    const bool incremental = audiosync::isReexport(*timeline);

    // Nothing changes when a locked track is in the way.
    if (auto blocked = audiosync::lockedTrackInTheWay(*timeline, plan, incremental)) {
        if (incremental) {
            spdlog::warn("AudioSync: re-export blocked by locked track '{}'", blocked->track);
            m_lastExportError = tr("Track '%1' is locked; clip '%2' (line %3) cannot be updated.")
                .arg(QString::fromStdString(blocked->track),
                     QString::fromStdString(blocked->clipLabel))
                .arg(blocked->line);
        } else {
            spdlog::warn("AudioSync: export blocked by locked track '{}'", blocked->track);
            m_lastExportError = tr("Track '%1' is locked and is required by this export.")
                .arg(QString::fromStdString(blocked->track));
        }
        return kExportBlockedByLockedTrack;
    }

    int placed=audiosync::applyExport(*timeline, plan, incremental, m_shotPresetManager != nullptr,
                                  placeGroupVisuals);
    if (placed > 0) {
        episode.apply(*timeline);
        studio2::markDialogue(*timeline,session().script.get(),plan);
    }
    return placed;
}

} // namespace rt
