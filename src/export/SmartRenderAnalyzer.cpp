/*
 * SmartRenderAnalyzer.cpp — implementation of smart render analysis.
 */

#include "SmartRenderAnalyzer.h"
#include "Encoder.h"

#include "Constants.h"
#include "FrameTime.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/VideoClip.h"
#include "timeline/PassthroughEligibility.h"

#include <spdlog/spdlog.h>
#include <cmath>

namespace rt {

const char* encoderCodecToSourceName(EncoderCodec codec) noexcept
{
    switch (codec) {
        case EncoderCodec::H264:  return "h264";
        case EncoderCodec::H265:  return "hevc";
        case EncoderCodec::AV1:   return "av1";
        case EncoderCodec::ProRes: return "prores";
        case EncoderCodec::DNxHR:  return "dnxhd";
        default:                  return "";
    }
}

/// Check if a VideoClip is an "identity" clip with no modifications.
static bool isIdentityClip(Clip& clip, const VideoClip& vc,
                           const EncoderConfig& enc,
                           uint32_t outW, uint32_t outH)
{
    if (vc.mediaPath().empty() || !std::isfinite(vc.sourceFps())) return false;
    // Blending and optical flow synthesize pixels even at 1.0x, so they can
    // never use packet passthrough / smart render.
    if (clip.timeInterpolation() != TimeInterpolation::FrameSampling)
        return false;

    // Speed must be exactly 1.0
    if (clip.speed() != 1.0)
        return false;

    // Speed ramp must be static at 1.0
    if (!clip.speedRamp().isStatic() || clip.speedRamp().defaultValue() != 1.0f)
        return false;

    // Opacity must be static at 1.0
    if (!clip.opacity().isStatic() || clip.opacity().defaultValue() != 1.0f)
        return false;

    // Transform must be identity
    if (!clip.positionX().isStatic() || clip.positionX().defaultValue() != 0.0f)
        return false;
    if (!clip.positionY().isStatic() || clip.positionY().defaultValue() != 0.0f)
        return false;
    if (!clip.scaleX().isStatic() || clip.scaleX().defaultValue() != 1.0f)
        return false;
    if (!clip.scaleY().isStatic() || clip.scaleY().defaultValue() != 1.0f)
        return false;
    if (!clip.rotation().isStatic() || clip.rotation().defaultValue() != 0.0f)
        return false;
    if (!clip.shutterAngle().isStatic() ||
        clip.shutterAngle().defaultValue() != 0.0f)
        return false;

    // No effects
    if (!clip.effects().isEmpty())
        return false;

    // No masks
    if (clip.hasAssignedMasks())
        return false;

    // Blend mode must be Normal (0)
    if (clip.blendMode() != 0)
        return false;

    // No crop
    if (vc.cropLeft() != 0.0f || vc.cropRight() != 0.0f ||
        vc.cropTop() != 0.0f || vc.cropBottom() != 0.0f)
        return false;

    // Source resolution must match export resolution
    if (vc.sourceWidth() != outW || vc.sourceHeight() != outH)
        return false;

    // Source codec must match export codec
    const char* expectedCodec = encoderCodecToSourceName(enc.codec);
    if (!expectedCodec[0] || vc.sourceCodecName() != expectedCodec)
        return false;

    // Source FPS must match export FPS (within 0.01)
    double exportFps = static_cast<double>(enc.fpsNum) / enc.fpsDen;
    if (std::abs(vc.sourceFps() - exportFps) > 0.01)
        return false;

    return true;
}

SmartRenderPlan analyzeSmartRender(
    const Timeline& timeline,
    const EncoderConfig& encoderConfig,
    uint32_t outputWidth,
    uint32_t outputHeight,
    int64_t startFrame,
    int64_t endFrame,
    bool singleSourceOnly)
{
    SmartRenderPlan plan;
    if (startFrame < 0 || endFrame <= startFrame) return plan;
    plan.totalFrames = endFrame - startFrame;
    const auto requireComposite = [&]() {
        SmartRenderPlan fallback;
        fallback.totalFrames = fallback.reEncodeCount = plan.totalFrames;
        return fallback;
    };
    if (encoderConfig.fpsNum <= 0 || encoderConfig.fpsDen <= 0)
        return requireComposite();

    // Same rational rate RenderQueue renders with, so frame f is analysed at
    // exactly the tick it is rendered at.
    const uint32_t fpsNum = encoderConfig.fpsNum > 0
        ? static_cast<uint32_t>(encoderConfig.fpsNum) : 1u;
    const uint32_t fpsDen = encoderConfig.fpsDen > 0
        ? static_cast<uint32_t>(encoderConfig.fpsDen) : 1u;

    // Image sequences can't do passthrough
    if (encoderConfig.codec == EncoderCodec::ImageSequence) {
        plan.reEncodeCount = plan.totalFrames;
        spdlog::info("SmartRender: Image sequence export — no passthrough");
        return plan;
    }

    // Transition influence can extend around an edit and requires compositing.
    // Until the analyzer proves the exact affected interval, any transition
    // makes the complete export ineligible.
    for (size_t ti = 0; ti < timeline.trackCount(); ++ti) {
        const auto* track = timeline.track(ti);
        if (track && track->transitionCount() > 0) {
            plan.reEncodeCount = plan.totalFrames;
            return plan;
        }
    }

    for (int64_t f = startFrame; f < endFrame; ++f) {
        // Frame start tick, rounded like RenderQueue (truncating put 40% of
        // NTSC frames one tick early — before a cut that starts on them).
        const int64_t tick = frameIndexToTick(f, fpsNum, fpsDen);

        // Share all visible-layer gates with 16F passthrough. This query is
        // read-only. Keyframe accessors in Clip still require a mutable view.
        const auto candidate = evaluatePassthroughAt(const_cast<Timeline&>(timeline), tick);
        auto* clip = candidate.clip;
        if (!candidate.eligible || !clip ||
            !isIdentityClip(*clip, *clip, encoderConfig, outputWidth, outputHeight)) {
            if (singleSourceOnly) return requireComposite();
            ++plan.reEncodeCount;
            continue;
        }

        // Compute source frame number:
        // clip local offset in ticks = tick - timelineIn
        // source tick = sourceIn + localOffset (speed==1.0 guaranteed)
        int64_t localOffset = tick - clip->timelineIn();
        int64_t sourceTick = clip->sourceIn() + localOffset;
        const int64_t sourceFrame = nearestFrameIndex(sourceTick, {fpsNum, fpsDen});
        const int64_t outputFrame = f - startFrame;
        if (singleSourceOnly) {
            if (plan.sourcePath.empty()) plan.sourcePath = clip->mediaPath();
            if (plan.sourcePath != clip->mediaPath() || sourceFrame < 0)
                return requireComposite();
            if (plan.runs.empty() ||
                outputFrame - plan.runs.back().firstOutput != sourceFrame - plan.runs.back().firstSource)
                plan.runs.push_back({outputFrame, sourceFrame});
        } else {
            plan.passthroughFrames[outputFrame] = {clip->mediaPath(), sourceFrame};
        }
        ++plan.passthroughCount;
    }

    spdlog::info("SmartRender: {}/{} frames passthrough ({:.1f}%), {} re-encode",
                 plan.passthroughCount, plan.totalFrames,
                 100.0 * plan.passthroughCount / std::max<int64_t>(plan.totalFrames, 1),
                 plan.reEncodeCount);

    return plan;
}

} // namespace rt
