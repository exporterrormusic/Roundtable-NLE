/*
 * MarkerCommands — undo/redo command for adding a timeline marker.
 */

#pragma once

#include <cstdint>
#include <string>

#include "command/Command.h"
#include "timeline/Marker.h"

namespace rt {

class Timeline;

// ── Command type IDs for markers ────────────────────────────────────────────
// Extends CommandTypeId enum range (markers = 500+)
enum class MarkerCommandTypeId : int
{
    AddMarker    = 500,
};

// ─────────────────────────────────────────────────────────────────────────────
// AddMarkerCommand — adds a marker to the timeline
// ─────────────────────────────────────────────────────────────────────────────
class AddMarkerCommand : public Command
{
public:
    AddMarkerCommand(Timeline* timeline, int64_t time,
                     const std::string& label, uint32_t color = 0xFF4444FF);

    void execute() override;
    void undo() override;
    [[nodiscard]] std::string description() const override;
    [[nodiscard]] int typeId() const override {
        return static_cast<int>(MarkerCommandTypeId::AddMarker);
    }

private:
    Timeline*   m_timeline;
    Marker      m_marker;
};

} // namespace rt
