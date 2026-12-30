#pragma once

#include "ai/ScriptMatcher.h"
#include "ai/ShotPipeline.h"
#include "ai/Transcriber.h"
#include "audiosync/SyncClip.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace rt {

// Only these fields and the separately editable pipeline are written to v8.
// Decoded samples, parsed scripts, selection and job status are not edits.
struct AudioSessionFields {
    std::vector<SyncClip> clips;
    std::string audioPath;
    std::vector<std::string> audioPaths;
    bool scriptLoaded{false};
    bool audioImported{false};
    bool transcriptionDone{false};
    bool syncDone{false};
    std::string displayName;
    std::string sourceUrl;
    std::string rawContent;
    std::unordered_map<int, std::string> lineAudioFile;
    std::vector<TranscriptionResult> allTranscriptionResults;
    std::unordered_map<std::string, std::string> shotOverrides;

    bool operator==(const AudioSessionFields& other) const;
};

struct ScriptSession : AudioSessionFields {
    // Runtime only. A URL can be reused after deletion or script replacement.
    static uint64_t nextIdentity() noexcept;
    uint64_t identity{nextIdentity()};
    ShowPipelineState pipeline;
    // Undo commands follow relinks without bringing back stale path keys.
    std::unordered_map<std::string, std::shared_ptr<std::string>> framingPaths;
    std::unique_ptr<Script> script;
    mutable std::unordered_map<std::string, AudioSampleData> audioSamples;

    // ShowSession permits callers to retain a writable pipeline reference.
    // Watch that small portion even across a manual save.
    bool pipelineExposed{false};
    std::optional<ShowPipelineState> savedPipeline;
    mutable std::optional<ShowPipelineState> observedPipeline;
};

struct DecodedAudioSync {
    std::unordered_map<std::string, ScriptSession> sessions;
    std::string activeKey;
    ScriptSession scratch;
};

// Project-owned and confined to the editing thread. Standalone panels use
// their own store until a project is bound. No callbacks into Qt or a panel.
class AudioSessionStore {
public:
    [[nodiscard]] const ScriptSession& current() const noexcept;
    [[nodiscard]] uint64_t revision() const;
    [[nodiscard]] bool hasUnsavedChanges() const { return revision() != m_savedRevision; }
    [[nodiscard]] std::vector<uint8_t> serializeToBlob() const;
    void install(DecodedAudioSync&& decoded);
    void markSaved();
    void invalidateSavedRevision() noexcept;

private:
    friend class AudioSync;
    friend struct AudioSyncTestAccess;
    std::unordered_map<std::string, ScriptSession> sessions;
    std::string activeKey;
    ScriptSession scratch;
    ScriptSession& edit(const std::string& key);
    ScriptSession& add(const std::string& key, ScriptSession session);
    void remove(const std::string& key);
    ShowPipelineState& writablePipeline() noexcept { return writablePipeline(activeKey); }
    ShowPipelineState& writablePipeline(const std::string& key) noexcept;

    struct Checkpoint {
        std::optional<AudioSessionFields> before; // empty for a newly added script
        bool removedOriginal{false};
        bool pending{true};
        bool changed{false};
    };
    // Snapshot only the first time an individual session is edited after Save.
    mutable std::unordered_map<std::string, Checkpoint> m_edits;
    mutable uint64_t m_serial{1};
    mutable uint64_t m_revision{1};
    uint64_t m_savedRevision{1};
    bool m_baselineValid{true};
    bool m_watchPipelines{false};
};

} // namespace rt
