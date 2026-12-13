/*
 * SequenceClip — Nested sequence clip.
 *
 * References another sequence (Timeline) by its session ID. The project
 * maintains the corresponding index for the v48 file format.
 * When rendered, the inner sequence is composited and used as a single
 * video layer in the parent timeline.
 */

#pragma once

#include "timeline/Clip.h"

namespace rt {

class SequenceClip : public Clip
{
public:
    SequenceClip();
    ~SequenceClip() override = default;

    /// Zero denotes an index-only reference, e.g. before file load completes.
    [[nodiscard]] uint64_t sequenceId() const noexcept { return m_sequenceId; }
    [[nodiscard]] size_t sequenceIndex() const noexcept { return m_sequenceIndex; }
    void setSequenceIndex(size_t idx) noexcept { setSequenceReference(idx, 0); }
    void setSequenceReference(size_t index, uint64_t id) noexcept
    {
        m_sequenceIndex = index;
        m_sequenceId = id;
    }

    /// Display name of the nested sequence (informational, not authoritative).
    [[nodiscard]] const std::string& sequenceName() const noexcept { return m_sequenceName; }
    void setSequenceName(const std::string& name) { m_sequenceName = name; }
protected:

    [[nodiscard]] std::unique_ptr<Clip> createEmpty() const override;

    void copyOwnStateFrom(const Clip& src, CloneMode mode) override;
public:

private:
    uint64_t    m_sequenceId{0};
    size_t      m_sequenceIndex{0};
    std::string m_sequenceName;
};

} // namespace rt
