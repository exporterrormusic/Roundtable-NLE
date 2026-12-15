/*
 * MarkerCommands — implementation of the marker undo/redo command.
 */

#include "command/commands/MarkerCommands.h"
#include "timeline/Timeline.h"

namespace rt {

// ─── AddMarkerCommand ────────────────────────────────────────────────────────

AddMarkerCommand::AddMarkerCommand(Timeline* timeline, int64_t time,
                                   const std::string& label, uint32_t color)
    : m_timeline(timeline)
{
    m_marker.time  = time;
    m_marker.label = label;
    m_marker.color = color;
}

void AddMarkerCommand::execute()
{
    m_timeline->addMarker(m_marker.time, m_marker.label, m_marker.color);
}

void AddMarkerCommand::undo()
{
    // Find the marker we added by matching time
    const auto& markers = m_timeline->markers();
    for (size_t i = 0; i < markers.size(); ++i) {
        if (markers[i].time == m_marker.time && markers[i].label == m_marker.label) {
            m_timeline->removeMarker(i);
            return;
        }
    }
}

std::string AddMarkerCommand::description() const
{
    return "Add Marker";
}

} // namespace rt
