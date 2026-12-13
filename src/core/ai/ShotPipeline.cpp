/*
 * ShotPipeline.cpp — see header.
 */
#include "ai/ShotPipeline.h"

#include "Constants.h"
#include "project/BinaryIO.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <exception>
#include <limits>
#include <set>
#include <string_view>

namespace rt {

namespace {

constexpr uint32_t kPipelineBlockVersion = 8;   // v8: timeline assembly template

void writeFraming(BinaryWriter& w, const ShotFraming& f)
{
    w.writeF64(f.scale);
    w.writeF64(f.centerX);
    w.writeF64(f.centerY);
}

ShotFraming readFraming(BinaryReader& r)
{
    ShotFraming f;
    f.scale   = r.readF64();
    f.centerX = r.readF64();
    f.centerY = r.readF64();
    // Dragging allows centres beyond the source rectangle. Do not clamp
    // an intentional off-screen crop to the spin boxes' display limits.
    if (!(f.scale > 0.01 && f.scale < 20.0) ||
        !std::isfinite(f.centerX) || !std::isfinite(f.centerY))
        r.invalidate();
    return f;
}

int readBoundedInt(BinaryReader& r, int minimum, int maximum)
{
    const auto value = r.readI64();
    if (value < minimum || value > maximum) {
        r.invalidate();
        return 0;
    }
    return static_cast<int>(value);
}

int readFps(BinaryReader& r)
{
    // 0 inherits the workflow. MiniMax H3 records at 24 fps.
    const auto fps = r.readI64();
    if (fps == 0 || fps == kScailReducedFps || fps == kScailDefaultFps || fps == 24)
        return static_cast<int>(fps);
    r.invalidate();
    return 0;
}

bool validSeconds(double seconds)
{
    // Times are later converted to integral ticks during assembly.
    return seconds >= 0.0 && seconds < double(std::numeric_limits<int64_t>::max() / kTicksPerSecond);
}

int evenRound(double v)
{
    return std::max(2, static_cast<int>(std::lround(v / 2.0)) * 2);
}

std::string formatSeconds(double s)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", std::max(0.0, s));
    return buf;
}

} // namespace

// ─── ShotSettings / ShowPipelineState ───────────────────────────────────────

const RenderVersion* ShotSettings::activeRender() const
{
    if (renders.empty()) return nullptr;
    if (chosenRender >= 0 && chosenRender < static_cast<int>(renders.size()))
        return &renders[static_cast<size_t>(chosenRender)];
    return &renders.back();
}

ShotReview ShotSettings::reviewFor(const RenderVersion* render) const
{
    if (review == ShotReview::Retake) return review;
    return render && render->file == reviewedRender ? review : ShotReview::Unreviewed;
}

void ShotSettings::setFreshSeed(uint32_t candidate, int64_t fallbackSeed)
{
    int64_t next = candidate & 0x7fffffffU;
    while (next == seed || next == fallbackSeed ||
           std::any_of(renders.begin(), renders.end(), [next](const RenderVersion& r) { return r.seed == next; }))
        next = (next + 1) & 0x7fffffffLL;
    seed = next;
}

ShotFraming ShowPipelineState::framingFor(const std::string& shotKey,
                                          const std::string& sourceFile,
                                          bool closeUp) const
{
    auto s = shots.find(shotKey);
    if (s != shots.end() && s->second.hasFraming) return s->second.framing;
    auto rec = recordings.find(sourceFile);
    const RecordingFraming defaults = rec != recordings.end() ? rec->second : RecordingFraming{};
    return closeUp ? defaults.closeUp : defaults.wide;
}

int ShowPipelineState::padFramesFor(const std::string& shotKey) const
{
    auto s = shots.find(shotKey);
    if (s != shots.end() && s->second.padFrames >= 0) return s->second.padFrames;
    return std::max(0, defaultPadFrames);
}

int ShowPipelineState::fpsFor(const std::string& shotKey) const
{
    auto s = shots.find(shotKey);
    if (s != shots.end() && s->second.fps == kScailReducedFps) return kScailReducedFps;
    return kScailDefaultFps;
}

int64_t ShowPipelineState::seedFor(const std::string& shotKey) const
{
    auto s = shots.find(shotKey);
    if (s != shots.end() && s->second.seed >= 0) return s->second.seed;
    return seed;
}

int ShowPipelineState::renderFramesFor(const std::string& shotKey, double durationSec) const
{
    const int fps = fpsFor(shotKey);
    return static_cast<int>(std::ceil(std::max(0.0, durationSec) * fps - 1e-6)) + padFramesFor(shotKey);
}

void ShowPipelineState::write(BinaryWriter& w) const
{
    w.writeU32(kPipelineBlockVersion);

    w.writeU32(static_cast<uint32_t>(recordings.size()));
    for (const auto& [path, rec] : recordings) {
        w.writeString(path);
        writeFraming(w, rec.wide);
        writeFraming(w, rec.closeUp);
    }

    w.writeU32(static_cast<uint32_t>(shots.size()));
    for (const auto& [key, s] : shots) {
        w.writeString(key);
        w.writeU8(s.hasFraming ? 1 : 0);
        writeFraming(w, s.framing);
        w.writeI64(s.padFrames);
        w.writeString(s.expression);
        w.writeI64(s.fps);
        w.writeString(s.exportedFile);
        w.writeF64(s.exportedTailPadSec);
        // v2
        w.writeI64(s.seed);
        w.writeU32(static_cast<uint32_t>(s.renders.size()));
        for (const auto& r : s.renders) {
            w.writeString(r.file);
            w.writeI64(r.seed);
            w.writeString(r.expression);
            w.writeI64(r.fps);
            w.writeF64(r.tailPadSec);
            w.writeI64(r.renderedAt);
            // v4
            w.writeF64(r.trimIn);
            w.writeF64(r.trimOut);
        }
        w.writeI64(s.chosenRender);
    }

    w.writeI64(defaultPadFrames);
    w.writeString(defaultExpression);
    w.writeI64(frameCapThreshold);
    w.writeString(outputDir);
    // v2
    w.writeString(workflowFile);
    w.writeString(wideReferenceImage);
    w.writeString(closeUpReferenceImage);
    w.writeI64(seed);
    // v3
    w.writeString(background);
    w.writeF64(closeUpBackgroundZoom);
    w.writeF64(segmentGapSec);
    // Append to preserve the layout of older pipeline blocks.
    w.writeU32(static_cast<uint32_t>(shots.size()));
    for (const auto& [key, s] : shots) {
        w.writeString(key);
        w.writeU8(static_cast<uint8_t>(s.review));
        w.writeString(s.reviewedRender);
    }
    w.writeF64(closeUpBackgroundOffsetX);
    w.writeF64(closeUpBackgroundOffsetY);
    w.writeU32(backgroundFramingRevision);
    w.writeString(timelineTemplate);
}

void ShowPipelineState::read(BinaryReader& r)
{
    size_t budget = 256u * 1024u * 1024u;
    (void)read(r, budget);
}

bool ShowPipelineState::read(BinaryReader& r, size_t& remainingBudget)
try
{
    const auto reject = [&r] { r.invalidate(); return false; };
    const uint32_t version = r.readU32();
    if (!r.ok() || version == 0 || version > kPipelineBlockVersion) return reject();

    ShowPipelineState pending;
    size_t budget = remainingBudget;
    // Charge tree payloads plus three links and colour/alignment per node.
    // The minimum wire sizes count every empty string's four-byte prefix.
    constexpr size_t nodeOverhead = 4 * sizeof(void*);
    constexpr size_t recordingBytes = sizeof(decltype(recordings)::value_type) + nodeOverhead;
    constexpr size_t shotBytes = sizeof(decltype(shots)::value_type) + nodeOverhead;
    const uint32_t recCount = r.readBudgetedCount(budget, recordingBytes, 52);
    if (!r.ok()) return false;
    for (uint32_t i = 0; i < recCount; ++i) {
        auto path = r.readString(budget);
        RecordingFraming rec{readFraming(r), readFraming(r)};
        if (!r.ok() || !pending.recordings.emplace(std::move(path), rec).second)
            return reject();
    }

    // v2 adds a seed, render count and chosen index per shot. v4 adds
    // two doubles for trim points on each render.
    const uint32_t shotCount = r.readBudgetedCount(budget, shotBytes, version >= 2 ? 81 : 61);
    if (!r.ok()) return false;
    for (uint32_t i = 0; i < shotCount; ++i) {
        auto key = r.readString(budget);
        const auto hasFraming = r.readU8();
        if (!r.ok() || hasFraming > 1) return reject();
        auto [it, inserted] = pending.shots.try_emplace(std::move(key));
        if (!inserted) return reject();
        auto& s = it->second;
        s.hasFraming         = hasFraming == 1;
        s.framing            = readFraming(r);
        s.padFrames          = readBoundedInt(r, -1, 120);
        s.expression         = r.readString(budget);
        s.fps                = readFps(r);
        s.exportedFile       = r.readString(budget);
        s.exportedTailPadSec = r.readF64();
        if (!r.ok() || !validSeconds(s.exportedTailPadSec)) return reject();
        if (version >= 2) {
            s.seed = r.readI64();
            const uint32_t renderCount = r.readBudgetedCount(
                budget, sizeof(RenderVersion), version >= 4 ? 56 : 40);
            if (!r.ok() || s.seed < -1) return reject();
            s.renders.reserve(renderCount);
            for (uint32_t k = 0; k < renderCount; ++k) {
                auto& rv = s.renders.emplace_back();
                rv.file       = r.readString(budget);
                rv.seed       = r.readI64();
                rv.expression = r.readString(budget);
                rv.fps        = readFps(r);
                rv.tailPadSec = r.readF64();
                rv.renderedAt = r.readI64();
                if (version >= 4) {
                    rv.trimIn  = r.readF64();
                    rv.trimOut = r.readF64();
                }
                // A negative trimOut requests automatic trimming.
                if (!r.ok() || rv.seed < -1 || rv.renderedAt < 0 ||
                    !validSeconds(rv.tailPadSec) || !validSeconds(rv.trimIn) ||
                    !std::isfinite(rv.trimOut) ||
                    (rv.trimOut >= 0.0 && (!validSeconds(rv.trimOut) || rv.trimOut <= rv.trimIn)))
                    return reject();
            }
            s.chosenRender = readBoundedInt(r, -1, static_cast<int>(renderCount) - 1);
            if (!r.ok()) return false;
        }
    }

    pending.defaultPadFrames  = readBoundedInt(r, 0, 120);
    pending.defaultExpression = r.readString(budget);
    pending.frameCapThreshold = readBoundedInt(r, 0, 10000);
    pending.outputDir         = r.readString(budget);
    if (version >= 2) {
        pending.workflowFile          = r.readString(budget);
        pending.wideReferenceImage    = r.readString(budget);
        pending.closeUpReferenceImage = r.readString(budget);
        pending.seed                  = r.readI64();
        if (pending.seed < -1) return reject();
    }
    if (version >= 3) {
        pending.background            = r.readString(budget);
        pending.closeUpBackgroundZoom = r.readF64();
        pending.segmentGapSec         = r.readF64();
        // Imported background presets may exceed the spin box ranges.
        if (!(pending.closeUpBackgroundZoom >= 0.0 &&
              pending.closeUpBackgroundZoom <= std::numeric_limits<float>::max()) ||
            !(pending.segmentGapSec >= 0.0 && pending.segmentGapSec <= 60.0))
            return reject();
    }
    if (version >= 5) {
        const auto count = r.readBudgetedCount(
            budget, sizeof(std::string_view) + nodeOverhead, 9, shotCount);
        if (!r.ok() || count != shotCount) return reject();
        // Review keys refer to existing shots and must be unique. No
        // additional key copies are needed while the staged map is alive.
        std::set<std::string_view> reviewed;
        for (uint32_t i = 0; i < count; ++i) {
            const auto key = r.readString(budget);
            const auto review = r.readU8();
            const auto it = pending.shots.find(key);
            if (!r.ok() || review > static_cast<uint8_t>(ShotReview::Retake) ||
                it == pending.shots.end() || !reviewed.insert(it->first).second)
                return reject();
            it->second.review = static_cast<ShotReview>(review);
            it->second.reviewedRender = r.readString(budget);
            if (!r.ok()) return false;
        }
    }
    if (version >= 6) {
        pending.closeUpBackgroundOffsetX = r.readF64();
        pending.closeUpBackgroundOffsetY = r.readF64();
        if (!(std::abs(pending.closeUpBackgroundOffsetX) <= std::numeric_limits<float>::max()) ||
            !(std::abs(pending.closeUpBackgroundOffsetY) <= std::numeric_limits<float>::max()))
            return reject();
    }
    if (version >= 7) pending.backgroundFramingRevision = r.readU32();
    if (version >= 8) pending.timelineTemplate = r.readString(budget);
    if (!r.ok() || r.remaining() != 0) return reject();

    *this = std::move(pending);
    remainingBudget = budget;
    return true;
}
catch (const std::exception&)
{
    r.invalidate();
    return false;
}

// ─── Framing math + export command ──────────────────────────────────────────

CropPlacement computeCropPlacement(int srcW, int srcH, const ShotFraming& framing,
                                   int outW, int outH)
{
    CropPlacement p;
    p.scaledW = evenRound(srcW * framing.scale);
    p.scaledH = evenRound(srcH * framing.scale);
    // The scaled source sits at (outW, outH) inside a canvas padded by one
    // output frame on each side; centre the crop on the framing centre.
    const double cx = outW + framing.centerX * p.scaledW - outW / 2.0;
    const double cy = outH + framing.centerY * p.scaledH - outH / 2.0;
    p.cropX = std::clamp(static_cast<int>(std::lround(cx)), 0, p.scaledW + outW);
    p.cropY = std::clamp(static_cast<int>(std::lround(cy)), 0, p.scaledH + outH);
    return p;
}

std::string shotExportSignature(const ShotExportJob& job, int64_t sourceBytes, int64_t sourceModifiedMs)
{
    // %.17g round-trips doubles exactly; any real edit changes the string.
    char buf[512];
    std::snprintf(buf, sizeof(buf), "v1|%lld|%lld|%.17g|%.17g|%.17g|%dx%d|%.17g|%.17g|%.17g|%dx%d|",
                  static_cast<long long>(sourceBytes), static_cast<long long>(sourceModifiedMs),
                  job.start, job.end, job.tailPadSec, job.srcW, job.srcH,
                  job.framing.scale, job.framing.centerX, job.framing.centerY, job.outW, job.outH);
    return std::string(buf) + job.sourceFile + "|" + job.outputFile;
}

std::vector<std::string> buildShotExportArgs(const ShotExportJob& job)
{
    const CropPlacement p = computeCropPlacement(job.srcW, job.srcH, job.framing, job.outW, job.outH);
    char filter[512];
    std::snprintf(filter, sizeof(filter),
                  "scale=%d:%d:flags=lanczos,"
                  "pad=%d:%d:%d:%d:color=0x00FF00,"
                  "crop=%d:%d:%d:%d,setsar=1,format=yuv420p",
                  p.scaledW, p.scaledH,
                  p.scaledW + 2 * job.outW, p.scaledH + 2 * job.outH, job.outW, job.outH,
                  job.outW, job.outH, p.cropX, p.cropY);

    std::vector<std::string> args{
        "-y", "-hide_banner", "-loglevel", "error", "-nostdin",
        // -ss before -i + re-encode is frame-accurate and avoids decoding
        // the whole recording up to the take.
        "-ss", formatSeconds(job.start),
        "-i", job.sourceFile,
        "-t", formatSeconds(job.end - job.start + job.tailPadSec),
        "-map", "0:v:0", "-map", "0:a:0?",
        "-vf", filter,
        "-c:v", job.videoEncoder,
    };
    if (job.videoEncoder == "h264_nvenc") {
        for (const char* a : {"-preset", "p5", "-rc", "vbr", "-cq", "16", "-b:v", "0"})
            args.emplace_back(a);
    } else {
        for (const char* a : {"-b:v", "20M"}) args.emplace_back(a);
    }
    for (const char* a : {"-c:a", "aac", "-b:a", "192k", "-movflags", "+faststart"})
        args.emplace_back(a);
    args.push_back(job.outputFile);
    return args;
}

FillWidthPlacement fillWidthBottom(int srcW, int srcH, int outW, int outH)
{
    FillWidthPlacement p;
    if (srcW <= 0 || srcH <= 0 || outW <= 0 || outH <= 0) return p;
    const double widthFit = static_cast<double>(outW) / srcW;
    const double coverFit = std::max(widthFit, static_cast<double>(outH) / srcH);
    p.scale = static_cast<float>(widthFit / coverFit);
    const double scaledH = srcH * widthFit;
    p.posYPx = static_cast<float>((outH - scaledH) / 2.0);   // push down to the bottom edge
    return p;
}

AssemblyPlan planAssembly(const std::vector<AssemblyShot>& shots, int64_t startTick,
                          double segmentGapSec, double backgroundSec)
{
    auto ticks = [](double sec) { return static_cast<int64_t>(std::llround(sec * kTicksPerSecond)); };
    AssemblyPlan plan;
    int64_t t = startTick;
    std::string segment;
    const int64_t bgLen = backgroundSec > 0 ? std::max<int64_t>(1, ticks(backgroundSec)) : 0;

    // Every shot restarts the background. Only a shot longer than the source
    // needs additional loop pieces; adjacent shots never share a clip.
    auto addBackground = [&](size_t firstShot, int64_t from, int64_t to) {
        const bool closeUp = shots[firstShot].closeUp;
        while (from < to) {
            int64_t len = to - from;
            int64_t sourceIn = 0;
            if (bgLen > 0) {
                len = std::min(len, bgLen);
            }
            plan.backgrounds.push_back({closeUp, firstShot, from, len, sourceIn});
            from += len;
        }
    };

    for (size_t i = 0; i < shots.size(); ++i) {
        const AssemblyShot& s = shots[i];
        if (i == 0 || s.segment != segment) {
            if (i > 0) t += ticks(std::max(0.0, segmentGapSec));
            segment = s.segment;
            plan.markers.push_back({t, segment});
        }
        const double out = s.renderOutSec >= 0.0 ? s.renderOutSec : s.renderDurationSec - s.tailPadSec;
        const int64_t dur = std::max<int64_t>(1, ticks(out - std::max(0.0, s.renderInSec)));
        plan.shots.push_back({i, t, dur});
        addBackground(i, t, t + dur);
        t += dur;
    }
    plan.end = t;
    return plan;
}

std::string shotFileName(int order, const std::string& segment,
                         const std::string& shot, int lineNumber)
{
    auto clean = [](const std::string& s) {
        std::string out;
        for (unsigned char c : s) {
            if (std::isalnum(c)) out += static_cast<char>(std::toupper(c));
            else if ((c == ' ' || c == '-' || c == '_') && !out.empty() && out.back() != '-')
                out += '-';
        }
        while (!out.empty() && out.back() == '-') out.pop_back();
        return out.empty() ? std::string("X") : out;
    };
    const std::string shotTag = shot == "CLOSE-UP" ? std::string("CU") : clean(shot);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%03d_", order);
    return buf + clean(segment) + "_" + shotTag + "_L" + std::to_string(lineNumber) + ".mp4";
}

} // namespace rt
