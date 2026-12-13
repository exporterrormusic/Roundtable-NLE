// DropControllerNest.cpp — timeline edits that reference another sequence.

#include "panels/timeline/DropController.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "panels/timeline/ClipBindingController.h"
#include "panels/timeline/TimelinePanel.h"
#include "panels/project/ProjectBin.h"
#include "MainWindow.h"
#include "command/Command.h"
#include "command/LambdaCommand.h"
#include "command/CommandStack.h"
#include "edit/EditSession.h"
#include "edit/ModelDelta.h"
#include "playback/PlaybackController.h"
#include "project/Project.h"
#include "timeline/AudioClip.h"
#include "timeline/EditOperations.h"
#include "timeline/NestTransitionTransfer.h"
#include "timeline/SequenceClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"

#include <QDockWidget>
#include <QPointer>
#include <algorithm>
#include <limits>
#include <memory>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace rt {
namespace {

size_t sequenceIndex(const Project& project, uint64_t id)
{
    for (size_t i = 0; i < project.sequenceCount(); ++i)
        if (project.sequence(i)->id() == id) return i;
    return project.sequenceCount();
}

std::unique_ptr<SequenceClip> makeReference(const Timeline& child, size_t index,
                                             int64_t start, int64_t duration, int64_t sourceIn = 0)
{
    auto clip = std::make_unique<SequenceClip>();
    clip->setSequenceReference(index, child.id());
    clip->setSequenceName(child.name());
    clip->setLabel(child.name());
    clip->setTimelineIn(start);
    clip->setSourceIn(sourceIn);
    clip->setDuration(duration);
    return clip;
}

// A nest changes two models. The parent delta parks its original live clips,
// including the transition endpoints. Undo parks the actual child sequence
// so edits recorded against its ID still have a target after redo.
class NestCommand final : public Command {
public:
    NestCommand(TimelineWorkspace& ws, ModelDelta parent, std::unique_ptr<Timeline> child)
        : m_ws(&ws), m_parent(std::move(parent)), m_childId(child->id()),
          m_index(ws.project()->sequenceCount()), m_child(std::move(child)) {}

    std::string description() const override { return "Nest Selected Clips"; }

    bool insert()
    {
        auto* project = liveProject();
        if (!project || !m_child) return false;
        auto* parent = project->sequence(sequenceIndex(*project, m_parent.sequenceId));
        if (!parent) return false;
        m_index = std::min(m_index, project->sequenceCount());
        if (!project->insertSequence(m_index, std::move(m_child))) return false;
        // Insertion validates the child's outgoing edges. The incoming edge
        // must also be safe in the graph as it exists at redo time.
        if (!project->canNestSequence(sequenceIndex(*project, parent->id()), m_index)) {
            m_child = project->extractSequence(m_index);
            return false;
        }
        applyDelta(*parent, m_parent, DeltaSide::After);
        if (!project->refreshSequenceReferences()) {
            applyDelta(*parent, m_parent, DeltaSide::Before);
            m_child = project->extractSequence(m_index);
            return false;
        }
        if (m_reopen) {
            auto open = project->openSequenceIndices();
            open.push_back(m_index);
            project->setOpenSequenceIndices(std::move(open));
        }
        refresh(*parent);
        return true;
    }

    void execute() override { insert(); }

    void undo() override
    {
        auto* project = liveProject();
        if (!project || m_child) return;
        auto* parent = project->sequence(sequenceIndex(*project, m_parent.sequenceId));
        m_index = sequenceIndex(*project, m_childId);
        if (!parent || m_index >= project->sequenceCount()) return;
        const auto& open = project->openSequenceIndices();
        m_reopen = std::find(open.begin(), open.end(), m_index) != open.end();
        const bool wasActive = project->activeSequenceIndex() == m_index;

        // Remove our references first. Extraction is still refused if any
        // other live clip has since started referencing the child.
        applyDelta(*parent, m_parent, DeltaSide::Before);
        m_child = project->extractSequence(m_index);
        if (!m_child) {
            applyDelta(*parent, m_parent, DeltaSide::After);
            project->refreshSequenceReferences();
            return;
        }
        if (wasActive) {
            const auto index = sequenceIndex(*project, parent->id());
            project->setActiveSequence(index);
            auto tabs = project->openSequenceIndices();
            tabs.push_back(index);
            project->setOpenSequenceIndices(std::move(tabs));
        }
        refresh(*parent);
    }

private:
    Project* liveProject() const
    {
        return m_ws && !m_ws->isDestroying() ? m_ws->project() : nullptr;
    }

    void refresh(Timeline& parent)
    {
        const bool affected = m_ws->timeline() == &parent ||
                              (m_child && m_ws->timeline() == m_child.get());
        if (affected) {
            m_ws->selection().clip = nullptr;
            m_ws->selection().graphicLayerIdx = -1;
            m_ws->timelinePanel()->selection().clear();
            m_ws->clipBinding().clearClipPanels();
        }
        m_ws->markSnapshotDirty(/*allSequences=*/true);
        if (auto* bin = m_ws->projectBin()) {
            bin->refreshSequences();
            emit bin->sequencesChanged();
        }
        // A workspace without MainWindow's sequence-change listener must
        // also stop displaying the parked child before history can discard it.
        if (m_child && m_ws->timeline() == m_child.get()) {
            auto* active = m_ws->project()->timeline();
            m_ws->setTimeline(active);
            if (auto* playback = m_ws->playbackController()) playback->setTimeline(active);
        }
        m_ws->refreshSequenceTabs();
        EditImpact impact;
        impact.selection = affected;
        m_ws->applyEditImpact(impact);
    }

    QPointer<TimelineWorkspace> m_ws;
    ModelDelta m_parent;
    uint64_t m_childId;
    size_t m_index;
    std::unique_ptr<Timeline> m_child;
    bool m_reopen{false};
};

void nestSelection(TimelineWorkspace& ws, const std::vector<ClipRef>& clips, const QString& name)
{
    auto* parent = ws.timeline();
    auto* project = ws.project();
    auto* stack = ws.commandStack();
    if (ws.isDestroying() || !parent || !project || !stack || clips.empty()) return;
    // A timeline-only gesture cannot absorb a structural project command.
    if (stack->editSession() && stack->editSession()->isOpen()) return;
    if (sequenceIndex(*project, parent->id()) >= project->sequenceCount()) return;

    std::unordered_set<uint64_t> selected;
    std::set<size_t> tracks;
    int64_t start = std::numeric_limits<int64_t>::max();
    int64_t end = std::numeric_limits<int64_t>::min();
    for (const auto& ref : clips) {
        auto* track = parent->track(ref.trackIndex);
        if (!track || track->isLocked() || track->isDivider() || track->isCaptionTrack()) return;
        const auto* clip = track->clip(track->findClipIndexById(ref.clipId));
        if (!clip || !selected.insert(ref.clipId).second) return;
        tracks.insert(ref.trackIndex);
        start = std::min(start, clip->timelineIn());
        end = std::max(end, clip->timelineOut());
    }
    // Bind index-only clips before making either snapshot. Splitting existing
    // edges through one new child preserves acyclicity of the validated graph.
    if (start >= end || !project->refreshSequenceReferences()) return;
    const auto transitions = captureTransitionsForNest(*parent, selected);
    auto staged = parent->cloneForSnapshot();
    auto child = std::make_unique<Timeline>();
    child->setName(name.isEmpty() ? project->nextSequenceName() : name.toStdString());
    child->setSettings(parent->settings());
    std::unordered_map<size_t, size_t> trackMap;
    std::unordered_map<uint64_t, uint64_t> clipMap;
    std::vector<size_t> targets;
    for (const auto type : {TrackType::Video, TrackType::Audio}) {
        bool first = true;
        for (const auto index : tracks) {
            const auto* source = parent->track(index);
            if (source->type() != type) continue;
            trackMap[index] = child->trackCount();
            if (type == TrackType::Video) child->addVideoTrack(source->name());
            else child->addAudioTrack(source->name());
            if (first) targets.push_back(index);
            first = false;
        }
    }
    for (const auto& ref : clips) {
        const auto source = staged->track(ref.trackIndex)->removeClipById(ref.clipId);
        if (!source) return;
        auto copy = source->clone();
        copy->setTimelineIn(source->timelineIn() - start);
        clipMap[ref.clipId] = copy->id();
        child->track(trackMap.at(ref.trackIndex))->addClip(std::move(copy));
    }
    addTransitionsInsideNest(*child, transitions, selected, trackMap, clipMap, start);

    uint64_t group = 0;
    for (size_t target : targets) {
        auto wrapper = makeReference(*child, project->sequenceCount(), start, end - start);
        const auto id = wrapper->id();
        if (targets.size() > 1) {
            if (!group) group = id;
            wrapper->setGroupId(group);
        }
        staged->track(target)->addClip(std::move(wrapper));
        addBoundaryTransitionsToNestClip(*staged, transitions, selected, target, id);
    }
    auto command = std::make_unique<NestCommand>(ws, diffSequence(*parent, *staged), std::move(child));
    if (command->insert()) stack->pushWithoutExecute(std::move(command));
}

void dropSequence(TimelineWorkspace& ws, size_t index, int64_t tick, size_t trackIndex,
                  int64_t sourceIn, int64_t sourceOut, int mode)
{
    auto* parent = ws.timeline();
    auto* project = ws.project();
    auto* stack = ws.commandStack();
    if (ws.isDestroying() || !parent || !project || !stack) return;
    if (!project->canNestSequence(sequenceIndex(*project, parent->id()), index)) return;

    const auto& child = *project->sequence(index);
    const bool video = mode != TimelinePanel::DragAudioOnly;
    bool audio = false;
    for (size_t i = 0; i < child.trackCount() && !audio && mode != TimelinePanel::DragVideoOnly; ++i) {
        const auto* track = child.track(i);
        if (track->type() != TrackType::Audio || track->isDivider()) continue;
        for (size_t j = 0; j < track->clipCount(); ++j) {
            const auto* clip = track->clip(j);
            if (clip->isEnabled() && (dynamic_cast<const AudioClip*>(clip) ||
                                      dynamic_cast<const SequenceClip*>(clip))) {
                audio = true;
                break;
            }
        }
    }
    if (!video && !audio) return;

    // Resolve both destinations before changing either. Track pointers in the
    // staged copy survive insertion of a new video track above the audio.
    auto staged = parent->cloneForSnapshot();
    const bool above = trackIndex == SIZE_MAX - 1;
    auto target = [&](TrackType type) -> Track* {
        auto usable = [type](const Track* t) {
            return t && t->type() == type && !t->isDivider() && !t->isCaptionTrack();
        };
        if (usable(staged->track(trackIndex))) return staged->track(trackIndex);
        for (size_t i = 0; i < staged->trackCount(); ++i) {
            auto* t = staged->track(type == TrackType::Audio ? i : staged->trackCount() - 1 - i);
            if (usable(t)) return t;
        }
        return nullptr;
    };
    auto* videoTrack = video && !above ? target(TrackType::Video) : nullptr;
    auto* audioTrack = audio ? target(TrackType::Audio) : nullptr;
    if ((videoTrack && videoTrack->isLocked()) || (audioTrack && audioTrack->isLocked())) return;
    if (video && !videoTrack) {
        if (above) {
            const size_t top = staged->trackCount() && staged->track(0)->isCaptionTrack() ? 1 : 0;
            videoTrack = staged->insertTrack(top, std::make_unique<Track>(TrackType::Video));
        } else {
            videoTrack = staged->addVideoTrack("V1");
        }
    }
    if (audio && !audioTrack) audioTrack = staged->addAudioTrack("A1");

    const bool trimmed = sourceIn >= 0 && sourceOut > sourceIn;
    int64_t duration = trimmed ? sourceOut - sourceIn : child.duration();
    if (duration <= 0) duration = 48000 * 5;
    uint64_t group = 0;
    for (size_t i = 0; i < staged->trackCount(); ++i) {
        auto* track = staged->track(i);
        if (track != videoTrack && track != audioTrack) continue;
        auto clip = makeReference(child, index, tick, duration, trimmed ? sourceIn : 0);
        const auto id = clip->id();
        if (!group) group = id;
        clip->setGroupId(group);
        if (!track->addClip(std::move(clip))) return;
        if (auto overlap = EditOperations::resolveOverlaps(*staged, i, id))
            overlap->execute();
    }

    constexpr auto description = "Add Sequence to Timeline";
    const bool rebuild = staged->trackCount() != parent->trackCount();
    if (auto* edits = stack->editSession()) {
        edits->assignSequence(description, *parent, *staged);
    } else {
        // Standalone workspaces can lack the application's EditSession.
        auto delta = std::make_shared<ModelDelta>(diffSequence(*parent, *staged));
        auto replay = [view = QPointer<TimelineWorkspace>(&ws), delta](DeltaSide side) {
            if (!view || view->isDestroying() || !view->project()) return;
            auto& project = *view->project();
            auto* target = project.sequence(sequenceIndex(project, delta->sequenceId));
            if (!target) return;
            applyDelta(*target, *delta, side);
            if (!project.refreshSequenceReferences()) {
                applyDelta(*target, *delta, side == DeltaSide::After ? DeltaSide::Before : DeltaSide::After);
                return;
            }
            view->markSnapshotDirty(true);
        };
        stack->execute(std::make_unique<LambdaCommand>(description,
            [replay] { replay(DeltaSide::After); }, [replay] { replay(DeltaSide::Before); }));
    }
    EditImpact impact;
    if (rebuild) impact.timeline = TimelineRefresh::Rebuild;
    ws.applyEditImpact(impact);
}

} // namespace

void DropController::wireNestSignals()
{
    if (m_ws->timelinePanel()) {
        connect(m_ws->timelinePanel(), &TimelinePanel::nestSelectedClips,
                this, [this](const std::vector<ClipRef>& clips, const QString& name) {
            nestSelection(*m_ws, clips, name);
        });
        connect(m_ws->timelinePanel(), &TimelinePanel::sequenceDropped,
                this, [this](size_t index, int64_t tick, size_t track,
                             int64_t sourceIn, int64_t sourceOut, int mode) {
            dropSequence(*m_ws, index, tick, track, sourceIn, sourceOut, mode);
        });

        // -- Open nested sequence (from context menu) --------------------
        connect(m_ws->timelinePanel(), &TimelinePanel::openNestedSequence,
                this, [this](size_t sequenceIndex) {
            if (m_ws->isDestroying()) return;
            if (!m_ws->project() || sequenceIndex >= m_ws->project()->sequenceCount()) return;
            auto* mw = qobject_cast<MainWindow*>(m_ws->window());
            if (mw) mw->switchSequence(sequenceIndex);
        });

        // -- Reveal in Project Bin (from clip context menu) --------------
        connect(m_ws->timelinePanel(), &TimelinePanel::revealInProjectBin,
                this, [this](const QString& filePath) {
            if (m_ws->isDestroying()) return;
            if (m_ws->projectBin()) {
                m_ws->projectBin()->revealByPath(filePath);
                // Raise the Project Bin dock so the user sees the selection
                if (auto* dock = m_ws->dockForPanel(QStringLiteral("Project")))  {
                    dock->setVisible(true);
                    dock->raise();
                }
            }
        });
    }
}

} // namespace rt
