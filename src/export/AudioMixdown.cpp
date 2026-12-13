/*
 * AudioMixdown.cpp — Multi-track audio mixing for export.
 */

#include "AudioMixdown.h"

#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Clip.h"
#include "timeline/AudioClip.h"
#include "timeline/Transition.h"
#include "audio/AudioFile.h"
#include "audio/AudioRegionReader.h"
#include "audio/TimelineAudioMix.h"
#include "playback/EngineContracts.h"
#include "project/Project.h"
#include "audiofx/FxChain.h"
#include "effects/Effect.h"
#include "effects/EffectStack.h"
#include "PathUtils.h"

#include <spdlog/spdlog.h>

#ifdef ROUNDTABLE_HAS_SOUNDTOUCH
#include <SoundTouch.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <numeric>
#include <limits>

namespace rt {

const char* audioCodecExtension(AudioCodec codec) noexcept
{
    switch (codec) {
        case AudioCodec::PCM_S16LE:
        case AudioCodec::PCM_F32LE: return ".wav";
        case AudioCodec::AAC:       return ".m4a";
        case AudioCodec::FLAC:      return ".flac";
        case AudioCodec::MP3:       return ".mp3";
        default:                    return ".wav";
    }
}

AudioMixdown::AudioMixdown() = default;
AudioMixdown::~AudioMixdown() = default;

// ── AudioMixStream ──────────────────────────────────────────────────────────

/// One clip's contribution: timing and gain staging copied from the
/// timeline, plus the source reader and effect state carried between blocks.
struct AudioMixStream::ClipSource
{
    /// A cross-dissolve touching this clip: a fade-out when the clip is its
    /// left side, a fade-in when it is the right side.
    struct TransitionFade {
        int64_t startTick;
        int64_t endTick;
        bool   isLeft;  // true = fade-out, false = fade-in
    };

    std::string mediaPath;
    int         audioStreamIndex{-1};
    bool        knownOffline{false};

    int64_t mixStart{0};       ///< first output frame, from the range start
    int64_t mixFrames{0};      ///< frames requested from the source region
    int64_t sourceStart{0};    ///< region start, output-rate domain
    int64_t readStartTick{0};
    int64_t clipOffsetTicks{0};     ///< timeline offset, negative on a pre-roll handle
    int64_t clipDurationTicks{0};   ///< natural timeline length, excluding handles
    int64_t fadeInTicks{0};
    int64_t fadeOutTicks{0};
    std::vector<TransitionFade> transFades;
    std::vector<EffectType>     channelFills;   ///< enabled fill effects, stack order
    audiofx::FxChain fx;
    bool    hasFx{false};
    int     busIndex{-1};      ///< track bus (m_buses) or -1 = straight to the mix
    // FX latency compensation (pitch shifter): processed frames read ahead,
    // the first `fxLatency` dropped, the source tail flushed with silence.
    int64_t fxLatency{0};
    int64_t fxDrop{0};
    int64_t fxFlushLeft{0};
    bool    fxSourceDone{false};
    std::vector<float> fxAhead;   ///< processed frames not handed out yet
    KeyframeTrack<float> volumeCurve{1.0f};   ///< clip volume, clip-local ticks
    bool    volumeKeyed{false};               ///< apply volumeCurve per sample
    float   volume{1.0f};      ///< clip volume x track volume
    float   pan{0.0f};

    // Opened when the clip's first block comes up; released once it is done
    // so a long timeline never holds every source open at once.
    bool     started{false};
    bool     done{false};
    uint16_t sourceChannels{0};
    uint32_t outputRate{48000};
    std::unique_ptr<AudioFile>         file;
    std::unique_ptr<AudioRegionReader> reader;

    // -- Clip speed (Speed/Duration) --------------------------------------
    // The region holds SOURCE samples; output runs `speed` source frames per
    // output frame, as in playback (AudioEngine::mixSource).  Preserve Pitch
    // time-stretches with SoundTouch using playback's settings
    // (TimeStretch.cpp); otherwise the source is resampled (pitch shifts).
    // This was missing: export played every sped-up clip at 1x, so its
    // audio drifted further behind its video every second.
    double speed{1.0};          ///< |clip speed|
    bool   maintainPitch{false};
    bool   sourceEnded{false};
    std::vector<float> chunk;   ///< scratch for source reads
    // Resample path: source frames read but not yet passed, and the exact
    // position of the next output frame within them.
    std::vector<float> pending;
    double pendingPos{0.0};
#ifdef ROUNDTABLE_HAS_SOUNDTOUCH
    std::unique_ptr<soundtouch::SoundTouch> stretch;
    bool flushed{false};
#endif

    [[nodiscard]] bool atSpeed() const noexcept
    {
        return std::abs(speed - 1.0) >= 0.001;
    }

    /// Playback bakes fills and latency-compensated clip effects into the
    /// decoded source before resampling or time stretching.
    int64_t readProcessed(int64_t wanted, std::vector<float>& out, std::vector<float>& fxScratch);
    int64_t readOutput(int64_t wanted, std::vector<float>& out, std::vector<float>& fxScratch);

    void release()
    {
        done = true;
        reader.reset();   // reads from `file`: goes first
        file.reset();
        fx = {};
        pending = {};
        chunk = {};
#ifdef ROUNDTABLE_HAS_SOUNDTOUCH
        stretch.reset();
#endif
    }
};

int64_t AudioMixStream::ClipSource::readOutput(int64_t wanted, std::vector<float>& out,
                                              std::vector<float>& fxScratch)
{
    if (!atSpeed()) return readProcessed(wanted, out, fxScratch);

    const size_t ch = sourceChannels;
    out.resize(static_cast<size_t>(wanted) * ch);
    constexpr int64_t kChunkFrames = 8192;

#ifdef ROUNDTABLE_HAS_SOUNDTOUCH
    if (maintainPitch) {
        if (!stretch) {
            // Same settings as playback's TimeStretch.
            stretch = std::make_unique<soundtouch::SoundTouch>();
            stretch->setSampleRate(outputRate);
            stretch->setChannels(sourceChannels);
            stretch->setTempo(speed);
            stretch->setPitch(1.0);
            stretch->setRate(1.0);
            stretch->setSetting(SETTING_USE_QUICKSEEK, 0);
            stretch->setSetting(SETTING_USE_AA_FILTER, 1);
            stretch->setSetting(SETTING_SEQUENCE_MS, 40);
            stretch->setSetting(SETTING_SEEKWINDOW_MS, 15);
            stretch->setSetting(SETTING_OVERLAP_MS, 8);
        }
        int64_t got = 0;
        while (got < wanted) {
            const unsigned received = stretch->receiveSamples(
                out.data() + static_cast<size_t>(got) * ch,
                static_cast<unsigned>(wanted - got));
            got += received;
            if (received > 0) continue;
            if (sourceEnded) {
                if (flushed) break;
                stretch->flush();   // the tail still inside SoundTouch
                flushed = true;
                continue;
            }
            const int64_t n = readProcessed(kChunkFrames, chunk, fxScratch);
            if (n <= 0) { sourceEnded = true; continue; }
            stretch->putSamples(chunk.data(), static_cast<unsigned>(n));
        }
        return got;
    }
#endif

    // Resample by `speed` (linear interpolation; pitch follows speed).
    const auto pendingFrames = [&] {
        return static_cast<int64_t>(pending.size() / ch);
    };
    int64_t got = 0;
    for (; got < wanted; ++got) {
        const auto i0 = static_cast<int64_t>(std::floor(pendingPos));
        while (i0 + 1 >= pendingFrames() && !sourceEnded) {
            const int64_t n = readProcessed(kChunkFrames, chunk, fxScratch);
            if (n <= 0) { sourceEnded = true; break; }
            pending.insert(pending.end(), chunk.begin(),
                           chunk.begin() + static_cast<ptrdiff_t>(n * ch));
        }
        if (i0 >= pendingFrames()) break;
        const float t = static_cast<float>(pendingPos - static_cast<double>(i0));
        const bool hasNext = i0 + 1 < pendingFrames();
        for (size_t c = 0; c < ch; ++c) {
            const float a = pending[static_cast<size_t>(i0) * ch + c];
            const float b = hasNext ? pending[static_cast<size_t>(i0 + 1) * ch + c] : a;
            out[static_cast<size_t>(got) * ch + c] = a + (b - a) * t;
        }
        pendingPos += speed;
    }
    // Drop source frames every later output frame is past.
    const auto consumed = std::min<int64_t>(
        static_cast<int64_t>(std::floor(pendingPos)), pendingFrames());
    if (consumed > 0) {
        pending.erase(pending.begin(),
                      pending.begin() + static_cast<ptrdiff_t>(consumed * ch));
        pendingPos -= static_cast<double>(consumed);
    }
    return got;
}

AudioMixStream::AudioMixStream(const Timeline& timeline, const AudioMixdownConfig& config,
                               const RenderSnapshot* snapshot)
    : m_sampleRate(config.sampleRate)
    , m_channels(config.channels)
    , m_masterVolume(config.masterVolume)
{
    const double maxTime = static_cast<double>(std::numeric_limits<int64_t>::max()) /
                           std::max<int64_t>(config.sampleRate, kTicksPerSecond);
    if (!config.sampleRate || !config.channels || !std::isfinite(config.masterVolume) ||
        !std::isfinite(config.startTime) || !std::isfinite(config.endTime) ||
        config.startTime < 0 || config.startTime >= maxTime || config.endTime >= maxTime) {
        m_lastError = "AudioMixdown: Invalid output format or time range";
        return;
    }

    // Resolve in ticks first, then convert absolute endpoints to output samples.
    // Truncating floating-point seconds separately for each clip can lose a
    // sample at a cut and makes a range export differ from the full mix.
    const timeline_audio::TimelineAudioWindow window{
        std::llround(config.startTime * kTicksPerSecond),
        config.endTime > config.startTime
            ? std::llround(config.endTime * kTicksPerSecond) : timeline.duration()};
    const auto outputFrame = [this](int64_t tick) {
        return av_rescale(tick, m_sampleRate, kTicksPerSecond);
    };
    const int64_t firstOutput = outputFrame(window.startFrame);
    if (window.endFrame <= window.startFrame || outputFrame(window.endFrame) <= firstOutput) {
        m_lastError = "AudioMixdown: Empty timeline";
        return;
    }
    m_duration = ticksToSeconds(window.endFrame - window.startFrame);
    m_totalFrames = outputFrame(window.endFrame) - firstOutput;
    const auto resolve = [&](const SequenceClip& nested) -> const Timeline* {
        if (snapshot) return snapshot->resolveNested(nested);
        const auto* project = timeline.owningProject();
        return project ? project->sequence(project->resolveSequenceIndex(nested)) : nullptr;
    };

    // Check for solo tracks
    bool hasSolo = false;
    for (size_t ti = 0; ti < timeline.trackCount(); ++ti) {
        const Track* track = timeline.track(ti);
        if (track && track->type() == TrackType::Audio) {
            ++m_audioTracks;
            if (track->isSoloed()) hasSolo = true;
        }
    }

    for (size_t ti = 0; ti < timeline.trackCount(); ++ti) {
        const Track* track = timeline.track(ti);
        if (!track || track->type() != TrackType::Audio) continue;

        bool muted = track->isMuted();
        if (hasSolo && !track->isSoloed()) muted = true;
        if (muted) continue;

        // Track audio effects: this track's clips sum into a bus that runs
        // the chain block by block for the whole export (tails continue
        // past clip ends, as in playback).
        int busIndex = -1;
        if (track->audioFx().isActive()) {
            TrackBus bus;
            bus.chain = track->audioFx().clone();
            bus.chain.prepare(static_cast<double>(config.sampleRate), config.channels);
            m_buses.push_back(std::move(bus));
            busIndex = static_cast<int>(m_buses.size()) - 1;
        }

        // Expand the same synthetic clips as playback, resolving exclusively
        // through the immutable queue snapshot when supplied.
        std::vector<const AudioClip*> active;
        std::vector<std::unique_ptr<AudioClip>> nestedClips;
        for (size_t ci = 0; ci < track->clipCount(); ++ci) {
            const auto* clip = track->clip(ci);
            if (!clip || !clip->isEnabled()) continue;
            if (const auto* audio = dynamic_cast<const AudioClip*>(clip)) {
                active.push_back(audio);
            } else if (const auto* nested = dynamic_cast<const SequenceClip*>(clip)) {
                if (nested->timelineIn() >= window.endFrame || nested->timelineOut() <= window.startFrame)
                    continue;
                const size_t first = nestedClips.size();
                if (!timeline_audio::expandSequenceAudio(
                        *nested, &timeline, resolve, 0, nestedClips, {}, window)) {
                    m_lastError = "AudioMixdown: Unresolved, cyclic or too deeply nested audio "
                        "in sequence clip " + std::to_string(nested->id()) + " at tick " +
                        std::to_string(std::max(window.startFrame, nested->timelineIn()));
                    m_totalFrames = 0;
                    return;
                }
                for (size_t i = first; i < nestedClips.size(); ++i)
                    active.push_back(nestedClips[i].get());
            }
        }
        for (const auto* aclip : active) {
            if (aclip->mediaPath().empty()) continue;
            const auto clipId = aclip->id();
            const auto handles = timeline_audio::computeClipTransitionExtension(track, clipId);
            const auto region = timeline_audio::computeTimelineAudioRegion(
                *aclip, &window, handles.beforeTicks, handles.afterTicks);
            if (!region) continue;

            auto source = std::make_unique<ClipSource>();
            const auto start = outputFrame(region->timelineStartFrame);
            source->mixStart = start - firstOutput;
            source->mixFrames = outputFrame(region->timelineEndFrame) - start;
            if (source->mixFrames <= 0) continue;
            source->speed = std::max(1e-6, std::abs(aclip->speed()));
            source->maintainPitch = aclip->maintainPitch();
            source->sourceStart = outputFrame(region->sourceStartFrame);
            source->readStartTick = region->timelineStartFrame;
            source->clipOffsetTicks = region->timelineStartFrame - aclip->timelineIn();
            source->clipDurationTicks = aclip->duration();

            for (const auto& transition : track->transitions()) {
                if (transition.leftClipId != clipId && transition.rightClipId != clipId) continue;
                int64_t startTick, endTick;
                transition.getRange(startTick, endTick);
                if (endTick <= startTick) continue;
                source->transFades.push_back({startTick - aclip->timelineIn(),
                                              endTick - aclip->timelineIn(),
                                              transition.leftClipId == clipId});
            }

            // Open on the clip's chosen audio stream (-1 = auto/best) so the
            // export uses the SAME stream the user picked for preview.
            source->mediaPath        = aclip->mediaPath();
            source->audioStreamIndex = aclip->audioStreamIndex();
            source->knownOffline     = aclip->isOffline();

            // Channel fill effects (applied to stereo sources only).
            const auto& fxStack = aclip->effects();
            for (size_t ei = 0; ei < fxStack.effectCount(); ++ei) {
                const auto& fx = fxStack.effect(ei);
                if (!fx.isEnabled()) continue;
                if (fx.effectType() == EffectType::FillLeftWithRight ||
                    fx.effectType() == EffectType::FillRightWithLeft)
                    source->channelFills.push_back(fx.effectType());
            }

            // Per-clip audio FX chain (EQ / dynamics), state kept across blocks.
            if (aclip->hasProcessing()) {
                source->fx    = aclip->buildProcessingChain();
                source->hasFx = true;
            }

            source->busIndex     = busIndex;
            source->fadeInTicks = aclip->fadeInDuration();
            source->fadeOutTicks = aclip->fadeOutDuration();

            // ── Volume and pan ──────────────────────────────────────────
            // Keyframed volume (rubber band / ducking) follows the curve per
            // sample in mixClip(); otherwise one value for the clip.
            if (aclip->volume().keyframeCount() > 0) {
                source->volumeCurve = aclip->volume();
                source->volumeKeyed = true;
                source->volume = track->volume();
            } else {
                source->volume = track->volume() * aclip->volume().evaluate(0);
            }
            source->pan = timeline_audio::clipPan(*track, *aclip);

            m_clips.push_back(std::move(source));
        }
    }
    // The cursor advances monotonically. Do not visit every future and
    // retired clip in every block of a sparse timeline.
    m_byStart.resize(m_clips.size());
    std::iota(m_byStart.begin(), m_byStart.end(), size_t{0});
    std::sort(m_byStart.begin(), m_byStart.end(), [this](size_t a, size_t b) {
        return m_clips[a]->mixStart < m_clips[b]->mixStart;
    });
}

AudioMixStream::~AudioMixStream() = default;

int64_t AudioMixStream::read(float* out, int64_t frames)
{
    const int64_t blockFrames = std::min(frames, m_totalFrames - m_position);
    if (!out || blockFrames <= 0 || !m_lastError.empty()) return 0;

    const size_t blockSamples = static_cast<size_t>(blockFrames) * m_channels;
    std::fill(out, out + blockSamples, 0.0f);
    for (auto& bus : m_buses) bus.input.assign(blockSamples, 0.0f);
    const size_t priorActive = m_active.size();
    while (m_nextStart < m_byStart.size() &&
           m_clips[m_byStart[m_nextStart]]->mixStart < m_position + blockFrames) {
        m_active.push_back(m_byStart[m_nextStart++]);
    }
    // Preserve the exact floating point accumulation order across block sizes.
    if (m_active.size() != priorActive) std::sort(m_active.begin(), m_active.end());
    size_t keep = 0;
    for (const size_t index : m_active) {
        auto& clip = m_clips[index];
        float* target = clip->busIndex >= 0
            ? m_buses[static_cast<size_t>(clip->busIndex)].input.data() : out;
        mixClip(*clip, target, blockFrames);
        if (!m_lastError.empty()) return 0;
        if (clip->done) clip.reset();
        else m_active[keep++] = index;
    }
    m_active.resize(keep);
    // Track buses run every block (even with no clip in it) and add in.
    for (auto& bus : m_buses) {
        bus.chain.process(bus.input.data(), static_cast<int>(blockFrames));
        for (size_t i = 0; i < blockSamples; ++i) out[i] += bus.input[i];
    }
    // Master gain follows all bus effects, including their tails.
    if (m_masterVolume != 1.0f)
        for (size_t i = 0; i < blockSamples; ++i) out[i] *= m_masterVolume;
    if (!audiofx::allFinite(out, blockSamples)) {
        m_lastError = "AudioMixdown: Non-finite audio at output frame " + std::to_string(m_position);
        return 0;
    }
    m_position += blockFrames;
    return blockFrames;
}

namespace {

void applyChannelFills(const std::vector<EffectType>& fills, uint16_t channels,
                       float* src, int64_t frames)
{
    if (channels != 2) return;
    for (const EffectType fill : fills) {
        for (int64_t f = 0; f < frames; ++f) {
            float* frame = src + f * 2;
            if (fill == EffectType::FillLeftWithRight) frame[0] = frame[1];
            else                                       frame[1] = frame[0];
        }
    }
}

} // namespace

int64_t AudioMixStream::ClipSource::readProcessed(int64_t wanted, std::vector<float>& out,
                                                 std::vector<float>& fxScratch)
{
    const size_t ch = sourceChannels;
    // No latency: read, channel fills, effects - in place.
    if (!hasFx || fxLatency == 0) {
        const int64_t n = reader->read(wanted, out);
        if (n <= 0) return n;
        applyChannelFills(channelFills, sourceChannels, out.data(), n);
        if (hasFx) fx.process(out.data(), static_cast<int>(n));
        return n;
    }

    // Latency: keep `wanted` processed frames ahead. The effect's first
    // fxLatency output frames are its lead-in silence (dropped); once the
    // source ends, fxLatency frames of silence push its tail out.
    while (static_cast<int64_t>(fxAhead.size() / ch) < wanted) {
        int64_t n = 0;
        if (!fxSourceDone) {
            n = reader->read(wanted, fxScratch);
            if (n <= 0) { fxSourceDone = true; n = 0; }
            else applyChannelFills(channelFills, sourceChannels, fxScratch.data(), n);
        }
        if (fxSourceDone) {
            if (fxFlushLeft <= 0) break;
            n = std::min<int64_t>(fxFlushLeft, std::max<int64_t>(wanted, 1024));
            fxScratch.assign(static_cast<size_t>(n) * ch, 0.0f);
            fxFlushLeft -= n;
        }
        fx.process(fxScratch.data(), static_cast<int>(n));
        const int64_t drop = std::min(fxDrop, n);
        fxDrop -= drop;
        fxAhead.insert(fxAhead.end(),
                       fxScratch.begin() + static_cast<ptrdiff_t>(drop * ch),
                       fxScratch.begin() + static_cast<ptrdiff_t>(n * ch));
    }
    const int64_t give = std::min<int64_t>(wanted, static_cast<int64_t>(fxAhead.size() / ch));
    out.assign(fxAhead.begin(), fxAhead.begin() + static_cast<ptrdiff_t>(give * ch));
    fxAhead.erase(fxAhead.begin(), fxAhead.begin() + static_cast<ptrdiff_t>(give * ch));
    return give;
}

void AudioMixStream::mixClip(ClipSource& clip, float* out, int64_t blockFrames)
{
    if (!clip.started) {
        clip.started = true;
        auto file = std::make_unique<AudioFile>();
        if (!file->open(utf8ToPath(clip.mediaPath), clip.audioStreamIndex)) {
            // A clip already flagged offline at queue time can use the
            // existing missing-media policy. Newly lost media is a failure.
            if (!clip.knownOffline) {
                m_lastError = "AudioMixdown: Cannot open " + clip.mediaPath +
                    " (stream " + std::to_string(clip.audioStreamIndex) +
                    ", tick " + std::to_string(clip.readStartTick) + ")";
                spdlog::error("{}", m_lastError);
            }
            clip.release();
            return;
        }
        auto reader = std::make_unique<AudioRegionReader>();
        // A sped-up clip reads `speed` source frames per output frame, plus
        // a little more so time-stretching ends on real audio, not padding.
        const int64_t sourceFrames = clip.atSpeed()
            ? static_cast<int64_t>(std::ceil(
                  static_cast<double>(clip.mixFrames) * clip.speed)) +
                  static_cast<int64_t>(m_sampleRate) / 10
            : clip.mixFrames;
        if (!reader->begin(*file, clip.sourceStart, sourceFrames, m_sampleRate)) {
            // A requested range can lie beyond the audio stream of a longer
            // video. Otherwise an uninitializable reader is a failed source.
            const auto& info = file->info();
            const bool pastEnd = info.frames > 0 && info.sampleRate > 0 &&
                clip.sourceStart >= av_rescale(info.frames, m_sampleRate, info.sampleRate);
            if (!clip.knownOffline && !pastEnd) {
                m_lastError = "AudioMixdown: Cannot initialize reader for " + clip.mediaPath +
                    " (stream " + std::to_string(clip.audioStreamIndex) + ", tick " +
                    std::to_string(clip.readStartTick) + ")";
            }
            clip.release();
            return;
        }
        clip.sourceChannels = reader->channels();
        clip.outputRate     = static_cast<uint32_t>(m_sampleRate);
        if (clip.hasFx) {
            clip.fx.prepare(m_sampleRate, clip.sourceChannels);
            clip.fxLatency = std::max(0, clip.fx.latencyFrames());
            clip.fxDrop = clip.fxLatency;
            clip.fxFlushLeft = clip.fxLatency;
        }
        clip.file   = std::move(file);
        clip.reader = std::move(reader);
    }

    // The part of the clip's region that falls in this block. Blocks come in
    // order, so `first` is exactly where the previous block stopped reading.
    const int64_t limit = std::min(clip.mixFrames, m_totalFrames - clip.mixStart);
    const int64_t first = std::max<int64_t>(0, m_position - clip.mixStart);
    const int64_t last  = std::min(limit, m_position + blockFrames - clip.mixStart);
    if (last <= first) {
        if (first >= limit) clip.release();
        return;
    }

    const int64_t wanted = last - first;
    const int64_t framesRead = clip.readOutput(wanted, m_source, m_fxScratch);
    if (clip.reader->failed()) {
        m_lastError = "AudioMixdown: Decode failed for " + clip.mediaPath +
            " (stream " + std::to_string(clip.audioStreamIndex) + ", tick " +
            std::to_string(clip.readStartTick + av_rescale(first, kTicksPerSecond, m_sampleRate)) +
            ")";
        clip.release();
        return;
    }
    if (framesRead < wanted && !clip.knownOffline) {
        // A short read can be normal at EOF or after a decoder's final
        // padded frame. An absent source is not a normal short read.
        std::error_code ec;
        if (!std::filesystem::exists(utf8ToPath(clip.mediaPath), ec)) {
            m_lastError = "AudioMixdown: Cannot read " + clip.mediaPath + " (stream " +
                std::to_string(clip.audioStreamIndex) + ", tick " +
                std::to_string(clip.readStartTick + av_rescale(first, kTicksPerSecond, m_sampleRate)) +
                ")";
            clip.release();
            return;
        }
    }
    if (framesRead <= 0) {
        clip.release();
        return;
    }

    const uint16_t srcCh = clip.sourceChannels;
    const uint16_t outCh = m_channels;
    const float* src = m_source.data();
    float* dst = out + static_cast<size_t>(clip.mixStart + first - m_position) * outCh;
    float panL, panR;
    timeline_audio::computePan(clip.pan, srcCh, panL, panR);

    // Cut positions, fade durations and gain keyframes are all timeline ticks.
    // Speed changes which source sample is heard at each tick.
    const bool hasEnvelope = clip.volumeKeyed || clip.fadeInTicks > 0 ||
                             clip.fadeOutTicks > 0 || !clip.transFades.empty();
    const double ticksPerSample = static_cast<double>(kTicksPerSecond) / m_sampleRate;
    for (int64_t i = 0; i < framesRead; ++i, src += srcCh, dst += outCh) {
        float gain = clip.volume;
        if (hasEnvelope) {
            const double pos = clip.clipOffsetTicks + (first + i) * ticksPerSample;
            // An explicit fade-in holds the incoming handle silent through
            // the clip start, even if a transition requests earlier audio.
            if (clip.fadeInTicks > 0 && pos < clip.fadeInTicks)
                gain *= static_cast<float>(std::max(0.0, pos / clip.fadeInTicks));
            if (pos >= 0.0 && clip.fadeOutTicks > 0 &&
                pos > clip.clipDurationTicks - clip.fadeOutTicks)
                gain *= static_cast<float>(std::clamp(
                    (clip.clipDurationTicks - pos) / clip.fadeOutTicks, 0.0, 1.0));
            for (const auto& fade : clip.transFades) {
                const double t = std::clamp(
                    (pos - fade.startTick) / (fade.endTick - fade.startTick), 0.0, 1.0);
                gain *= static_cast<float>(fade.isLeft ? 1.0 - t : t);
            }
            if (clip.volumeKeyed) {
                const auto localTick = static_cast<int64_t>(std::max(0.0, pos));
                gain *= std::max(0.0f, clip.volumeCurve.evaluate(localTick));
            }
        }

        // Match AudioEngine::mixSource. Mono uses equal-power panning,
        // stereo uses balance, and multichannel sources map common channels.
        if (srcCh == 1 || srcCh == 2) {
            dst[0] += src[0] * gain * panL;
            if (outCh > 1) dst[1] += src[srcCh - 1] * gain * panR;
        } else {
            for (uint16_t c = 0; c < std::min(srcCh, outCh); ++c)
                dst[c] += src[c] * gain;
        }
    }

    // A short read means the source ran out: the clip is done.
    if (framesRead < wanted || first + framesRead >= limit) clip.release();
}

// ── AudioMixdown ────────────────────────────────────────────────────────────

MixdownResult AudioMixdown::mix(const Timeline& timeline,
                                 const AudioMixdownConfig& config,
                                 const MixdownProgressFn& progress)
{
    MixdownResult result;
    m_lastError.clear();

    AudioMixStream stream(timeline, config);
    if (!stream.isValid()) {
        if (!stream.lastError().empty()) m_lastError = stream.lastError();
        return result;
    }

    const int64_t totalFrames = stream.totalFrames();
    result.sampleRate  = stream.sampleRate();
    result.channels    = stream.channels();
    result.totalFrames = totalFrames;
    result.duration    = stream.duration();
    result.samples.resize(static_cast<size_t>(totalFrames) * result.channels, 0.0f);

    if (progress) progress(0.0f, "Mixing audio...");

    constexpr int64_t kBlockFrames = 1 << 16;   // ~1.4 s at 48 kHz
    for (int64_t pos = 0; pos < totalFrames;) {
        const int64_t framesMixed = stream.read(
            result.samples.data() + static_cast<size_t>(pos) * result.channels,
            std::min(kBlockFrames, totalFrames - pos));
        if (framesMixed <= 0) {
            m_lastError = stream.lastError().empty() ? "Audio mix ended unexpectedly" : stream.lastError();
            return {};
        }
        pos += framesMixed;
        if (progress)
            progress(static_cast<float>(pos) / static_cast<float>(totalFrames), "Mixing audio...");
    }

    if (progress) progress(1.0f, "Mix complete");
    spdlog::info("AudioMixdown: Mixed {} tracks, {} frames, {:.1f}s",
                 stream.audioTrackCount(), totalFrames, result.duration);
    return result;
}

bool AudioMixdown::mixToFile(const Timeline& timeline,
                              const std::filesystem::path& outputPath,
                              const AudioMixdownConfig& config,
                              const MixdownProgressFn& progress)
{
    auto result = mix(timeline, config, progress);
    if (!result.isValid()) return false;
    return writeWav(result, outputPath);
}

// ── AudioFileWriter ─────────────────────────────────────────────────────────

/// PCM 16-bit WAV, sizes patched into the header by finish().
struct AudioFileWriter::WavOut
{
    std::ofstream         out;
    std::filesystem::path path;
    uint32_t              sampleRate{0};
    uint16_t              channels{0};
    int64_t               frames{0};
    std::vector<int16_t>  converted;
};

/// FFmpeg encoder + muxer. Input collects in `fifo` until a whole encoder
/// frame is there, so the frames the encoder sees never depend on how the
/// caller splits its writes; only the last one may be short.
struct AudioFileWriter::EncodedOut
{
    AVFormatContext* fmt{nullptr};
    AVStream*        stream{nullptr};
    AVCodecContext*  ctx{nullptr};
    SwrContext*      swr{nullptr};
    AVFrame*         frame{nullptr};
    AVPacket*        pkt{nullptr};
    std::string      pathUtf8;
    uint16_t         channels{0};
    int              frameSize{0};
    int64_t          pts{0};
    int64_t          frames{0};
    bool             writeError{false};
    std::vector<float> fifo;
    size_t             fifoHead{0};

    ~EncodedOut()
    {
        if (pkt)   av_packet_free(&pkt);
        if (frame) av_frame_free(&frame);
        if (swr)   swr_free(&swr);
        if (ctx)   avcodec_free_context(&ctx);
        if (fmt) {
            if (fmt->pb && !(fmt->oformat->flags & AVFMT_NOFILE))
                avio_closep(&fmt->pb);
            avformat_free_context(fmt);
        }
    }

    void drain(bool flushing = false)
    {
        int status;
        while ((status = avcodec_receive_packet(ctx, pkt)) == 0) {
            pkt->stream_index = stream->index;
            av_packet_rescale_ts(pkt, ctx->time_base, stream->time_base);
            if (av_interleaved_write_frame(fmt, pkt) < 0) writeError = true;
            av_packet_unref(pkt);
        }
        if (status != (flushing ? AVERROR_EOF : AVERROR(EAGAIN))) writeError = true;
    }

    void encode(const float* samples, int chunk)
    {
        const uint8_t* srcData[] = { reinterpret_cast<const uint8_t*>(samples) };
        if (av_frame_make_writable(frame) < 0) {
            writeError = true;
            return;
        }
        frame->nb_samples = chunk;
        if (swr_convert(swr, frame->extended_data, chunk, srcData, chunk) != chunk) {
            writeError = true;
            return;
        }

        frame->pts = pts;
        pts += chunk;

        if (avcodec_send_frame(ctx, frame) < 0) {
            writeError = true;
            return;
        }
        drain();
    }
};

AudioFileWriter::AudioFileWriter() = default;
AudioFileWriter::~AudioFileWriter() = default;

bool AudioFileWriter::isOpen() const noexcept
{
    return m_wav || m_encoded;
}

int64_t AudioFileWriter::framesWritten() const noexcept
{
    if (m_wav) return m_wav->frames;
    if (m_encoded) return m_encoded->frames;
    return 0;
}

bool AudioFileWriter::open(const std::filesystem::path& outputPath, AudioCodec codec,
                           uint32_t sampleRate, uint16_t channels, int bitrate)
{
    m_wav.reset();
    m_encoded.reset();
    m_lastError.clear();
    if (sampleRate == 0 || channels == 0) {
        m_lastError = "AudioMixdown: invalid audio format";
        return false;
    }

    // WAV → a plain PCM-16 writer (no encoder/muxer needed).
    if (codec == AudioCodec::PCM_S16LE) {
        auto wav = std::make_unique<WavOut>();
        wav->out.open(outputPath, std::ios::binary);
        if (!wav->out.is_open()) {
            m_lastError = "AudioMixdown: Cannot open " + pathToUtf8(outputPath) + " for writing";
            spdlog::error("{}", m_lastError);
            return false;
        }
        wav->path       = outputPath;
        wav->sampleRate = sampleRate;
        wav->channels   = channels;

        // WAV header (PCM 16-bit); the two sizes are patched by finish().
        const uint16_t bitsPerSamp = 16;
        const uint32_t byteRate    = sampleRate * channels * (bitsPerSamp / 8);
        const uint16_t blockAlign  = static_cast<uint16_t>(channels * (bitsPerSamp / 8));
        const uint32_t sizePlaceholder = 0;
        const uint32_t fmtSize = 16;
        const uint16_t audioFmt = 1; // PCM
        auto& out = wav->out;
        out.write("RIFF", 4);
        out.write(reinterpret_cast<const char*>(&sizePlaceholder), 4);
        out.write("WAVE", 4);
        out.write("fmt ", 4);
        out.write(reinterpret_cast<const char*>(&fmtSize), 4);
        out.write(reinterpret_cast<const char*>(&audioFmt), 2);
        out.write(reinterpret_cast<const char*>(&channels), 2);
        out.write(reinterpret_cast<const char*>(&sampleRate), 4);
        out.write(reinterpret_cast<const char*>(&byteRate), 4);
        out.write(reinterpret_cast<const char*>(&blockAlign), 2);
        out.write(reinterpret_cast<const char*>(&bitsPerSamp), 2);
        out.write("data", 4);
        out.write(reinterpret_cast<const char*>(&sizePlaceholder), 4);
        if (!out) {
            m_lastError = "AudioMixdown: Cannot write " + pathToUtf8(outputPath);
            spdlog::error("{}", m_lastError);
            return false;
        }
        m_wav = std::move(wav);
        return true;
    }

    // Map our format → FFmpeg encoder id, container short-name, and the
    // sample format the encoder expects.  Hard-coding the sample format avoids
    // the deprecated AVCodec::sample_fmts query and is correct for these codecs.
    AVCodecID      codecId   = AV_CODEC_ID_AAC;
    const char*    fmtName   = "ipod";              // .m4a (MP4/AAC)
    AVSampleFormat sampleFmt = AV_SAMPLE_FMT_FLTP;
    bool           usesBitrate = true;
    switch (codec) {
        case AudioCodec::MP3:  codecId = AV_CODEC_ID_MP3;  fmtName = "mp3";  sampleFmt = AV_SAMPLE_FMT_FLTP; usesBitrate = true;  break;
        case AudioCodec::AAC:  codecId = AV_CODEC_ID_AAC;  fmtName = "ipod"; sampleFmt = AV_SAMPLE_FMT_FLTP; usesBitrate = true;  break;
        case AudioCodec::FLAC: codecId = AV_CODEC_ID_FLAC; fmtName = "flac"; sampleFmt = AV_SAMPLE_FMT_S16;  usesBitrate = false; break;
        case AudioCodec::PCM_F32LE: codecId = AV_CODEC_ID_PCM_F32LE; fmtName = "wav"; sampleFmt = AV_SAMPLE_FMT_FLT; usesBitrate = false; break;
        default: break;
    }

    auto enc = std::make_unique<EncodedOut>();
    enc->pathUtf8 = pathToUtf8(outputPath);
    enc->channels = channels;
    const std::string& outUtf8 = enc->pathUtf8;
    auto fail = [&](std::string message) {
        m_lastError = "AudioMixdown: " + std::move(message);
        spdlog::error("{}", m_lastError);
        return false;
    };

    const AVCodec* encoder = avcodec_find_encoder(codecId);
    if (!encoder)
        return fail("audio encoder not available in this build (codec id " +
                    std::to_string(static_cast<int>(codecId)) + ")");

    avformat_alloc_output_context2(&enc->fmt, nullptr, fmtName, outUtf8.c_str());
    if (!enc->fmt)
        return fail("failed to allocate output context for " + outUtf8);

    enc->stream = avformat_new_stream(enc->fmt, nullptr);
    enc->ctx = enc->stream ? avcodec_alloc_context3(encoder) : nullptr;
    if (!enc->stream || !enc->ctx)
        return fail("failed to create audio stream/encoder context");

    AVCodecContext* ctx = enc->ctx;
    ctx->sample_fmt  = sampleFmt;
    ctx->sample_rate = static_cast<int>(sampleRate);
    av_channel_layout_default(&ctx->ch_layout, channels);
    ctx->time_base   = {1, ctx->sample_rate};
    if (usesBitrate)
        ctx->bit_rate = bitrate > 0 ? bitrate : 192000;
    if (enc->fmt->oformat->flags & AVFMT_GLOBALHEADER)
        ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    if (avcodec_open2(ctx, encoder, nullptr) < 0)
        return fail("failed to open audio encoder");
    if (avcodec_parameters_from_context(enc->stream->codecpar, ctx) < 0)
        return fail("failed to set audio stream parameters");
    enc->stream->time_base = ctx->time_base;

    if (!(enc->fmt->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&enc->fmt->pb, outUtf8.c_str(), AVIO_FLAG_WRITE) < 0)
            return fail("failed to open output file: " + outUtf8);
    }
    if (avformat_write_header(enc->fmt, nullptr) < 0)
        return fail("failed to write container header for " + outUtf8);

    // Resample interleaved float (mix buffer) → the encoder's sample format.
    if (swr_alloc_set_opts2(&enc->swr,
                            &ctx->ch_layout, sampleFmt, ctx->sample_rate,
                            &ctx->ch_layout, AV_SAMPLE_FMT_FLT, static_cast<int>(sampleRate),
                            0, nullptr) < 0 || !enc->swr || swr_init(enc->swr) < 0)
        return fail("failed to init resampler");

    enc->frameSize = ctx->frame_size > 0 ? ctx->frame_size : 4096;

    enc->frame = av_frame_alloc();
    if (!enc->frame)
        return fail("failed to allocate audio frame");
    enc->frame->format      = sampleFmt;
    enc->frame->sample_rate = ctx->sample_rate;
    if (av_channel_layout_copy(&enc->frame->ch_layout, &ctx->ch_layout) < 0)
        return fail("failed to copy audio channel layout");
    enc->frame->nb_samples  = enc->frameSize;
    if (av_frame_get_buffer(enc->frame, 0) < 0)
        return fail("failed to allocate audio frame buffer");

    enc->pkt = av_packet_alloc();
    if (!enc->pkt)
        return fail("failed to allocate audio packet");

    m_encoded = std::move(enc);
    return true;
}

bool AudioFileWriter::write(const float* samples, int64_t frames)
{
    if (frames <= 0) return true;
    if (!samples || !isOpen()) return false;

    if (m_wav) {
        WavOut& wav = *m_wav;
        const size_t count = static_cast<size_t>(frames) * wav.channels;
        wav.converted.resize(count);
        for (size_t i = 0; i < count; ++i) {
            const float sample = std::clamp(samples[i], -1.0f, 1.0f);
            wav.converted[i] = static_cast<int16_t>(sample * 32767.0f);
        }
        wav.out.write(reinterpret_cast<const char*>(wav.converted.data()),
                      static_cast<std::streamsize>(count * sizeof(int16_t)));
        wav.frames += frames;
        if (!wav.out) {
            m_lastError = "AudioMixdown: error writing " + pathToUtf8(wav.path);
            return false;
        }
        return true;
    }

    EncodedOut& enc = *m_encoded;
    if (enc.writeError) return false;
    const size_t channels = enc.channels;
    enc.fifo.insert(enc.fifo.end(), samples, samples + static_cast<size_t>(frames) * channels);
    enc.frames += frames;

    const size_t frameSamples = static_cast<size_t>(enc.frameSize) * channels;
    while (!enc.writeError && enc.fifo.size() - enc.fifoHead >= frameSamples) {
        enc.encode(enc.fifo.data() + enc.fifoHead, enc.frameSize);
        enc.fifoHead += frameSamples;
    }
    enc.fifo.erase(enc.fifo.begin(), enc.fifo.begin() + static_cast<std::ptrdiff_t>(enc.fifoHead));
    enc.fifoHead = 0;

    if (enc.writeError) {
        m_lastError = "AudioMixdown: error writing encoded audio to " + enc.pathUtf8;
        return false;
    }
    return true;
}

bool AudioFileWriter::finish()
{
    if (m_wav) {
        std::unique_ptr<WavOut> wav = std::move(m_wav);
        const uint64_t bytes = static_cast<uint64_t>(wav->frames) * wav->channels * 2;
        // A RIFF size field is 32-bit; past 4 GB readers go by the file length.
        const uint32_t dataSize = static_cast<uint32_t>(std::min<uint64_t>(bytes, 0xFFFFFFFFull - 36));
        const uint32_t fileSize = 36 + dataSize;
        wav->out.seekp(4);
        wav->out.write(reinterpret_cast<const char*>(&fileSize), 4);
        wav->out.seekp(40);
        wav->out.write(reinterpret_cast<const char*>(&dataSize), 4);
        wav->out.close();
        if (wav->out.fail()) {
            m_lastError = "AudioMixdown: error finishing " + pathToUtf8(wav->path);
            spdlog::error("{}", m_lastError);
            return false;
        }
        spdlog::info("AudioMixdown: Wrote {} ({:.1f}s, {} Hz, {} ch)", pathToUtf8(wav->path),
                     static_cast<double>(wav->frames) / wav->sampleRate,
                     wav->sampleRate, wav->channels);
        return true;
    }

    if (!m_encoded) return false;
    std::unique_ptr<EncodedOut> enc = std::move(m_encoded);

    // The short last frame, then flush the encoder.
    const int64_t tail = static_cast<int64_t>(enc->fifo.size() / enc->channels);
    if (tail > 0 && !enc->writeError)
        enc->encode(enc->fifo.data(), static_cast<int>(tail));
    if (!enc->writeError && avcodec_send_frame(enc->ctx, nullptr) < 0)
        enc->writeError = true;
    if (!enc->writeError) enc->drain(true);
    if (!enc->writeError && av_write_trailer(enc->fmt) < 0)
        enc->writeError = true;
    if (enc->fmt->pb && !(enc->fmt->oformat->flags & AVFMT_NOFILE) &&
        avio_closep(&enc->fmt->pb) < 0)
        enc->writeError = true;

    if (enc->writeError) {
        m_lastError = "AudioMixdown: error writing encoded audio to " + enc->pathUtf8;
        spdlog::error("{}", m_lastError);
        return false;
    }
    spdlog::info("AudioMixdown: wrote {} ({:.1f}s)", enc->pathUtf8,
                 static_cast<double>(enc->frames) / enc->ctx->sample_rate);
    return true;
}

// ── AudioMixdown file output ────────────────────────────────────────────────

namespace {
bool writeResult(const MixdownResult& result, const std::filesystem::path& outputPath,
                 AudioCodec codec, int bitrate)
{
    if (!result.isValid()) return false;
    AudioFileWriter writer;
    return writer.open(outputPath, codec, result.sampleRate, result.channels, bitrate) &&
           writer.write(result.samples.data(), result.totalFrames) &&
           writer.finish();
}
} // namespace

// static
bool AudioMixdown::writeWav(const MixdownResult& result,
                             const std::filesystem::path& outputPath)
{
    return writeResult(result, outputPath, AudioCodec::PCM_S16LE, 0);
}

// static
bool AudioMixdown::writeAudioFile(const MixdownResult& result,
                                  const std::filesystem::path& outputPath,
                                  AudioCodec codec, int bitrate)
{
    return writeResult(result, outputPath, codec, bitrate);
}

// static
size_t AudioMixdown::estimateFileSize(const AudioMixdownConfig& config, double durationSec)
{
    switch (config.codec) {
        case AudioCodec::PCM_S16LE:
            return static_cast<size_t>(durationSec * config.sampleRate * config.channels * 2) + 44;
        case AudioCodec::PCM_F32LE:
            return static_cast<size_t>(durationSec * config.sampleRate * config.channels * 4) + 44;
        case AudioCodec::AAC:
        case AudioCodec::MP3:
            return static_cast<size_t>(durationSec * config.bitrate / 8);
        case AudioCodec::FLAC:
            // FLAC is ~60% of PCM
            return static_cast<size_t>(durationSec * config.sampleRate * config.channels * 2 * 0.6);
        default:
            return 0;
    }
}

} // namespace rt
