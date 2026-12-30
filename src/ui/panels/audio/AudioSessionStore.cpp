#include "panels/audio/AudioSessionStore.h"

#include <atomic>
#include <utility>

namespace rt {
namespace {

// Only word text and source times survive the v8 writer. Segment boundaries,
// status, language and per-run diagnostics do not participate in dirty checks.
struct WordCursor {
    const TranscriptionResult* result;
    size_t segment{};
    size_t word{};

    const WordSegment* next()
    {
        while (result && segment < result->segments.size()) {
            const auto& words = result->segments[segment].words;
            if (word < words.size()) return &words[word++];
            ++segment;
            word = 0;
        }
        return nullptr;
    }
};
} // namespace

uint64_t ScriptSession::nextIdentity() noexcept
{
    static std::atomic_uint64_t next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

bool AudioSessionFields::operator==(const AudioSessionFields& other) const
{
    if (audioPaths != other.audioPaths || audioPath != other.audioPath ||
        scriptLoaded != other.scriptLoaded || audioImported != other.audioImported ||
        transcriptionDone != other.transcriptionDone || syncDone != other.syncDone ||
        displayName != other.displayName || sourceUrl != other.sourceUrl ||
        rawContent != other.rawContent || lineAudioFile != other.lineAudioFile ||
        shotOverrides != other.shotOverrides || clips != other.clips) return false;

    for (size_t i = 0; i < audioPaths.size(); ++i) {
        auto cursor = [i](const auto& results) {
            return WordCursor{i < results.size() ? &results[i] : nullptr};
        };
        auto a = cursor(allTranscriptionResults);
        auto b = cursor(other.allTranscriptionResults);
        while (const auto* left = a.next()) {
            const auto* right = b.next();
            if (!right || left->start != right->start || left->end != right->end ||
                left->word != right->word) return false;
        }
        if (b.next()) return false;
    }
    return true;
}

const ScriptSession& AudioSessionStore::current() const noexcept
{
    const auto it = sessions.find(activeKey);
    return it == sessions.end() ? scratch : it->second;
}

ScriptSession& AudioSessionStore::edit(const std::string& key)
{
    const auto it = sessions.find(key);
    auto& s = it == sessions.end() ? scratch : it->second;
    static const std::string emptyKey;
    auto [entry, first] = m_edits.try_emplace(it == sessions.end() ? emptyKey : key);
    if (first) entry->second.before.emplace(s);
    entry->second.pending = true;
    return s;
}

ScriptSession& AudioSessionStore::add(const std::string& key, ScriptSession session)
{
    m_edits[key].pending = true;
    return sessions.try_emplace(key, std::move(session)).first->second;
}

void AudioSessionStore::remove(const std::string& key)
{
    if (sessions.contains(key)) {
        edit(key);
        auto& entry = m_edits.at(key);
        entry.removedOriginal = entry.before.has_value();
        sessions.erase(key);
    }
}

ShowPipelineState& AudioSessionStore::writablePipeline(const std::string& key) noexcept
{
    auto it = sessions.find(key);
    auto& s = it == sessions.end() ? scratch : it->second;
    m_watchPipelines = true;
    s.pipelineExposed = true;
    return s.pipeline;
}

uint64_t AudioSessionStore::revision() const
{
    bool edited = false;
    bool dirty = !m_baselineValid;
    for (auto& [key, entry] : m_edits) {
        if (entry.pending) {
            const auto it = sessions.find(key);
            const auto* current = key.empty() ? &scratch :
                it == sessions.end() ? nullptr : &it->second;
            entry.changed = current ? (entry.removedOriginal || !entry.before || *entry.before != *current)
                                    : entry.before.has_value();
            entry.pending = false;
            edited = true;
        }
        dirty |= entry.changed;
    }

    if (m_watchPipelines) {
        static const ShowPipelineState empty;
        auto check = [&](const ScriptSession& s) {
            if (!s.pipelineExposed) return;
            const auto& saved = s.savedPipeline ? *s.savedPipeline : empty;
            const auto& previous = s.observedPipeline ? *s.observedPipeline : saved;
            if (previous != s.pipeline) {
                edited = true;
                if (s.pipeline == saved) s.observedPipeline.reset();
                else s.observedPipeline = s.pipeline;
            }
            dirty |= s.observedPipeline.has_value();
        };
        check(scratch);
        for (const auto& [key, s] : sessions) check(s);
    }
    if (!dirty) m_revision = m_savedRevision;
    else if (edited) m_revision = ++m_serial;
    return m_revision;
}

void AudioSessionStore::invalidateSavedRevision() noexcept
{
    // A write finished with a different revision. The stored bytes cannot
    // safely be reused even if the editor returns to the previous baseline.
    m_baselineValid = false;
    m_revision = ++m_serial;
}

void AudioSessionStore::markSaved()
{
    m_savedRevision = m_revision = revision();
    m_baselineValid = true;
    m_edits.clear();
    m_watchPipelines = false;
    auto capture = [this](ScriptSession& s) {
        if (s.pipeline == ShowPipelineState{}) s.savedPipeline.reset();
        else s.savedPipeline = s.pipeline;
        s.observedPipeline.reset();
        m_watchPipelines |= s.pipelineExposed;
    };
    capture(scratch);
    for (auto& [key, s] : sessions) capture(s);
}

void AudioSessionStore::install(DecodedAudioSync&& decoded)
{
    sessions = std::move(decoded.sessions);
    activeKey = std::move(decoded.activeKey);
    scratch = std::move(decoded.scratch);
    m_edits.clear();
    m_savedRevision = m_revision = ++m_serial;
    markSaved();
}

} // namespace rt
