#pragma once

#include "project/Project.h"
#include "timeline/SequenceClip.h"
#include "timeline/Timeline.h"

namespace rt {

// A clipboard item or a delta may outlive the original sequence order.
// Check the prospective edge before changing any track or moving clips.
inline bool canPlaceSequence(const Timeline& parent, const SequenceClip& clip)
{
    const auto* project = parent.owningProject();
    if (!project) return false;
    const size_t child = project->resolveSequenceIndex(clip);
    for (size_t i = 0; i < project->sequenceCount(); ++i)
        if (project->sequence(i) == &parent) return project->canNestSequence(i, child);
    return false;
}

inline bool bindSequenceReference(const Project& project, SequenceClip& clip)
{
    const auto index = project.resolveSequenceIndex(clip);
    const auto* target = project.sequence(index);
    if (!target) return false;
    clip.setSequenceReference(index, target->id());
    return true;
}

} // namespace rt
