/*
 * ShowFraming — how a shot-table script's shots look on the timeline: which
 * look a shot uses, what is behind it, and the settings a script falls back
 * to. Shared by Script Sync (cards, looks) and ComfyPanel (assembly), so the
 * pictures shown while framing match what is assembled.
 */

#pragma once

#include "ai/ShotPipeline.h"
#include "panels/comfy/FramingEditor.h"

#include <QImage>
#include <QSize>

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace rt {

struct ShowShot;

namespace showframing {

/// A WIDE the timeline template keeps centred: the first one, INTRO's last
/// one, and the show's last shot. The others stand to the side.
[[nodiscard]] std::set<int> centeredWides(const std::vector<ShowShot>& shots);
[[nodiscard]] bool isCentredWide(const std::vector<ShowShot>& shots, int index);
[[nodiscard]] DirectShotType directTypeOf(const std::vector<ShowShot>& shots, int index,
                                          const ShowPipelineState& state);

/// Native picture size of a video (opens the file); 3840x2160 if unreadable.
[[nodiscard]] QSize probeVideoSize(const std::string& path);

/// The show's background as it sits behind a shot of this kind.
[[nodiscard]] FramingEditor::Backdrop backdropFor(const ShowPipelineState& state, bool closeUp,
                                                  const std::string& recording, QSize recordingSize,
                                                  const QImage& background);

/// Looks last used in any script (application settings). Saving nullopt
/// goes back to the built-in ones.
void loadLastUsedLooks();
void saveLastUsedLooks(const std::optional<DirectFraming>& looks);

/// `state` with its empty fields filled from a local
/// dev_defaults/comfy/comfy_defaults.json; nullopt when there is none.
[[nodiscard]] std::optional<ShowPipelineState> withLocalDefaults(const ShowPipelineState& state);
/// A file named in that json under `key`, if it exists; else empty.
[[nodiscard]] std::string localDefaultPath(const char* key);

} // namespace showframing
} // namespace rt
