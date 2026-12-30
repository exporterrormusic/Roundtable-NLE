/*
 * test_audio_sync_workflow.cpp — characterization of the AudioSync workflow:
 * auto-sync, clip edits, export to the timeline, script sessions and the
 * project blob. The expected strings were recorded from the code as it was
 * before the Stage 14 split; a later change that moves a clip boundary by a
 * millisecond, renumbers a match or reorders an export shows up here.
 *
 * Audio is synthetic: each character's file holds speech-like bursts at known
 * times, and the transcription results (whisper's job) are written by hand
 * with whisper's usual loose segment edges.
 */

#include <gtest/gtest.h>
#include "AudioSyncFixture.h"
#include "../support/StallGuard.h"

#include "MainWindow.h"
#include "PathUtils.h"
#include "ProjectController.h"
#include "Settings.h"
#include "ai/ScriptMatcher.h"
#include "ai/Transcriber.h"
#include "command/CommandStack.h"
#include "panels/audio/AudioSessionStore.h"
#include "panels/audio/AudioSync.h"
#include "panels/audio/RoundtableTalk.h"
#include "spine/ShotPreset.h"
#include "timeline/AudioClip.h"
#include "panels/comfy/ComfyPanel.h"
#include "panels/project/ProjectBin.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "project/AutoSave.h"
#include "project/BinaryIO.h"
#include "project/Project.h"
#include "project/ProjectSaveState.h"
#include "project/ProjectSerializer.h"
#include "timeline/Clip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "widgets/MiniWaveformWidget.h"

#include <QContextMenuEvent>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QListWidget>
#include <QMenu>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace rt {

/// Private steps the workflow tests drive (friend of AudioSync).
struct AudioSyncTestAccess
{
    static const std::vector<SyncClip>& clips(const AudioSync& a) { return a.session().clips; }
    static std::vector<SyncClip>& editClips(AudioSync& a) { return a.editSession().clips; }
    static const std::vector<TranscriptionResult>& transcriptions(AudioSync& a)
    {
        return a.session().allTranscriptionResults;
    }
    static void confirmAll(AudioSync& a) { a.m_confirmAllActionBtn->click(); }
    static void closeGaps(AudioSync& a) { a.closeInterClipGaps(); }
    static void split(AudioSync& a, size_t clip) { a.splitClip(clip); }
    static void merge(AudioSync& a, size_t clip) { a.mergeClipWithNext(clip); }
    static void removeFile(AudioSync& a, int file) { a.removeFileFromSync(file); }
    static QListWidget* recordings(AudioSync& a) { return a.m_audioFileList; }
    static QScrollArea* matchArea(AudioSync& a) { return a.m_rightScrollArea; }
    static int selectedClip(AudioSync& a) { return a.m_selectedClipIdx; }
    static void switchTo(AudioSync& a, const std::string& key) { a.switchToScript(key); }
    static std::string activeKey(const AudioSync& a) { return a.m_sessions->activeKey; }
    static void removeActiveScript(AudioSync& a)
    {
        // Mirror the panel's delete action without touching script_history.txt.
        const auto key = a.m_sessions->activeKey;
        a.m_sessions->remove(key);
        a.clearCurrentSession();
        a.populateScriptSessionList();
    }
    static bool restoring(const AudioSync& a) { return a.m_restoring; }
    static const ScriptLine& firstLine(AudioSync& a) { return a.session().script->lines.at(0); }
    static QListWidget* sessionList(AudioSync& a) { return a.m_scriptSessionList; }
    static const std::vector<SyncClip>& clipsOf(const AudioSync& a, const std::string& key)
    {
        return a.m_sessions->sessions.at(key).clips;
    }
    static bool transcribing(AudioSync& a) { return a.m_transcriptionRunner->isActive(); }
    static void cancelTranscription(AudioSync& a) { a.onCancelTranscriptionClicked(); }
    static std::string transcribeStatus(AudioSync& a)
    {
        return a.m_transcribeStatus->text().toStdString();
    }
    static bool filterCharacter(AudioSync& a, const QString& name)
    {
        QListWidget* list = a.m_charFilterList;
        if (!list) return false;
        for (int row = 0; row < list->count(); ++row) {
            if (list->item(row)->text().compare(name, Qt::CaseInsensitive) == 0) {
                list->setCurrentRow(row);
                return true;
            }
        }
        return false;
    }
};

} // namespace rt

namespace {

using rt::AudioSyncTestAccess;

/// One spoken script line inside a character's recording.
struct Said
{
    const char* text;
    double start;   ///< burst start (s)
    double end;     ///< burst end (s)
};

const char* const kScript =
    "ALICE: Welcome back to the morning show everyone.\n"
    "BOB: Thanks Alice it is great to be here today.\n"
    "ALICE: Let us talk about the weather this weekend.\n"
    "BOB: It will be sunny with a light breeze on Saturday.\n"
    "ALICE: That sounds perfect for a picnic in the park.\n"
    "BOB: Do not forget to bring an umbrella just in case.\n";

const std::vector<Said> kAlice = {
    {"Welcome back to the morning show everyone.", 0.40, 2.40},
    {"Let us talk about the weather this weekend.", 3.20, 5.30},
    {"That sounds perfect for a picnic in the park.", 6.10, 8.00},
};
const std::vector<Said> kBob = {
    {"Thanks Alice it is great to be here today.", 0.30, 2.50},
    {"It will be sunny with a light breeze on Saturday.", 3.40, 5.60},
    {"Do not forget to bring an umbrella just in case.", 6.30, 8.40},
};
constexpr double kFileSeconds = 9.5;

std::vector<std::pair<double, double>> burstsOf(const std::vector<Said>& said)
{
    std::vector<std::pair<double, double>> bursts;
    for (const auto& s : said) bursts.emplace_back(s.start, s.end);
    return bursts;
}

/// What whisper returns for a file: one segment per burst with loose edges
/// (starts early, ends late) and, optionally, word times spread over it.
rt::TranscriptionResult transcriptionOf(const std::vector<Said>& said, bool withWords)
{
    rt::TranscriptionResult result;
    result.status = rt::TranscriptionStatus::Success;
    result.language = "en";
    result.duration = kFileSeconds;
    int id = 0;
    for (const auto& s : said) {
        rt::TranscriptionSegment segment;
        segment.id = id++;
        segment.text = s.text;
        segment.start = std::max(0.0, s.start - 0.25);
        segment.end = s.end + 0.35;
        if (withWords) {
            std::vector<std::string> words;
            std::istringstream in(s.text);
            for (std::string w; in >> w;) words.push_back(w);
            const double from = s.start + 0.05;
            const double step = (s.end - 0.05 - from) / double(words.size());
            for (size_t i = 0; i < words.size(); ++i) {
                rt::WordSegment word;
                word.word = " " + words[i];
                word.start = from + step * double(i);
                word.end = from + step * double(i + 1) - 0.02;
                segment.words.push_back(word);
            }
        }
        result.segments.push_back(std::move(segment));
    }
    return result;
}

long long ms(double seconds) { return std::llround(seconds * 1000.0); }

std::string describe(const std::vector<rt::SyncClip>& clips)
{
    std::ostringstream out;
    for (const auto& c : clips) {
        const auto slash = c.sourceFile.find_last_of("/\\");
        out << c.id << ' ' << c.sourceFile.substr(slash == std::string::npos ? 0 : slash + 1)
            << ' ' << c.character << " line=" << c.scriptLineNumber << " state=" << c.matchState
            << ' ' << ms(c.start) << '-' << ms(c.end) << '\n';
    }
    return out.str();
}

std::string describe(const rt::Timeline& timeline)
{
    std::ostringstream out;
    for (size_t t = 0; t < timeline.trackCount(); ++t) {
        const rt::Track* track = timeline.track(t);
        out << (track->type() == rt::TrackType::Audio ? "A " : "V ") << track->name()
            << (track->isCaptionTrack() ? " [captions]" : "") << '\n';
        for (size_t c = 0; c < track->clipCount(); ++c) {
            const rt::Clip* clip = track->clip(c);
            out << "  " << clip->label() << " in=" << clip->timelineIn()
                << " dur=" << clip->duration() << " src=" << clip->sourceIn()
                << " line=" << clip->syncLine() << '\n';
        }
    }
    return out.str();
}

/// Prints the actual value so a re-recorded expectation can be pasted in.
void expectPinned(const std::string& name, const std::string& actual, const std::string& expected)
{
    if (actual != expected)
        std::printf("PIN %s BEGIN\n%sPIN %s END\n", name.c_str(), actual.c_str(), name.c_str());
    EXPECT_EQ(actual, expected) << name;
}

class AudioSyncWorkflowTest : public AudioSyncFixture
{
protected:
    void SetUp() override
    {
        ASSERT_TRUE(directory.isValid());
        alicePath = makeSpeech(directory.path(), QStringLiteral("ALICE.wav"), kFileSeconds,
                               burstsOf(kAlice)).toStdString();
        bobPath = makeSpeech(directory.path(), QStringLiteral("BOB.wav"), kFileSeconds,
                             burstsOf(kBob)).toStdString();
    }

    /// Script loaded, both files imported and decoded, transcriptions in.
    void prepare(rt::AudioSync& audioSync, bool withWords,
                 const std::string& key = "memory://morning-show")
    {
        ASSERT_TRUE(audioSync.loadScript(kScript, key));
        ASSERT_TRUE(audioSync.importAudio(alicePath));
        ASSERT_TRUE(audioSync.importAudio(bobPath));
        ASSERT_TRUE(waitFor([&] { return !audioSync.audioSamplesPending(); }));
        audioSync.setTranscriptionsForTesting(
            {transcriptionOf(kAlice, withWords), transcriptionOf(kBob, withWords)});
    }

    void openNamedProject(rt::MainWindow& mw, rt::CommandStack& commands)
    {
        rt::appSettings().setValue("ProjectsDirectory", directory.path());
        mw.setCommandStack(&commands);
        mw.buildPanels();
        ASSERT_TRUE(QDir(directory.path()).mkpath("Session"));
        auto project = rt::Project::createNew("Session");
        project->setFilePath(QFileInfo(directory.filePath("Session/Session.rtp")).filesystemFilePath());
        project->setOpenSequenceIndices({0});
        ASSERT_TRUE(mw.projectController().setCurrentProject(std::move(project)));
        ASSERT_NE(mw.audioSync(), nullptr);
    }

    QTemporaryDir directory;
    std::string alicePath;
    std::string bobPath;
};

TEST_F(AudioSyncWorkflowTest, RoundtableTalkSyncUsesKeptRangesAndReflowsTheEpisode)
{
    using namespace rt;
    const std::string html =
        "<html><body><p>ROUNDTABLE TALK</p><p>CHIME: Tonight!</p>"
        "<p><span>INTRO</span></p><p>CROWN: Welcome.<br><br>NEWS<br>CROWN: News.</p>"
        "<p>INTERVIEW</p><p>MARIAN: Hi!</p><p>GACHA FORECAST</p>"
        "<p>MARIAN: Tomorrow.</p><p>OUTRO</p><p>CROWN: Bye.</p></body></html>";
    const auto script = Script::fromHtml(html);
    ASSERT_EQ(script.lines.size(), 6u);
    EXPECT_EQ(script.lines[2].segment, "NEWS");
    EXPECT_EQ(script.lines[2].lineNumber, 7);
    EXPECT_FALSE(talk::eligible("Kingdom Connection", &script));
    EXPECT_TRUE(talk::eligible("Roundtable Talk", &script));
    CommandStack commands;
    ShotPresetManager presets;
    presets.scan(utf8ToPath(directory.path().toStdString()));
    auto chime = ShotPreset::createDefault("Chime");
    chime.setName("Chime (Intro)");
    chime.setShow("ROUNDTABLE TALK");
    ASSERT_TRUE(presets.save(chime));
    AudioSync sync;
    sync.setShotPresetManager(&presets);
    sync.setCommandStack(&commands);
    sync.setCurrentShow("ROUNDTABLE TALK");
    ASSERT_TRUE(sync.loadScript(html, "memory://talk"));
    auto& takes = AudioSyncTestAccess::editClips(sync);
    for (const auto& line : script.lines) {
        auto& c = takes.emplace_back();
        c.character = line.character;
        c.sourceFile = alicePath;
        c.scriptLineNumber = line.lineNumber;
        c.matchState = 2;
        c.end = 5;
    }
    takes[0].deletedRegions = {{1, 2}};
    takes[2].end = 200;
    Timeline timeline;
    talk::Options options;
    options.assets = directory.filePath("UNIVERSAL ASSETS");
    EXPECT_EQ(sync.exportToTimeline(&timeline, &options), 0);
    EXPECT_TRUE(sync.lastExportError().contains("INTRO.wav"));
    EXPECT_EQ(timeline.trackCount(), 0u);
    for (auto name : {"VIDEO/CROWN AND CREW OPENING.mp4", "VIDEO/MARIAN FORECAST INTRO_H264.mp4",
                      "AUDIO/MUSIC/INTRO.wav", "AUDIO/MUSIC/GACHA FORECAST.wav",
                      "AUDIO/MUSIC/INTERVIEW.wav", "AUDIO/MUSIC/MARIAN FORECAST V2.wav",
                      "AUDIO/MUSIC/CROWN OUTRO SONG.wav", "GFX/BAR CROP.png", "GFX/CREDITS.png"}) {
        QFile file(QDir(options.assets).filePath(name));
        ASSERT_TRUE(QDir().mkpath(QFileInfo(file).absolutePath()));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    }
    ASSERT_EQ(sync.exportToTimeline(&timeline, &options), 7) << sync.lastExportError().toStdString();
    auto find = [&](std::string role) -> Clip* {
        Clip* found = nullptr;
        for (size_t t = 0; t < timeline.trackCount(); ++t) {
            auto* track = timeline.track(t);
            for (size_t i = 0; i < track->clipCount(); ++i) {
                auto* c = track->clip(i);
                if (c->layerId() != "rtt/" + role) continue;
                EXPECT_EQ(found, nullptr);
                found = c;
            }
        }
        return found;
    };
    for (auto role : {"opening", "duck", "theme", "flash", "intro/bed/0", "news/bed/0",
                      "news/bed/1", "news/bed/2", "interview/bed/0", "forecast/marian",
                      "forecast/lead", "forecast/bed/0", "outro/bed/0", "credits", "bars"})
        ASSERT_NE(find(role), nullptr) << role;
    EXPECT_EQ(find("duck")->duration(), secondsToTicks(4));
    EXPECT_EQ(find("opening")->timelineOut(), secondsToTicks(43));
    EXPECT_EQ(find("intro/bed/0")->timelineIn(), secondsToTicks(43));
    EXPECT_EQ(find("news/bed/2")->timelineOut(), secondsToTicks(248));
    EXPECT_EQ(find("forecast/marian")->timelineIn(), secondsToTicks(253));
    EXPECT_EQ(find("forecast/bed/0")->timelineIn(), secondsToTicks(253) + 483200);
    EXPECT_EQ(find("credits")->timelineIn(), secondsToTicks(263) + 483200);
    EXPECT_EQ(find("bars")->timelineOut(), timeline.duration());
    EXPECT_NE(describe(timeline).find("Chime - idle"), std::string::npos);
    auto transition = [&](uint64_t left, uint64_t right) -> const Transition* {
        for (size_t i = 0; i < timeline.trackCount(); ++i) {
            auto* t = timeline.track(i);
            auto index = t->findTransition(left, right);
            if (index != Track::kNoTransition) return t->transition(index);
        }
        return nullptr;
    };
    const Transition* chimeFade = nullptr;
    for (size_t i = 0; i < timeline.trackCount(); ++i) {
        auto* t = timeline.track(i);
        if (t->type() != TrackType::Video) continue;
        for (size_t j = 0; j < t->clipCount(); ++j)
            if (t->clip(j)->syncLine() == script.lines.front().lineNumber)
                chimeFade = transition(t->clip(j)->id(), 0);
    }
    ASSERT_NE(chimeFade, nullptr);
    EXPECT_EQ(chimeFade->duration, 24000);
    EXPECT_EQ(chimeFade->editPointTick, secondsToTicks(4));
    const auto* rise = transition(find("duck")->id(), find("theme")->id());
    ASSERT_NE(rise, nullptr);
    EXPECT_EQ(rise->duration, 24000);
    EXPECT_EQ(rise->editPointTick, chimeFade->editPointTick);
    ASSERT_TRUE(commands.undo());
    EXPECT_EQ(timeline.duration(), 0);
    ASSERT_TRUE(commands.redo());
    const auto forecastId = find("forecast/marian")->id();
    auto* music = static_cast<AudioClip*>(find("news/bed/0"));
    music->volume().setDefaultValue(.25f);
    AudioSyncTestAccess::editClips(sync)[2].end = 12;
    ASSERT_EQ(sync.exportToTimeline(&timeline), 7) << sync.lastExportError().toStdString();
    EXPECT_EQ(find("news/bed/1"), nullptr);
    EXPECT_FLOAT_EQ(static_cast<AudioClip*>(find("news/bed/0"))->volume().defaultValue(), .25f);
    EXPECT_EQ(static_cast<AudioClip*>(find("news/bed/0"))->fadeOutDuration(), kTicksPerSecond / 2);
    EXPECT_EQ(find("forecast/marian")->id(), forecastId);
    EXPECT_EQ(find("forecast/marian")->timelineIn(), secondsToTicks(65));
    // Stretch a short forecast across two complete phrases, then end
    // partway through the next short cut. Check the actual source edits.
    auto& longer = AudioSyncTestAccess::editClips(sync);
    longer[1].end = 150;
    longer[3].end = 170;
    longer[4].end = 125;
    ASSERT_EQ(sync.exportToTimeline(&timeline), 7) << sync.lastExportError().toStdString();
    const auto* handoff = transition(find("forecast/lead")->id(), find("forecast/bed/0")->id());
    ASSERT_NE(handoff, nullptr);
    EXPECT_EQ(handoff->duration, 24000);
    EXPECT_EQ(handoff->editPointTick, find("forecast/lead")->timelineOut());
    int64_t at = handoff->editPointTick;
    const std::vector<std::pair<int64_t, int64_t>> edits = {
        {573144, 224000}, {2258434, 494400}, {2181674, 572800},
        {2181674, 571200}, {2181674, 571200}, {2181674, 571200},
        {2258434, 494400}, {2181674, 571200}, {2181674, 571200},
        {2181674, 571200}, {2181674, 571200}, {2258434, 216000}
    };
    for (size_t i = 0; i < edits.size(); ++i) {
        auto* part = dynamic_cast<AudioClip*>(find("forecast/bed/" + std::to_string(i)));
        ASSERT_NE(part, nullptr) << i;
        EXPECT_EQ(part->timelineIn(), at);
        EXPECT_EQ(part->sourceIn(), edits[i].first);
        EXPECT_EQ(part->duration(), edits[i].second);
        EXPECT_EQ(part->fadeInDuration(), 0);
        EXPECT_EQ(part->fadeOutDuration(), i + 1 == edits.size() ? 24000 : 0);
        at = part->timelineOut();
    }
    EXPECT_EQ(at, find("outro/bed/0")->timelineIn());
    for (auto section : {"intro", "interview"}) {
        auto* repeat = find(std::string(section) + "/bed/1");
        ASSERT_NE(repeat, nullptr);
        const bool intro = std::string(section) == "intro";
        EXPECT_EQ(repeat->sourceIn(), intro ? 904548 : 0);
        EXPECT_EQ(repeat->sourceIn() + repeat->duration(), intro ? 3595200 : 3665600);
    }
    for (size_t t = 0; t < timeline.trackCount(); ++t)
        if (timeline.track(t)->name() == "RTT Music") timeline.track(t)->setLocked(true);
    const auto before = describe(timeline);
    EXPECT_EQ(sync.exportToTimeline(&timeline), 0);
    EXPECT_TRUE(sync.lastExportError().contains("Unlock"));
    EXPECT_EQ(before, describe(timeline));
}

TEST_F(AudioSyncWorkflowTest, RoundtableTalkSavedEpisode)
{
    using namespace rt;
    const auto path = qEnvironmentVariable("ROUNDTABLE_TALK_EPISODE");
    if (path.isEmpty()) GTEST_SKIP() << "Set ROUNDTABLE_TALK_EPISODE to a finished episode";
    auto project = ProjectSerializer{}.load(QFileInfo(path).filesystemFilePath());
    ASSERT_TRUE(project);
    auto sessions = AudioSync::decodeBlob(project->audioSyncBlob());
    ASSERT_TRUE(sessions);
    ShotPresetManager presets;
    presets.scan(std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "assets/presets/shots");
    AudioSync sync;
    sync.setCurrentShow("ROUNDTABLE TALK");
    sync.setShotPresetManager(&presets);
    sync.audioSessions()->install(std::move(*sessions));
    Timeline timeline;
    ASSERT_GT(sync.exportToTimeline(&timeline), 0) << sync.lastExportError().toStdString();
    std::set<std::string> roles;
    for (size_t i = 0; i < timeline.trackCount(); ++i) {
        auto* track = timeline.track(i);
        for (size_t j = 0; j < track->clipCount(); ++j) {
            auto* c = track->clip(j);
            if (!talk::generated(*c)) continue;
            EXPECT_TRUE(roles.insert(c->layerId()).second);
            std::printf("%s at %.3fs for %.3fs\n", c->layerId().c_str(),
                        ticksToSeconds(c->timelineIn()), ticksToSeconds(c->duration()));
        }
    }
    for (auto role : {"opening", "intro/bed/0", "news/bed/0", "interview/bed/0",
                      "forecast/marian", "forecast/bed/0", "outro/bed/0", "credits"})
        EXPECT_TRUE(roles.contains(std::string("rtt/") + role)) << role;

    for (auto selection : {talk::Forecast::OnlyOne, talk::Forecast::Maria, talk::Forecast::None}) {
        Timeline alternate;
        talk::Options options;
        options.forecast = selection;
        options.bars = options.credits = false;
        ASSERT_GT(sync.exportToTimeline(&alternate, &options), 0) << sync.lastExportError().toStdString();
        const auto firstPass = describe(alternate);
        ASSERT_GT(sync.exportToTimeline(&alternate), 0) << sync.lastExportError().toStdString();
        EXPECT_EQ(firstPass, describe(alternate));
        EXPECT_EQ(firstPass.find("BAR CROP"), std::string::npos);
        EXPECT_EQ(firstPass.find("CREDITS"), std::string::npos);
        EXPECT_EQ(firstPass.find("MARIAN FORECAST INTRO"), std::string::npos);
        EXPECT_EQ(firstPass.find("dr maria forecast") != std::string::npos, selection == talk::Forecast::Maria);
        EXPECT_EQ(firstPass.find("ONLYONE FORECAST") != std::string::npos, selection == talk::Forecast::OnlyOne);
    }
}

TEST_F(AudioSyncWorkflowTest, TranscriptionsBecomeClipsPerFileSegment)
{
    rt::AudioSync audioSync;
    prepare(audioSync, true);
    EXPECT_TRUE(audioSync.isTranscriptionComplete());
    expectPinned("clips after transcription",
                 describe(AudioSyncTestAccess::clips(audioSync)),
        "0 ALICE.wav Alice line=-1 state=0 150-2750\n"
        "1 ALICE.wav Alice line=-1 state=0 2950-5650\n"
        "2 ALICE.wav Alice line=-1 state=0 5850-8350\n"
        "3 BOB.wav Bob line=-1 state=0 50-2850\n"
        "4 BOB.wav Bob line=-1 state=0 3150-5950\n"
        "5 BOB.wav Bob line=-1 state=0 6050-8750\n");
}

TEST_F(AudioSyncWorkflowTest, AutoSyncWithWordTimesMatchesEveryLineAndTrims)
{
    rt::AudioSync audioSync;
    prepare(audioSync, true);
    audioSync.runAutoSync();
    EXPECT_TRUE(audioSync.isSyncComplete());
    expectPinned("word-aligned sync", describe(AudioSyncTestAccess::clips(audioSync)),
        "0 ALICE.wav Alice line=1 state=1 410-2500\n"
        "1 ALICE.wav Alice line=3 state=1 3210-5430\n"
        "2 ALICE.wav Alice line=5 state=1 6110-8130\n"
        "3 BOB.wav Bob line=2 state=1 310-2630\n"
        "4 BOB.wav Bob line=4 state=1 3410-5730\n"
        "5 BOB.wav Bob line=6 state=1 6310-8530\n");
}

TEST_F(AudioSyncWorkflowTest, AutoSyncWithoutWordTimesUsesTheHeuristicPath)
{
    rt::AudioSync audioSync;
    prepare(audioSync, false);
    audioSync.runAutoSync();
    expectPinned("heuristic sync", describe(AudioSyncTestAccess::clips(audioSync)),
        "0 ALICE.wav Alice line=1 state=1 400-2600\n"
        "1 ALICE.wav Alice line=3 state=1 3200-5500\n"
        "2 ALICE.wav Alice line=5 state=1 6100-8200\n"
        "3 BOB.wav Bob line=2 state=1 300-2690\n"
        "4 BOB.wav Bob line=4 state=1 3400-5790\n"
        "5 BOB.wav Bob line=6 state=1 6300-8600\n");
}

TEST_F(AudioSyncWorkflowTest, CharacterColumnFiltersLinesWithoutOpeningTheDrawer)
{
    rt::AudioSync sync;
    ASSERT_TRUE(sync.loadScript(kScript, "memory://morning-show"));
    sync.resize(1500, 850);
    sync.show();
    QApplication::processEvents();

    auto* filter = sync.findChild<QListWidget*>("ScriptCharacterFilter");
    auto* lines = sync.scriptListWidget();
    ASSERT_TRUE(filter && filter->isVisible());
    EXPECT_LT(filter->mapTo(&sync, filter->rect().topRight()).x(),
              lines->mapTo(&sync, QPoint()).x());
    EXPECT_LE(filter->width(), 160);
    EXPECT_GT(filter->height(), filter->width());
    ASSERT_EQ(lines->count(), 6);

    ASSERT_TRUE(AudioSyncTestAccess::filterCharacter(sync, "BOB"));
    ASSERT_EQ(lines->count(), 3);
    for (int i = 0; i < lines->count(); ++i)
        EXPECT_EQ(lines->item(i)->data(Qt::UserRole).toInt(), 2 * (i + 1));
    EXPECT_EQ(sync.audioSidePanelMode(), -1);
    ASSERT_TRUE(AudioSyncTestAccess::filterCharacter(sync, "ALL"));
    EXPECT_EQ(lines->count(), 6);
}

TEST_F(AudioSyncWorkflowTest, ClickingFilteredDialogueHighlightsAndTrimsTheDisplayedTake)
{
    rt::AudioSync sync;
    prepare(sync, true);
    ASSERT_TRUE(AudioSyncTestAccess::filterCharacter(sync, "BOB"));
    sync.runAutoSync();
    sync.resize(1500, 500);
    sync.show();
    QApplication::processEvents();

    auto* list = sync.scriptListWidget();
    auto* area = AudioSyncTestAccess::matchArea(sync);
    auto* bar = area->verticalScrollBar();
    auto dialogue = [list](int row) -> QLabel* {
        auto* card = list->itemWidget(list->item(row));
        if (card) {
            for (auto* label : card->findChildren<QLabel*>())
                if (label->property("scriptTextCopyEnabled").toBool()) return label;
        }
        return nullptr;
    };
    ASSERT_EQ(list->count(), 3);
    auto* text = dialogue(2);
    ASSERT_NE(text, nullptr);
    QTest::mouseMove(text);
    EXPECT_EQ(text->cursor().shape(), Qt::ArrowCursor);
    QTest::mouseClick(text, Qt::LeftButton);
    ASSERT_EQ(list->currentRow(), 2);
    EXPECT_TRUE(list->hasFocus());
    auto* overlay = area->findChild<QFrame*>("cardHighlightOverlay");
    ASSERT_TRUE(overlay && overlay->isVisible());
    EXPECT_TRUE(overlay->testAttribute(Qt::WA_TransparentForMouseEvents));
    auto* editor = overlay->parentWidget();
    EXPECT_EQ(editor->objectName(), "scriptCard_6");
    EXPECT_EQ(editor->findChild<QLabel*>("activeMatchLabel"), nullptr);
    auto* wave = editor->findChild<rt::MiniWaveformWidget*>();
    ASSERT_NE(wave, nullptr);
    ASSERT_TRUE(waitFor([&] { return bar->value() > 0 && !wave->visibleRegion().isEmpty(); }));
    if (const auto path = qEnvironmentVariable("ROUNDTABLE_MATCH_CAPTURE"); !path.isEmpty()) {
        const auto top = list->mapTo(&sync, QPoint());
        const auto bottom = area->mapTo(&sync, area->rect().bottomRight());
        EXPECT_TRUE(sync.grab(QRect(top, bottom)).save(path));
    }
    ASSERT_EQ(AudioSyncTestAccess::selectedClip(sync), 5);
    wave->setPlayhead(6.8);
    QTest::keyClick(list, Qt::Key_I);
    EXPECT_DOUBLE_EQ(AudioSyncTestAccess::clips(sync)[5].start, 6.8);
    EXPECT_EQ(list->currentRow(), 2);
    wave->setPlayhead(8.1);
    QTest::keyClick(list, Qt::Key_O);
    EXPECT_DOUBLE_EQ(AudioSyncTestAccess::clips(sync)[5].end, 8.1);
    EXPECT_EQ(list->currentRow(), 2);
    EXPECT_TRUE(overlay->isVisible());
    EXPECT_EQ(overlay->parentWidget(), editor);

    // The first row may already be current after scrolling. Clicking it must
    // still move the highlight and switch the shortcut target.
    bar->setValue(0);
    ASSERT_NE(dialogue(0), nullptr);
    QTest::mouseClick(dialogue(0), Qt::LeftButton);
    EXPECT_EQ(overlay->parentWidget()->objectName(), "scriptCard_2");
    EXPECT_TRUE(overlay->isVisible());
    EXPECT_EQ(AudioSyncTestAccess::selectedClip(sync), 3);
    auto* number = list->itemWidget(list->item(1))->findChild<QLabel*>("scriptRowNumber");
    ASSERT_NE(number, nullptr);
    QTest::mouseClick(number, Qt::LeftButton);
    EXPECT_EQ(overlay->parentWidget()->objectName(), "scriptCard_4");
    EXPECT_EQ(AudioSyncTestAccess::selectedClip(sync), 4);
    ASSERT_TRUE(AudioSyncTestAccess::filterCharacter(sync, "UNMATCHED"));
    ASSERT_NE(dialogue(0), nullptr);
    QTest::mouseClick(dialogue(0), Qt::LeftButton);
    EXPECT_EQ(overlay->parentWidget()->objectName(), "scriptCard_1");
    EXPECT_EQ(AudioSyncTestAccess::selectedClip(sync), -1);
    EXPECT_TRUE(overlay->isVisible());
    EXPECT_EQ(overlay->parentWidget()->findChild<QLabel*>("activeMatchLabel"), nullptr);
}

TEST_F(AudioSyncWorkflowTest, ScopedSyncLeavesTheOtherCharacterAlone)
{
    rt::AudioSync audioSync;
    prepare(audioSync, true);
    ASSERT_TRUE(AudioSyncTestAccess::filterCharacter(audioSync, QStringLiteral("BOB")));
    audioSync.runAutoSync();
    expectPinned("BOB-only sync", describe(AudioSyncTestAccess::clips(audioSync)),
        "0 ALICE.wav Alice line=-1 state=0 150-2750\n"
        "1 ALICE.wav Alice line=-1 state=0 2950-5650\n"
        "2 ALICE.wav Alice line=-1 state=0 5850-8350\n"
        "3 BOB.wav Bob line=2 state=1 300-2630\n"
        "4 BOB.wav Bob line=4 state=1 3400-5730\n"
        "5 BOB.wav Bob line=6 state=1 6300-8530\n");
}

TEST_F(AudioSyncWorkflowTest, AutoSyncUndoAndRedoRestoreTheClips)
{
    rt::CommandStack commands;
    rt::AudioSync audioSync;
    audioSync.setCommandStack(&commands);
    prepare(audioSync, true);
    const std::string before = describe(AudioSyncTestAccess::clips(audioSync));
    audioSync.runAutoSync();
    const std::string after = describe(AudioSyncTestAccess::clips(audioSync));
    ASSERT_NE(before, after);
    ASSERT_TRUE(commands.undo());
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), before);
    ASSERT_TRUE(commands.redo());
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), after);
}

TEST_F(AudioSyncWorkflowTest, CloseGapsSplitMergeAndRemoveAFile)
{
    rt::AudioSync audioSync;
    prepare(audioSync, false);
    AudioSyncTestAccess::closeGaps(audioSync);
    expectPinned("after close gaps", describe(AudioSyncTestAccess::clips(audioSync)),
        "0 ALICE.wav Alice line=-1 state=0 340-2440\n"
        "1 ALICE.wav Alice line=-1 state=0 3140-5340\n"
        "2 ALICE.wav Alice line=-1 state=0 6040-8030\n"
        "3 BOB.wav Bob line=-1 state=0 240-2530\n"
        "4 BOB.wav Bob line=-1 state=0 3340-5630\n"
        "5 BOB.wav Bob line=-1 state=0 6240-8440\n");

    AudioSyncTestAccess::split(audioSync, 0);
    expectPinned("after split", describe(AudioSyncTestAccess::clips(audioSync)),
        "0 ALICE.wav Alice line=-1 state=0 340-1390\n"
        "6 ALICE.wav Alice line=-1 state=0 1390-2440\n"
        "1 ALICE.wav Alice line=-1 state=0 3140-5340\n"
        "2 ALICE.wav Alice line=-1 state=0 6040-8030\n"
        "3 BOB.wav Bob line=-1 state=0 240-2530\n"
        "4 BOB.wav Bob line=-1 state=0 3340-5630\n"
        "5 BOB.wav Bob line=-1 state=0 6240-8440\n");
    AudioSyncTestAccess::merge(audioSync, 0);
    expectPinned("after merge", describe(AudioSyncTestAccess::clips(audioSync)),
        "0 ALICE.wav Alice line=-1 state=0 340-2440\n"
        "1 ALICE.wav Alice line=-1 state=0 3140-5340\n"
        "2 ALICE.wav Alice line=-1 state=0 6040-8030\n"
        "3 BOB.wav Bob line=-1 state=0 240-2530\n"
        "4 BOB.wav Bob line=-1 state=0 3340-5630\n"
        "5 BOB.wav Bob line=-1 state=0 6240-8440\n");

    AudioSyncTestAccess::removeFile(audioSync, 0);
    ASSERT_EQ(audioSync.audioPaths().size(), 1u);
    EXPECT_EQ(audioSync.audioPaths()[0], bobPath);
    EXPECT_EQ(AudioSyncTestAccess::transcriptions(audioSync).size(), 1u);
    expectPinned("after removing ALICE", describe(AudioSyncTestAccess::clips(audioSync)),
        "3 BOB.wav Bob line=-1 state=0 240-2530\n"
        "4 BOB.wav Bob line=-1 state=0 3340-5630\n"
        "5 BOB.wav Bob line=-1 state=0 6240-8440\n");
}

TEST_F(AudioSyncWorkflowTest, RecordingsMenuRemovesOnlyTheSelectedFiles)
{
    rt::AudioSync sync;
    prepare(sync, false);
    ASSERT_TRUE(sync.importAudio(makeTone(directory.path(), "EXTRA.wav", 1).toStdString()));
    ASSERT_TRUE(waitFor([&] { return !sync.audioSamplesPending(); }));
    auto* list = AudioSyncTestAccess::recordings(sync);
    ASSERT_EQ(list->count(), 3);
    list->resize(480, 640);
    list->doItemsLayout();
    list->clearSelection();
    list->item(0)->setSelected(true);
    list->item(2)->setSelected(true);

    auto removeFromMenu = [list](int row, QString label) {
        const auto pos = list->visualItemRect(list->item(row)).center();
        ASSERT_EQ(list->itemAt(pos), list->item(row));
        QTimer::singleShot(0, list, [list, label] {
            auto* menu = list->findChild<QMenu*>(QString{}, Qt::FindDirectChildrenOnly);
            ASSERT_NE(menu, nullptr);
            for (auto* action : menu->actions()) {
                if (!action->text().contains("Remove")) continue;
                EXPECT_TRUE(action->text().endsWith(label));
                menu->setActiveAction(action);
                QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                QApplication::sendEvent(menu, &enter);
                return;
            }
            menu->close();
            FAIL() << "Missing Remove action";
        });
        QContextMenuEvent event(QContextMenuEvent::Mouse, pos, list->mapToGlobal(pos));
        QApplication::sendEvent(list, &event);
    };
    removeFromMenu(0, "Remove 2 Files");
    ASSERT_EQ(sync.audioPaths().size(), 1u);
    EXPECT_EQ(sync.audioPaths().front(), bobPath);
    ASSERT_EQ(AudioSyncTestAccess::transcriptions(sync).size(), 1u);
    EXPECT_FALSE(AudioSyncTestAccess::transcriptions(sync).front().segments.empty());
    ASSERT_EQ(AudioSyncTestAccess::clips(sync).size(), 3u);
    for (const auto& clip : AudioSyncTestAccess::clips(sync))
        EXPECT_EQ(clip.sourceFile, bobPath);

    ASSERT_EQ(list->count(), 1);
    list->item(0)->setSelected(true);
    removeFromMenu(0, "Remove File");
    EXPECT_TRUE(sync.audioPaths().empty());
    EXPECT_TRUE(AudioSyncTestAccess::clips(sync).empty());
}

TEST_F(AudioSyncWorkflowTest, ExportPlacesConfirmedClipsAndReexportMovesOnlyTheChange)
{
    rt::AudioSync audioSync;
    prepare(audioSync, true);
    audioSync.runAutoSync();
    AudioSyncTestAccess::confirmAll(audioSync);

    rt::Timeline timeline;
    const int exported = audioSync.exportToTimeline(&timeline);
    EXPECT_GT(exported, 0) << audioSync.lastExportError().toStdString();
    expectPinned("export", describe(timeline),
        "A Alice\n"
        "  ALICE.wav in=0 dur=100320 src=19680 line=1\n"
        "  ALICE.wav in=211681 dur=106559 src=154080 line=3\n"
        "  ALICE.wav in=429600 dur=96961 src=293278 line=5\n"
        "A Bob\n"
        "  BOB.wav in=100320 dur=111361 src=14878 line=2\n"
        "  BOB.wav in=318240 dur=111360 src=163680 line=4\n"
        "  BOB.wav in=526561 dur=106559 src=302880 line=6\n");

    // Lengthen BOB's second line by half a second and export again.
    auto& clips = AudioSyncTestAccess::editClips(audioSync);
    for (auto& clip : clips)
        if (clip.scriptLineNumber == 4) clip.end += 0.5;
    EXPECT_GT(audioSync.exportToTimeline(&timeline), 0) << audioSync.lastExportError().toStdString();
    expectPinned("re-export", describe(timeline),
        "A Alice\n"
        "  ALICE.wav in=0 dur=100320 src=19680 line=1\n"
        "  ALICE.wav in=211681 dur=106559 src=154080 line=3\n"
        "  ALICE.wav in=453600 dur=96961 src=293278 line=5\n"
        "A Bob\n"
        "  BOB.wav in=100320 dur=111361 src=14878 line=2\n"
        "  BOB.wav in=318240 dur=135360 src=163680 line=4\n"
        "  BOB.wav in=550561 dur=106559 src=302880 line=6\n");
}

// The legacy formats have no writer in the app. Record field positions while
// building a small, valid payload so corruptions never rely on the path length.
struct AudioSessionBytes
{
    std::vector<uint8_t> bytes;
    std::vector<size_t> counts;
    size_t flags{}, clipStart{}, clipEnd{}, match{}, confidence{}, deletionEnd{};
    size_t wordEnd{}, pipelineLength{}, pipelineVersion{};

    AudioSessionBytes(uint32_t version, const std::string& script, const std::string& media)
    {
        rt::BinaryWriter w;
        auto one = [&] { counts.push_back(w.size()); w.writeU32(1); };
        w.writeU32(version);
        if (version >= 4) {
            one(); // sessions
            w.writeString(script); // active key
        }
        w.writeString(script); // legacy source or session key
        if (version >= 2) w.writeString("Offline episode");
        if (version >= 4) w.writeString(script); // source
        if (version >= 3) w.writeString("ALICE: Greetings.\n");
        one(); // audio paths
        w.writeString(media);
        flags = w.size();
        for (int i = 0; i < 4; ++i) w.writeU8(1);
        if (version >= 4) w.writeString(media);
        one(); // clips
        w.writeU32(23);
        w.writeString(media);
        w.writeString("Alice");
        clipStart = w.size();
        w.writeF64(0.25);
        clipEnd = w.size();
        w.writeF64(2.0);
        w.writeString("Greetings.");
        w.writeString("Greetings!");
        match = w.size();
        w.writeU32(2);
        confidence = w.size();
        w.writeF32(0.9f);
        w.writeU32(1);
        w.writeString("INTRO");
        one(); // removed ranges
        w.writeF64(1.25);
        deletionEnd = w.size();
        w.writeF64(1.5);
        if (version >= 4) {
            one(); // line-to-file map
            w.writeI64(1);
            w.writeString(media);
        }
        if (version >= 5) {
            one(); // transcription files
            one(); // words
            w.writeF64(0.5);
            wordEnd = w.size();
            w.writeF64(1.0);
            if (version >= 6) w.writeString("Greetings.");
        }
        if (version >= 7) {
            one(); // shot overrides
            w.writeString("greetings");
            w.writeString("WIDE");
        }
        if (version >= 8) {
            rt::ShowPipelineState state;
            state.timelineTemplate = "assembly.json";
            rt::BinaryWriter block;
            state.write(block);
            pipelineLength = w.size();
            w.writeU32(static_cast<uint32_t>(block.size()));
            pipelineVersion = w.size();
            w.writeBytes(block.data().data(), block.size());
        }
        bytes = w.data();
    }
};

TEST(AudioSyncCorpus, ValidatesProductionReader)
{
    namespace fs = std::filesystem;
    std::vector<fs::path> roots;
    if (const auto env = qEnvironmentVariable("ROUNDTABLE_PROJECT_CORPUS"); !env.isEmpty()) {
        roots.push_back(QFileInfo(env).filesystemFilePath());
    } else {
        const auto source = fs::path(__FILE__).parent_path().parent_path().parent_path();
        roots = {source / "projects", source / "artifacts"};
    }
    std::vector<fs::path> files;
    for (const auto& root : roots) {
        std::error_code ec;
        if (!fs::is_directory(root, ec)) continue;
        for (fs::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
            if (ec) break;
            if (it->is_regular_file(ec) && it->path().extension() == ".rtp")
                files.push_back(it->path());
        }
    }
    if (files.empty())
        GTEST_SKIP() << "no project corpus (set ROUNDTABLE_PROJECT_CORPUS)";
    std::sort(files.begin(), files.end());
    size_t populated = 0;
    for (const auto& file : files) {
        SCOPED_TRACE(rt::pathToUtf8(file));
        const auto project = rt::ProjectSerializer{}.load(file);
        ASSERT_NE(project, nullptr);
        const auto& blob = project->audioSyncBlob();
        if (!blob.empty()) ++populated;
        EXPECT_TRUE(rt::AudioSync::validateBlob(blob)) << blob.size() << " bytes";
    }
    std::printf("[corpus] %zu projects, %zu with AudioSync data\n", files.size(), populated);
}

TEST_F(AudioSyncWorkflowTest, BlobVersionsOneThroughEightKeepOfflineMediaAndRejectEveryShortPrefix)
{
    QFile script(directory.filePath("episode.txt"));
    ASSERT_TRUE(script.open(QIODevice::WriteOnly));
    const QByteArray contents("ALICE: Greetings.\n");
    ASSERT_EQ(script.write(contents), contents.size());
    script.close();
    const auto missing = directory.filePath("offline.wav").toStdString();
    for (uint32_t version = 1; version <= 8; ++version) {
        SCOPED_TRACE(version);
        const AudioSessionBytes fixture(version, script.fileName().toStdString(), missing);
        ASSERT_TRUE(rt::AudioSync::validateBlob(fixture.bytes));
        auto prefix = fixture.bytes;
        while (prefix.size() > 1) {
            prefix.pop_back();
            ASSERT_FALSE(rt::AudioSync::validateBlob(prefix)) << "prefix length " << prefix.size();
        }
        rt::AudioSync restored;
        ASSERT_TRUE(restored.deserializeFromBlob(fixture.bytes));
        EXPECT_FALSE(AudioSyncTestAccess::restoring(restored));
        ASSERT_EQ(restored.scriptLineCount(), 1);
        EXPECT_EQ(restored.audioPaths(), std::vector<std::string>{missing});
        ASSERT_EQ(restored.clipCount(), 1);
        const auto& clip = restored.clip(0);
        EXPECT_EQ(clip.sourceFile, missing);
        EXPECT_EQ(clip.editedText, "Greetings!");
        EXPECT_EQ(clip.matchState, 2);
        ASSERT_EQ(clip.deletedRegions.size(), 1u);
        EXPECT_EQ(clip.deletedRegions.front(), std::make_pair(1.25, 1.5));
        if (version >= 5) {
            const auto& files = AudioSyncTestAccess::transcriptions(restored);
            ASSERT_EQ(files.size(), 1u);
            ASSERT_FALSE(files.front().segments.empty());
            const auto& words = files.front().segments.front().words;
            ASSERT_EQ(words.size(), 1u);
            EXPECT_DOUBLE_EQ(words.front().start, 0.5);
            EXPECT_EQ(words.front().word, version == 5 ? "" : "Greetings.");
        }
        if (version >= 7)
            EXPECT_EQ(restored.effectiveShot(AudioSyncTestAccess::firstLine(restored)), "WIDE");
        if (version == 8) {
            EXPECT_EQ(restored.pipeline().timelineTemplate, "assembly.json");
            EXPECT_EQ(restored.serializeToBlob(), fixture.bytes);
        }
    }
}

TEST_F(AudioSyncWorkflowTest, BlobRejectionLeavesBothSessionsAndActiveSelectionUntouched)
{
    rt::AudioSync live;
    ASSERT_NO_FATAL_FAILURE(prepare(live, true, "memory://keep"));
    const auto kept = AudioSyncTestAccess::clips(live);
    ASSERT_TRUE(live.loadScript("CAROL: Still editing.\n", "memory://active"));
    live.pipeline().seed = 9182;
    const auto before = live.serializeToBlob();
    ASSERT_TRUE(rt::AudioSync::validateBlob({}));
    EXPECT_TRUE(live.deserializeFromBlob({}));
    EXPECT_EQ(live.serializeToBlob(), before);
    auto reject = [&](const std::vector<uint8_t>& bad) {
        ASSERT_FALSE(rt::AudioSync::validateBlob(bad));
        EXPECT_FALSE(live.deserializeFromBlob(bad));
        EXPECT_FALSE(AudioSyncTestAccess::restoring(live));
        EXPECT_EQ(AudioSyncTestAccess::activeKey(live), "memory://active");
        EXPECT_EQ(live.serializeToBlob(), before);
    };
    // A complete first session must not replace anything if the second fails.
    auto shortSecond = before;
    shortSecond.pop_back();
    reject(shortSecond);
    auto trailing = before;
    trailing.push_back(0);
    reject(trailing);

    const AudioSessionBytes f(8, "memory://replacement", directory.filePath("missing.wav").toStdString());
    ASSERT_TRUE(rt::AudioSync::validateBlob(f.bytes));
    auto corrupt = [&](size_t offset, size_t length, uint8_t value) {
        SCOPED_TRACE(offset);
        auto bad = f.bytes;
        std::fill_n(bad.begin() + offset, length, value);
        reject(bad);
    };
    corrupt(0, 4, 0); // reserved version
    corrupt(0, 1, 9); // future version
    for (const auto offset : f.counts) corrupt(offset, 4, 0xff);
    corrupt(f.flags, 1, 2);
    corrupt(f.clipStart, 8, 0xff); // NaN
    corrupt(f.clipEnd, 8, 0); // end before start
    corrupt(f.match, 4, 0xff);
    corrupt(f.confidence, 4, 0xff);
    corrupt(f.deletionEnd, 8, 0);
    corrupt(f.wordEnd, 8, 0);
    corrupt(f.pipelineLength, 4, 0xff);
    // These leave the outer length valid. The nested reader must fail alone.
    corrupt(f.pipelineVersion, 4, 0xff);
    corrupt(f.pipelineVersion + 4, 4, 0xff); // recording count
    auto shortBlock = f.bytes;
    ASSERT_LT(shortBlock.size() - f.pipelineVersion, 256u);
    --shortBlock[f.pipelineLength];
    shortBlock.pop_back(); // truncated final string within an exactly framed block
    reject(shortBlock);
    EXPECT_EQ(live.pipeline().seed, 9182);
    AudioSyncTestAccess::switchTo(live, "memory://keep");
    EXPECT_EQ(AudioSyncTestAccess::clips(live), kept);
    EXPECT_TRUE(live.hasAudioSamples(alicePath));
}

TEST_F(AudioSyncWorkflowTest, BlobRoundTripIsByteIdenticalWithTwoScripts)
{
    rt::AudioSync audioSync;
    prepare(audioSync, true, "memory://first");
    audioSync.runAutoSync();
    ASSERT_TRUE(audioSync.loadScript(
        "CAROL: A second script with one line only.\n", "memory://second"));
    auto& shot = audioSync.pipeline().shots["a second script with one line only"];
    shot.renders.push_back({"approved.mov", 731, "Happy", 24});
    shot.review = rt::ShotReview::Approved;
    shot.reviewedRender = shot.renders.front().file;
    const std::vector<uint8_t> blob = audioSync.serializeToBlob();
    ASSERT_FALSE(blob.empty());
    ASSERT_TRUE(rt::AudioSync::validateBlob(blob));

    rt::AudioSync restored;
    ASSERT_TRUE(restored.deserializeFromBlob(blob));
    EXPECT_EQ(AudioSyncTestAccess::activeKey(restored), "memory://second");
    EXPECT_EQ(restored.pipeline(), audioSync.pipeline());
    EXPECT_EQ(restored.serializeToBlob(), blob);

    // The last copy of this filename is the review record: enum, string length, name.
    auto invalidReview = blob;
    const auto& name = shot.reviewedRender;
    const auto filename = std::find_end(invalidReview.begin(), invalidReview.end(),
                                        name.begin(), name.end());
    ASSERT_NE(filename, invalidReview.end());
    ASSERT_GE(filename - invalidReview.begin(), 5);
    *(filename - 5) = 0xff;
    EXPECT_FALSE(rt::AudioSync::validateBlob(invalidReview));
    EXPECT_FALSE(restored.deserializeFromBlob(invalidReview));
    EXPECT_EQ(restored.serializeToBlob(), blob);

    AudioSyncTestAccess::switchTo(restored, "memory://first");
    AudioSyncTestAccess::switchTo(audioSync, "memory://first");
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(restored)),
              describe(AudioSyncTestAccess::clips(audioSync)));
}

TEST_F(AudioSyncWorkflowTest, SaveAsKeepsLiveSessionsAndShotUndoAndPersistsBothScripts)
{
    rt::appSettings().setValue("ProjectsDirectory", directory.path());
    rt::CommandStack commands;
    rt::MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    auto& controller = mw.projectController();
    controller.setCurrentProject(rt::Project::createNew("Old"));
    ASSERT_NE(mw.audioSync(), nullptr);
    auto& sync = *mw.audioSync();
    ASSERT_NO_FATAL_FAILURE(prepare(sync, true, "memory://dialogue"));
    sync.runAutoSync();
    const auto dialogue = describe(AudioSyncTestAccess::clips(sync));
    ASSERT_FALSE(dialogue.empty());

    ASSERT_TRUE(sync.loadScript(
        "<html><body><table><tr><td>SHOT</td><td>ACTION</td><td>SCRIPT</td></tr>"
        "<tr><td></td><td></td><td>Welcome back.</td></tr></table></body></html>",
        "memory://shots"));
    ASSERT_EQ(sync.showShots().size(), 1u);
    sync.setShotOverride(AudioSyncTestAccess::firstLine(sync), "CLOSE-UP");
    ASSERT_EQ(sync.showShots().front().shot, "CLOSE-UP");
    const auto history = commands.historySnapshot();
    ASSERT_GT(history.currentIndex, 0u);
    const auto expected = sync.serializeToBlob();
    ASSERT_NE(mw.currentProject()->audioSyncBlob(), expected);

    const QString file = directory.filePath("Copy.rtp");
    rt::ProjectController::SaveServices services;
    services.choosePath = [file] { return file; };
    services.confirmDestination = [](const QString&, bool) { return true; };
    controller.setSaveServices(std::move(services));
    const auto result = controller.saveProject(rt::ProjectController::SaveMode::SaveAs);
    ASSERT_EQ(result.status, rt::ProjectController::SaveStatus::Saved);
    EXPECT_EQ(result.path, directory.filePath("Copy/Copy.rtp"));
    ASSERT_EQ(mw.audioSync(), &sync);
    EXPECT_EQ(sync.serializeToBlob(), expected);
    EXPECT_EQ(commands.historySnapshot().descriptions, history.descriptions);
    EXPECT_EQ(commands.historySnapshot().currentIndex, history.currentIndex);

    // A title/path refresh must leave the existing command bound to the live session.
    ASSERT_TRUE(commands.undo());
    ASSERT_EQ(sync.showShots().size(), 1u);
    EXPECT_TRUE(sync.showShots().front().shot.empty());
    ASSERT_TRUE(commands.redo());
    EXPECT_EQ(sync.serializeToBlob(), expected);

    const auto saved = rt::ProjectSerializer{}.load(std::filesystem::path(result.path.toStdWString()));
    ASSERT_NE(saved, nullptr);
    ASSERT_EQ(saved->audioSyncBlob(), expected);
    rt::AudioSync restored;
    ASSERT_TRUE(restored.deserializeFromBlob(saved->audioSyncBlob()));
    ASSERT_EQ(restored.showShots().size(), 1u);
    EXPECT_EQ(restored.showShots().front().shot, "CLOSE-UP");
    AudioSyncTestAccess::switchTo(restored, "memory://dialogue");
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(restored)), dialogue);
}

TEST_F(AudioSyncWorkflowTest, ProjectKeepsUnsavedSessionsWhenTheAudioPanelDetaches)
{
    rt::CommandStack commands;
    rt::MainWindow mw;
    ASSERT_NO_FATAL_FAILURE(openNamedProject(mw, commands));
    auto& sync = *mw.audioSync();
    const std::weak_ptr<rt::AudioSessionStore> store = mw.currentProject()->audioSessions();
    ASSERT_FALSE(store.expired());
    ASSERT_NO_FATAL_FAILURE(prepare(sync, true, "memory://first"));
    ASSERT_GT(sync.clipCount(), 0);
    AudioSyncTestAccess::editClips(sync).front().editedText = "In progress.";
    const auto first = AudioSyncTestAccess::clips(sync);
    ASSERT_TRUE(sync.loadScript("CAROL: Second script.\n", "memory://second"));
    sync.pipeline().seed = 526;
    const auto before = sync.serializeToBlob();
    ASSERT_TRUE(sync.hasUnsavedChanges());
    ASSERT_NE(mw.currentProject()->audioSyncBlob(), before);

    sync.bindAudioSessions(nullptr);
    EXPECT_EQ(sync.scriptLineCount(), 0);
    EXPECT_TRUE(sync.audioPaths().empty());
    EXPECT_FALSE(sync.hasUnsavedChanges());
    ASSERT_TRUE(sync.loadScript("BOB: Standalone.\n", "memory://unrelated"));
    ASSERT_FALSE(store.expired());
    ASSERT_EQ(mw.currentProject()->audioSessions(), store.lock());
    {
        rt::AudioSync replacement;
        replacement.bindAudioSessions(mw.currentProject()->audioSessions());
        EXPECT_EQ(replacement.serializeToBlob(), before);
        EXPECT_EQ(AudioSyncTestAccess::activeKey(replacement), "memory://second");
        EXPECT_TRUE(replacement.hasUnsavedChanges());
        replacement.pipeline().seed = 527;
    }
    sync.bindAudioSessions(mw.currentProject()->audioSessions());
    EXPECT_EQ(AudioSyncTestAccess::activeKey(sync), "memory://second");
    EXPECT_EQ(sync.pipeline().seed, 527);
    EXPECT_TRUE(sync.hasUnsavedChanges());
    AudioSyncTestAccess::switchTo(sync, "memory://first");
    EXPECT_EQ(AudioSyncTestAccess::clips(sync), first);
    EXPECT_EQ(sync.audioPaths(), (std::vector<std::string>{alicePath, bobPath}));
    EXPECT_EQ(AudioSyncTestAccess::transcriptions(sync).size(), 2u);
}

TEST_F(AudioSyncWorkflowTest, ShotUndoAndRedoAcrossScriptsRespectTheSavedRevision)
{
    rt::CommandStack commands;
    rt::MainWindow mw;
    ASSERT_NO_FATAL_FAILURE(openNamedProject(mw, commands));
    auto& controller = mw.projectController();
    auto& sync = *mw.audioSync();
    int prompts = 0;
    rt::ProjectController::SaveServices services;
    services.askUnsaved = [&] { ++prompts; return QMessageBox::Cancel; };
    controller.setSaveServices(std::move(services));
    ASSERT_TRUE(sync.loadScript(kScript, "memory://dialogue"));
    ASSERT_TRUE(sync.loadScript(
        "<html><body><table><tr><td>SHOT</td><td>ACTION</td><td>SCRIPT</td></tr>"
        "<tr><td></td><td></td><td>Welcome back.</td></tr></table></body></html>",
        "memory://shots"));
    ASSERT_EQ(sync.showShots().size(), 1u);
    ASSERT_EQ(controller.saveProject().status, rt::ProjectController::SaveStatus::Saved);
    const auto saved = sync.sessionRevision();
    EXPECT_FALSE(sync.hasUnsavedChanges());
    EXPECT_TRUE(sync.showShots().front().shot.empty());
    EXPECT_TRUE(sync.pipeline().shots.empty());
    EXPECT_EQ(sync.sessionRevision(), saved);
    AudioSyncTestAccess::switchTo(sync, "memory://dialogue");
    EXPECT_FALSE(sync.hasUnsavedChanges());
    EXPECT_TRUE(controller.checkUnsavedChanges());
    AudioSyncTestAccess::switchTo(sync, "memory://shots");
    EXPECT_TRUE(controller.checkUnsavedChanges());
    EXPECT_EQ(prompts, 0);

    sync.setShotOverride(AudioSyncTestAccess::firstLine(sync), "CLOSE-UP");
    const auto edited = sync.sessionRevision();
    EXPECT_NE(edited, saved);
    EXPECT_TRUE(sync.hasUnsavedChanges());
    EXPECT_FALSE(controller.checkUnsavedChanges());
    EXPECT_EQ(prompts, 1);
    AudioSyncTestAccess::switchTo(sync, "memory://dialogue");
    ASSERT_TRUE(commands.undo());
    EXPECT_FALSE(sync.hasUnsavedChanges());
    EXPECT_TRUE(controller.checkUnsavedChanges());
    AudioSyncTestAccess::switchTo(sync, "memory://shots");
    ASSERT_EQ(sync.showShots().size(), 1u);
    EXPECT_TRUE(sync.showShots().front().shot.empty());
    EXPECT_EQ(prompts, 1);
    ASSERT_TRUE(commands.redo());
    EXPECT_EQ(sync.showShots().front().shot, "CLOSE-UP");
    EXPECT_TRUE(sync.hasUnsavedChanges());
    ASSERT_EQ(controller.saveProject().status, rt::ProjectController::SaveStatus::Saved);
    ASSERT_TRUE(commands.undo());
    EXPECT_TRUE(sync.hasUnsavedChanges());
    EXPECT_FALSE(controller.checkUnsavedChanges());
    ASSERT_TRUE(commands.redo());
    EXPECT_FALSE(sync.hasUnsavedChanges());
    EXPECT_TRUE(controller.checkUnsavedChanges());
    EXPECT_EQ(prompts, 2);
}

TEST_F(AudioSyncWorkflowTest, UndoCannotRestoreAnOverrideOnARecreatedScript)
{
    rt::CommandStack commands;
    rt::AudioSync sync;
    sync.setCommandStack(&commands);
    ASSERT_TRUE(sync.loadScript(kScript, "memory://same"));
    sync.setShotOverride(AudioSyncTestAccess::firstLine(sync), "WIDE");
    sync.setShotOverride(AudioSyncTestAccess::firstLine(sync), "CLOSE-UP");
    ASSERT_EQ(sync.effectiveShot(AudioSyncTestAccess::firstLine(sync)), "CLOSE-UP");
    AudioSyncTestAccess::removeActiveScript(sync);
    ASSERT_TRUE(sync.loadScript(kScript, "memory://same"));
    ASSERT_TRUE(sync.effectiveShot(AudioSyncTestAccess::firstLine(sync)).empty());
    sync.audioSessions()->markSaved();
    const auto recreated = sync.serializeToBlob();
    // Both keys match. The two commands still belong to the deleted script.
    ASSERT_TRUE(commands.undo());
    EXPECT_EQ(sync.serializeToBlob(), recreated);
    EXPECT_FALSE(sync.hasUnsavedChanges());
    ASSERT_TRUE(commands.redo());
    EXPECT_EQ(sync.serializeToBlob(), recreated);
    EXPECT_FALSE(sync.hasUnsavedChanges());
}

TEST_F(AudioSyncWorkflowTest, RecreatingAScriptWithoutItsPipelineCountsAsAnEdit)
{
    rt::AudioSync sync;
    ASSERT_TRUE(sync.loadScript(kScript, "memory://same"));
    sync.pipeline().timelineTemplate = "saved-assembly.json";
    sync.audioSessions()->markSaved();
    ASSERT_FALSE(sync.hasUnsavedChanges());
    const auto saved = sync.sessionRevision();
    const rt::AudioSessionFields fields = sync.audioSessions()->current();
    AudioSyncTestAccess::removeActiveScript(sync);
    ASSERT_TRUE(sync.loadScript(kScript, "memory://same"));
    const auto& recreated = sync.audioSessions()->current();
    ASSERT_EQ(fields, static_cast<const rt::AudioSessionFields&>(recreated));
    ASSERT_TRUE(recreated.pipeline.timelineTemplate.empty());
    EXPECT_TRUE(sync.hasUnsavedChanges());
    EXPECT_NE(sync.sessionRevision(), saved);
}

TEST_F(AudioSyncWorkflowTest, RetainedPipelineEditsStayDirtyAcrossAFailedSave)
{
    rt::CommandStack commands;
    rt::MainWindow mw;
    ASSERT_NO_FATAL_FAILURE(openNamedProject(mw, commands));
    auto& controller = mw.projectController();
    auto& sync = *mw.audioSync();
    ASSERT_TRUE(sync.loadScript(kScript, "memory://pipeline"));
    auto& pipeline = sync.pipeline();
    auto& shot = pipeline.shots["welcome back to the morning show everyone"];
    shot.seed = 916;
    ASSERT_EQ(controller.saveProject().status, rt::ProjectController::SaveStatus::Saved);
    const auto baseline = mw.currentProject()->audioSyncBlob();
    const auto saved = sync.sessionRevision();
    ASSERT_FALSE(sync.hasUnsavedChanges());
    // Render callbacks may retain references across a save and never call
    // pipeline() again. Observe every edit through the public dirty check.
    shot.renders.push_back({"take.mov", 916, "Happy", 24});
    ASSERT_TRUE(sync.hasUnsavedChanges());
    const auto rendered = sync.sessionRevision();
    EXPECT_NE(rendered, saved);
    shot.review = rt::ShotReview::Approved;
    shot.reviewedRender = shot.renders.front().file;
    const auto approved = sync.sessionRevision();
    EXPECT_NE(approved, rendered);
    pipeline.seed = 917;
    const auto seeded = sync.sessionRevision();
    EXPECT_NE(seeded, approved);
    pipeline.timelineTemplate = "assembly.json";
    const auto edited = sync.sessionRevision();
    EXPECT_NE(edited, seeded);
    const auto expected = sync.serializeToBlob();
    ASSERT_NE(expected, baseline);
    int writes = 0;
    rt::ProjectController::SaveServices services;
    services.askUnsaved = [] { return QMessageBox::Cancel; };
    services.write = [&](const rt::Project&, const std::filesystem::path&,
                         const rt::ProjectSaveState& state, bool, std::string& error) {
        ++writes;
        EXPECT_EQ(state.audioSyncBlob, expected);
        error = "Simulated disk full";
        return false;
    };
    controller.setSaveServices(std::move(services));
    EXPECT_EQ(controller.saveProject().status, rt::ProjectController::SaveStatus::Failed);
    EXPECT_EQ(writes, 1);
    EXPECT_EQ(mw.currentProject()->audioSyncBlob(), baseline);
    EXPECT_EQ(sync.sessionRevision(), edited);
    EXPECT_TRUE(sync.hasUnsavedChanges());
    EXPECT_FALSE(controller.checkUnsavedChanges());
    controller.setSaveServices({});
    ASSERT_EQ(controller.saveProject().status, rt::ProjectController::SaveStatus::Saved);
    EXPECT_FALSE(sync.hasUnsavedChanges());
    const auto loaded = rt::ProjectSerializer{}.load(mw.currentProject()->filePath());
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->audioSyncBlob(), expected);
}

TEST_F(AudioSyncWorkflowTest, AudioBeforeTheFirstScriptSurvivesManualSaveAndReopen)
{
    rt::CommandStack commands;
    rt::MainWindow mw;
    ASSERT_NO_FATAL_FAILURE(openNamedProject(mw, commands));
    auto& controller = mw.projectController();
    auto& sync = *mw.audioSync();
    ASSERT_TRUE(sync.importAudio(alicePath));
    ASSERT_TRUE(waitFor([&] { return !sync.audioSamplesPending(); }));
    ASSERT_TRUE(sync.hasUnsavedChanges());
    ASSERT_FALSE(sync.isScriptLoaded());
    sync.setTranscriptionsForTesting({transcriptionOf(kAlice, true)});
    const auto clips = AudioSyncTestAccess::clips(sync);
    ASSERT_FALSE(clips.empty());
    ASSERT_EQ(controller.saveProject().status, rt::ProjectController::SaveStatus::Saved);
    EXPECT_FALSE(sync.hasUnsavedChanges());
    auto loaded = rt::ProjectSerializer{}.load(mw.currentProject()->filePath());
    ASSERT_NE(loaded, nullptr);
    ASSERT_FALSE(loaded->audioSyncBlob().empty());
    ASSERT_TRUE(rt::AudioSync::validateBlob(loaded->audioSyncBlob()));
    ASSERT_TRUE(controller.setCurrentProject(std::move(loaded)));
    ASSERT_TRUE(waitFor([&] { return !sync.audioSamplesPending(); }));
    EXPECT_FALSE(sync.hasUnsavedChanges());
    EXPECT_FALSE(sync.isScriptLoaded());
    EXPECT_EQ(sync.scriptLineCount(), 0);
    auto expectRecording = [&] {
        EXPECT_EQ(sync.audioPaths(), std::vector<std::string>{alicePath});
        EXPECT_TRUE(sync.isAudioImported());
        EXPECT_TRUE(sync.hasAudioSamples(alicePath));
        EXPECT_TRUE(sync.isTranscriptionComplete());
        EXPECT_EQ(AudioSyncTestAccess::clips(sync), clips);
        const auto& files = AudioSyncTestAccess::transcriptions(sync);
        ASSERT_EQ(files.size(), 1u);
        ASSERT_FALSE(files.front().segments.empty());
        const auto& words = files.front().segments.front().words;
        ASSERT_FALSE(words.empty());
        EXPECT_EQ(words.front().word, " Welcome");
    };
    ASSERT_NO_FATAL_FAILURE(expectRecording());
    ASSERT_TRUE(sync.loadScript(kScript, "memory://first"));
    EXPECT_TRUE(sync.hasUnsavedChanges());
    EXPECT_EQ(AudioSyncTestAccess::activeKey(sync), "memory://first");
    EXPECT_EQ(sync.scriptLineCount(), 6);
    expectRecording();
}

TEST_F(AudioSyncWorkflowTest, ScratchRecordingSurvivesReopenAlongsideStoredScripts)
{
    rt::CommandStack commands;
    rt::MainWindow mw;
    ASSERT_NO_FATAL_FAILURE(openNamedProject(mw, commands));
    auto& controller = mw.projectController();
    auto& sync = *mw.audioSync();
    ASSERT_TRUE(sync.loadScript("ALICE: Deleted script.\n", "memory://A"));
    ASSERT_TRUE(sync.loadScript("BOB: Keep this script.\n", "memory://B"));
    sync.pipeline().seed = 461;
    AudioSyncTestAccess::switchTo(sync, "memory://A");
    AudioSyncTestAccess::removeActiveScript(sync);
    ASSERT_FALSE(sync.isScriptLoaded());
    ASSERT_TRUE(sync.importAudio(alicePath));
    ASSERT_TRUE(waitFor([&] { return !sync.audioSamplesPending(); }));
    ASSERT_EQ(controller.saveProject().status, rt::ProjectController::SaveStatus::Saved);
    auto loaded = rt::ProjectSerializer{}.load(mw.currentProject()->filePath());
    ASSERT_NE(loaded, nullptr);
    ASSERT_TRUE(rt::AudioSync::validateBlob(loaded->audioSyncBlob()));
    ASSERT_TRUE(controller.setCurrentProject(std::move(loaded)));
    ASSERT_TRUE(waitFor([&] { return !sync.audioSamplesPending(); }));
    EXPECT_FALSE(sync.isScriptLoaded());
    EXPECT_EQ(sync.audioPaths(), std::vector<std::string>{alicePath});
    ASSERT_NE(AudioSyncTestAccess::sessionList(sync), nullptr);
    EXPECT_EQ(AudioSyncTestAccess::sessionList(sync)->count(), 1);
    EXPECT_FALSE(sync.hasUnsavedChanges());
    AudioSyncTestAccess::switchTo(sync, "memory://B");
    ASSERT_TRUE(sync.isScriptLoaded());
    EXPECT_EQ(sync.pipeline().seed, 461);
    EXPECT_TRUE(sync.audioPaths().empty());
    EXPECT_FALSE(sync.hasUnsavedChanges());
    ASSERT_TRUE(sync.loadScript(kScript, "memory://C"));
    ASSERT_TRUE(waitFor([&] { return !sync.audioSamplesPending(); }));
    EXPECT_EQ(AudioSyncTestAccess::activeKey(sync), "memory://C");
    EXPECT_EQ(sync.audioPaths(), std::vector<std::string>{alicePath});
    EXPECT_TRUE(sync.isAudioImported());
    EXPECT_TRUE(sync.hasAudioSamples(alicePath));
    EXPECT_TRUE(sync.hasUnsavedChanges());
    AudioSyncTestAccess::switchTo(sync, "memory://B");
    EXPECT_TRUE(sync.audioPaths().empty());
    EXPECT_EQ(sync.pipeline().seed, 461);
}

TEST_F(AudioSyncWorkflowTest, TimedAndRenderRecoveryCaptureLiveEditsWithoutSavingTheProject)
{
    rt::appSettings().setValue("ProjectsDirectory", directory.path());
    rt::CommandStack commands;
    rt::MainWindow mw;
    mw.setCommandStack(&commands);
    mw.buildPanels();
    auto& controller = mw.projectController();
    ASSERT_TRUE(QDir(directory.path()).mkpath("Episode"));
    const std::filesystem::path path(directory.filePath("Episode/Episode.rtp").toStdWString());
    auto project = rt::Project::createNew("Episode");
    project->setFilePath(path);
    project->setOpenSequenceIndices({0});
    controller.setCurrentProject(std::move(project));
    ASSERT_EQ(controller.saveProject().status, rt::ProjectController::SaveStatus::Saved);
    auto* live = mw.currentProject();
    const auto baseline = live->audioSyncBlob();

    ASSERT_NE(mw.audioSync(), nullptr);
    auto& sync = *mw.audioSync();
    ASSERT_NO_FATAL_FAILURE(prepare(sync, true, "memory://dialogue"));
    sync.runAutoSync();
    ASSERT_FALSE(AudioSyncTestAccess::clips(sync).empty());
    AudioSyncTestAccess::editClips(sync).front().editedText = "Corrected opening.";
    ASSERT_TRUE(sync.loadScript(
        "<html><body><table><tr><td>SHOT</td><td>ACTION</td><td>SCRIPT</td></tr>"
        "<tr><td></td><td></td><td>Welcome back.</td></tr></table></body></html>",
        "memory://shots"));
    ASSERT_EQ(sync.showShots().size(), 1u);
    sync.setShotOverride(AudioSyncTestAccess::firstLine(sync), "CLOSE-UP");
    const auto key = sync.showShots().front().key;
    sync.pipeline().shots[key].seed = 917;
    sync.pipeline().timelineTemplate = "episode.json";
    const auto beforeRender = sync.serializeToBlob();
    ASSERT_NE(beforeRender, baseline);

    live->addSequence("Closed");
    live->addSequence("Alternate");
    mw.timelineWorkspace()->openSequenceTab(2);
    const std::filesystem::path media(directory.filePath("ALICE.wav").toStdWString());
    live->setSourceMarkersFor(media, {{4800, "First word", 0xff224466}});
    // Only the second instance belongs in the folder. A path-only key would
    // reparent the first matching instance when the project is reopened.
    ASSERT_NE(mw.projectBin(), nullptr);
    mw.projectBin()->restoreBinModel(
        {{41, media, "Original", 0xff112233}, {42, media, "Alternate", 0xff335577}},
        {{"Takes", false, {"@42"}}});
    ASSERT_TRUE(live->binItems().empty());
    ASSERT_TRUE(live->isModified());
    controller.onAutoSave();
    ASSERT_TRUE(waitFor([&] { return !controller.recoveryPending(); }));
    const auto copies = rt::AutoSave::listAutoSaves(path);
    ASSERT_EQ(copies.size(), 1u);
    ASSERT_NE(copies.front().path, path);
    rt::ProjectSerializer serializer;
    const auto timed = serializer.load(copies.front().path);
    ASSERT_NE(timed, nullptr);
    EXPECT_TRUE(live->isModified());
    EXPECT_EQ(live->audioSyncBlob(), baseline);
    EXPECT_TRUE(live->binItems().empty());
    const auto original = serializer.load(path);
    ASSERT_NE(original, nullptr);
    EXPECT_EQ(original->audioSyncBlob(), baseline);
    EXPECT_TRUE(original->binItems().empty());

    auto checkCapture = [&](const rt::Project& copy) {
        EXPECT_EQ(copy.sequenceCount(), 3u);
        EXPECT_EQ(copy.openSequenceIndices(), (std::vector<size_t>{0, 2}));
        const auto markers = copy.sourceMarkersFor(media);
        ASSERT_EQ(markers.size(), 1u);
        EXPECT_EQ(markers.front().time, 4800);
        EXPECT_EQ(markers.front().label, "First word");
        ASSERT_EQ(copy.binItems().size(), 2u);
        EXPECT_EQ(copy.binItems()[0].id, 41u);
        EXPECT_EQ(copy.binItems()[1].id, 42u);
        EXPECT_EQ(copy.binItems()[1].path, media);
        EXPECT_EQ(copy.binItems()[1].displayName, "Alternate");
        EXPECT_EQ(copy.binItems()[1].labelColor, 0xff335577u);
        ASSERT_EQ(copy.binFolders().size(), 1u);
        EXPECT_EQ(copy.binFolders().front().name, "Takes");
        EXPECT_FALSE(copy.binFolders().front().expanded);
        EXPECT_EQ(copy.binFolders().front().childKeys, (std::vector<std::string>{"@42"}));
    };
    checkCapture(*timed);
    EXPECT_EQ(timed->audioSyncBlob(), beforeRender);
    ASSERT_EQ(controller.saveProject().status, rt::ProjectController::SaveStatus::Saved);
    const auto manual = serializer.load(path);
    ASSERT_NE(manual, nullptr);
    checkCapture(*manual);
    EXPECT_EQ(manual->audioSyncBlob(), timed->audioSyncBlob());

    // A completed render changes only the panel's pipeline. Exercise the real
    // queued signal without starting a ComfyUI server or running inference.
    auto* comfy = mw.findChild<rt::ComfyPanel*>();
    ASSERT_NE(comfy, nullptr);
    sync.pipeline().shots[key].renders.push_back({"take.mov", 917, "Happy", 24});
    const auto afterRender = sync.serializeToBlob();
    ASSERT_NE(afterRender, beforeRender);
    ASSERT_FALSE(live->isModified());
    comfy->renderRecorded();
    ASSERT_TRUE(waitFor([&] {
        if (controller.recoveryPending()) return false;
        const auto entries = rt::AutoSave::listAutoSaves(path);
        return !entries.empty() && entries.front().path != copies.front().path;
    }));
    const auto latest = rt::AutoSave::listAutoSaves(path);
    ASSERT_FALSE(latest.empty());
    const auto rendered = serializer.load(latest.front().path);
    ASSERT_NE(rendered, nullptr);
    checkCapture(*rendered);
    ASSERT_EQ(rendered->audioSyncBlob(), afterRender);
    EXPECT_EQ(live->audioSyncBlob(), beforeRender);
    rt::ProjectController::SaveServices services;
    services.askUnsaved = [] { return QMessageBox::Cancel; };
    controller.setSaveServices(std::move(services));
    EXPECT_FALSE(controller.checkUnsavedChanges());

    rt::AudioSync restored;
    ASSERT_TRUE(restored.deserializeFromBlob(rendered->audioSyncBlob()));
    ASSERT_EQ(restored.showShots().size(), 1u);
    EXPECT_EQ(restored.showShots().front().shot, "CLOSE-UP");
    EXPECT_EQ(restored.pipeline(), sync.pipeline());
    AudioSyncTestAccess::switchTo(restored, "memory://dialogue");
    ASSERT_FALSE(AudioSyncTestAccess::clips(restored).empty());
    EXPECT_EQ(AudioSyncTestAccess::clips(restored).front().editedText, "Corrected opening.");
    const auto& words = AudioSyncTestAccess::transcriptions(restored);
    ASSERT_EQ(words.size(), 2u);
    ASSERT_FALSE(words.front().segments.empty());
    ASSERT_FALSE(words.front().segments.front().words.empty());
    EXPECT_EQ(words.front().segments.front().words.front().word, " Welcome");
}

TEST_F(AudioSyncWorkflowTest, SwitchingScriptsKeepsEachScriptsData)
{
    rt::AudioSync audioSync;
    prepare(audioSync, true, "memory://first");
    audioSync.runAutoSync();
    const std::string first = describe(AudioSyncTestAccess::clips(audioSync));
    const auto firstPaths = audioSync.audioPaths();

    ASSERT_TRUE(audioSync.loadScript(kScript, "memory://second"));
    expectPinned("second script on load", describe(AudioSyncTestAccess::clips(audioSync)), "");
    ASSERT_TRUE(audioSync.importAudio(bobPath));
    ASSERT_TRUE(waitFor([&] { return !audioSync.audioSamplesPending(); }));
    audioSync.setTranscriptionsForTesting({transcriptionOf(kBob, false)});
    const std::string second = describe(AudioSyncTestAccess::clips(audioSync));

    AudioSyncTestAccess::switchTo(audioSync, "memory://first");
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), first);
    EXPECT_EQ(audioSync.audioPaths(), firstPaths);
    EXPECT_EQ(AudioSyncTestAccess::transcriptions(audioSync).size(), 2u);
    EXPECT_TRUE(audioSync.isSyncComplete());

    AudioSyncTestAccess::switchTo(audioSync, "memory://second");
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), second);
    ASSERT_EQ(audioSync.audioPaths().size(), 1u);
    EXPECT_EQ(audioSync.audioPaths()[0], bobPath);
}

TEST_F(AudioSyncWorkflowTest, AudioImportedBeforeAnyScript)
{
    rt::AudioSync audioSync;
    ASSERT_TRUE(audioSync.importAudio(alicePath));
    ASSERT_TRUE(waitFor([&] { return !audioSync.audioSamplesPending(); }));
    ASSERT_TRUE(audioSync.loadScript(kScript, "memory://after-import"));
    std::ostringstream state;
    state << "paths=" << audioSync.audioPaths().size()
          << " imported=" << audioSync.isAudioImported()
          << " samples=" << audioSync.hasAudioSamples(alicePath) << '\n';
    expectPinned("import before script", state.str(),
        "paths=1 imported=1 samples=1\n");
}

// Re-loading the same source (a Google Doc edited and fetched again) keeps
// the clips, remapped onto the new lines, and asks for a new sync.
TEST_F(AudioSyncWorkflowTest, ReloadingTheOpenScriptKeepsItsClips)
{
    rt::AudioSync audioSync;
    prepare(audioSync, true, "memory://doc");
    audioSync.runAutoSync();
    std::string edited = kScript;
    edited.insert(0, "ALICE: A brand new opening line.\n");
    ASSERT_TRUE(audioSync.loadScript(edited, "memory://doc"));
    EXPECT_EQ(audioSync.scriptLineCount(), 7);
    EXPECT_FALSE(audioSync.isSyncComplete());
    expectPinned("open script reloaded", describe(AudioSyncTestAccess::clips(audioSync)),
        "0 ALICE.wav Alice line=2 state=1 410-2500\n"
        "1 ALICE.wav Alice line=4 state=1 3210-5430\n"
        "2 ALICE.wav Alice line=6 state=1 6110-8130\n"
        "3 BOB.wav Bob line=3 state=1 310-2630\n"
        "4 BOB.wav Bob line=5 state=1 3410-5730\n"
        "5 BOB.wav Bob line=7 state=1 6310-8530\n");
}

TEST_F(AudioSyncWorkflowTest, ReloadingAScriptInTheBackgroundSwitchesToIt)
{
    rt::AudioSync audioSync;
    prepare(audioSync, true, "memory://doc");
    audioSync.runAutoSync();
    ASSERT_TRUE(audioSync.loadScript(
        "CAROL: A second script with one line only.\n", "memory://other"));
    std::string edited = kScript;
    edited.insert(0, "ALICE: A brand new opening line.\n");
    ASSERT_TRUE(audioSync.loadScript(edited, "memory://doc"));
    EXPECT_EQ(audioSync.scriptLineCount(), 7);
    expectPinned("background script reloaded",
                 describe(AudioSyncTestAccess::clips(audioSync)),
        "0 ALICE.wav Alice line=2 state=1 410-2500\n"
        "1 ALICE.wav Alice line=4 state=1 3210-5430\n"
        "2 ALICE.wav Alice line=6 state=1 6110-8130\n"
        "3 BOB.wav Bob line=3 state=1 310-2630\n"
        "4 BOB.wav Bob line=5 state=1 3410-5730\n"
        "5 BOB.wav Bob line=7 state=1 6310-8530\n");
    std::ostringstream state;
    state << "paths=" << audioSync.audioPaths().size()
          << " transcriptions=" << AudioSyncTestAccess::transcriptions(audioSync).size()
          << " synced=" << audioSync.isSyncComplete() << '\n';
    expectPinned("background script reloaded state", state.str(),
        "paths=2 transcriptions=2 synced=0\n");
}

// A script that fails to load (no lines) leaves the open script as it was.
// (It used to empty it and replace its saved text with the failed text.)
TEST_F(AudioSyncWorkflowTest, AFailedScriptLoadKeepsTheOpenScript)
{
    rt::AudioSync audioSync;
    prepare(audioSync, true, "memory://doc");
    audioSync.runAutoSync();
    const std::string clipsBefore = describe(AudioSyncTestAccess::clips(audioSync));
    const std::vector<uint8_t> blobBefore = audioSync.serializeToBlob();

    EXPECT_FALSE(audioSync.loadScript("no dialogue here at all", "memory://broken"));
    EXPECT_EQ(audioSync.scriptLineCount(), 6);
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), clipsBefore);
    EXPECT_EQ(audioSync.serializeToBlob(), blobBefore);
}

// The script list's row for the open script shows its clips and progress.
// (It used to show "0 clips" and the progress from when it was opened.)
TEST_F(AudioSyncWorkflowTest, ActiveScriptRowShowsItsClipsAndState)
{
    rt::AudioSync audioSync;
    prepare(audioSync, true, "memory://first");
    ASSERT_TRUE(audioSync.loadScript(
        "CAROL: A second script with one line only.\n", "memory://second"));
    AudioSyncTestAccess::switchTo(audioSync, "memory://first");
    // Synced while open: the row must follow.
    audioSync.runAutoSync();
    ASSERT_TRUE(audioSync.isSyncComplete());

    QListWidget* list = AudioSyncTestAccess::sessionList(audioSync);
    ASSERT_NE(list, nullptr);
    bool found = false;
    for (int row = 0; row < list->count(); ++row) {
        QListWidgetItem* item = list->item(row);
        if (!item->data(Qt::UserRole + 2).toBool()) continue;
        found = true;
        const QString meta = item->data(Qt::UserRole + 1).toString();
        EXPECT_TRUE(meta.contains(QStringLiteral("%1 clips").arg(audioSync.clipCount())))
            << meta.toStdString();
        EXPECT_EQ(item->data(Qt::UserRole + 3).toInt(), 3) << "synced";
    }
    EXPECT_TRUE(found) << "no active row";
}

// ── Transcription runs (TranscriptionRunner with a fake transcribe) ────────

/// Holds a fake transcribe call until released or stopped.
struct TranscribeGate
{
    std::mutex mutex;
    std::condition_variable_any cv;
    bool open{false};
    std::atomic<bool> entered{false};

    bool wait(std::stop_token stop)
    {
        entered = true;
        std::unique_lock lock(mutex);
        return cv.wait(lock, stop, [this] { return open; });
    }
    void release()
    {
        {
            std::lock_guard lock(mutex);
            open = true;
        }
        cv.notify_all();
    }
};

class AudioSyncTranscribeTest : public AudioSyncWorkflowTest
{
protected:
    /// Script loaded and both files imported and decoded; no transcriptions.
    void importBoth(rt::AudioSync& audioSync, const std::string& key = "memory://morning-show")
    {
        ASSERT_TRUE(audioSync.loadScript(kScript, key));
        ASSERT_TRUE(audioSync.importAudio(alicePath));
        ASSERT_TRUE(audioSync.importAudio(bobPath));
        ASSERT_TRUE(waitFor([&] { return !audioSync.audioSamplesPending(); }));
    }

    /// Whisper's results for the two files; `bob` decides Bob's.
    rt::TranscriptionRunner::TranscribeFn fake(
        std::function<rt::TranscriptionResult(std::stop_token)> bob = {}) const
    {
        const std::string alice = alicePath;
        return [alice, bob](const std::string& path, std::stop_token stop,
                            const rt::TranscriptionRunner::ProgressFn& progress) {
            progress(50.0f, "Transcribing...");
            if (path == alice) return transcriptionOf(kAlice, true);
            return bob ? bob(stop) : transcriptionOf(kBob, true);
        };
    }

    static rt::TranscriptionResult stopped()
    {
        rt::TranscriptionResult result;
        result.status = rt::TranscriptionStatus::Cancelled;
        return result;
    }

    const char* const kAllClips =
        "0 ALICE.wav Alice line=-1 state=0 150-2750\n"
        "1 ALICE.wav Alice line=-1 state=0 2950-5650\n"
        "2 ALICE.wav Alice line=-1 state=0 5850-8350\n"
        "3 BOB.wav Bob line=-1 state=0 50-2850\n"
        "4 BOB.wav Bob line=-1 state=0 3150-5950\n"
        "5 BOB.wav Bob line=-1 state=0 6050-8750\n";
    const char* const kAliceClips =
        "0 ALICE.wav Alice line=-1 state=0 150-2750\n"
        "1 ALICE.wav Alice line=-1 state=0 2950-5650\n"
        "2 ALICE.wav Alice line=-1 state=0 5850-8350\n";
};

TEST_F(AudioSyncTranscribeTest, TranscriptionProgressLeavesSavedRevisionCleanUntilResultsArrive)
{
    TranscribeGate first;
    TranscribeGate second;
    rt::AudioSync sync;
    ASSERT_NO_FATAL_FAILURE(importBoth(sync));
    sync.audioSessions()->markSaved();
    const auto saved = sync.sessionRevision();
    ASSERT_FALSE(sync.hasUnsavedChanges());
    sync.setTranscribeFunctionForTesting(
        [&](const std::string& path, std::stop_token stop,
            const rt::TranscriptionRunner::ProgressFn& progress) {
            if (path == alicePath) {
                progress(50.0f, "First file progress");
                return first.wait(stop) ? transcriptionOf(kAlice, true) : stopped();
            }
            return second.wait(stop) ? transcriptionOf(kBob, true) : stopped();
        });
    sync.startTranscription();
    EXPECT_FALSE(sync.hasUnsavedChanges());
    EXPECT_EQ(sync.sessionRevision(), saved);
    ASSERT_TRUE(waitFor([&] {
        return first.entered.load() &&
               AudioSyncTestAccess::transcribeStatus(sync).find("First file progress") != std::string::npos;
    }));
    EXPECT_TRUE(AudioSyncTestAccess::transcribing(sync));
    EXPECT_FALSE(sync.hasUnsavedChanges());
    EXPECT_EQ(sync.sessionRevision(), saved);
    first.release();
    ASSERT_TRUE(waitFor([&] {
        const auto& files = AudioSyncTestAccess::transcriptions(sync);
        return second.entered.load() && !files.empty() && !files.front().segments.empty();
    }));
    EXPECT_TRUE(sync.hasUnsavedChanges());
    EXPECT_NE(sync.sessionRevision(), saved);
    second.release();
    ASSERT_TRUE(waitFor([&] { return !AudioSyncTestAccess::transcribing(sync); }));
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(sync)), kAllClips);
}

// A run builds the same clips as installing the results directly.
TEST_F(AudioSyncTranscribeTest, ARunBuildsTheClipsOfEveryFile)
{
    rt::AudioSync audioSync;
    importBoth(audioSync);
    audioSync.setTranscribeFunctionForTesting(fake());
    audioSync.startTranscription();
    EXPECT_TRUE(AudioSyncTestAccess::transcribing(audioSync));
    ASSERT_TRUE(waitFor([&] { return !AudioSyncTestAccess::transcribing(audioSync); }));

    EXPECT_TRUE(audioSync.isTranscriptionComplete());
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), kAllClips);
    EXPECT_EQ(AudioSyncTestAccess::transcriptions(audioSync).size(), 2u);
    EXPECT_EQ(AudioSyncTestAccess::transcribeStatus(audioSync),
              "Transcribed 6 segments from 2 file(s)");

    // Everything is transcribed: a second click has nothing to do.
    audioSync.startTranscription();
    EXPECT_FALSE(AudioSyncTestAccess::transcribing(audioSync));
    EXPECT_EQ(AudioSyncTestAccess::transcribeStatus(audioSync), "All files already transcribed");
}

TEST_F(AudioSyncTranscribeTest, AFailedFileLeavesTheOthersTranscribed)
{
    rt::AudioSync audioSync;
    importBoth(audioSync);
    audioSync.setTranscribeFunctionForTesting(fake([](std::stop_token) {
        rt::TranscriptionResult failed;
        failed.status = rt::TranscriptionStatus::Failed;
        failed.error.message = "could not decode BOB.wav";
        return failed;
    }));
    audioSync.startTranscription();
    ASSERT_TRUE(waitFor([&] { return !AudioSyncTestAccess::transcribing(audioSync); }));

    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), kAliceClips);
    EXPECT_EQ(AudioSyncTestAccess::transcribeStatus(audioSync),
              "Transcription completed with errors (2/2): could not decode BOB.wav");
}

// Cancel keeps the files already done and stops the one in progress.
TEST_F(AudioSyncTranscribeTest, CancelKeepsTheFilesAlreadyDone)
{
    TranscribeGate gate;   // outlives the panel and its run
    rt::AudioSync audioSync;
    importBoth(audioSync);
    audioSync.setTranscribeFunctionForTesting(fake([&](std::stop_token stop) {
        return gate.wait(stop) ? transcriptionOf(kBob, true) : stopped();
    }));
    audioSync.startTranscription();
    ASSERT_TRUE(waitFor([&] {
        return gate.entered.load()
            && !AudioSyncTestAccess::transcriptions(audioSync)[0].segments.empty();
    }));

    AudioSyncTestAccess::cancelTranscription(audioSync);
    EXPECT_EQ(AudioSyncTestAccess::transcribeStatus(audioSync), "Cancelling transcription...");
    ASSERT_TRUE(waitFor([&] { return !AudioSyncTestAccess::transcribing(audioSync); }));

    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), kAliceClips);
    EXPECT_TRUE(AudioSyncTestAccess::transcriptions(audioSync)[1].segments.empty());
    EXPECT_EQ(AudioSyncTestAccess::transcribeStatus(audioSync),
              "Transcription cancelled (1 of 2 file(s) completed)");
}

// Opening another script mid-run: the results still go to the script the
// run started in. (They used to land in whichever script was open.)
TEST_F(AudioSyncTranscribeTest, ResultsGoToTheScriptTheRunStartedIn)
{
    TranscribeGate gate;   // outlives the panel and its run
    rt::AudioSync audioSync;
    importBoth(audioSync, "memory://first");
    audioSync.setTranscribeFunctionForTesting(fake([&](std::stop_token stop) {
        return gate.wait(stop) ? transcriptionOf(kBob, true) : stopped();
    }));
    audioSync.startTranscription();
    ASSERT_TRUE(waitFor([&] { return gate.entered.load(); }));

    ASSERT_TRUE(audioSync.loadScript(
        "CAROL: A second script with one line only.\n", "memory://second"));
    gate.release();
    ASSERT_TRUE(waitFor([&] { return !AudioSyncTestAccess::transcribing(audioSync); }));

    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), "");
    EXPECT_TRUE(audioSync.audioPaths().empty());
    EXPECT_EQ(describe(AudioSyncTestAccess::clipsOf(audioSync, "memory://first")), kAllClips);

    AudioSyncTestAccess::switchTo(audioSync, "memory://first");
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), kAllClips);
    EXPECT_EQ(AudioSyncTestAccess::transcriptions(audioSync).size(), 2u);
    EXPECT_TRUE(audioSync.isTranscriptionComplete());
}

TEST_F(AudioSyncTranscribeTest, InvalidBlobDoesNotDetachInFlightTranscription)
{
    TranscribeGate gate;
    rt::AudioSync sync;
    ASSERT_NO_FATAL_FAILURE(importBoth(sync));
    sync.setTranscribeFunctionForTesting(fake([&](std::stop_token stop) {
        return gate.wait(stop) ? transcriptionOf(kBob, true) : stopped();
    }));
    sync.startTranscription();
    ASSERT_TRUE(waitFor([&] { return gate.entered.load(); }));
    auto truncated = sync.serializeToBlob();
    ASSERT_FALSE(truncated.empty());
    truncated.pop_back();
    EXPECT_FALSE(sync.deserializeFromBlob(truncated));
    EXPECT_TRUE(AudioSyncTestAccess::transcribing(sync));
    gate.release();
    ASSERT_TRUE(waitFor([&] { return !AudioSyncTestAccess::transcribing(sync); }));
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(sync)), kAllClips);
}

// Opening a project mid-run cancels the run; its results are dropped, even
// when the project has a script and file of the same name.
TEST_F(AudioSyncTranscribeTest, OpeningAProjectMidRunDropsTheRun)
{
    std::vector<uint8_t> project;
    {
        rt::AudioSync other;
        ASSERT_TRUE(other.loadScript(kScript, "memory://morning-show"));
        ASSERT_TRUE(other.importAudio(bobPath));
        ASSERT_TRUE(waitFor([&] { return !other.audioSamplesPending(); }));
        project = other.serializeToBlob();
    }

    TranscribeGate gate;   // outlives the panel and its run
    rt::AudioSync audioSync;
    importBoth(audioSync);
    audioSync.setTranscribeFunctionForTesting(fake([&](std::stop_token stop) {
        return gate.wait(stop) ? transcriptionOf(kBob, true) : stopped();
    }));
    audioSync.startTranscription();
    ASSERT_TRUE(waitFor([&] { return gate.entered.load(); }));

    ASSERT_TRUE(audioSync.deserializeFromBlob(project));
    ASSERT_TRUE(waitFor([&] { return !AudioSyncTestAccess::transcribing(audioSync); }));
    EXPECT_EQ(describe(AudioSyncTestAccess::clips(audioSync)), "");
    EXPECT_EQ(audioSync.audioPaths(), std::vector<std::string>{bobPath});
    EXPECT_EQ(audioSync.serializeToBlob(), project);
}

TEST_F(AudioSyncTranscribeTest, ClosingThePanelMidRunStopsTheRun)
{
    TranscribeGate gate;
    std::atomic<bool> sawStop{false};
    auto audioSync = std::make_unique<rt::AudioSync>();
    importBoth(*audioSync);
    audioSync->setTranscribeFunctionForTesting(fake([&](std::stop_token stop) {
        if (!gate.wait(stop)) sawStop = true;
        return stopped();
    }));
    audioSync->startTranscription();
    ASSERT_TRUE(waitFor([&] { return gate.entered.load(); }));

    {
        rt::test::StallGuard guard("AudioSync destroyed mid-transcription");
        audioSync.reset();
    }
    EXPECT_TRUE(sawStop.load());
    QCoreApplication::processEvents();   // nothing queued reaches the dead panel
}

} // namespace
