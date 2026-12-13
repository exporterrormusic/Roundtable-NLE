/*
 * ProjectSerializer — .rtp project files.
 *
 * File format:
 *   [Header]    Magic(8) + FormatVersion(4) + SectionCount(4) + Reserved(16)
 *   [Sections]  Each: TypeTag(4) + DataSize(4) + Data(N), little-endian
 *
 * Since v48 each section's data is a field-tagged record whose meaning is
 * defined once, by schema tables (schema/Schema.h; clips in
 * schema/ClipSchemas.cpp, the rest in schema/LeafSchemas.cpp and
 * ProjectSerializer.cpp). Saving something new is one schema line; it does
 * not change the version. Sections written by v48:
 *   0x01 Settings      the project's default sequence settings (first, so
 *                      readMetadata finds it in the first few KB)
 *   0x0D ProjectMeta   name, show
 *   0x0A Sequences     active index + every sequence (settings, tracks with
 *                      clips and transitions, markers)
 *   0x06 Assets   0x0B BinState   0x0C AudioSync (opaque blob)
 *   0x0E WorkspaceState (open sequence tabs)
 *
 * Files up to v47 are positional (every field in a fixed order) and load
 * through the frozen ProjectSerializerLegacy.cpp; they are saved as v48.
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>
#include <string>

namespace rt {

class Project;
struct ProjectSaveState;
namespace record { class FieldLog; }

class ProjectSerializer
{
public:
    ProjectSerializer() = default;
    ~ProjectSerializer() = default;

    // ── Save / Load ─────────────────────────────────────────────────────
    /// Save a project to a .rtp binary file.
    /// Returns true on success.
    [[nodiscard]] bool save(const Project& project, const std::filesystem::path& path) const;

    /// Initial project creation must never replace another project.
    [[nodiscard]] bool saveNew(const Project& project, const std::filesystem::path& path) const
    {
        std::string error;
        return saveImpl(project, path, nullptr, false, error);
    }

    /// Write proposed UI values without mutating project. With overwrite=false
    /// the destination must be absent at the instant the save is committed.
    /// On failure, error describes the failed operation.
    [[nodiscard]] bool saveWithState(const Project& project, const std::filesystem::path& path,
                                     const ProjectSaveState& state, bool overwrite,
                                     std::string& error) const;

    /// Capture on the project owner's thread. The result owns all data needed
    /// by saveSnapshot, even if the live session is edited or closed meanwhile.
    [[nodiscard]] std::vector<uint8_t> serializeWithState(const Project& project,
                                                          const ProjectSaveState& state) const
    {
        return serializeImpl(project, &state, nullptr);
    }

    /// Publish captured project bytes without replacing any existing snapshot.
    [[nodiscard]] static bool saveSnapshot(const std::vector<uint8_t>& bytes,
                                           const std::filesystem::path& path, std::string& error);

    /// Load a project from a .rtp binary file.
    /// Returns nullptr on failure.
    [[nodiscard]] std::unique_ptr<Project> load(const std::filesystem::path& path) const;

    // ── In-memory round-trip (for testing) ──────────────────────────────
    /// Serialize to a byte buffer.
    [[nodiscard]] std::vector<uint8_t> serialize(const Project& project) const;
    /// Same, telling `log` every record field written (the format tests'
    /// coverage check).
    [[nodiscard]] std::vector<uint8_t> serialize(const Project& project,
                                                 record::FieldLog* log) const;

    /// Deserialize from a byte buffer.
    [[nodiscard]] std::unique_ptr<Project> deserialize(const std::vector<uint8_t>& data) const;

    // ── Lightweight metadata read (no full deserialization) ────────────
    struct Metadata {
        uint32_t    resW{1920};
        uint32_t    resH{1080};
        double      fps{30.0};
        std::string name;
    };

    /// Read only the Settings + Timeline-name sections from a .rtp
    /// file.  Much faster than load() — ideal for project list display.
    [[nodiscard]] static bool readMetadata(const std::filesystem::path& path, Metadata& out);

    /// Read just the project's associated show (Section_ProjectMeta) without
    /// deserializing the project. Returns "" if unset or unreadable. Scans
    /// section headers only, so it stays cheap even for large project files.
    [[nodiscard]] static std::string readProjectShow(const std::filesystem::path& path);

    // ── Format info ─────────────────────────────────────────────────────
    static constexpr uint8_t  MAGIC[8] = {'R','N','D','T','B','L','v','2'};
    /// Bump ONLY when the meaning of saved data changes and old files need
    /// converting after load (as v45/v46 did) — never to add a field.
    static constexpr uint32_t FORMAT_VERSION = 48;  // v48 = field-tagged records (schema tables)
    static constexpr uint32_t LAST_POSITIONAL_VERSION = 47;
                                                    // v47 = mask "unassigned" flag (Premiere 26 Unassigned Masks)
                                                    // v46 = clips on the canonical frame grid (one-time align of older files)
                                                    // v45 = Premiere vignette (Amount sign, Roundness -100..100)
                                                    // v44 = clip A/V linkId
                                                    // v43 = open sequence-tab workspace state
                                                    // v42 = caption transcription confidence
                                                    // v40 = complete rich-text appearance, typography, and paragraph runs
                                                    // v39 = leading overrides in rich-text runs
                                                    // v38 = caps/tracking/baseline overrides in rich-text runs
                                                    // v37 = character-level rich-text style runs for captions
                                                    // v36 = character-level rich-text style runs for graphic text
                                                    // v35 = keyframeable transform motion-blur shutter angle
                                                    // v34 = authoritative video dimensions/rotation for safe legacy-mask migration
                                                    // v33 = mask coordinate space + stable mask IDs
                                                    // v32 = per-clip time interpolation (sampling / blending / optical flow)
                                                    // v31 = caption burn-in style (bold toggle / outline / speaker label)
                                                    // v30 = Premiere-parity masks: keyframeable mask scalars (feather/opacity/expansion), Mask Path keyframes, per-EFFECT masks
                                                    // v29 = per-clip AudioSync export back-link (syncLine) for non-destructive incremental re-export
                                                    // v28 = TierListClip (ranking board: grid + entry pool + timed POPUP/DROP/Reorder events)
                                                    // v27 = per-clip audio stream index (multi-stream media: multicam / scratch+lav / OBS multi-track)
                                                    // v26 = PngPuppetClip (Veadotube-style 4-image PNG puppet character) type-specific fields
                                                    // v25 = per-sequence Settings (resolution/fps/colour/audio independent per sequence)
                                                    // v24 = persist beat-reactive effect onset times + audio source id
                                                    // v23 = persist Project.show (per-show default shots)
                                                    // v22 = persist AudioClip audiofx chain (ParametricEQ / Dynamics)
                                                    // v21 = persist Track.isCaptionTrack (subtitle track pinned on top) + CaptionClip type-specific fields
                                                    // v20 = persist Track.isPermanentDivider so user-added dividers don't get hijacked when whoever sits at the V/A boundary is greedily promoted
                                                    // v19 = clip anchorX/anchorY tracks (rotation/scale pivot)
                                                    // v18 = persist Track.isDivider flag (V/A separator)
                                                    // v17 = Sequences section correctly writes v16+ transition fields
                                                    // v16 = transition clip-link + edit-point positioning (bug: Sequences section omitted them)
                                                    // v15 = spatial keyframe handles (motion path)

    /// Section types
    enum SectionType : uint32_t
    {
        Section_Settings    = 0x01,
        Section_Timeline    = 0x02,
        Section_Tracks      = 0x03,
        Section_Clips       = 0x04,
        Section_Keyframes   = 0x05,
        Section_Assets      = 0x06,
        Section_Characters  = 0x07,
        Section_Markers     = 0x08,
        Section_Transitions = 0x09,
        Section_Sequences   = 0x0A,   ///< Multi-sequence support (v4+)
        Section_BinState    = 0x0B,   ///< Project bin media files + folders
        Section_AudioSync   = 0x0C,   ///< AudioSync panel state (v13+)
        Section_ProjectMeta = 0x0D,   ///< Project-level metadata: show assignment (v23+)
        Section_WorkspaceState = 0x0E, ///< Open sequence tabs (v43+)
    };

private:
    [[nodiscard]] std::vector<uint8_t> serializeImpl(const Project& project,
                                                     const ProjectSaveState* state,
                                                     record::FieldLog* log) const;
    [[nodiscard]] bool saveImpl(const Project& project, const std::filesystem::path& path,
                                const ProjectSaveState* state, bool overwrite,
                                std::string& error) const;
    [[nodiscard]] static bool saveBytes(const std::vector<uint8_t>& data,
                                        const std::filesystem::path& path, bool overwrite,
                                        std::string& error);

    /// Positional files (v1–47): ProjectSerializerLegacy.cpp, frozen.
    [[nodiscard]] static std::unique_ptr<Project> deserializeLegacy(const std::vector<uint8_t>& data);
    /// Record files (v48+).
    [[nodiscard]] static std::unique_ptr<Project> deserializeRecords(const std::vector<uint8_t>& data);
};

} // namespace rt
