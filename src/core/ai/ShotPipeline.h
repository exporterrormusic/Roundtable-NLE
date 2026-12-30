/*
 * ShotPipeline — data + pure logic for the green-screen → ComfyUI (SCAIL)
 * show pipeline: per-recording WIDE / CLOSE-UP framing, per-shot settings,
 * and the ffmpeg command that exports one framed 1080p shot.
 *
 * Framing uses Premiere-style numbers so they match the owner's old manual
 * workflow: `scale` is the source's size relative to its native pixels
 * (0.5 = a 3840-wide recording exactly fills a 1920-wide frame), and the
 * centre is where in the SOURCE the output frame is centred (0..1).
 * Anything outside the source is filled with pure green so it keys out with
 * the rest of the background.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace rt {

class BinaryWriter;
class BinaryReader;

/// Frame rate the SCAIL workflow drives at unless a shot is switched to 12.
inline constexpr int kScailDefaultFps = 16;
inline constexpr int kScailReducedFps = 12;

struct ShotFraming
{
    double scale{0.5};
    double centerX{0.5};
    double centerY{0.5};

    bool operator==(const ShotFraming&) const = default;
};

/// Default WIDE / CLOSE-UP framing for one source recording.
struct RecordingFraming
{
    // 65 % = the owner's Premiere WIDE ("W65"); 50 % (whole 4K frame) left
    // the subject ~30 % smaller than the workflow was tuned for.
    ShotFraming wide{0.65, 0.5, 0.5};
    ShotFraming closeUp{0.9, 0.5, 0.4};

    bool operator==(const RecordingFraming&) const = default;
};

/// Framing for a recording that goes straight onto the timeline (an avatar
/// recorded with a transparent background: no ComfyUI render in between).
struct DirectFraming
{
    ShotFraming wide;
    ShotFraming closeUp;
    /// How far WIDE shots that leave room beside the character are moved,
    /// in 1920x1080 pixels from the `wide` position (negative = left). They
    /// share WIDE's zoom and height, so WIDE is only framed once.
    double      sideOffsetX{-548.0};

    bool operator==(const DirectFraming&) const = default;

    /// WIDE = the whole height of the recording (knees up); CLOSE-UP = waist
    /// up, as the episodes rendered in ComfyUI. Independent of resolution.
    [[nodiscard]] static DirectFraming builtInFor(int srcH);
    /// What a script starts from: the looks last used, else the built-in ones.
    [[nodiscard]] static DirectFraming defaultsFor(int srcW, int srcH);
    /// Looks last used in any script (nullopt = built-in), for a recording
    /// kLookHeight high. The UI loads and saves them; GUI thread only.
    static void setLastUsed(const std::optional<DirectFraming>& looks);
    [[nodiscard]] static std::optional<DirectFraming> lastUsed();

    /// The same picture for a recording `toH` high instead of `fromH`.
    [[nodiscard]] DirectFraming rescaled(int fromH, int toH) const;
};

/// Looks are stored for a recording this high, so they fit any resolution.
inline constexpr int kLookHeight = 3840;

/// Which of a recording's framings a shot uses.
enum class DirectShotType : uint8_t { Wide, WideSide, CloseUp };

/// What one recording frames differently from the script's looks (the
/// character stands elsewhere, or is larger). Parts not set follow the looks.
struct RecordingLooks
{
    std::optional<ShotFraming> wide;
    std::optional<ShotFraming> closeUp;
    std::optional<double>      sideOffsetX;
    int                        height{0};   ///< recording height the framings are for; 0 = the file's own

    bool operator==(const RecordingLooks&) const = default;
    [[nodiscard]] bool empty() const { return !wide && !closeUp && !sideOffsetX; }
    [[nodiscard]] bool has(DirectShotType type) const
    {
        return type == DirectShotType::CloseUp ? closeUp.has_value()
             : type == DirectShotType::Wide    ? wide.has_value()
                                               : wide.has_value() || sideOffsetX.has_value();
    }
};

enum class LookScope : uint8_t { ThisRecording, Shared, EveryRecording };

/// The "my recording" half of the pipeline. Kept apart from the ComfyUI
/// framing so switching back and forth loses nothing.
struct DirectRecordingState
{
    bool enabled{true};                ///< the script's choice: my recording (else ComfyUI renders)
    std::set<std::string> exceptions;  ///< shots that use the other one; key as ShowPipelineState::shots
    /// The script's WIDE / CLOSE-UP looks, for every recording (kLookHeight).
    /// Not set = DirectFraming::defaultsFor().
    std::optional<DirectFraming> looks;
    /// Recordings framed differently from `looks`. Key: source path (UTF-8).
    std::map<std::string, RecordingLooks> recordings;
    std::map<std::string, ShotFraming>   shots;       ///< per-shot overrides; key as ShowPipelineState::shots

    // Absent on v9-v12 line adjustments, whose original resolution was not saved.
    std::map<std::string, int> shotHeights;

    bool operator==(const DirectRecordingState&) const = default;

    /// This shot is cut from the recording itself, not from a ComfyUI render.
    [[nodiscard]] bool uses(const std::string& shotKey) const { return enabled != exceptions.contains(shotKey); }
    void setAll(bool direct) { enabled = direct; exceptions.clear(); }
    void set(const std::string& shotKey, bool direct)
    {
        if (direct == enabled) exceptions.erase(shotKey);
        else                   exceptions.insert(shotKey);
    }

    [[nodiscard]] DirectFraming recordingFraming(const std::string& sourceFile, int srcW, int srcH) const;
    [[nodiscard]] ShotFraming framingFor(const std::string& shotKey, const std::string& sourceFile,
                                         DirectShotType type, int srcW, int srcH) const;
    /// Change the look shots of `type` share, as framed on this recording: in
    /// every recording (dropping what any of them set apart), or in this one.
    void setRecordingFraming(const std::string& sourceFile, DirectShotType type, const ShotFraming& framing,
                             int srcW, int srcH, LookScope scope = LookScope::EveryRecording);
    /// Shots of `type` follow the script's looks again, in this recording.
    void clearRecordingFraming(const std::string& sourceFile, DirectShotType type);
    [[nodiscard]] bool recordingHasOwn(const std::string& sourceFile, DirectShotType type) const
    {
        const auto it = recordings.find(sourceFile);
        return it != recordings.end() && it->second.has(type);
    }
    /// Keep the looks in use now, whatever is used in other scripts later.
    void pinLooks() { if (!looks) looks = DirectFraming::defaultsFor(0, kLookHeight); }
};

/// One ComfyUI render of a shot. Every render is kept so a re-roll never
/// throws away a take the owner liked better.
struct RenderVersion
{
    std::string file;            ///< rendered clip on disk (UTF-8 path)
    int64_t     seed{-1};
    std::string expression;
    int         fps{0};
    double      tailPadSec{0.0}; ///< source padding this render includes (trim on import)
    int64_t     renderedAt{0};   ///< unix seconds
    // Manual in/out on the render (seconds in the rendered file), set on the
    // SHOTS page. trimOut < 0 = automatic: the file's end minus tailPadSec.
    double      trimIn{0.0};
    double      trimOut{-1.0};

    /// Out point used on the timeline for a file `durationSec` long.
    [[nodiscard]] double effectiveOut(double durationSec) const
    {
        const double out = trimOut >= 0.0 ? trimOut : durationSec - tailPadSec;
        return out > trimIn ? out : durationSec;
    }

    bool operator==(const RenderVersion&) const = default;
};

enum class ShotReview : uint8_t { Unreviewed, Approved, Retake };

/// Per-shot (per script line) settings. Unset values fall back to the
/// recording / pipeline defaults.
struct ShotSettings
{
    bool        hasFraming{false};   ///< true → `framing` overrides the recording default
    ShotFraming framing;
    int         padFrames{-1};       ///< -1 → ShowPipelineState::defaultPadFrames
    std::string expression;          ///< empty → script ACTION → default expression
    int         fps{0};              ///< 0 → kScailDefaultFps; else 12 or 16

    // Last export (what import must trim back off).
    std::string exportedFile;
    double      exportedTailPadSec{0.0};

    int64_t                    seed{-1};        ///< -1 → ShowPipelineState::seed
    std::vector<RenderVersion> renders;
    int                        chosenRender{-1}; ///< index into renders; -1 → newest
    ShotReview                 review{ShotReview::Unreviewed};
    std::string                reviewedRender; ///< approval belongs to this file only

    [[nodiscard]] ShotReview reviewFor(const RenderVersion* render) const;
    /// Pick a seed different from the configured seed and every previous render.
    void setFreshSeed(uint32_t candidate, int64_t fallbackSeed);

    /// The render the timeline should use (chosen, else newest), or nullptr.
    [[nodiscard]] const RenderVersion* activeRender() const;

    bool operator==(const ShotSettings&) const = default;
};

struct ShowPipelineState
{
    std::map<std::string, RecordingFraming> recordings;  ///< key: source path (UTF-8)
    std::map<std::string, ShotSettings>     shots;       ///< key: ScriptMatcher::normalize(dialogue)
    int         defaultPadFrames{0};
    std::string defaultExpression;
    int         frameCapThreshold{120}; ///< frames @16 fps before suggesting 12; 0 = no check
    std::string outputDir;

    // ComfyUI render settings (per show)
    std::string workflowFile;           ///< editor-format workflow .json (e.g. SCAIL 2 FINAL V10)
    std::string wideReferenceImage;
    std::string closeUpReferenceImage;
    int64_t     seed{-1};               ///< -1 → the workflow's own seed

    // Timeline assembly (per show)
    std::string background;             ///< video/image under every shot (e.g. "bkg loop.mp4")
    double      closeUpBackgroundZoom{0.0}; ///< background zoom under CLOSE-UPs; 0 = auto
                                            ///< (the recording's CLOSE-UP / WIDE framing scale)
    double      segmentGapSec{3.0};     ///< room left for the stinger between segments
    double      closeUpBackgroundOffsetX{0.0}; ///< pixels from centre in a 1920x1080 frame
    double      closeUpBackgroundOffsetY{0.0}; ///< positive = down
    uint32_t    backgroundFramingRevision{0}; ///< last local preset applied; later manual edits survive refresh
    std::string timelineTemplate;       ///< optional saved assembly recipe (.json)

    bool noBackground{false};  ///< Explicit None overrides the local project defaults.
    bool noTemplate{false};
    DirectRecordingState direct;        ///< recordings used as they are, without ComfyUI

    bool operator==(const ShowPipelineState&) const = default;

    /// Framing for a shot: its own override, else its recording's WIDE or
    /// CLOSE-UP default, else the built-in default.
    [[nodiscard]] ShotFraming framingFor(const std::string& shotKey,
                                         const std::string& sourceFile,
                                         bool closeUp) const;
    /// Tail padding for a shot, in frames at the shot's render fps.
    [[nodiscard]] int padFramesFor(const std::string& shotKey) const;
    /// Render fps for a shot (16 unless switched to 12).
    [[nodiscard]] int fpsFor(const std::string& shotKey) const;
    /// Seed for a shot: its re-roll seed, else the show seed, else -1 (workflow's).
    [[nodiscard]] int64_t seedFor(const std::string& shotKey) const;
    /// Frames SCAIL will generate for a take of `durationSec` (incl. tail pad).
    [[nodiscard]] int renderFramesFor(const std::string& shotKey, double durationSec) const;

    void write(BinaryWriter& w) const;
    /// Read exactly one length-delimited block. Invalid or unsupported data
    /// invalidates r and leaves both the live pipeline and the budget intact.
    /// The one-argument form uses a standalone 256 MiB allocation budget.
    void read(BinaryReader& r);
    [[nodiscard]] bool read(BinaryReader& r, size_t& remainingBudget);
};

/// Where the output frame sits after scaling the source and padding it by one
/// output frame on every side (so any centre is reachable).
struct CropPlacement
{
    int scaledW{0};
    int scaledH{0};
    int cropX{0};   ///< in the padded image
    int cropY{0};
};

[[nodiscard]] CropPlacement computeCropPlacement(int srcW, int srcH, const ShotFraming& framing,
                                                 int outW = 1920, int outH = 1080);

/// One framed shot to export from a source recording.
struct ShotExportJob
{
    std::string sourceFile;
    double      start{0.0};        ///< seconds in the source
    double      end{0.0};
    double      tailPadSec{0.0};   ///< extra source time after `end`
    int         srcW{3840};
    int         srcH{2160};
    ShotFraming framing;
    int         outW{1920};
    int         outH{1080};
    std::string outputFile;
    std::string videoEncoder{"h264_nvenc"};
};

/// ffmpeg arguments (without the executable) for one shot.
[[nodiscard]] std::vector<std::string> buildShotExportArgs(const ShotExportJob& job);

/// Everything that decides an exported shot's pixels: source identity (path,
/// size, mtime), in/out, tail pad, source size, framing, output size and
/// path.  Equal signature = the existing export can be reused.  The encoder
/// is deliberately excluded (an NVENC → software fallback changes nothing).
[[nodiscard]] std::string shotExportSignature(const ShotExportJob& job, int64_t sourceBytes,
                                              int64_t sourceModifiedMs);

// ─── Timeline assembly ──────────────────────────────────────────────────────

/// Scale (relative to the compositor's default "cover" fit) and vertical
/// offset that make a render fill the output WIDTH and sit on the bottom edge
/// (the channel-URL bar covers any gap at the top).
struct FillWidthPlacement
{
    float scale{1.0f};
    float posYPx{0.0f};   ///< pixels from centre, + = down
};
[[nodiscard]] FillWidthPlacement fillWidthBottom(int srcW, int srcH, int outW = 1920, int outH = 1080);

/// Clip transform that shows a source through `framing` in a 1920x1080
/// frame: scale relative to the compositor's "cover" fit, position in
/// pixels from the centre (+ = right / down).
struct FramingPlacement
{
    float scale{1.0f};
    float posXPx{0.0f};
    float posYPx{0.0f};
};
[[nodiscard]] FramingPlacement placeFraming(int srcW, int srcH, const ShotFraming& framing,
                                            int outW = 1920, int outH = 1080);

/// One rendered shot to lay out.
struct AssemblyShot
{
    std::string segment;
    bool        closeUp{false};
    double      renderDurationSec{0.0};   ///< whole rendered file
    double      tailPadSec{0.0};          ///< trimmed off the end (when renderOutSec < 0)
    double      renderInSec{0.0};         ///< manual in point on the render
    double      renderOutSec{-1.0};       ///< manual out point; < 0 = duration − tailPadSec
};

struct AssemblyPlan
{
    struct Shot       { size_t index; int64_t timelineIn; int64_t duration; };
    struct Background { bool closeUp; size_t firstShot; int64_t timelineIn; int64_t duration; int64_t sourceIn; };
    struct Marker     { int64_t time; std::string label; };

    std::vector<Shot>       shots;
    std::vector<Background> backgrounds;
    std::vector<Marker>     markers;
    int64_t                 end{0};
};

/// Lay the shots end to end from `startTick` (ticks = kTicksPerSecond):
/// a `segmentGapSec` gap (for the stinger) before every segment after the
/// first, a marker at each segment start, and a fresh background starting at
/// source time zero for every shot. Shots longer than `backgroundSec` repeat
/// the background within that shot. `backgroundSec` <= 0 means a still image.
[[nodiscard]] AssemblyPlan planAssembly(const std::vector<AssemblyShot>& shots, int64_t startTick,
                                        double segmentGapSec, double backgroundSec);

/// "007_STORY_CU_L12.mp4" — sortable, readable, unique per line.
[[nodiscard]] std::string shotFileName(int order, const std::string& segment,
                                       const std::string& shot, int lineNumber);

} // namespace rt
