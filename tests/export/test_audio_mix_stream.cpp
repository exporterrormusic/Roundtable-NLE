/*
 * test_audio_mix_stream.cpp — block-wise audio export mixing.
 *
 * AudioMixStream mixes a block at a time, AudioRegionReader reads a source
 * region a block at a time and AudioFileWriter writes a file a block at a
 * time. Each must give exactly the same output as the one-shot path
 * whatever the block size: these tests use several block sizes, including
 * ones that cut through fades, transitions and resampler, decoder and
 * encoder frame boundaries.
 */

#include <gtest/gtest.h>

#include "AudioMixdown.h"
#include "Encoder.h"
#include "ExportIntegrity.h"
#include "Muxer.h"

#include "audio/AudioEngine.h"
#include "audio/AudioFile.h"
#include "audio/AudioPlaybackService.h"
#include "audio/AudioRegionReader.h"
#include "audiofx/Delay.h"
#include "audiofx/Dynamics.h"
#include "audiofx/FxChain.h"
#include "audiofx/ParametricEQ.h"
#include "effects/Effect.h"
#include "effects/EffectStack.h"
#include "playback/EngineContracts.h"
#include "playback/PlaybackController.h"
#include "project/Project.h"
#include "timeline/AudioClip.h"
#include "timeline/SequenceClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/Transition.h"
#include "Constants.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#ifdef ROUNDTABLE_HAS_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
}
#endif

namespace rt {
// Exercise the real device callback without opening a sound device.
struct AudioEngineTestAccess {
    static void render(AudioEngine& engine, float* output, unsigned long frames)
    {
        engine.m_state.store(TransportState::Playing);
        engine.onAudioCallback(output, frames, 0);
    }
};
} // namespace rt

using namespace rt;

namespace {

namespace fs = std::filesystem;

/// Per-test temp directory (ctest runs tests in parallel processes).
class TempDir
{
public:
    TempDir()
    {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        m_path = fs::temp_directory_path() /
                 (std::string("rt_mixstream_") + info->test_suite_name() + "_" + info->name());
        fs::remove_all(m_path);
        fs::create_directories(m_path);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(m_path, ec);
    }
    [[nodiscard]] const fs::path& path() const noexcept { return m_path; }

private:
    fs::path m_path;
};

/// A 32-bit float WAV of two tones plus a little noise, different per
/// channel, so resampling and filters all have something to chew on.
fs::path writeTestWav(const fs::path& path, uint32_t rate, uint16_t channels,
                      double seconds, uint32_t seed)
{
    std::ofstream f(path, std::ios::binary);
    if (!f) return {};

    const auto frames = static_cast<uint32_t>(seconds * rate);
    const uint32_t dataSize = frames * channels * 4;
    auto w32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto w16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4); w32(36 + dataSize); f.write("WAVE", 4);
    f.write("fmt ", 4); w32(16); w16(3 /* IEEE float */); w16(channels);
    w32(rate); w32(rate * channels * 4); w16(static_cast<uint16_t>(channels * 4)); w16(32);
    f.write("data", 4); w32(dataSize);

    uint32_t lcg = seed;
    for (uint32_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / rate;
        for (uint16_t c = 0; c < channels; ++c) {
            lcg = lcg * 1664525u + 1013904223u;
            const float noise = (static_cast<float>(lcg >> 8) / 16777216.0f - 0.5f) * 0.05f;
            const float v = 0.4f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * (220.0 + 55.0 * c) * t)) +
                            0.2f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 1375.0 * t)) + noise;
            f.write(reinterpret_cast<const char*>(&v), 4);
        }
    }
    return f ? path : fs::path{};
}

AudioClip* addAudioClip(Track* track, const fs::path& media, uint32_t rate, uint16_t channels,
                        double startSec, double durationSec, double sourceInSec,
                        double sourceSeconds)
{
    auto clip = std::make_unique<AudioClip>();
    clip->setMediaPath(media.string());
    clip->setSampleRate(rate);
    clip->setChannels(channels);
    clip->setTimelineIn(secondsToTicks(startSec));
    clip->setDuration(secondsToTicks(durationSec));
    clip->setSourceIn(secondsToTicks(sourceInSec));
    clip->setSourceDuration(secondsToTicks(sourceSeconds));
    AudioClip* raw = clip.get();
    track->addClip(std::move(clip));
    return raw;
}

/// Three audio tracks: fades, a cross-dissolve, EQ + dynamics, a channel
/// fill, pan/volume, 44.1 kHz sources in a 48 kHz mix, and a muted track.
struct MixFixture
{
    std::unique_ptr<Timeline> timeline = std::make_unique<Timeline>();
    Track* mutedTrack{nullptr};
    bool ok{false};

    explicit MixFixture(const fs::path& dir)
    {
        const auto stereo48 = writeTestWav(dir / "stereo48.wav", 48000, 2, 3.0, 1);
        const auto mono44   = writeTestWav(dir / "mono44.wav", 44100, 1, 3.0, 2);
        const auto stereo44 = writeTestWav(dir / "stereo44.wav", 44100, 2, 3.0, 3);
        if (stereo48.empty() || mono44.empty() || stereo44.empty()) return;

        Track* a1 = timeline->addAudioTrack("A1");
        Track* a2 = timeline->addAudioTrack("A2");
        Track* a3 = timeline->addAudioTrack("A3");
        if (!a1 || !a2 || !a3) return;

        AudioClip* c1 = addAudioClip(a1, stereo48, 48000, 2, 0.0, 1.5, 0.0, 3.0);
        c1->setFadeInDuration(secondsToTicks(0.2));
        c1->pan().setDefaultValue(-0.3f);
        c1->volume().setDefaultValue(0.8f);
        c1->effects().addEffect(createEffect(EffectType::FillLeftWithRight));
        static_cast<audiofx::ParametricEQ*>(
            c1->audioFx().add(audiofx::ProcessorKind::ParametricEQ))->loadVoicePreset();
        static_cast<audiofx::Dynamics*>(
            c1->audioFx().add(audiofx::ProcessorKind::Dynamics))->loadVoicePreset();

        AudioClip* c2 = addAudioClip(a1, mono44, 44100, 1, 1.5, 1.5, 0.25, 3.0);

        Transition dissolve;
        dissolve.type          = TransitionType::CrossDissolve;
        dissolve.duration      = secondsToTicks(0.4);
        dissolve.leftClipId    = c1->id();
        dissolve.rightClipId   = c2->id();
        dissolve.editPointTick = secondsToTicks(1.5);
        a1->addTransition(dissolve);

        AudioClip* c3 = addAudioClip(a2, stereo44, 44100, 2, 0.7, 1.9, 0.1, 3.0);
        c3->setFadeOutDuration(secondsToTicks(0.3));
        c3->pan().setDefaultValue(0.5f);
        c3->volume().setDefaultValue(1.2f);

        addAudioClip(a3, stereo48, 48000, 2, 0.0, 3.0, 0.0, 3.0);
        a3->setMuted(true);
        mutedTrack = a3;
        ok = true;
    }
};

float rms(const std::vector<float>& s)
{
    if (s.empty()) return 0.0f;
    double acc = 0.0;
    for (float v : s) acc += static_cast<double>(v) * v;
    return static_cast<float>(std::sqrt(acc / s.size()));
}

float maxAbsDiff(const std::vector<float>& a, const std::vector<float>& b)
{
    if (a.size() != b.size()) return INFINITY;
    float worst = 0.0f;
    for (size_t i = 0; i < a.size(); ++i) worst = std::max(worst, std::abs(a[i] - b[i]));
    return worst;
}

std::vector<float> streamAll(AudioMixStream& stream, int64_t blockFrames)
{
    std::vector<float> out(static_cast<size_t>(stream.totalFrames()) * stream.channels());
    int64_t pos = 0;
    while (pos < stream.totalFrames()) {
        const int64_t got = stream.read(out.data() + static_cast<size_t>(pos) * stream.channels(),
                                        std::min(blockFrames, stream.totalFrames() - pos));
        if (got <= 0) break;
        pos += got;
    }
    out.resize(static_cast<size_t>(pos) * stream.channels());
    return out;
}

std::vector<float> readerAll(AudioFile& file, int64_t start, int64_t frames, uint32_t rate,
                             int64_t blockFrames)
{
    AudioRegionReader reader;
    std::vector<float> all, block;
    if (!reader.begin(file, start, frames, rate)) return all;
    while (reader.read(blockFrames, block) > 0) all.insert(all.end(), block.begin(), block.end());
    return all;
}

} // namespace

// ── AudioRegionReader ───────────────────────────────────────────────────────

TEST(AudioRegionReader, SameRateMatchesOneShotRead)
{
    TempDir dir;
    const auto wav = writeTestWav(dir.path() / "a.wav", 48000, 2, 2.0, 7);
    AudioFile file;
    ASSERT_TRUE(file.open(wav));

    std::vector<float> expected;
    ASSERT_GT(file.readRegionResampled(1234, 50000, 48000, expected), 0);
    for (int64_t block : {1, 997, 4096, 200000}) {
        EXPECT_EQ(readerAll(file, 1234, 50000, 48000, block), expected) << "block " << block;
    }
}

TEST(AudioRegionReader, ResampledMatchesOneShotRead)
{
    TempDir dir;
    const auto wav = writeTestWav(dir.path() / "a.wav", 44100, 2, 2.0, 8);
    AudioFile file;
    ASSERT_TRUE(file.open(wav));

    // A region that starts mid-file and one that runs past the end.
    for (const auto [start, frames] : {std::pair<int64_t, int64_t>{1234, 50000},
                                       std::pair<int64_t, int64_t>{60000, 90000}}) {
        std::vector<float> expected;
        ASSERT_GT(file.readRegionResampled(start, frames, 48000, expected), 0);
        for (int64_t block : {1, 997, 4096, 200000}) {
            EXPECT_EQ(readerAll(file, start, frames, 48000, block), expected)
                << "start " << start << " block " << block;
        }
    }
}

TEST(AudioRegionReader, SeparatelyResampledPagesJoinSeamlessly)
{
    // Playback reads 44.1 kHz audio as independently resampled 48 kHz pages.
    // Each page used to carry its own sub-sample offset (its output grid was
    // anchored at a rounded position), so pages stepped at every join.
    TempDir dir;
    const auto wav = writeTestWav(dir.path() / "pages.wav", 44100, 2, 6.0, 9);
    AudioFile file;
    ASSERT_TRUE(file.open(wav));

    const int64_t page = 48000;
    std::vector<float> joined, chunk;
    for (int64_t start = 0; start < 5 * page; start += page) {
        ASSERT_EQ(file.readRegionResampled(start, page, 48000, chunk), page);
        joined.insert(joined.end(), chunk.begin(), chunk.end());
    }
    EXPECT_EQ(joined, readerAll(file, 0, 5 * page, 48000, 4096));
}

TEST(AudioRegionReader, SequentialCompressedReadsDecodeContinuously)
{
    // AAC decodes with an inter-frame overlap: a seek per read would put a
    // priming transient at every boundary. Sequential reads must continue
    // the decode and so match one long read exactly.
    TempDir dir;
    MixdownResult tone;
    tone.sampleRate = 48000;
    tone.channels = 2;
    tone.totalFrames = 48000 * 2;
    tone.duration = 2.0;
    tone.samples.resize(static_cast<size_t>(tone.totalFrames) * 2);
    for (int64_t i = 0; i < tone.totalFrames; ++i) {
        const float v = 0.5f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 440.0 * i / 48000.0));
        tone.samples[static_cast<size_t>(i) * 2] = v;
        tone.samples[static_cast<size_t>(i) * 2 + 1] = -v;
    }
    const auto m4a = dir.path() / "tone.m4a";
    if (!AudioMixdown::writeAudioFile(tone, m4a, AudioCodec::AAC, 192000))
        GTEST_SKIP() << "AAC encoder unavailable in this FFmpeg build";

    AudioFile oneShot;
    ASSERT_TRUE(oneShot.open(m4a));
    ASSERT_EQ(oneShot.backend(), AudioBackend::FFmpeg);
    std::vector<float> expected;
    const int64_t frames = oneShot.readRegion(1000, 80000, expected);
    ASSERT_EQ(frames, 80000);

    AudioFile sequential;
    ASSERT_TRUE(sequential.open(m4a));
    std::vector<float> got, block;
    for (int64_t pos = 1000; pos < 81000; pos += 3001) {
        const int64_t n = std::min<int64_t>(3001, 81000 - pos);
        ASSERT_EQ(sequential.readRegion(pos, n, block), n) << "at " << pos;
        got.insert(got.end(), block.begin(), block.end());
    }
    EXPECT_EQ(got, expected);

    // A non-sequential read afterwards seeks instead of continuing: it
    // matches a fresh file's read (a stale continuation would be off by
    // ~40000 frames).
    AudioFile fresh;
    ASSERT_TRUE(fresh.open(m4a));
    std::vector<float> again, freshRead;
    ASSERT_EQ(sequential.readRegion(40000, 8192, again), 8192);
    ASSERT_EQ(fresh.readRegion(40000, 8192, freshRead), 8192);
    EXPECT_LE(maxAbsDiff(again, freshRead), 1e-5f);
}

TEST(AudioRegionReader, CompressedSeekReadsMatchAContinuousDecode)
{
    // Decoding AAC from exactly a seek point (no pre-roll) got the first
    // samples wrong by up to 80% of the signal: a click at the start of every
    // playback page. Region reads must match one continuous decode.
    TempDir dir;
    MixdownResult tone;
    tone.sampleRate = 48000;
    tone.channels = 2;
    tone.totalFrames = 48000 * 4;
    tone.duration = 4.0;
    tone.samples.resize(static_cast<size_t>(tone.totalFrames) * 2);
    for (int64_t i = 0; i < tone.totalFrames; ++i) {
        const float v = 0.5f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 440.0 * i / 48000.0));
        tone.samples[static_cast<size_t>(i) * 2] = v;
        tone.samples[static_cast<size_t>(i) * 2 + 1] = -v;
    }
    const auto m4a = dir.path() / "tone.m4a";
    if (!AudioMixdown::writeAudioFile(tone, m4a, AudioCodec::AAC, 192000))
        GTEST_SKIP() << "AAC encoder unavailable in this FFmpeg build";

    AudioFile whole;
    ASSERT_TRUE(whole.open(m4a));
    std::vector<float> continuous;
    ASSERT_EQ(whole.readRegion(0, tone.totalFrames, continuous), tone.totalFrames);
    auto slice = [&](int64_t start, int64_t frames) {
        return std::vector<float>(continuous.begin() + start * 2,
                                  continuous.begin() + (start + frames) * 2);
    };

    for (int64_t start : {5000, 30000, 96000, 150001}) {
        AudioFile file;
        ASSERT_TRUE(file.open(m4a));
        std::vector<float> region;
        ASSERT_EQ(file.readRegion(start, 8192, region), 8192);
        EXPECT_LE(maxAbsDiff(region, slice(start, 8192)), 1e-5f) << "start " << start;
    }

    // Also after the file has decoded somewhere else (the playback case),
    // including a seek back to the very start (replaying a clip from its
    // first frame), which has nothing earlier to pre-roll through.
    for (int64_t start : {int64_t(30000), int64_t(0), int64_t(500)}) {
        AudioFile reused;
        ASSERT_TRUE(reused.open(m4a));
        std::vector<float> scratch, region;
        ASSERT_GT(reused.readRegion(120000, 4000, scratch), 0);
        ASSERT_EQ(reused.readRegion(start, 8192, region), 8192);
        EXPECT_LE(maxAbsDiff(region, slice(start, 8192)), 1e-5f) << "after decode, start " << start;
    }
}

TEST(AudioFileStreaming, CompressedReadAllStreamingMatchesReadAll)
{
    TempDir dir;
    MixdownResult tone;
    tone.sampleRate = 48000;
    tone.channels = 2;
    tone.totalFrames = 48000 * 2 + 333;
    tone.duration = static_cast<double>(tone.totalFrames) / 48000.0;
    tone.samples.resize(static_cast<size_t>(tone.totalFrames) * 2);
    for (size_t i = 0; i < tone.samples.size(); ++i)
        tone.samples[i] = 0.3f * static_cast<float>(std::sin(0.01 * static_cast<double>(i)));
    const auto m4a = dir.path() / "tone.m4a";
    if (!AudioMixdown::writeAudioFile(tone, m4a, AudioCodec::AAC, 128000))
        GTEST_SKIP() << "AAC encoder unavailable in this FFmpeg build";

    // One file for both: the streaming read rewinds to the start after
    // readAll() and must decode exactly like the first pass.
    AudioFile file;
    ASSERT_TRUE(file.open(m4a));
    ASSERT_EQ(file.backend(), AudioBackend::FFmpeg);
    const auto all = file.readAll();
    ASSERT_FALSE(all.empty());

    std::vector<float> streamed;
    const int64_t frames = file.readAllStreaming([&](const float* samples, int64_t n) {
        streamed.insert(streamed.end(), samples, samples + n * 2);
        return true;
    });
    EXPECT_EQ(frames, static_cast<int64_t>(all.size() / 2));
    EXPECT_EQ(streamed, all);
}

// ── AudioMixStream ──────────────────────────────────────────────────────────

TEST(AudioMixStream, SparseSourcesEnterAndLeaveInOriginalSumOrder)
{
    TempDir dir;
    Timeline timeline;
    for (int i = 0; i < 4; ++i) {
        auto* track = timeline.addAudioTrack("A" + std::to_string(i + 1));
        const auto wav = writeTestWav(dir.path() / (std::to_string(i) + ".wav"),
                                      48000, 2, 0.5, 1234 + i);
        ASSERT_FALSE(wav.empty());
        for (int j = 0; j < 12; ++j)
            addAudioClip(track, wav, 48000, 2, j + (3 - i) * 0.03125, 0.25, 0.0, 0.5);
    }
    AudioMixdownConfig cfg;
    cfg.endTime = 12.0;
    AudioMixStream whole(timeline, cfg);
    const auto samples = streamAll(whole, whole.totalFrames());
    ASSERT_GT(rms(samples), 0.01f);
    AudioMixStream blocks(timeline, cfg);
    EXPECT_EQ(streamAll(blocks, 431), samples);
}

TEST(AudioMixStream, NewlyMissingSourceFailsInsteadOfContributingSilence)
{
    TempDir dir;
    const auto wav = writeTestWav(dir.path() / "lost.wav", 48000, 2, 0.5, 42);
    ASSERT_FALSE(wav.empty());
    Timeline timeline;
    addAudioClip(timeline.addAudioTrack("A1"), wav, 48000, 2, 0.25, 0.25, 0.0, 0.5);
    AudioMixdownConfig cfg;
    AudioMixStream stream(timeline, cfg);
    ASSERT_TRUE(fs::remove(wav));
    std::vector<float> buf(12000 * stream.channels());
    EXPECT_EQ(stream.read(buf.data(), 12000), 12000);
    EXPECT_TRUE(stream.lastError().empty());
    EXPECT_EQ(stream.read(buf.data(), 12000), 0);
    EXPECT_NE(stream.lastError().find("lost.wav"), std::string::npos);
    EXPECT_EQ(stream.position(), 12000);
    AudioMixdown mix;
    EXPECT_FALSE(mix.mix(timeline, cfg).isValid());
    EXPECT_FALSE(mix.lastError().empty());
}

TEST(AudioMixStream, BlockSizeDoesNotChangeTheMix)
{
    TempDir dir;
    MixFixture fx(dir.path());
    ASSERT_TRUE(fx.ok);

    for (const auto [startSec, endSec] : {std::pair<double, double>{0.0, 0.0},
                                          std::pair<double, double>{0.9, 2.2}}) {
        AudioMixdownConfig cfg;
        cfg.sampleRate = 48000;
        cfg.channels = 2;
        cfg.startTime = startSec;
        cfg.endTime = endSec;
        cfg.masterVolume = 0.9f;

        AudioMixdown mixdown;
        const MixdownResult whole = mixdown.mix(*fx.timeline, cfg);
        ASSERT_TRUE(whole.isValid());
        if (rms(whole.samples) < 1e-3f) GTEST_SKIP() << "No audio backend available to read WAV";

        for (int64_t block : {1, 7, 997, 4096, 1 << 20}) {
            AudioMixStream stream(*fx.timeline, cfg);
            ASSERT_TRUE(stream.isValid());
            EXPECT_EQ(streamAll(stream, block), whole.samples)
                << "range " << startSec << "-" << endSec << " block " << block;
        }
    }
}


// ── Track audio effects (bus) ───────────────────────────────────────────────

namespace {

/// A1 holds a 1 s clip at 0 s; the render runs to 2 s so a tail can show.
/// Track effect: a plain 0.5 s echo (no feedback, flat filters).
struct BusFixture
{
    Timeline timeline;
    Track* a1{nullptr};
    bool ok{false};

    explicit BusFixture(const fs::path& dir, bool withTrackFx)
    {
        const auto wav = writeTestWav(dir / "bus.wav", 48000, 2, 1.0, 4);
        if (wav.empty()) return;
        a1 = timeline.addAudioTrack("A1");
        addAudioClip(a1, wav, 48000, 2, 0.0, 1.0, 0.0, 1.0);
        if (withTrackFx) {
            audiofx::FxChain chain;
            auto* d = static_cast<audiofx::ParamProcessor*>(chain.add(audiofx::ProcessorKind::Delay));
            d->setParam(audiofx::Delay::Time, 500.0f);
            d->setParam(audiofx::Delay::Feedback, 0.0f);
            d->setParam(audiofx::Delay::LowCut, 20.0f);
            d->setParam(audiofx::Delay::HighCut, 20000.0f);
            d->setParam(audiofx::Delay::Wet, 100.0f);
            a1->setAudioFx(std::move(chain));
        }
        ok = true;
    }
};

AudioMixdownConfig busConfig()
{
    AudioMixdownConfig cfg;
    cfg.sampleRate = 48000;
    cfg.channels = 2;
    cfg.startTime = 0.0;
    cfg.endTime = 2.0;
    return cfg;
}

float rmsOfRange(const std::vector<float>& mix, double fromSec, double toSec)
{
    const auto a = static_cast<size_t>(fromSec * 48000) * 2;
    const auto b = std::min(mix.size(), static_cast<size_t>(toSec * 48000) * 2);
    double acc = 0.0;
    for (size_t i = a; i < b; ++i) acc += static_cast<double>(mix[i]) * mix[i];
    return b > a ? static_cast<float>(std::sqrt(acc / static_cast<double>(b - a))) : 0.0f;
}

} // namespace

TEST(AudioMixStream, TrackEffectTailContinuesPastTheClip)
{
    TempDir dir;
    BusFixture plain(dir.path(), false);
    BusFixture echoed(dir.path(), true);
    ASSERT_TRUE(plain.ok && echoed.ok);

    AudioMixdown mixdown;
    const MixdownResult dry = mixdown.mix(plain.timeline, busConfig());
    const MixdownResult wet = mixdown.mix(echoed.timeline, busConfig());
    ASSERT_TRUE(dry.isValid() && wet.isValid());
    if (rms(dry.samples) < 1e-3f) GTEST_SKIP() << "No audio backend available to read WAV";

    // After the clip ends (1.0-1.5 s) the plain mix is silent, the echoed
    // one still carries the 0.5-1.0 s echo.
    EXPECT_LT(rmsOfRange(dry.samples, 1.05, 1.45), 1e-4f);
    EXPECT_GT(rmsOfRange(wet.samples, 1.05, 1.45), 0.02f);
    // And it is gone once the echo has played out.
    EXPECT_LT(rmsOfRange(wet.samples, 1.55, 1.95), 1e-4f);
}

TEST(AudioMixStream, TrackEffectMixIsTheSameForAnyBlockSize)
{
    TempDir dir;
    BusFixture fx(dir.path(), true);
    ASSERT_TRUE(fx.ok);
    AudioMixdown mixdown;
    const MixdownResult whole = mixdown.mix(fx.timeline, busConfig());
    ASSERT_TRUE(whole.isValid());
    if (rms(whole.samples) < 1e-3f) GTEST_SKIP() << "No audio backend available to read WAV";
    for (int64_t block : {7, 997, 4096}) {
        AudioMixStream stream(fx.timeline, busConfig());
        EXPECT_EQ(streamAll(stream, block), whole.samples) << "block " << block;
    }
}


TEST(AudioMixStream, KeyframedClipVolumeFollowsTheCurve)
{
    TempDir dir;
    const auto wav = writeTestWav(dir.path() / "kf.wav", 48000, 2, 2.0, 5);
    ASSERT_FALSE(wav.empty());
    auto mixWith = [&](bool keyed) {
        Timeline timeline;
        Track* a1 = timeline.addAudioTrack("A1");
        AudioClip* clip = addAudioClip(a1, wav, 48000, 2, 0.0, 2.0, 0.0, 2.0);
        if (keyed) {
            // Full level for the first second, silent in the second.
            clip->volume().addKeyframe(0, 1.0f);
            clip->volume().addKeyframe(secondsToTicks(0.9), 1.0f);
            clip->volume().addKeyframe(secondsToTicks(1.0), 0.0f);
        }
        AudioMixdownConfig cfg;
        cfg.sampleRate = 48000;
        cfg.channels = 2;
        AudioMixdown mixdown;
        return mixdown.mix(timeline, cfg).samples;
    };
    const auto flat = mixWith(false);
    const auto keyed = mixWith(true);
    if (rms(flat) < 1e-3f) GTEST_SKIP() << "No audio backend available to read WAV";
    ASSERT_EQ(flat.size(), keyed.size());
    // First half identical, second half silent.
    for (size_t i = 0; i < static_cast<size_t>(0.8 * 48000) * 2; ++i)
        ASSERT_FLOAT_EQ(keyed[i], flat[i]) << i;
    for (size_t i = static_cast<size_t>(1.05 * 48000) * 2; i < keyed.size(); ++i)
        ASSERT_EQ(keyed[i], 0.0f) << i;
}

// ── Clip speed (Speed/Duration) ─────────────────────────────────────────────

namespace {

/// Stereo float WAV whose every sample equals its own time in seconds, so a
/// mixed sample's value says which source moment it came from.
fs::path writeSecondsRampWav(const fs::path& path, double seconds)
{
    std::ofstream f(path, std::ios::binary);
    if (!f) return {};
    const uint32_t rate = 48000;
    const auto frames = static_cast<uint32_t>(seconds * rate);
    const uint32_t dataSize = frames * 2 * 4;
    auto w32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto w16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4); w32(36 + dataSize); f.write("WAVE", 4);
    f.write("fmt ", 4); w32(16); w16(3); w16(2);
    w32(rate); w32(rate * 2 * 4); w16(8); w16(32);
    f.write("data", 4); w32(dataSize);
    for (uint32_t i = 0; i < frames; ++i) {
        const float v = static_cast<float>(i) / static_cast<float>(rate);
        f.write(reinterpret_cast<const char*>(&v), 4);
        f.write(reinterpret_cast<const char*>(&v), 4);
    }
    return f ? path : fs::path{};
}

/// Median of the left channel over output frames [from, to).
float medianLeftOf(const std::vector<float>& mix, int64_t from, int64_t to)
{
    std::vector<float> v;
    for (int64_t i = from; i < to; ++i) v.push_back(mix[static_cast<size_t>(i) * 2]);
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

} // namespace

// The bug: export read every clip at 1x, so a 2.5x clip's audio fell
// further behind its video every second (Marian, scarlet at 2.5x).
TEST(AudioMixStream, SpedUpClipPlaysItsSourceAtClipSpeed)
{
    TempDir dir;
    const auto wav = writeSecondsRampWav(dir.path() / "ramp.wav", 20.0);
    ASSERT_FALSE(wav.empty());
    for (const bool maintainPitch : {false, true}) {
        SCOPED_TRACE(maintainPitch ? "preserve pitch" : "resample");
        Timeline timeline;
        Track* a1 = timeline.addAudioTrack("A1");
        // Timeline 1..5 s shows source 2 s onward at 2.5x (2..12 s).
        AudioClip* clip = addAudioClip(a1, wav, 48000, 2, 1.0, 4.0, 2.0, 20.0);
        clip->setSpeed(2.5);
        clip->setMaintainPitch(maintainPitch);

        AudioMixdownConfig cfg;
        cfg.sampleRate = 48000;
        cfg.channels = 2;
        AudioMixdown mixdown;
        const MixdownResult mix = mixdown.mix(timeline, cfg);
        ASSERT_TRUE(mix.isValid());
        if (rms(mix.samples) < 1e-3f) GTEST_SKIP() << "No audio backend available to read WAV";

        for (const double t : {1.5, 3.0, 4.5}) {
            SCOPED_TRACE(t);
            const auto at = static_cast<int64_t>(t * 48000);
            const float heard = medianLeftOf(mix.samples, at, at + 1024);
            const double expected = 2.0 + (t - 1.0) * 2.5 + 512.0 / 48000.0 * 2.5;
            EXPECT_NEAR(heard, expected, 0.06);   // 60 ms of source
        }
    }
}

TEST(AudioMixStream, SpedUpClipMixIsTheSameForAnyBlockSize)
{
    TempDir dir;
    const auto wav = writeTestWav(dir.path() / "tone.wav", 48000, 2, 12.0, 7);
    ASSERT_FALSE(wav.empty());
    for (const bool maintainPitch : {false, true}) {
        SCOPED_TRACE(maintainPitch ? "preserve pitch" : "resample");
        Timeline timeline;
        Track* a1 = timeline.addAudioTrack("A1");
        AudioClip* clip = addAudioClip(a1, wav, 48000, 2, 0.5, 3.0, 1.0, 12.0);
        clip->setSpeed(2.5);
        clip->setMaintainPitch(maintainPitch);
        AudioMixdownConfig cfg;
        cfg.sampleRate = 48000;
        cfg.channels = 2;
        AudioMixdown mixdown;
        const MixdownResult whole = mixdown.mix(timeline, cfg);
        ASSERT_TRUE(whole.isValid());
        if (rms(whole.samples) < 1e-3f) GTEST_SKIP() << "No audio backend available to read WAV";
        for (int64_t block : {1, 997, 4096, 1 << 20}) {
            AudioMixStream stream(timeline, cfg);
            EXPECT_EQ(streamAll(stream, block), whole.samples) << "block " << block;
        }
    }
}

namespace {
std::vector<float> previewBlock(Timeline& timeline, int64_t start, float master)
{
    AudioEngine engine;
    PlaybackController playback;
    playback.setTimeline(&timeline);
    AudioPlaybackService service;
    service.setProject(timeline.owningProject());
    service.setTimeline(&timeline);
    service.setAudioEngine(&engine);
    service.setPlaybackController(&playback);
    service.loadSources(true);
    EXPECT_TRUE(engine.hasTrackSources());
    engine.seekToFrame(start);
    engine.setMasterVolume(master);
    std::vector<float> samples(128);
    AudioEngineTestAccess::render(engine, samples.data(), 64);
    return samples;
}
} // namespace

TEST(AudioMixStream, DisabledClipsSoloPanAndGainMatchDeviceFreePlayback)
{
    TempDir dir;
    for (uint16_t channels : {1, 2}) {
        SCOPED_TRACE(channels);
        const auto wav = writeTestWav(dir.path() / "preview.wav", 48000, channels, 1.0, 13);
        ASSERT_FALSE(wav.empty());
        Timeline timeline;
        auto* track = timeline.addAudioTrack("Audible");
        track->setSoloed(true);
        track->setVolume(0.6f);
        track->setPan(0.25f);
        auto* clip = addAudioClip(track, wav, 48000, channels, 0.25, 0.5, 0.125, 1.0);
        clip->volume().addKeyframe(0, 0.3f);
        clip->volume().addKeyframe(24000, 0.8f);
        // Playback samples static pan at clip-local zero, even on a later cut.
        clip->pan().addKeyframe(0, -0.5f);
        clip->pan().addKeyframe(4800, 1.0f);
        auto* disabled = timeline.addAudioTrack("Disabled clip");
        disabled->setSoloed(true);
        addAudioClip(disabled, dir.path() / "absent.wav", 48000, 2, 0, 1, 0, 1)->setEnabled(false);
        auto* muted = timeline.addAudioTrack("Muted solo");
        muted->setMuted(true);
        muted->setSoloed(true);
        addAudioClip(muted, wav, 48000, channels, 0, 1, 0, 1);
        addAudioClip(timeline.addAudioTrack("Other"), wav, 48000, channels, 0, 1, 0, 1);

        constexpr int64_t tick = 16016;
        AudioMixdownConfig cfg;
        cfg.startTime = ticksToSeconds(tick);
        cfg.endTime = ticksToSeconds(tick + 64);
        cfg.masterVolume = 0.75f;
        const auto preview = previewBlock(timeline, tick, cfg.masterVolume);
        ASSERT_GT(rms(preview), 0.01f);
        AudioMixStream stream(timeline, cfg);
        ASSERT_EQ(stream.totalFrames(), 64);
        EXPECT_LT(maxAbsDiff(streamAll(stream, 11), preview), 1e-5f);
    }
}

TEST(AudioMixStream, MonoImpulseAt44100MatchesBothHardPansIn48000Playback)
{
    TempDir dir;
    const auto wav = dir.path() / "pulse.wav";
    AudioFileWriter writer;
    ASSERT_TRUE(writer.open(wav, AudioCodec::PCM_F32LE, 44100, 1));
    std::vector<float> pulse(4410, 0.0f);
    pulse[441] = 0.8f; // 10 ms, or sample 480 at the output rate.
    ASSERT_TRUE(writer.write(pulse.data(), 4410));
    ASSERT_TRUE(writer.finish());

    Timeline timeline;
    auto* clip = addAudioClip(timeline.addAudioTrack("Pulse"), wav, 44100, 1, 0, 0.1, 0, 0.1);
    AudioMixdownConfig cfg;
    cfg.startTime = ticksToSeconds(448);
    cfg.endTime = ticksToSeconds(512);
    for (int side : {0, 1}) {
        SCOPED_TRACE(side);
        clip->pan().setDefaultValue(side == 0 ? -1.0f : 1.0f);
        const auto preview = previewBlock(timeline, 448, 1.0f);
        AudioMixStream stream(timeline, cfg);
        const auto samples = streamAll(stream, 7);
        ASSERT_EQ(samples.size(), 128u);
        EXPECT_GT(samples[64 + side], 0.5f);
        EXPECT_NEAR(samples[64 + 1 - side], 0.0f, 1e-6f);
        EXPECT_LT(maxAbsDiff(samples, preview), 1e-5f);
    }
}

TEST(AudioMixStream, RangeStartingAtCutKeepsOutgoingHandleAndAlignsShortIncomingSource)
{
    TempDir dir;
    const auto wav = writeSecondsRampWav(dir.path() / "cut.wav", 2.0);
    ASSERT_FALSE(wav.empty());
    Timeline timeline;
    auto* track = timeline.addAudioTrack("A1");
    auto* left = addAudioClip(track, wav, 48000, 2, 0, 1, 0, 2);
    auto* right = addAudioClip(track, wav, 48000, 2, 1, 1, 0, 2);
    Transition dissolve;
    dissolve.type = TransitionType::CrossDissolve;
    dissolve.duration = 9600;
    dissolve.editPointTick = 48000;
    dissolve.leftClipId = left->id();
    dissolve.rightClipId = right->id();
    track->addTransition(dissolve);
    AudioMixdownConfig cfg;
    AudioMixStream whole(timeline, cfg);
    const auto all = streamAll(whole, 1024);
    ASSERT_EQ(all.size(), 2u * 96000);
    cfg.startTime = 1.0;
    cfg.endTime = ticksToSeconds(48000 + 3203);
    AudioMixStream range(timeline, cfg);
    const auto slice = streamAll(range, 103);
    ASSERT_EQ(slice.size(), 2u * 3203);
    EXPECT_NEAR(slice[0], 0.5f, 1e-5f);
    EXPECT_NEAR(slice[2400 * 2], 0.3f, 1e-5f);
    EXPECT_TRUE(std::equal(slice.begin(), slice.end(), all.begin() + 96000));
    const auto preview = previewBlock(timeline, 48000, 1.0f);
    EXPECT_LT(maxAbsDiff({slice.begin(), slice.begin() + 128}, preview), 1e-5f);
}

TEST(AudioMixStream, RetimedCrossfadeAndClipFadesStayAtTheirTimelineTicks)
{
    TempDir dir;
    const auto wav = dir.path() / "flat.wav";
    AudioFileWriter writer;
    ASSERT_TRUE(writer.open(wav, AudioCodec::PCM_F32LE, 48000, 1));
    std::vector<float> tone(480000, 0.8f);
    ASSERT_TRUE(writer.write(tone.data(), 480000));
    ASSERT_TRUE(writer.finish());

    Timeline timeline;
    auto* track = timeline.addAudioTrack("A1");
    auto* left = addAudioClip(track, wav, 48000, 1, 0, 4, 0, 10);
    auto* right = addAudioClip(track, wav, 48000, 1, 4, 2, 1, 10);
    left->setSpeed(2.0);
    right->setSpeed(0.5);
    left->setMaintainPitch(false);
    right->setMaintainPitch(false);
    left->pan().setDefaultValue(-1.0f);
    right->pan().setDefaultValue(1.0f);
    left->setFadeInDuration(48000);
    right->setFadeOutDuration(24000);
    Transition fade;
    fade.type = TransitionType::CrossDissolve;
    fade.duration = 48000;
    fade.editPointTick = 4 * 48000;
    fade.leftClipId = left->id();
    fade.rightClipId = right->id();
    track->addTransition(fade);

    AudioMixdownConfig cfg;
    AudioMixStream full(timeline, cfg);
    const auto mix = streamAll(full, 997);
    ASSERT_EQ(mix.size(), 6u * 48000 * 2);
    const auto check = [&](double time, float l, float r) {
        SCOPED_TRACE(time);
        const auto tick = secondsToTicks(time);
        EXPECT_NEAR(mix[2 * tick], l, 1e-5f);
        EXPECT_NEAR(mix[2 * tick + 1], r, 1e-5f);
        const auto preview = previewBlock(timeline, tick, 1.0f);
        EXPECT_NEAR(preview[0], l, 1e-5f);
        EXPECT_NEAR(preview[1], r, 1e-5f);
    };
    check(0.25, 0.2f, 0.0f);
    check(2.00, 0.8f, 0.0f);
    check(3.75, 0.6f, 0.2f);
    check(4.00, 0.4f, 0.4f);
    check(4.25, 0.2f, 0.6f);
    check(4.50, 0.0f, 0.8f);
    check(5.75, 0.0f, 0.4f);
    cfg.startTime = 3.75;
    cfg.endTime = 4.25;
    AudioMixStream range(timeline, cfg);
    const auto samples = streamAll(range, 113);
    ASSERT_EQ(samples.size(), 48000u);
    EXPECT_TRUE(std::equal(samples.begin(), samples.end(), mix.begin() + 360000));

    // An explicit fade-in must not play the otherwise audible pre-roll
    // and then jump down to zero at the beginning of the clip.
    right->setFadeInDuration(24000);
    cfg.endTime = 4.5;
    AudioMixStream manual(timeline, cfg);
    const auto faded = streamAll(manual, 127);
    ASSERT_EQ(faded.size(), 72000u);
    EXPECT_NEAR(faded[1], 0.0f, 1e-5f);
    EXPECT_NEAR(faded[24001], 0.0f, 1e-5f);
    EXPECT_NEAR(faded[48001], 0.3f, 1e-5f);
    const auto preRoll = previewBlock(timeline, secondsToTicks(3.75), 1.0f);
    EXPECT_NEAR(preRoll[1], 0.0f, 1e-5f);
}

TEST(AudioMixStream, ClipEffectsRunBeforeSpeedConversionAndMasterFollowsTrackBus)
{
    TempDir dir;
    const auto wav = writeTestWav(dir.path() / "fx.wav", 48000, 2, 1.0, 37);
    ASSERT_FALSE(wav.empty());
    Timeline timeline;
    auto* track = timeline.addAudioTrack("A1");
    auto* clip = addAudioClip(track, wav, 48000, 2, 0, 0.5, 0, 1);
    clip->setSpeed(2.0);
    clip->setMaintainPitch(false);
    clip->effects().addEffect(createEffect(EffectType::FillLeftWithRight));
    static_cast<audiofx::ParametricEQ*>(clip->audioFx().add(
        audiofx::ProcessorKind::ParametricEQ))->loadVoicePreset();
    clip->audioFx().add(audiofx::ProcessorKind::DeHum);
    clip->audioFx().add(audiofx::ProcessorKind::HologramVoice);
    audiofx::FxChain bus;
    static_cast<audiofx::Dynamics*>(bus.add(
        audiofx::ProcessorKind::Dynamics))->loadVoicePreset();
    track->setAudioFx(std::move(bus));

    AudioMixdownConfig cfg;
    cfg.masterVolume = 0.35f;
    const auto preview = previewBlock(timeline, 0, cfg.masterVolume);
    ASSERT_GT(rms(preview), 1e-4f);
    AudioMixStream a(timeline, cfg), b(timeline, cfg);
    const auto samples = streamAll(a, 37);
    ASSERT_EQ(samples.size(), 48000u);
    EXPECT_LT(maxAbsDiff({samples.begin(), samples.begin() + 128}, preview), 1e-5f);
    EXPECT_LT(maxAbsDiff(samples, streamAll(b, 4096)), 1e-5f);
    cfg.masterVolume = 1.0f;
    AudioMixStream unity(timeline, cfg);
    auto expected = streamAll(unity, 37);
    for (auto& sample : expected) sample *= 0.35f;
    EXPECT_EQ(samples, expected);
}

TEST(AudioMixStream, QueuedSnapshotKeepsNestedAudioTrimAndRepeatedInstances)
{
    TempDir dir;
    const auto wav = writeSecondsRampWav(dir.path() / "child.wav", 2.0);
    ASSERT_FALSE(wav.empty());
    auto project = Project::createNew("Root");
    auto* parent = project->timeline();
    auto* child = project->addSequence("Child");
    addAudioClip(child->track(1), wav, 48000, 2, 0.1, 1.5, 0.2, 2);
    auto* muted = child->addAudioTrack("Muted child");
    muted->setMuted(true);
    addAudioClip(muted, dir.path() / "missing.wav", 48000, 2, 0, 1, 0, 1);
    auto* host = parent->track(1);
    host->setVolume(0.5f);
    for (int64_t start : {0, 24000}) {
        auto nested = std::make_unique<SequenceClip>();
        nested->setSequenceIndex(1);
        nested->setTimelineIn(start);
        nested->setDuration(12000);
        nested->setSourceIn(14400);
        host->addClip(std::move(nested));
    }
    ASSERT_TRUE(project->refreshSequenceReferences());
    const auto preview = previewBlock(*parent, 0, 1.0f);
    AudioMixdownConfig cfg;
    AudioMixStream direct(*parent, cfg);
    const auto original = streamAll(direct, 256);
    ASSERT_EQ(original.size(), 2u * 36000);
    EXPECT_NEAR(original[0], 0.2f, 1e-5f);
    EXPECT_EQ(original[12000 * 2], 0.0f);
    EXPECT_NEAR(original[24000 * 2], 0.2f, 1e-5f);
    EXPECT_LT(maxAbsDiff({original.begin(), original.begin() + 128}, preview), 1e-5f);

    RenderSnapshot snapshot;
    snapshot.timeline = parent->cloneForSnapshot();
    snapshot.sequences.push_back(snapshot.timeline);
    snapshot.sequences.emplace_back(child->cloneForSnapshot());
    project.reset();
    AudioMixStream queued(*snapshot.timeline, cfg, &snapshot);
    snapshot = {};
    EXPECT_EQ(streamAll(queued, 997), original);
}

TEST(AudioMixStream, NestedTrimSkipsRetimedSourceAndRespectsChildSoloAndZeroGain)
{
    TempDir dir;
    const auto wav = writeSecondsRampWav(dir.path() / "trim.wav", 5.0);
    ASSERT_FALSE(wav.empty());
    auto project = Project::createNew("Root");
    auto* parent = project->timeline();
    auto* child = project->addSequence("Child");
    auto* chosen = child->track(1);
    chosen->setSoloed(true);
    auto* clip = addAudioClip(chosen, wav, 48000, 2, 0, 2, 0.25, 5);
    clip->setSpeed(2.0);
    clip->setMaintainPitch(false);
    auto* zero = child->addAudioTrack("Soloed at zero gain");
    zero->setSoloed(true);
    zero->setVolume(0.0f);
    addAudioClip(zero, wav, 48000, 2, 0, 2, 0, 5);
    addAudioClip(child->addAudioTrack("Not soloed"), wav, 48000, 2, 0, 2, 0, 5);
    auto nest = std::make_unique<SequenceClip>();
    nest->setSequenceIndex(1);
    nest->setSourceIn(48000);
    nest->setDuration(24000);
    parent->track(1)->addClip(std::move(nest));
    ASSERT_TRUE(project->refreshSequenceReferences());
    const auto preview = previewBlock(*parent, 0, 1.0f);
    AudioMixStream stream(*parent, {});
    const auto samples = streamAll(stream, 257);
    ASSERT_EQ(samples.size(), 48000u);
    EXPECT_NEAR(samples[0], 2.25f, 1e-5f);
    EXPECT_NEAR(samples[24000], 2.75f, 1e-5f);
    EXPECT_LT(maxAbsDiff({samples.begin(), samples.begin() + 128}, preview), 1e-5f);
}

TEST(AudioMixStream, UnresolvedOrCyclicNestedAudioFailsOnlyInTheAudibleRange)
{
    auto parent = std::make_shared<Timeline>();
    auto child = std::make_shared<Timeline>();
    auto outer = std::make_unique<SequenceClip>();
    outer->setSequenceIndex(1);
    outer->setDuration(48000);
    parent->addAudioTrack("Nested")->addClip(std::move(outer));
    auto inner = std::make_unique<SequenceClip>();
    inner->setSequenceIndex(2);
    inner->setTimelineIn(24000);
    inner->setDuration(24000);
    auto* childTrack = child->addAudioTrack("Incomplete");
    childTrack->addClip(std::move(inner));
    RenderSnapshot snapshot;
    snapshot.timeline = parent;
    snapshot.sequences = {parent, child};
    AudioMixdownConfig cfg;
    cfg.endTime = 0.25;
    AudioMixStream before(*parent, cfg, &snapshot);
    ASSERT_TRUE(before.isValid());
    EXPECT_EQ(rms(streamAll(before, 64)), 0.0f);
    EXPECT_TRUE(before.lastError().empty());
    cfg.startTime = 0.5;
    cfg.endTime = 1.0;
    AudioMixStream unresolved(*parent, cfg, &snapshot);
    EXPECT_FALSE(unresolved.isValid());
    EXPECT_NE(unresolved.lastError().find("nested audio"), std::string::npos);
    EXPECT_NE(unresolved.lastError().find("24000"), std::string::npos);
    snapshot.sequences.push_back(parent);
    AudioMixStream cycle(*parent, cfg, &snapshot);
    EXPECT_FALSE(cycle.isValid());
    EXPECT_FALSE(cycle.lastError().empty());
    childTrack->setMuted(true);
    AudioMixStream muted(*parent, cfg, &snapshot);
    EXPECT_TRUE(muted.isValid());
    EXPECT_TRUE(muted.lastError().empty());
}

TEST(AudioMixStream, EmptySourceFailsButKnownOfflineAndPastAudioEndStaySilent)
{
    TempDir dir;
    const auto empty = writeTestWav(dir.path() / "empty.wav", 48000, 2, 0, 1);
    const auto shortWav = writeTestWav(dir.path() / "short.wav", 48000, 2, 0.1, 2);
    ASSERT_FALSE(empty.empty());
    ASSERT_FALSE(shortWav.empty());
    Timeline timeline;
    auto* broken = addAudioClip(timeline.addAudioTrack("Empty"), empty, 48000, 2,
                                0.5, 0.25, 0, 1);
    AudioMixdownConfig cfg;
    cfg.startTime = 0.5;
    cfg.endTime = 0.75;
    AudioMixStream stream(timeline, cfg);
    EXPECT_TRUE(streamAll(stream, 256).empty());
    EXPECT_NE(stream.lastError().find("empty.wav"), std::string::npos);
    EXPECT_NE(stream.lastError().find("tick 24000"), std::string::npos);
    broken->setOffline(true);
    addAudioClip(timeline.addAudioTrack("Past source end"), shortWav, 48000, 2,
                 0, 1, 0, 1);
    AudioMixStream silent(timeline, cfg);
    const auto samples = streamAll(silent, 115);
    ASSERT_EQ(samples.size(), 24000u);
    EXPECT_EQ(rms(samples), 0.0f);
    EXPECT_TRUE(silent.lastError().empty());
}

TEST(AudioMixStream, MutedTrackAndChannelCountsHonored)
{
    TempDir dir;
    MixFixture fx(dir.path());
    ASSERT_TRUE(fx.ok);

    AudioMixdownConfig cfg;
    cfg.sampleRate = 48000;
    cfg.channels = 2;
    AudioMixStream stream(*fx.timeline, cfg);
    ASSERT_TRUE(stream.isValid());
    EXPECT_EQ(stream.audioTrackCount(), 3u);
    EXPECT_EQ(stream.totalFrames(), static_cast<int64_t>(3.0 * 48000));

    // Unmuting the third track (a full-length clip) changes the mix.
    const auto withMute = streamAll(stream, 4096);
    fx.mutedTrack->setMuted(false);
    AudioMixStream unmuted(*fx.timeline, cfg);
    const auto withoutMute = streamAll(unmuted, 4096);
    if (rms(withMute) < 1e-3f) GTEST_SKIP() << "No audio backend available to read WAV";
    EXPECT_GT(maxAbsDiff(withMute, withoutMute), 0.01f);
}

TEST(AudioMixStream, TimelineMayGoAwayAfterConstruction)
{
    TempDir dir;
    MixFixture fx(dir.path());
    ASSERT_TRUE(fx.ok);

    AudioMixdownConfig cfg;
    AudioMixdown mixdown;
    const MixdownResult whole = mixdown.mix(*fx.timeline, cfg);
    ASSERT_TRUE(whole.isValid());

    AudioMixStream stream(*fx.timeline, cfg);
    fx.timeline.reset();
    EXPECT_EQ(streamAll(stream, 4096), whole.samples);
}

TEST(AudioMixStream, EmptyTimelineIsInvalid)
{
    Timeline timeline;
    AudioMixStream stream(timeline, {});
    EXPECT_FALSE(stream.isValid());
    EXPECT_FALSE(stream.lastError().empty());
    std::vector<float> out(64);
    EXPECT_EQ(stream.read(out.data(), 32), 0);
}

// ── AudioFileWriter ─────────────────────────────────────────────────────────

namespace {

MixdownResult testSignal(double seconds, uint32_t rate, uint16_t channels)
{
    MixdownResult mix;
    mix.sampleRate = rate;
    mix.channels = channels;
    mix.totalFrames = static_cast<int64_t>(seconds * rate);
    mix.duration = seconds;
    mix.samples.resize(static_cast<size_t>(mix.totalFrames) * channels);
    uint32_t lcg = 99;
    for (size_t i = 0; i < mix.samples.size(); ++i) {
        lcg = lcg * 1664525u + 1013904223u;
        const double t = static_cast<double>(i / channels) / rate;
        // Peaks past +-1 exercise the PCM-16 clamp.
        mix.samples[i] = 1.2f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 330.0 * t)) +
                         (static_cast<float>(lcg >> 8) / 16777216.0f - 0.5f) * 0.1f;
    }
    return mix;
}

std::vector<char> fileBytes(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

TEST(AudioFileWriter, BlockSizesWriteIdenticalFiles)
{
    TempDir dir;
    const MixdownResult mix = testSignal(1.3, 48000, 2);
    for (const AudioCodec codec : {AudioCodec::PCM_S16LE, AudioCodec::PCM_F32LE,
                                   AudioCodec::FLAC, AudioCodec::MP3, AudioCodec::AAC}) {
        const std::string ext = audioCodecExtension(codec);
        const auto whole = dir.path() / ("whole" + ext);
        if (!AudioMixdown::writeAudioFile(mix, whole, codec, 160000)) {
            ADD_FAILURE() << "codec " << static_cast<int>(codec) << " unavailable";
            continue;
        }
        const auto validation = validateExportFile(
            whole, 0, 0, 0, 0, 0, {}, {mix.totalFrames, 48000, 2});
        EXPECT_TRUE(validation.ok) << ext << ": " << validation.error;
        EXPECT_FALSE(validateExportFile(
            whole, 0, 0, 0, 0, 0, {}, {mix.totalFrames, 48000, 1}).ok);
        EXPECT_FALSE(validateExportFile(
            whole, 0, 0, 0, 0, 0, {}, {mix.totalFrames * 2, 48000, 2}).ok);
        for (int64_t block : {1, 997, 4096}) {
            const auto streamed = dir.path() / ("streamed" + std::to_string(block) + ext);
            AudioFileWriter writer;
            ASSERT_TRUE(writer.open(streamed, codec, 48000, 2, 160000));
            for (int64_t pos = 0; pos < mix.totalFrames; pos += block) {
                const int64_t n = std::min(block, mix.totalFrames - pos);
                ASSERT_TRUE(writer.write(mix.samples.data() + static_cast<size_t>(pos) * 2, n));
            }
            EXPECT_EQ(writer.framesWritten(), mix.totalFrames);
            ASSERT_TRUE(writer.finish());
            EXPECT_EQ(fileBytes(streamed), fileBytes(whole))
                << "codec " << static_cast<int>(codec) << " block " << block;
        }
    }
}

TEST(AudioFileWriter, WavHeaderSizesAreFilledIn)
{
    TempDir dir;
    const MixdownResult mix = testSignal(0.5, 44100, 1);
    const auto path = dir.path() / "mono.wav";
    ASSERT_TRUE(AudioMixdown::writeWav(mix, path));

    const auto bytes = fileBytes(path);
    ASSERT_EQ(bytes.size(), 44u + static_cast<size_t>(mix.totalFrames) * 2);
    uint32_t riffSize = 0, dataSize = 0;
    std::memcpy(&riffSize, bytes.data() + 4, 4);
    std::memcpy(&dataSize, bytes.data() + 40, 4);
    EXPECT_EQ(dataSize, static_cast<uint32_t>(mix.totalFrames * 2));
    EXPECT_EQ(riffSize, 36u + dataSize);

    AudioFile file;
    ASSERT_TRUE(file.open(path));
    EXPECT_EQ(file.info().frames, mix.totalFrames);
    EXPECT_EQ(file.info().sampleRate, 44100u);
}

TEST(AudioFileWriter, UnfinishedWriterCanBeDiscarded)
{
    TempDir dir;
    const auto path = dir.path() / "partial.flac";
    {
        AudioFileWriter writer;
        if (!writer.open(path, AudioCodec::FLAC, 48000, 2))
            GTEST_SKIP() << "FLAC encoder unavailable";
        const MixdownResult mix = testSignal(0.2, 48000, 2);
        ASSERT_TRUE(writer.write(mix.samples.data(), mix.totalFrames));
    }   // destroyed without finish(): the file must be closed, so removable
    std::error_code ec;
    EXPECT_TRUE(fs::remove(path, ec)) << ec.message();
}

// ── Muxer: audio pulled while the video is written ──────────────────────────

#ifdef ROUNDTABLE_HAS_FFMPEG
namespace {

/// A few tiny MPEG-4 Part 2 frames, so the muxer has real video to write.
struct TinyVideo
{
    AVCodecContext* ctx{nullptr};
    std::vector<std::vector<uint8_t>> payloads;
    std::vector<EncodedPacket> packets;

    explicit TinyVideo(int frames)
    {
        const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
        if (!codec) return;
        ctx = avcodec_alloc_context3(codec);
        ctx->width = 64;
        ctx->height = 64;
        ctx->pix_fmt = AV_PIX_FMT_YUV420P;
        ctx->time_base = {1, 30};
        ctx->framerate = {30, 1};
        ctx->gop_size = 10;
        ctx->max_b_frames = 0;
        ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if (avcodec_open2(ctx, codec, nullptr) < 0) {
            avcodec_free_context(&ctx);
            return;
        }
        AVFrame* frame = av_frame_alloc();
        frame->format = ctx->pix_fmt;
        frame->width = 64;
        frame->height = 64;
        av_frame_get_buffer(frame, 0);
        AVPacket* pkt = av_packet_alloc();
        auto collect = [&]() {
            while (avcodec_receive_packet(ctx, pkt) == 0) {
                payloads.emplace_back(pkt->data, pkt->data + pkt->size);
                EncodedPacket ep;
                ep.size = pkt->size;
                ep.pts = pkt->pts;
                ep.dts = pkt->dts;
                ep.duration = 1;
                ep.isKeyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
                packets.push_back(ep);
                av_packet_unref(pkt);
            }
        };
        for (int i = 0; i < frames; ++i) {
            av_frame_make_writable(frame);
            for (int p = 0; p < 3; ++p) {
                const int h = p == 0 ? 64 : 32;
                for (int y = 0; y < h; ++y)
                    std::memset(frame->data[p] + y * frame->linesize[p], (i * 7 + p * 40) & 0xFF,
                                static_cast<size_t>(p == 0 ? 64 : 32));
            }
            frame->pts = i;
            avcodec_send_frame(ctx, frame);
            collect();
        }
        avcodec_send_frame(ctx, nullptr);
        collect();
        for (size_t i = 0; i < packets.size(); ++i) packets[i].data = payloads[i].data();
        av_packet_free(&pkt);
        av_frame_free(&frame);
    }
    ~TinyVideo() { if (ctx) avcodec_free_context(&ctx); }
};

} // namespace

TEST(MuxerAudioPull, PulledAudioMatchesDirectEncodeAndInterleaves)
{
    TempDir dir;
    // Longer than FFmpeg's 10 s interleave window, so writing all the video
    // before the audio would show up in the file layout.
    TinyVideo video(450);   // 15 s at 30 fps
    if (!video.ctx || video.packets.empty()) GTEST_SKIP() << "MPEG-4 encoder unavailable";

    const MixdownResult mix = testSignal(15.0, 48000, 2);

    // Reference: the same samples through the standalone AAC writer.
    const auto reference = dir.path() / "reference.m4a";
    ASSERT_TRUE(AudioMixdown::writeAudioFile(mix, reference, AudioCodec::AAC, 160000));

    MuxerConfig cfg;
    cfg.format = ContainerFormat::MP4;
    cfg.videoWidth = 64;
    cfg.videoHeight = 64;
    cfg.videoFpsNum = 30;
    cfg.videoFpsDen = 1;
    cfg.videoCodecId = AV_CODEC_ID_MPEG4;
    cfg.videoCodecContext = video.ctx;
    cfg.audioSampleRate = 48000;
    cfg.audioChannels = 2;
    cfg.audioBitrate = 160000;

    // Pull in small, odd blocks: none lines up with an AAC frame.
    int64_t pos = 0;
    MuxAudioSource source;
    source.sampleRate = 48000;
    source.channels = 2;
    source.pull = [&](float* out, int64_t maxFrames) {
        const int64_t n = std::min({maxFrames, int64_t(777), mix.totalFrames - pos});
        std::copy_n(mix.samples.data() + static_cast<size_t>(pos) * 2, n * 2, out);
        pos += n;
        return n;
    };
    const auto muxed = dir.path() / "muxed.mp4";
    ASSERT_TRUE(Muxer::muxFile(muxed, video.packets, &source, cfg));
    EXPECT_EQ(pos, mix.totalFrames);

    // Same AAC frames → the same decoded audio.
    AudioFile fromMux, fromWriter;
    ASSERT_TRUE(fromMux.open(muxed));
    ASSERT_TRUE(fromWriter.open(reference));
    const auto muxAudio = fromMux.readAll();
    const auto refAudio = fromWriter.readAll();
    ASSERT_FALSE(refAudio.empty());
    EXPECT_EQ(muxAudio, refAudio);

    // Interleaved: in file order, well under a second of video comes
    // before the first audio packet.
    AVFormatContext* fmt = nullptr;
    ASSERT_EQ(avformat_open_input(&fmt, muxed.string().c_str(), nullptr, nullptr), 0);
    ASSERT_GE(avformat_find_stream_info(fmt, nullptr), 0);
    struct Placed { int64_t pos; bool audio; };
    std::vector<Placed> order;
    AVPacket* pkt = av_packet_alloc();
    while (av_read_frame(fmt, pkt) >= 0) {
        const auto type = fmt->streams[pkt->stream_index]->codecpar->codec_type;
        order.push_back({pkt->pos, type == AVMEDIA_TYPE_AUDIO});
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&fmt);
    std::sort(order.begin(), order.end(),
              [](const Placed& a, const Placed& b) { return a.pos < b.pos; });
    const auto firstAudio = std::find_if(order.begin(), order.end(),
                                         [](const Placed& p) { return p.audio; });
    ASSERT_NE(firstAudio, order.end());
    EXPECT_LT(std::distance(order.begin(), firstAudio), 30);
}

TEST(MuxerAudioPull, FailedOrOversizedReadCannotFinish)
{
    TempDir dir;
    TinyVideo video(3);
    if (!video.ctx || video.packets.empty()) GTEST_SKIP() << "MPEG-4 encoder unavailable";
    MuxerConfig cfg;
    cfg.videoCodecContext = video.ctx;
    cfg.videoCodecId = AV_CODEC_ID_MPEG4;
    cfg.outputPath = dir.path() / "bad_audio.mp4";
    MuxAudioSource source;
    source.sampleRate = 48000;
    source.channels = 2;
    Muxer muxer;
    for (bool oversize : {false, true}) {
        source.pull = [oversize](float*, int64_t n) { return oversize ? n + 1 : int64_t(-1); };
        ASSERT_TRUE(muxer.beginStream(cfg, &source)) << muxer.lastError();
        EXPECT_FALSE(muxer.finishStream());
        EXPECT_FALSE(muxer.isOpen());
        EXPECT_FALSE(muxer.lastError().empty());
    }
}

TEST(MuxerAudioPull, InvalidSourceAndIncompatibleContainerFailBeforeOpening)
{
    TempDir dir;
    MuxerConfig cfg;
    cfg.outputPath = dir.path() / "rejected.webm";
    Muxer muxer;
    MuxAudioSource source;
    EXPECT_FALSE(muxer.beginStream(cfg, &source));
    EXPECT_FALSE(std::filesystem::exists(cfg.outputPath));
    cfg.format = ContainerFormat::WebM;
    source.sampleRate = 48000;
    source.channels = 2;
    source.pull = [](float*, int64_t) { return 0; };
    EXPECT_FALSE(muxer.beginStream(cfg, &source));
    EXPECT_FALSE(muxer.isOpen());
    EXPECT_FALSE(std::filesystem::exists(cfg.outputPath));
    EXPECT_NE(muxer.lastError().find("AAC"), std::string::npos);
}

TEST(MuxerAudioPull, NoAudioSourceWritesVideoOnly)
{
    TempDir dir;
    TinyVideo video(10);
    if (!video.ctx || video.packets.empty()) GTEST_SKIP() << "MPEG-4 encoder unavailable";

    MuxerConfig cfg;
    cfg.format = ContainerFormat::MP4;
    cfg.videoWidth = 64;
    cfg.videoHeight = 64;
    cfg.videoCodecId = AV_CODEC_ID_MPEG4;
    cfg.videoCodecContext = video.ctx;
    const auto muxed = dir.path() / "video_only.mp4";
    ASSERT_TRUE(Muxer::muxFile(muxed, video.packets, nullptr, cfg));

    AVFormatContext* fmt = nullptr;
    ASSERT_EQ(avformat_open_input(&fmt, muxed.string().c_str(), nullptr, nullptr), 0);
    EXPECT_EQ(fmt->nb_streams, 1u);
    avformat_close_input(&fmt);
}
#endif // ROUNDTABLE_HAS_FFMPEG
