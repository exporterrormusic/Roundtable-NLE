/*
 * Project.cpp — Top-level project container implementation.
 * Step 5: Project Serialization
 */

#include "project/Project.h"
#include "project/AssetDatabase.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/SequenceClip.h"
#include "command/CommandStack.h"

#include <spdlog/spdlog.h>
#include <algorithm>
#include <unordered_map>

namespace rt {

namespace {

// Build an edit plan without touching the live clips. Keep both video and
// audio edges, including parallel links and those on hidden/locked tracks.
struct SequenceGraph {
    struct Link {
        SequenceClip* clip;
        size_t child;
        uint64_t childId;
    };
    std::vector<Link> links;
    std::vector<std::vector<size_t>> children;
    std::vector<size_t> incoming;

    using Sequences = std::vector<std::unique_ptr<Timeline>>;

    // For insertion, resolve index-only references in the original ordering.
    // The candidate occupies the final slot until commit, regardless of where
    // it will be inserted. Only the file writer requests snapshot overrides.
    bool collect(const Sequences& sequences, Timeline* candidate = nullptr,
                 Sequences* overrides = nullptr)
    {
        const size_t count = sequences.size() + (candidate ? 1 : 0);
        auto at = [&](size_t i) { return i < sequences.size() ? sequences[i].get() : candidate; };
        std::unordered_map<uint64_t, size_t> indices;
        indices.reserve(count);
        for (size_t i = 0; i < count; ++i)
            if (!indices.emplace(at(i)->id(), i).second) return false;

        children.resize(count);
        incoming.resize(count);
        for (size_t parent = 0; parent < count; ++parent) {
            auto* timeline = at(parent);
            for (size_t t = 0; t < timeline->trackCount(); ++t) {
                auto* track = timeline->track(t);
                for (size_t c = 0; c < track->clipCount(); ++c) {
                    auto* clip = track->clip(c);
                    if (clip->clipType() != ClipType::Sequence) continue;
                    auto* link = static_cast<SequenceClip*>(clip);
                    size_t child = link->sequenceIndex();
                    if (link->sequenceId()) {
                        const auto it = indices.find(link->sequenceId());
                        if (it == indices.end()) return false;
                        child = it->second;
                    }
                    if (child >= count || child == parent) return false;
                    children[parent].push_back(child);
                    ++incoming[child];
                    links.push_back({link, child, at(child)->id()});

                    // An older undo snapshot can have a valid ID with an old
                    // index. Write the right index without changing the live
                    // document, even when a later part of the save fails.
                    if (overrides && child != link->sequenceIndex()) {
                        if (overrides->empty()) overrides->resize(count);
                        auto& copy = (*overrides)[parent];
                        if (!copy) copy = timeline->cloneForSnapshot();
                        auto* nested = static_cast<SequenceClip*>(copy->track(t)->clip(c));
                        nested->setSequenceReference(child, at(child)->id());
                    }
                }
            }
        }
        return true;
    }

    // Topological traversal also handles very deep untrusted files without
    // recursing on the process stack.
    bool acyclic() const
    {
        auto remaining = incoming;
        std::vector<size_t> ready;
        ready.reserve(remaining.size());
        for (size_t i = 0; i < remaining.size(); ++i)
            if (!remaining[i]) ready.push_back(i);
        for (size_t i = 0; i < ready.size(); ++i) {
            for (size_t child : children[ready[i]])
                if (--remaining[child] == 0) ready.push_back(child);
        }
        return ready.size() == remaining.size();
    }

    template<class Remap>
    void bind(Remap remap) const
    {
        for (const auto& link : links)
            link.clip->setSequenceReference(remap(link.child), link.childId);
    }
};

} // namespace

Project::Project()
    : m_assets(std::make_unique<AssetDatabase>())
    , m_commands(std::make_unique<CommandStack>())
{
    // Create a default sequence
    m_sequences.push_back(std::make_unique<Timeline>());
    m_sequences.front()->setOwningProject(this);

    bindCommandHistory();
}

Project::~Project() = default;

void Project::bindCommandHistory()
{
    if (!m_commands) return;
    // Keep dirty tracking independent of the History panel's refresh
    // callback. A moved stack still carries its original owner's listener.
    if (m_dirtyListenerId)
        m_commands->removeHistoryListener(m_dirtyListenerId);
    m_dirtyListenerId = m_commands->addHistoryListener([this](CommandStack::HistoryEvent event) {
        if (event != CommandStack::HistoryEvent::Cleared && !m_commands->audioSessionChange())
            setModified();
    });
}

Project::Project(Project&& o) noexcept
    : m_name(std::move(o.m_name))
    , m_show(std::move(o.m_show))
    , m_filePath(std::move(o.m_filePath))
    , m_modified(o.m_modified.load(std::memory_order_relaxed))
    , m_formatVersion(o.m_formatVersion)
    , m_settings(std::move(o.m_settings))
    , m_sequences(std::move(o.m_sequences))
    , m_sequenceRevision(o.m_sequenceRevision)
    , m_activeSequence(o.m_activeSequence)
    , m_openSequenceIndices(std::move(o.m_openSequenceIndices))
    , m_assets(std::move(o.m_assets))
    , m_audioSessions(std::move(o.m_audioSessions))
    , m_commands(std::move(o.m_commands))
    , m_dirtyListenerId(o.m_dirtyListenerId)
    , m_binFiles(std::move(o.m_binFiles))
    , m_binFolders(std::move(o.m_binFolders))
    , m_binItems(std::move(o.m_binItems))
    , m_sourceMarkers(std::move(o.m_sourceMarkers))
    , m_audioSyncBlob(std::move(o.m_audioSyncBlob))
{
    for (auto& seq : m_sequences) seq->setOwningProject(this);
    bindCommandHistory();
}

Project& Project::operator=(Project&& o) noexcept
{
    if (this != &o) {
        m_name            = std::move(o.m_name);
        m_show            = std::move(o.m_show);
        m_filePath        = std::move(o.m_filePath);
        m_modified.store(o.m_modified.load(std::memory_order_relaxed), std::memory_order_relaxed);
        m_formatVersion   = o.m_formatVersion;
        m_settings        = std::move(o.m_settings);
        m_sequences       = std::move(o.m_sequences);
        ++m_sequenceRevision;
        for (auto& seq : m_sequences) seq->setOwningProject(this);
        m_activeSequence  = o.m_activeSequence;
        m_openSequenceIndices = std::move(o.m_openSequenceIndices);
        m_assets          = std::move(o.m_assets);
        m_commands        = std::move(o.m_commands);
        m_audioSessions   = std::move(o.m_audioSessions);
        m_dirtyListenerId = o.m_dirtyListenerId;
        m_binFiles        = std::move(o.m_binFiles);
        m_binFolders      = std::move(o.m_binFolders);
        m_binItems        = std::move(o.m_binItems);
        m_sourceMarkers   = std::move(o.m_sourceMarkers);
        m_audioSyncBlob   = std::move(o.m_audioSyncBlob);
        bindCommandHistory();
    }
    return *this;
}

// ── Clip markers ────────────────────────────────────────────────────────────

namespace {
bool sameMediaFile(const std::filesystem::path& a, const std::filesystem::path& b)
{
    return a.lexically_normal() == b.lexically_normal();
}
} // namespace

std::vector<Marker> Project::sourceMarkersFor(const std::filesystem::path& media) const
{
    for (const auto& entry : m_sourceMarkers)
        if (sameMediaFile(entry.path, media))
            return entry.markers;
    return {};
}

void Project::setSourceMarkersFor(const std::filesystem::path& media, std::vector<Marker> markers)
{
    std::stable_sort(markers.begin(), markers.end());
    auto it = std::find_if(m_sourceMarkers.begin(), m_sourceMarkers.end(),
                           [&](const SourceMarkers& e) { return sameMediaFile(e.path, media); });
    if (markers.empty()) {
        if (it != m_sourceMarkers.end()) m_sourceMarkers.erase(it);
        return;
    }
    if (it != m_sourceMarkers.end())
        it->markers = std::move(markers);
    else
        m_sourceMarkers.push_back({media, std::move(markers)});
}

// ── Sequence accessors ──────────────────────────────────────────────────────

Timeline* Project::timeline() noexcept
{
    if (m_activeSequence < m_sequences.size())
        return m_sequences[m_activeSequence].get();
    if (!m_sequences.empty())
        return m_sequences[0].get();
    return nullptr;
}

const Timeline* Project::timeline() const noexcept
{
    if (m_activeSequence < m_sequences.size())
        return m_sequences[m_activeSequence].get();
    if (!m_sequences.empty())
        return m_sequences[0].get();
    return nullptr;
}

Timeline* Project::sequence(size_t index) noexcept
{
    return index < m_sequences.size() ? m_sequences[index].get() : nullptr;
}

const Timeline* Project::sequence(size_t index) const noexcept
{
    return index < m_sequences.size() ? m_sequences[index].get() : nullptr;
}

Timeline* Project::setActiveSequence(size_t index)
{
    if (index < m_sequences.size()) {
        m_activeSequence = index;
        spdlog::info("Project: switched to sequence {} '{}'",
                     index, m_sequences[index]->name());
        return m_sequences[index].get();
    }
    return timeline();
}

const Settings& Project::settings() const noexcept
{
    if (const Timeline* tl = timeline())
        return tl->settings();
    return m_settings;
}

Settings& Project::settings() noexcept
{
    if (Timeline* tl = timeline())
        return tl->settings();
    return m_settings;
}

size_t Project::resolveSequenceIndex(const SequenceClip& clip) const
{
    const size_t cached = clip.sequenceIndex();
    if (!clip.sequenceId()) return std::min(cached, sequenceCount());
    if (cached < sequenceCount() && sequence(cached)->id() == clip.sequenceId())
        return cached;
    for (size_t i = 0; i < sequenceCount(); ++i)
        if (sequence(i)->id() == clip.sequenceId()) return i;
    return sequenceCount();
}

bool Project::canNestSequence(size_t parent, size_t child) const
{
    if (parent >= sequenceCount() || child >= sequenceCount() || parent == child)
        return false;
    SequenceGraph graph;
    if (!graph.collect(m_sequences)) return false;
    graph.children[parent].push_back(child);
    ++graph.incoming[child];
    return graph.acyclic();
}

bool Project::canRemoveSequence(size_t index) const
{
    SequenceGraph graph;
    return index < sequenceCount() && graph.collect(m_sequences) &&
           !graph.incoming[index] && graph.acyclic();
}

bool Project::refreshSequenceReferences()
{
    SequenceGraph graph;
    if (!graph.collect(m_sequences) || !graph.acyclic()) return false;
    graph.bind([](size_t child) { return child; });
    for (auto& seq : m_sequences) seq->setOwningProject(this);
    return true;
}

bool Project::prepareSequenceWrite(std::vector<std::unique_ptr<Timeline>>& overrides) const
{
    SequenceGraph graph;
    return graph.collect(m_sequences, nullptr, &overrides) && graph.acyclic();
}

Timeline* Project::appendSequenceForLoad()
{
    auto seq = std::make_unique<Timeline>();
    seq->setSettings(m_settings);
    seq->setOwningProject(this);
    m_sequences.push_back(std::move(seq));
    ++m_sequenceRevision;
    return m_sequences.back().get();
}

Timeline* Project::addSequence(const std::string& name)
{
    auto tl = std::make_unique<Timeline>();
    tl->setName(name.empty() ? nextSequenceName() : name);
    tl->setSettings(m_settings);
    tl->addVideoTrack("Video 1");
    tl->addAudioTrack("Audio 1");
    return addSequence(std::move(tl));
}

Timeline* Project::addSequence(std::unique_ptr<Timeline>&& seq)
{
    return insertSequence(sequenceCount(), std::move(seq)) ? m_sequences.back().get() : nullptr;
}

Timeline* Project::duplicateSequence(size_t srcIndex)
{
    if (srcIndex >= sequenceCount()) return nullptr;
    const auto* src = sequence(srcIndex);
    auto dup = src->clone();
    dup->setName(src->name() + " Copy");
    return addSequence(std::move(dup));
}

bool Project::removeSequence(size_t index)
{
    if (sequenceCount() > 1) return extractSequence(index) != nullptr;
    if (!canRemoveSequence(index)) return false;

    // Direct removal always leaves a usable project. Undoable deletion can
    // insert its own placeholder first, then extract the original object.
    auto empty = std::make_unique<Timeline>();
    empty->setName(nextSequenceName());
    empty->setSettings(m_settings);
    empty->setOwningProject(this);
    m_sequences[0]->setOwningProject(nullptr);
    m_sequences[0] = std::move(empty);
    ++m_sequenceRevision;
    m_activeSequence = 0;
    m_openSequenceIndices = {0};
    m_modified = true;
    return true;
}

std::unique_ptr<Timeline> Project::extractSequence(size_t index)
{
    if (sequenceCount() <= 1 || index >= sequenceCount()) return nullptr;
    SequenceGraph graph;
    if (!graph.collect(m_sequences) || graph.incoming[index] || !graph.acyclic())
        return nullptr;

    std::vector<size_t> open;
    open.reserve(m_openSequenceIndices.size());
    for (size_t tab : m_openSequenceIndices)
        if (tab != index) open.push_back(tab - (tab > index));

    size_t active = m_activeSequence - (m_activeSequence > index);
    if (m_activeSequence == index) {
        if (open.empty()) {
            active = std::min(index, sequenceCount() - 2);
        } else {
            const auto next = std::lower_bound(open.begin(), open.end(), index);
            active = next != open.end() ? *next : open.back();
        }
    }
    if (open.empty()) open.push_back(active);

    auto seq = std::move(m_sequences[index]);
    m_sequences.erase(m_sequences.begin() + static_cast<ptrdiff_t>(index));
    seq->setOwningProject(nullptr);
    // Bind the extracted timeline's outgoing links too. Its eventual undo
    // may follow edits that reorder the remaining sequences again.
    graph.bind([index](size_t child) { return child - (child > index); });
    m_activeSequence = active;
    m_openSequenceIndices = std::move(open);
    ++m_sequenceRevision;
    m_modified = true;
    return seq;
}

bool Project::insertSequence(size_t index, std::unique_ptr<Timeline>&& seq)
{
    if (!seq) return false;
    const size_t oldCount = sequenceCount();
    index = std::min(index, oldCount);
    SequenceGraph graph;
    if (!graph.collect(m_sequences, seq.get()) || !graph.acyclic()) return false;

    m_sequences.insert(m_sequences.begin() + static_cast<ptrdiff_t>(index), std::move(seq));
    m_sequences[index]->setOwningProject(this);
    graph.bind([index, oldCount](size_t child) {
        return child == oldCount ? index : child + (child >= index);
    });
    for (auto& tab : m_openSequenceIndices)
        if (tab >= index) ++tab;
    if (m_activeSequence >= index && oldCount) ++m_activeSequence;
    ++m_sequenceRevision;
    m_modified = true;
    return true;
}

void Project::setOpenSequenceIndices(std::vector<size_t> indices)
{
    std::erase_if(indices, [this](size_t index) {
        return index >= m_sequences.size();
    });
    std::sort(indices.begin(), indices.end());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());

    if (indices.empty() && !m_sequences.empty()) {
        const size_t fallback = m_activeSequence < m_sequences.size()
                              ? m_activeSequence : 0;
        indices.push_back(fallback);
    }

    if (indices != m_openSequenceIndices) {
        m_openSequenceIndices = std::move(indices);
        m_modified.store(true, std::memory_order_relaxed);
    }
}

std::string Project::nextSequenceName() const
{
    int maxNum = 0;
    for (const auto& seq : m_sequences) {
        const auto& n = seq->name();
        if (n.rfind("Sequence ", 0) == 0) {
            try {
                int num = std::stoi(n.substr(9));
                maxNum = std::max(maxNum, num);
            } catch (...) {}
        }
    }
    return "Sequence " + std::to_string(maxNum + 1);
}

std::unique_ptr<Project> Project::createNew(const std::string& name)
{
    auto project = std::make_unique<Project>();
    project->setName(name);

    // The default constructor already creates a default sequence.
    // Add default tracks to it.
    project->timeline()->setName("Sequence 1");
    project->timeline()->addVideoTrack("Video 1");
    project->timeline()->addAudioTrack("Audio 1");

    project->setModified(false);
    spdlog::info("Created new project '{}'", name);
    return project;
}

} // namespace rt

