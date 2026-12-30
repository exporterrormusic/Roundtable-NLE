/*
 * CompositeService16f.cpp — Phase 4.2 export 16-bit-float passthrough.
 *
 * tryBuild16fPassthrough: when the composite at a tick is a single full-frame
 * opaque >8-bit video clip rendered 1:1, hand back that one source frame as
 * RGBA16F for the 10-bit encoder instead of an 8-bit composite.  It comes from
 * the same export decoder, with the same frame mapping and colour conversion,
 * as the clip's 8-bit frames, so an export can switch between the two (a title
 * over part of a clip).  Any miss returns nullptr → the caller falls back to
 * the normal 8-bit compositeFrame, so a bug here only ever degrades export to
 * 8-bit; it cannot corrupt output.  See the header for the full contract.
 */

#include "CompositeService.h"

#include "Nv12Converter.h"

#include "PathUtils.h"
#include "cache/FrameCache.h"
#include "decode/ConvertDecodedFrame.h"
#include "decode/VideoFrameMapping.h"
#include "playback/MediaPool.h"
#include "timeline/PassthroughEligibility.h"
#include "timeline/Timeline.h"
#include "timeline/VideoClip.h"

#include <spdlog/spdlog.h>
#include <cmath>

namespace rt {

std::shared_ptr<CachedFrame> CompositeService::tryBuild16fPassthrough(
    int64_t tick, uint32_t outW, uint32_t outH, bool preserveAlpha)
{
    if (!m_timeline || !m_mediaPool) return nullptr;

    // ── 1. Timeline-level eligibility (single opaque 1:1 video clip) ─────────
    const PassthroughTarget pt = evaluatePassthroughAt(*m_timeline, tick);
    if (!pt.eligible || !pt.clip) return nullptr;
    VideoClip* clip = pt.clip;

    // Temporal synthesis is an RGBA two-frame operation.  The direct 16F
    // single-frame passthrough cannot represent it, so route those clips
    // through the normal compositor (including full-resolution export).
    if (clip->timeInterpolation() != TimeInterpolation::FrameSampling)
        return nullptr;

    // Green-screen media is keyed on its 8-bit frames as they are decoded.
    if (isGreenScreenMediaPath(utf8ToPath(clip->mediaPath())))
        return nullptr;

    // ── 2. Resolve source handle + stream info ──────────────────────────────
    bool skip = false;
    const uint64_t handle = resolveVideoClipHandle(
        clip, /*playbackNonBlocking=*/false,
        /*forceFullResolution=*/true, skip);
    if (skip || handle == 0) return nullptr;
    const auto info = m_mediaPool->getInfo(handle);
    if (!info) return nullptr;

    // ── 3. Source-level gates ───────────────────────────────────────────────
    if (info->bitDepth <= 8) return nullptr;                       // only >8-bit benefits
    if (!Nv12Converter::handles(info->pixelFormat)) return nullptr;
    if (!std::isfinite(info->fps) || info->fps <= 0.0) return nullptr;
    // The converter returns straight color. Dropping its alpha
    // would expose hidden RGB instead of compositing against black.
    if (info->hasAlpha && (info->packedAlpha || !preserveAlpha)) return nullptr;
    if (info->packedTiles > 0) return nullptr;                     // stacked-tile proxy unsupported here
    if (info->isVFR) return nullptr;                               // frame mapping assumes CFR
    if (info->rotation != 0) return nullptr;                       // passthrough packs the source frame
                                                                   // 1:1 and bypasses the compositor's
                                                                   // display rotation → would ship sideways
    if (static_cast<uint32_t>(info->width) != outW ||
        static_cast<uint32_t>(info->contentHeight(static_cast<int>(info->height))) != outH)
        return nullptr;                                            // 1:1 only (no scale)

    // ── 4. The source frame (the ONE shared mapping authority) ──────────────
    const int64_t frameNum = mapTickToSourceFrame(*clip, tick, info.get()).frame;
    if (frameNum < 0) return nullptr;
    auto frame = m_mediaPool->getDeepColorFrame(handle, frameNum);
    if (!frame || frame->width != outW || frame->height != outH) return nullptr;

    static uint64_t s_count = 0;
    if ((++s_count % 120) == 1)
        spdlog::info("[16F-PASS] tick={} src='{}' frame={} {}x{} bitDepth={} → RGBA16F (#{} so far)",
                     tick, pathToUtf8(utf8ToPath(clip->mediaPath()).filename()), frameNum,
                     outW, outH, info->bitDepth, s_count);
    return frame;
}

} // namespace rt
