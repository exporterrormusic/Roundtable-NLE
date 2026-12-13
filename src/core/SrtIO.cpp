/*
 * SrtIO.cpp — SRT subtitle import / export implementation.
 */

#include "SrtIO.h"
#include "AtomicFile.h"

#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/CaptionClip.h"
#include "timeline/GraphicClip.h"
#include "timeline/GraphicLayer.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <limits>
#include <string_view>

namespace rt {

// ═════════════════════════════════════════════════════════════════════════════
//  SRT timestamp parsing helpers
// ═════════════════════════════════════════════════════════════════════════════

static constexpr int64_t kTicksPerMs = kTicksPerSecond / 1000;
static_assert(kTicksPerSecond % 1000 == 0);

static std::string_view trimSrtField(std::string_view field)
{
    const auto start = field.find_first_not_of(" \t");
    if (start == std::string_view::npos) return {};
    return field.substr(start, field.find_last_not_of(" \t") - start + 1);
}

static bool srtTimestampToTicks(std::string_view ts, int64_t& ticks)
{
    ts = trimSrtField(ts);
    const auto hourEnd = ts.find(':');
    if (hourEnd == std::string_view::npos || ts.size() - hourEnd != 10 ||
        ts[hourEnd + 3] != ':' || (ts[hourEnd + 6] != ',' && ts[hourEnd + 6] != '.'))
        return false;

    auto number = [](std::string_view field, uint64_t& value) {
        const auto end = field.data() + field.size();
        const auto result = std::from_chars(field.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end;
    };
    uint64_t h, m, s, ms;
    if (!number(ts.substr(0, hourEnd), h) ||
        !number(ts.substr(hourEnd + 1, 2), m) || m >= 60 ||
        !number(ts.substr(hourEnd + 4, 2), s) || s >= 60 ||
        !number(ts.substr(hourEnd + 7), ms)) return false;

    constexpr uint64_t maxMs = std::numeric_limits<int64_t>::max() / kTicksPerMs;
    const uint64_t remainder = (m * 60 + s) * 1000 + ms;
    if (h > (maxMs - remainder) / 3600000) return false;
    ticks = static_cast<int64_t>(h * 3600000 + remainder) * kTicksPerMs;
    return true;
}

static std::string ticksToSrtTimestamp(int64_t ticks)
{
    const int64_t totalMs = ticks / kTicksPerMs + (ticks % kTicksPerMs >= kTicksPerMs / 2);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%02lld:%02d:%02d,%03d",
                  static_cast<long long>(totalMs / 3600000),
                  static_cast<int>(totalMs / 60000 % 60),
                  static_cast<int>(totalMs / 1000 % 60),
                  static_cast<int>(totalMs % 1000));
    return buf;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Parse SRT
// ═════════════════════════════════════════════════════════════════════════════

std::vector<SrtEntry> parseSrt(const std::filesystem::path& path)
{
    std::vector<SrtEntry> entries;

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return entries;

    std::string line;
    enum State { ExpectIndex, ExpectTimestamp, ExpectText, SkipMalformed } state = ExpectIndex;
    SrtEntry current;

    while (std::getline(ifs, line)) {
        // Strip trailing \r
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        if (trimSrtField(line).empty()) {
            if (state == ExpectText && !current.text.empty()) entries.push_back(std::move(current));
            current = {};
            state = ExpectIndex;
            continue;
        }
        switch (state) {
        case ExpectIndex: {
            auto index = trimSrtField(line);
            if (index.starts_with("\xEF\xBB\xBF")) index = trimSrtField(index.substr(3));
            if (index.empty()) continue;
            const auto end = index.data() + index.size();
            const auto result = std::from_chars(index.data(), end, current.index);
            if (result.ec == std::errc{} && result.ptr == end && current.index >= 0)
                state = ExpectTimestamp;
            break;
        }
        case ExpectTimestamp: {
            const std::string_view range(line);
            const auto arrow = range.find("-->");
            state = SkipMalformed;
            if (arrow == std::string_view::npos ||
                !srtTimestampToTicks(range.substr(0, arrow), current.startTick)) break;
            auto end = trimSrtField(range.substr(arrow + 3));
            // Preserve support for SRT files with positioning metadata.
            const auto suffix = end.find_first_of(" \t");
            if (suffix != std::string_view::npos &&
                trimSrtField(end.substr(suffix)).starts_with("X1:"))
                end = end.substr(0, suffix);
            if (srtTimestampToTicks(end, current.endTick) && current.endTick > current.startTick)
                state = ExpectText;
            break;
        }
        case ExpectText:
            if (!current.text.empty()) current.text += '\n';
            current.text += line;
            break;
        case SkipMalformed:
            break;
        }
    }
    if (ifs.bad()) return {};
    if (state == ExpectText && !current.text.empty()) entries.push_back(std::move(current));

    return entries;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Import SRT → caption clips
// ═════════════════════════════════════════════════════════════════════════════

int importSrt(Timeline& timeline, const std::vector<SrtEntry>& entries)
{
    if (entries.empty()) return 0;

    Track* track = timeline.captionTrack();
    if (track && track->isLocked()) return 0;

    int count = 0;
    for (const auto& entry : entries) {
        if (entry.startTick < 0 || entry.endTick <= entry.startTick || entry.text.empty()) continue;
        if (!track) track = timeline.addCaptionTrack();
        if (!track) return count;
        auto clip = std::make_unique<CaptionClip>();
        clip->setText(entry.text);
        clip->setTimelineIn(entry.startTick);
        clip->setDuration(entry.endTick - entry.startTick);
        if (track->addClip(std::move(clip))) ++count;
    }

    return count;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Export SRT ← timeline text clips
// ═════════════════════════════════════════════════════════════════════════════

int exportSrt(const Timeline& timeline, const std::filesystem::path& path)
{
    // Collect all GraphicClip text clips from video tracks
    struct SubEntry {
        int64_t     start;
        int64_t     end;
        std::string text;
    };
    std::vector<SubEntry> subs;

    // Caption track first — this is where transcribed/imported captions live.
    if (const Track* ct = const_cast<Timeline&>(timeline).captionTrack()) {
        for (size_t ci = 0; ci < ct->clipCount(); ++ci) {
            const auto* cc = dynamic_cast<const CaptionClip*>(ct->clip(ci));
            if (!cc || cc->text().empty()) continue;
            // SRT has no speaker or rich-style metadata. Export caption text
            // verbatim so importing the sidecar does not alter its content.
            subs.push_back({cc->timelineIn(), cc->timelineOut(), cc->text()});
        }
    }

    // Fallback for legacy projects whose subtitles are Graphic text clips.
    for (size_t ti = 0; subs.empty() && ti < timeline.trackCount(); ++ti) {
        const Track* track = timeline.track(ti);
        if (!track || track->type() != TrackType::Video) continue;

        for (size_t ci = 0; ci < track->clipCount(); ++ci) {
            const Clip* clip = track->clip(ci);
            if (!clip || clip->clipType() != ClipType::Graphic) continue;

            const auto* gc = dynamic_cast<const GraphicClip*>(clip);
            if (!gc) continue;

            // Collect text from all TextLayers
            std::string text;
            for (size_t li = 0; li < gc->layerCount(); ++li) {
                const auto* layer = gc->layer(li);
                if (!layer || layer->layerType() != GraphicLayerType::Text) continue;

                const auto* tl = dynamic_cast<const TextLayer*>(layer);
                if (!tl) continue;

                if (!text.empty()) text += '\n';
                text += tl->text();
            }

            if (!text.empty()) {
                subs.push_back({clip->timelineIn(), clip->timelineOut(), text});
            }
        }
    }

    if (subs.empty()) return 0;

    // Sort by start time
    std::stable_sort(subs.begin(), subs.end(),
              [](const SubEntry& a, const SubEntry& b) { return a.start < b.start; });

    // Keep the platform's existing line endings. AtomicFile writes bytes.
#ifdef _WIN32
    constexpr auto newline = "\r\n";
#else
    constexpr auto newline = "\n";
#endif
    std::string data;
    for (size_t i = 0; i < subs.size(); ++i) {
        data += std::to_string(i + 1) + newline;
        data += ticksToSrtTimestamp(subs[i].start) + " --> " +
                ticksToSrtTimestamp(subs[i].end) + newline;
        for (char ch : subs[i].text) {
            if (ch == '\n') data += newline;
            else if (ch != '\r') data += ch;
        }
        data += newline;
        data += newline;
    }
    return writeFileAtomically(path, data) ? static_cast<int>(subs.size()) : 0;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Export YouTube chapters from timeline markers
// ═════════════════════════════════════════════════════════════════════════════

// "M:SS Title" / "H:MM:SS Title" — the format YouTube parses out of a video
// description. Hours are omitted below one hour (YouTube accepts both).
static std::string ticksToChapterTimestamp(int64_t ticks)
{
    if (ticks < 0) ticks = 0;
    const int64_t totalSec = static_cast<int64_t>(
        static_cast<double>(ticks) / kTicksPerSecond + 0.5);
    const int h = static_cast<int>(totalSec / 3600);
    const int m = static_cast<int>((totalSec / 60) % 60);
    const int s = static_cast<int>(totalSec % 60);
    char buf[32];
    if (h > 0) std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", h, m, s);
    else       std::snprintf(buf, sizeof(buf), "%02d:%02d", m, s);
    return buf;
}

int exportYouTubeChapters(const Timeline& timeline,
                          const std::filesystem::path& path)
{
    std::vector<Marker> markers = timeline.markers();
    if (markers.empty()) return 0;

    std::sort(markers.begin(), markers.end(),
              [](const Marker& a, const Marker& b) { return a.time < b.time; });

    std::ofstream ofs(path);
    if (!ofs.is_open()) return 0;

    int count = 0;
    // YouTube requires the chapter list to start at 00:00 — synthesize an
    // intro line when the first marker sits later on the timeline.
    if (static_cast<double>(markers.front().time) / kTicksPerSecond >= 1.0) {
        ofs << "00:00 Intro\n";
        ++count;
    }
    for (const Marker& mk : markers) {
        ofs << ticksToChapterTimestamp(mk.time) << ' '
            << (mk.label.empty() ? std::string("Chapter") : mk.label) << '\n';
        ++count;
    }
    return count;
}

} // namespace rt
