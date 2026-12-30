/*
 * ComfyPanelAssemble.cpp — lays every shot (the take itself as framed on
 * Script Sync, or its chosen ComfyUI render) onto a timeline:
 * script order, tail pad trimmed off, full-width bottom-aligned, keyed green,
 * WIDE / CLOSE-UP backgrounds underneath, render audio linked, and a gap +
 * named marker per segment for the stinger.
 *
 * Built on a detached clone and applied as ONE undoable step (same pattern as
 * AudioSync::exportToTimeline).
 */
#include "panels/comfy/ComfyPanel.h"
#include "panels/comfy/ComfyTimelineTemplate.h"
#include "panels/comfy/ShowFraming.h"

#include "Constants.h"
#include "PathUtils.h"
#include "command/CommandStack.h"
#include "command/LambdaCommand.h"
#include "edit/EditSession.h"
#include "decode/VideoDecoder.h"
#include "effects/ChromaKey.h"
#include "panels/audio/ShowSession.h"
#include "timeline/AudioClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/VideoClip.h"

#include <QFileInfo>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace rt {

namespace {

struct AssemblyProbe
{
    bool   ok{false};
    bool   still{false};
    double durationSec{0.0};
    double fps{0.0};
    int    width{0};
    int    height{0};
    bool   hasAudio{false};
    bool   hasAlpha{false};
};

AssemblyProbe probeAssemblyMedia(const std::string& path)
{
    AssemblyProbe p;
    const QString ext = QFileInfo(QString::fromStdString(path)).suffix().toLower();
    p.still = ext == QLatin1String("png") || ext == QLatin1String("jpg") || ext == QLatin1String("jpeg") ||
              ext == QLatin1String("webp") || ext == QLatin1String("bmp");
    VideoDecoder dec;
    if (!dec.open(utf8ToPath(path), /*forceSoftware=*/true)) return p;
    const auto& info = dec.info();
    p.ok = true;
    p.durationSec = info.duration;
    p.fps = info.fps;
    p.width = static_cast<int>(info.width);
    p.height = info.contentHeight(static_cast<int>(info.height));
    p.hasAudio = info.hasAudio;
    p.hasAlpha = info.hasAlpha || info.packedAlpha;
    return p;
}

/// Unlocked, clip-accepting video tracks, bottom layer (V1) LAST — the
/// timeline stacks higher indices underneath.
std::vector<Track*> assemblyVideoTracks(Timeline& tl)
{
    std::vector<Track*> out;
    for (size_t i = 0; i < tl.trackCount(); ++i) {
        Track* t = tl.track(i);
        if (t && t->type() == TrackType::Video && !t->isDivider() && !t->isCaptionTrack() && !t->isLocked())
            out.push_back(t);
    }
    return out;
}

Track* assemblyAudioTrack(Timeline& tl)
{
    for (size_t i = 0; i < tl.trackCount(); ++i) {
        Track* t = tl.track(i);
        if (t && t->type() == TrackType::Audio && !t->isDivider() && !t->isLocked()) return t;
    }
    return tl.addAudioTrack("A1");
}

} // namespace

int ComfyPanel::assembleIntoTimeline(Timeline* timeline, CommandStack* stack, QString* error)
{
    if (!timeline || !m_show) return 0;
    const auto shots = m_show->showShots();
    const auto defaults = settingsWithDevDefaults();
    const auto& state = defaults ? *defaults : m_show->pipelineView();

    // ── Collect what every shot uses, in script order: its take
    //    (my recording) or its chosen ComfyUI render ─────────────────────
    struct Item
    {
        const ShowShot* shot;
        std::string     file;
        double          in{0.0};    ///< seconds in `file`
        double          out{0.0};
        double          tailPadSec{0.0};
        AssemblyProbe   probe;
        bool            direct{false};   ///< the take itself, not a render
        std::vector<std::pair<int64_t, int64_t>> pieces; // source in, duration in ticks
        int64_t keptTicks{0};
    };
    const auto indexOf = [&shots](const ShowShot& shot) { return static_cast<int>(&shot - shots.data()); };
    std::vector<Item> items;
    QStringList missing, unrendered;
    std::unordered_map<std::string, AssemblyProbe> recordings;   // one recording holds many shots
    for (const auto& shot : shots) {
        if (state.direct.uses(shot.key)) {
            Item item{&shot, shot.take.sourceFile, std::max(0.0, shot.take.start), shot.take.end, 0.0, {}, true};
            if (isExportable(shot)) {
                auto [probed, fresh] = recordings.try_emplace(item.file);
                if (fresh) probed->second = probeAssemblyMedia(item.file);
                item.probe = probed->second;
                if (item.probe.durationSec > 0.0) item.out = std::min(item.out, item.probe.durationSec);
            }
            if (item.probe.ok && item.out > item.in) {
                // Keep the line as one template slot. Only its linked picture/sound split at cuts.
                auto deleted = shot.take.deletedRegions;
                std::sort(deleted.begin(), deleted.end());
                double cursor = item.in;
                const auto keepUntil = [&](double end) {
                    const auto in = std::llround(cursor * kTicksPerSecond);
                    const auto length = std::llround(end * kTicksPerSecond) - in;
                    if (length <= 0) return;
                    item.pieces.emplace_back(in, length);
                    item.keptTicks += length;
                };
                for (const auto& [from, to] : deleted) {
                    if (to <= cursor || from >= item.out || to <= from) continue;
                    if (from > cursor) keepUntil(from);
                    cursor = std::min(item.out, to);
                }
                keepUntil(item.out);
            }
            if (item.keptTicks > 0) items.push_back(std::move(item));
            else missing << QString::fromStdString(shot.dialogue).left(40);
            continue;
        }
        if (shot.shot.empty() || !shot.hasTake) continue;
        auto it = state.shots.find(shot.key);
        const RenderVersion* rv=nullptr;
        if(it!=state.shots.end()) {
            const auto &settings=it->second;
            if(settings.chosenRender>=0) {
                const auto pick=static_cast<size_t>(settings.chosenRender);
                if(pick<settings.renders.size()) rv=&settings.renders[pick];
                if(!rv || !QFileInfo(QString::fromStdString(rv->file)).isFile()) {
                    if(error) *error=tr("The selected render for line %1 is missing. Restore the file or choose another version before assembling.").arg(shot.lineNumber);
                    return 0;
                }
            } else rv=ComfyPanel::usableRender(settings);
        }
        if (!rv || !QFileInfo::exists(QString::fromStdString(rv->file))) {
            unrendered << QString::fromStdString(shot.dialogue).left(40);
            continue;
        }
        AssemblyProbe probe = probeAssemblyMedia(rv->file);
        if (!probe.ok || probe.durationSec <= 0.0) {
            if(it!=state.shots.end() && it->second.chosenRender>=0) {
                if(error) *error=tr("Cannot read the selected render for line %1. Check the file or choose another version before assembling.").arg(shot.lineNumber);
                return 0;
            }
            unrendered << QString::fromStdString(shot.dialogue).left(40);
            continue;
        }
        items.push_back({&shot, rv->file, std::max(0.0, rv->trimIn), rv->effectiveOut(probe.durationSec),
                         rv->tailPadSec, probe});
    }
    if (items.empty()) {
        if (error) *error = unrendered.isEmpty() && state.direct.enabled
            ? tr("No usable video takes. Confirm a take on Script Sync and check its trim points.")
            : tr("No finished renders. Press RENDER ALL in ComfyUI or choose Use recording on Script Sync.");
        return 0;
    }

    const AssemblyProbe bgProbe = state.background.empty() ? AssemblyProbe{} : probeAssemblyMedia(state.background);
    if (!state.background.empty() && !bgProbe.ok) {
        if (error) *error = QStringLiteral("Cannot read the assembly background: %1")
                               .arg(QString::fromStdString(state.background));
        return 0;
    }

    // ── Staged build (nothing visible changes until it all succeeded) ────
    // Exact copies: the staged build must keep every existing clip id.
    auto before = timeline->cloneForSnapshot();
    auto staged = timeline->cloneForSnapshot();
    Timeline& tl = *staged;

    // Start after everything already on the sequence.
    int64_t start = 0;
    for (size_t i = 0; i < tl.trackCount(); ++i) {
        const Track* t = tl.track(i);
        if (!t) continue;
        for (size_t c = 0; c < t->clipCount(); ++c)
            if (const Clip* clip = t->clip(c))
                start = std::max(start, clip->timelineIn() + clip->duration());
    }
    if (start > 0) start += static_cast<int64_t>(std::llround(state.segmentGapSec * kTicksPerSecond));

    std::vector<AssemblyShot> layout;
    for (const auto& item : items) {
        const double kept = static_cast<double>(item.keptTicks) / kTicksPerSecond;
        layout.push_back({item.shot->segment, item.shot->shot == "CLOSE-UP",
                          item.direct ? kept : item.probe.durationSec, item.tailPadSec,
                          item.direct ? 0.0 : item.in, item.direct ? kept : item.out});
    }
    AssemblyPlan plan;
    std::unique_ptr<ComfyTimelineTemplate> production;
    if (!state.timelineTemplate.empty()) {
        production = std::make_unique<ComfyTimelineTemplate>();
        if (!production->load(QString::fromStdString(state.timelineTemplate), error) ||
            !production->build(layout, start, bgProbe.still ? 0.0 : bgProbe.durationSec, tl, plan, error)) return 0;
    } else {
        plan = planAssembly(layout, start, state.segmentGapSec, bgProbe.still ? 0.0 : bgProbe.durationSec);
    }

    // Tracks: backgrounds on V1 (bottom), renders on the layer above.
    auto videoTracks = assemblyVideoTracks(tl);
    while (videoTracks.size() < 2) {
        tl.addVideoTrack("");
        videoTracks = assemblyVideoTracks(tl);
    }
    Track* bgTrack = videoTracks[videoTracks.size() - 1];
    Track* shotTrack = videoTracks[videoTracks.size() - 2];
    Track* audioTrack = assemblyAudioTrack(tl);
    if (!bgTrack || !shotTrack || !audioTrack) {
        if (error) *error = QStringLiteral("Could not find or create the video/audio tracks.");
        return 0;
    }

    for (const auto& bg : plan.backgrounds) {
        const std::string& path = state.background;
        const AssemblyProbe& probe = bgProbe;
        if (path.empty() || !probe.ok) continue;
        // Every WIDE uses the default centred background at 100%.
        double zoom = 1.0;
        if (bg.closeUp) {
            zoom = state.closeUpBackgroundZoom;
            if (zoom <= 0.0) {
                const ShowShot& s = *items[bg.firstShot].shot;
                double wide = state.framingFor(s.key, s.take.sourceFile, false).scale;
                double cu = state.framingFor(s.key, s.take.sourceFile, true).scale;
                if (items[bg.firstShot].direct) {
                    const auto& p = items[bg.firstShot].probe;
                    const DirectFraming rec = state.direct.recordingFraming(s.take.sourceFile, p.width, p.height);
                    wide = rec.wide.scale;
                    cu = rec.closeUp.scale;
                }
                zoom = wide > 0.0 ? cu / wide : 1.0;
            }
        }
        auto clip = std::make_unique<VideoClip>(path);
        clip->scaleX().setDefaultValue(static_cast<float>(zoom));
        clip->scaleY().setDefaultValue(static_cast<float>(zoom));
        if (bg.closeUp) {
            clip->positionX().setDefaultValue(static_cast<float>(state.closeUpBackgroundOffsetX));
            clip->positionY().setDefaultValue(static_cast<float>(state.closeUpBackgroundOffsetY));
        }
        clip->setTimelineIn(bg.timelineIn);
        clip->setDuration(bg.duration);
        clip->setSourceIn(bg.sourceIn);
        clip->setSourceDuration(probe.still ? 0 : static_cast<int64_t>(std::llround(probe.durationSec * kTicksPerSecond)));
        if (probe.fps > 0) clip->setSourceFps(probe.fps);
        if (probe.width > 0) clip->setSourceResolution(static_cast<uint32_t>(probe.width), static_cast<uint32_t>(probe.height));
        clip->setLabel(pathToUtf8(utf8ToPath(path).stem()));
        bgTrack->addClip(std::move(clip));
    }

    int placed = 0;
    for (const auto& ps : plan.shots) {
        const Item& item = items[ps.index];
        const ShowShot& shot = *item.shot;
        const std::string& file = item.file;
        const int64_t sourceLen = static_cast<int64_t>(std::llround(item.probe.durationSec * kTicksPerSecond));
        const QString label = QStringLiteral("%1 · %2 · %3")
            .arg(indexOf(shot) + 1, 3, 10, QLatin1Char('0'))
            .arg(QString::fromStdString(shot.segment),
                 shot.shot == "CLOSE-UP" ? QStringLiteral("CU") : QString::fromStdString(shot.shot));

        int64_t at = ps.timelineIn;
        const auto placePiece = [&](int64_t renderIn, int64_t length) {
            auto vc = std::make_unique<VideoClip>(file);
            vc->setTimelineIn(at);
            vc->setSourceIn(renderIn);
            vc->setDuration(length);
            vc->setSourceDuration(sourceLen);
            if (item.probe.fps > 0) vc->setSourceFps(item.probe.fps);
            vc->setSourceResolution(static_cast<uint32_t>(item.probe.width), static_cast<uint32_t>(item.probe.height));
            vc->setLabel(label.toStdString());
            const FillWidthPlacement fit = fillWidthBottom(item.probe.width, item.probe.height);
            vc->scaleX().setDefaultValue(fit.scale);
            vc->scaleY().setDefaultValue(fit.scale);
            vc->positionY().setDefaultValue(fit.posYPx);
            if (!item.probe.hasAlpha) {
                auto key = std::make_unique<ChromaKey>();
                key->applyFlatGreenPreset();
                vc->effects().addEffect(std::move(key));
            }
            if (item.direct) {
                // The template was laid out for ComfyUI renders: take its look
                // (effects, opacity), but place the clip as framed on Script Sync.
                const auto posX = vc->positionX(), posY = vc->positionY(), scaleX = vc->scaleX(), scaleY = vc->scaleY(),
                           rotation = vc->rotation(), anchorX = vc->anchorX(), anchorY = vc->anchorY();
                if (production) production->applyCharacterStyle(*vc, shot.shot == "CLOSE-UP", showframing::isCentredWide(shots, indexOf(shot)));
                vc->positionX() = posX;  vc->positionY() = posY;
                vc->scaleX() = scaleX;   vc->scaleY() = scaleY;
                vc->rotation() = rotation;
                vc->anchorX() = anchorX; vc->anchorY() = anchorY;
                const FramingPlacement place = placeFraming(item.probe.width, item.probe.height,
                    state.direct.framingFor(shot.key, shot.take.sourceFile, showframing::directTypeOf(shots, indexOf(shot), state),
                                            item.probe.width, item.probe.height));
                vc->scaleX().setDefaultValue(place.scale);
                vc->scaleY().setDefaultValue(place.scale);
                vc->positionX().setDefaultValue(place.posXPx);
                vc->positionY().setDefaultValue(place.posYPx);
            } else if (production) {
                production->applyCharacterStyle(*vc, shot.shot == "CLOSE-UP", showframing::isCentredWide(shots, indexOf(shot)));
            }
            // The saved style can contain one or more old Ultra Key instances.
            if (item.probe.hasAlpha)
                for (size_t e = vc->effects().effectCount(); e-- > 0;)
                    if (vc->effects().effect(e).effectType() == EffectType::ChromaKey)
                        (void)vc->effects().removeEffect(e);
            const uint64_t linkId = vc->id();
            if (item.probe.hasAudio) vc->setLinkId(linkId);
            shotTrack->addClip(std::move(vc));

            if (item.probe.hasAudio) {
                auto ac = std::make_unique<AudioClip>(file);
                ac->setTimelineIn(at);
                ac->setSourceIn(renderIn);
                ac->setDuration(length);
                ac->setSourceDuration(sourceLen);
                ac->setLabel(label.toStdString());
                ac->setLinkId(linkId);
                audioTrack->addClip(std::move(ac));
            }
            at += length;
        };
        if (item.direct) {
            for (const auto& [in, length] : item.pieces) placePiece(in, length);
        } else {
            placePiece(std::llround(item.in * kTicksPerSecond), ps.duration);
        }
        ++placed;
    }

    for (const auto& m : plan.markers)
        tl.addMarker(m.time, m.label, 0xFF40A0FF);

    // ── Apply as one undo step ───────────────────────────────────────────
    // In place through the edit session: existing clips keep their
    // objects and ids; removed ones are kept alive by the step.
    if (EditSession* edits = stack ? stack->editSession() : nullptr) {
        edits->assignSequence("Assemble shots", *timeline, *staged);
    } else {
        auto after = staged->cloneForSnapshot();
        timeline->restoreFrom(*staged);
        if (stack) {
            auto beforeShared = std::shared_ptr<Timeline>(std::move(before));
            auto afterShared = std::shared_ptr<Timeline>(std::move(after));
            stack->pushWithoutExecute(std::make_unique<LambdaCommand>(
                "Assemble shots",
                [timeline, afterShared]() { timeline->restoreFrom(*afterShared); },
                [timeline, beforeShared]() { timeline->restoreFrom(*beforeShared); }));
        }
    }

    if (error) {
        QStringList notes;
        const auto skipped = [&notes](const QStringList& lines, const QString& why) {
            if (!lines.isEmpty())
                notes << why.arg(lines.size()) + QStringLiteral("\n• ") + lines.mid(0, 12).join(QStringLiteral("\n• "));
        };
        skipped(missing, QStringLiteral("%1 line(s) have no SHOT or no picked video take and were skipped:"));
        skipped(unrendered, QStringLiteral("%1 line(s) have no ComfyUI render yet and were skipped:"));
        if (!notes.isEmpty()) *error = notes.join(QStringLiteral("\n\n"));
    }
    spdlog::info("ComfyPanel: assembled {} shot(s), {} background clip(s), {} marker(s)",
                 placed, plan.backgrounds.size(), plan.markers.size());
    return placed;
}

} // namespace rt
