/*
 * test_audio_sync.cpp — Tests for Step 23: Audio Sync Workflow
 *
 * Tests Transcriber, ScriptMatcher (text/HTML/JSON parsing, fuzzy matching,
 * soundex, metaphone, normalize, sequenceRatio), and data types.
 */

#include <gtest/gtest.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "ai/Transcriber.h"
#include "PathUtils.h"
#include "ai/ScriptMatcher.h"
#include "ai/ShotPipeline.h"
#include "Constants.h"
#include "project/BinaryIO.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

using namespace rt;

// ═══════════════════════════════════════════════════════════════════════════
//  Transcriber data types
// ═══════════════════════════════════════════════════════════════════════════

TEST(TranscriberTest, ModelNames)
{
    EXPECT_STREQ(whisperModelName(WhisperModelSize::Tiny), "tiny");
    EXPECT_STREQ(whisperModelName(WhisperModelSize::Base), "base");
    EXPECT_STREQ(whisperModelName(WhisperModelSize::Small), "small");
    EXPECT_STREQ(whisperModelName(WhisperModelSize::Medium), "medium");
    EXPECT_STREQ(whisperModelName(WhisperModelSize::LargeV3Turbo), "large-v3-turbo");
    EXPECT_STREQ(whisperModelName(WhisperModelSize::LargeV2), "large-v2");
    EXPECT_STREQ(whisperModelName(WhisperModelSize::LargeV3), "large-v3");
#ifdef ROUNDTABLE_HAS_CRISPERWHISPER
    EXPECT_STREQ(whisperModelName(WhisperModelSize::CrisperWhisper2Large),
                 "crisperwhisper-2-large-personal");
#endif
}

TEST(TranscriberTest, ModelFromName)
{
    EXPECT_EQ(whisperModelFromName("tiny"), WhisperModelSize::Tiny);
    EXPECT_EQ(whisperModelFromName("base"), WhisperModelSize::Base);
    EXPECT_EQ(whisperModelFromName("small"), WhisperModelSize::Small);
    EXPECT_EQ(whisperModelFromName("medium"), WhisperModelSize::Medium);
    EXPECT_EQ(whisperModelFromName("large-v3-turbo"), WhisperModelSize::LargeV3Turbo);
    EXPECT_EQ(whisperModelFromName("large-v2"), WhisperModelSize::LargeV2);
    EXPECT_EQ(whisperModelFromName("large-v3"), WhisperModelSize::LargeV3);
#ifdef ROUNDTABLE_HAS_CRISPERWHISPER
    EXPECT_EQ(whisperModelFromName("crisperwhisper-2-large-personal"),
              WhisperModelSize::CrisperWhisper2Large);
#endif
    EXPECT_EQ(whisperModelFromName("invalid"), kDefaultWhisperModel);
}

TEST(TranscriberTest, Defaults)
{
    Transcriber t;
    EXPECT_EQ(t.currentModel(), kDefaultWhisperModel);
    EXPECT_TRUE(t.isVadEnabled());
    t.setVadEnabled(false);
    EXPECT_FALSE(t.isVadEnabled());
#ifdef ROUNDTABLE_HAS_WHISPER_CUDA
    EXPECT_TRUE(t.isCudaAvailable());
#else
    EXPECT_FALSE(t.isCudaAvailable());
#endif
}

TEST(TranscriberTest, TranscriptionResultFullText)
{
    TranscriptionResult result;
    result.segments.push_back({0, "Hello world", 0.0, 1.0, {}, ""});
    result.segments.push_back({1, "How are you", 1.0, 2.0, {}, ""});

    EXPECT_EQ(result.fullText(), "Hello world How are you");
}

TEST(TranscriberTest, TranscriptionResultEmpty)
{
    TranscriptionResult result;
    EXPECT_TRUE(result.fullText().empty());
}

TEST(TranscriberTest, WordSegmentDefaults)
{
    WordSegment ws;
    EXPECT_TRUE(ws.word.empty());
    EXPECT_DOUBLE_EQ(ws.start, 0.0);
    EXPECT_DOUBLE_EQ(ws.end, 0.0);
    EXPECT_FLOAT_EQ(ws.probability, 1.0f);
}

// ═══════════════════════════════════════════════════════════════════════════
//  Transcriber instance (stub mode)
// ═══════════════════════════════════════════════════════════════════════════

TEST(TranscriberTest, Construction)
{
    Transcriber t;
    EXPECT_FALSE(t.isModelLoaded());
    EXPECT_FALSE(t.isLoading());
    EXPECT_FALSE(t.isTranscribing());
}

TEST(TranscriberTest, LoadModelStub)
{
    Transcriber t;
    bool ok = t.loadModel(WhisperModelSize::Tiny);
    EXPECT_TRUE(ok);
    EXPECT_TRUE(t.isModelLoaded());
    EXPECT_EQ(t.currentModel(), WhisperModelSize::Tiny);
}

TEST(TranscriberTest, UnloadModel)
{
    Transcriber t;
    t.loadModel(WhisperModelSize::Base);
    EXPECT_TRUE(t.isModelLoaded());
    t.unloadModel();
    EXPECT_FALSE(t.isModelLoaded());
}

TEST(TranscriberTest, TranscribeNonExistentFile)
{
    Transcriber t;
    t.loadModel(WhisperModelSize::Tiny);
    auto result = t.transcribe("nonexistent_audio.wav");
    EXPECT_TRUE(result.segments.empty());
}

TEST(TranscriberTest, TranscribeStubReturnsEmpty)
{
    Transcriber t;
    t.loadModel(WhisperModelSize::Base);
    // Stub mode always returns empty segments (but no error for existing files)
    // We test with a non-existent file to verify error handling
    auto result = t.transcribe("test_file_that_does_not_exist.wav");
    EXPECT_TRUE(result.segments.empty());
}

// ═══════════════════════════════════════════════════════════════════════════
//  Script parsing — Text format
// ═══════════════════════════════════════════════════════════════════════════

TEST(ScriptTest, ParseBasicText)
{
    std::string text =
        "CROWN: Welcome everyone!\n"
        "CREW: Thanks for having us.\n"
        "CROWN: Let's get started.\n";

    auto script = Script::fromText(text);
    EXPECT_EQ(script.lineCount(), 3u);
    EXPECT_EQ(script.lines[0].character, "Crown");
    EXPECT_EQ(script.lines[0].dialogue, "Welcome everyone!");
    EXPECT_EQ(script.lines[1].character, "Crew");
    EXPECT_EQ(script.lines[2].character, "Crown");
}

TEST(ScriptTest, ParseWithSegments)
{
    std::string text =
        "**INTRO**\n"
        "CROWN: Hello!\n"
        "**MAIN SEGMENT**\n"
        "CREW: Let's talk.\n"
        "CROWN: Agreed.\n";

    auto script = Script::fromText(text);
    EXPECT_EQ(script.lineCount(), 3u);
    EXPECT_EQ(script.segments.size(), 2u);
    EXPECT_EQ(script.segments[0], "INTRO");
    EXPECT_EQ(script.segments[1], "MAIN SEGMENT");
    EXPECT_EQ(script.lines[0].segment, "INTRO");
    EXPECT_EQ(script.lines[1].segment, "MAIN SEGMENT");
    EXPECT_EQ(script.lines[2].segment, "MAIN SEGMENT");
}

TEST(ScriptTest, ParseWithTimecode)
{
    std::string text =
        "CROWN: [1:30] This starts at 90 seconds.\n";

    auto script = Script::fromText(text);
    ASSERT_EQ(script.lineCount(), 1u);
    EXPECT_EQ(script.lines[0].dialogue, "This starts at 90 seconds.");
    ASSERT_TRUE(script.lines[0].timecode.has_value());
    EXPECT_DOUBLE_EQ(script.lines[0].timecode.value(), 90.0);
}

TEST(ScriptTest, ParseBracketFormat)
{
    std::string text =
        "[Crown] Hello there.\n"
        "[Crew] Hi!\n";

    auto script = Script::fromText(text);
    EXPECT_EQ(script.lineCount(), 2u);
    EXPECT_EQ(script.lines[0].character, "Crown");
    EXPECT_EQ(script.lines[1].character, "Crew");
}

TEST(ScriptTest, SkipCommentsAndEmpty)
{
    std::string text =
        "# This is a comment\n"
        "\n"
        "CROWN: Hello!\n"
        "   \n"
        "# Another comment\n"
        "CREW: Hi!\n";

    auto script = Script::fromText(text);
    EXPECT_EQ(script.lineCount(), 2u);
}

TEST(ScriptTest, CharacterListSorted)
{
    std::string text =
        "MODERNIA: Hi!\n"
        "CROWN: Hello!\n"
        "ALICE: Hey!\n";

    auto script = Script::fromText(text);
    ASSERT_EQ(script.characters.size(), 3u);
    EXPECT_EQ(script.characters[0], "Alice");
    EXPECT_EQ(script.characters[1], "Crown");
    EXPECT_EQ(script.characters[2], "Modernia");
}

TEST(ScriptTest, EmptyScript)
{
    auto script = Script::fromText("");
    EXPECT_TRUE(script.isEmpty());
    EXPECT_EQ(script.lineCount(), 0u);
}

TEST(ScriptTest, LinesBySegment)
{
    std::string text =
        "**SEG1**\n"
        "ALICE: Line1\n"
        "BOB: Line2\n"
        "**SEG2**\n"
        "CHARLIE: Line3\n";

    auto script = Script::fromText(text);
    auto seg1 = script.linesBySegment("SEG1");
    auto seg2 = script.linesBySegment("SEG2");
    EXPECT_EQ(seg1.size(), 2u);
    EXPECT_EQ(seg2.size(), 1u);
}

TEST(ScriptTest, SegmentForLine)
{
    std::string text =
        "**SEG1**\n"
        "ALICE: Line1\n";

    auto script = Script::fromText(text);
    EXPECT_EQ(script.segmentForLine(2), "SEG1"); // line 2 (after segment marker)
}

// ═══════════════════════════════════════════════════════════════════════════
//  Script parsing — HTML format
// ═══════════════════════════════════════════════════════════════════════════

TEST(ScriptTest, ParseHtml)
{
    std::string html =
        "<html><body>"
        "<p>CROWN: Hello from HTML!</p>"
        "<p>CREW: HTML is great.</p>"
        "</body></html>";

    auto script = Script::fromHtml(html);
    EXPECT_EQ(script.lineCount(), 2u);
    EXPECT_EQ(script.lines[0].character, "Crown");
}

TEST(ScriptTest, ParseHtmlEntities)
{
    std::string html =
        "<html><body>"
        "<p>CROWN: Hello &amp; welcome!</p>"
        "</body></html>";

    auto script = Script::fromHtml(html);
    ASSERT_EQ(script.lineCount(), 1u);
    EXPECT_TRUE(script.lines[0].dialogue.find("&") != std::string::npos);
}

// ═══════════════════════════════════════════════════════════════════════════
//  Script parsing — SHOT | ACTION | SCRIPT table (Google Docs export)
// ═══════════════════════════════════════════════════════════════════════════

namespace {

std::string shotRow(const std::string& shot, const std::string& action, const std::string& text)
{
    auto cell = [](const std::string& s) {
        return "<td class=\"c0\" colspan=\"1\" rowspan=\"1\"><p class=\"c3\"><span class=\"c6\">"
               + s + "</span></p></td>";
    };
    return "<tr class=\"c8\">" + cell(shot) + cell(action) + cell(text) + "</tr>";
}

// Mirrors the structure of a real Google Docs export of the show script.
std::string shotTableHtml()
{
    return "<html><head><style>.c0{border:1px}</style></head><body>"
           "<p class=\"title\"><span>GACHA IS SUFFERING: COIN RUSH SHOWDOWN</span></p>"
           "<table class=\"c16\"><tbody>"
           + shotRow("SHOT", "ACTION", "SCRIPT")
           + shotRow("WIDE", "", "Welcome to GACHA IS SUFFERING. ")
           + shotRow("CLOSE-UP", "a smug grin", "Let&rsquo;s talk about it.")
           + shotRow("-", "STORY", "-")
           + shotRow("WIDE", "", "Let&rsquo;s start with the story.")
           + shotRow("CLOSE-UP", "", "They had me in the first half.")
           + shotRow("", "", "But the Hard Mode ending did save the event.")
           + shotRow("", "", "")
           + shotRow("-", "BANNER", "-")
           + shotRow("Close up", "", "The banner units were much better.")
           + shotRow("", "MINI-GAME", "")
           + shotRow("WIDE SHOT", "", "The mini-game was simple.")
           + shotRow("", "lean in", "")
           + "</tbody></table></body></html>";
}

} // namespace

TEST(ScriptTest, ShotTableParsesShotsActionsAndSegments)
{
    auto script = Script::fromHtml(shotTableHtml());
    ASSERT_TRUE(script.isShotScript());
    ASSERT_EQ(script.lineCount(), 7u);

    EXPECT_EQ(script.lines[0].shot, "WIDE");
    EXPECT_EQ(script.lines[0].dialogue, "Welcome to GACHA IS SUFFERING.");
    EXPECT_EQ(script.lines[0].segment, "INTRO");
    EXPECT_EQ(script.lines[0].character, kShotScriptCharacter);

    EXPECT_EQ(script.lines[1].shot, "CLOSE-UP");
    EXPECT_EQ(script.lines[1].action, "a smug grin");
    EXPECT_EQ(script.lines[1].dialogue, "Let\xe2\x80\x99s talk about it.");

    EXPECT_EQ(script.lines[2].segment, "STORY");
    EXPECT_EQ(script.lines[5].segment, "BANNER");
    EXPECT_EQ(script.lines[5].shot, "CLOSE-UP");  // "Close up" normalized

    // Dash-less all-caps ACTION-only row is a segment; a lowercase one is not.
    EXPECT_EQ(script.lines[6].segment, "MINI-GAME");
    EXPECT_EQ(script.lines[6].shot, "WIDE");  // "WIDE SHOT" normalized

    const std::vector<std::string> expectedSegments{"INTRO", "STORY", "BANNER", "MINI-GAME"};
    EXPECT_EQ(script.segments, expectedSegments);
    EXPECT_EQ(script.characters, std::vector<std::string>{kShotScriptCharacter});
}

TEST(ScriptTest, ShotTableBlankShotStaysBlank)
{
    // A blank SHOT cell is a script error the user fixes; never guess it.
    auto script = Script::fromHtml(shotTableHtml());
    ASSERT_EQ(script.lineCount(), 7u);
    EXPECT_EQ(script.lines[3].shot, "CLOSE-UP");
    EXPECT_TRUE(script.lines[4].shot.empty());
    EXPECT_TRUE(script.isShotScript());
}

TEST(ScriptTest, ShotTableLineNumbersAreUniqueAndPositive)
{
    auto script = Script::fromHtml(shotTableHtml());
    std::vector<int> numbers;
    for (const auto& line : script.lines) {
        EXPECT_GT(line.lineNumber, 0);
        numbers.push_back(line.lineNumber);
    }
    EXPECT_TRUE(std::is_sorted(numbers.begin(), numbers.end()));
    EXPECT_EQ(std::adjacent_find(numbers.begin(), numbers.end()), numbers.end());
}

TEST(ScriptTest, ShotTableAutoDetectedByLoad)
{
    auto script = Script::load(shotTableHtml());
    EXPECT_TRUE(script.isShotScript());
    EXPECT_EQ(script.lineCount(), 7u);
}

TEST(ScriptTest, NonShotTableFallsBackToDialogueParser)
{
    // A table without SHOT/SCRIPT headers must not hijack a dialogue script.
    std::string html =
        "<html><body>"
        "<table><tr><td>NAME</td><td>ROLE</td></tr><tr><td>Crown</td><td>Lead</td></tr></table>"
        "<p>CROWN: Hello from HTML!</p>"
        "</body></html>";
    auto script = Script::fromHtml(html);
    EXPECT_FALSE(script.isShotScript());
    ASSERT_EQ(script.lineCount(), 1u);
    EXPECT_EQ(script.lines[0].character, "Crown");
    EXPECT_TRUE(script.lines[0].shot.empty());
}

// ═══════════════════════════════════════════════════════════════════════════
//  findLineTakes — every take of every line in one recording
// ═══════════════════════════════════════════════════════════════════════════

namespace {

/// Append a spoken phrase, one word per 0.3 s, then a 1 s pause.
void speak(std::vector<TimedWord>& words, double& t, const std::string& phrase)
{
    std::istringstream ss(phrase);
    std::string w;
    while (ss >> w) {
        words.push_back({w, t, t + 0.25});
        t += 0.3;
    }
    t += 1.0;
}

std::vector<ScriptLine> takeLines()
{
    std::vector<ScriptLine> lines(3);
    lines[0].lineNumber = 1; lines[0].dialogue = "Welcome to Gacha is Suffering.";
    lines[1].lineNumber = 2; lines[1].dialogue = "Where the eternal debate over maids vs bunny girls never ends!";
    lines[2].lineNumber = 3; lines[2].dialogue = "Let's talk about it.";
    return lines;
}

} // namespace

TEST(FindLineTakesTest, FindsEveryRepeatedTake)
{
    std::vector<TimedWord> words;
    double t = 0.0;
    speak(words, t, "welcome to gacha is suffering");
    speak(words, t, "welcome to gacha is suffering");   // second take
    speak(words, t, "where the eternal debate over maids vs bunny girls never ends");
    speak(words, t, "lets talk about it");
    speak(words, t, "welcome to gacha is suffering");   // third take, out of order

    const auto takes = findLineTakes(words, takeLines());
    ASSERT_EQ(takes.size(), 5u);
    EXPECT_EQ(takes[0].lineNumber, 1);
    EXPECT_EQ(takes[1].lineNumber, 1);
    EXPECT_EQ(takes[2].lineNumber, 2);
    EXPECT_EQ(takes[3].lineNumber, 3);
    EXPECT_EQ(takes[4].lineNumber, 1);
    for (size_t i = 1; i < takes.size(); ++i)
        EXPECT_GT(takes[i].start, takes[i - 1].end);  // distinct, time-ordered
    EXPECT_FLOAT_EQ(takes[0].coverage, 1.0f);
    EXPECT_DOUBLE_EQ(takes[0].start, words[0].start);
    EXPECT_DOUBLE_EQ(takes[0].end, words[4].end);
}

TEST(FindLineTakesTest, FlubbedRestartKeepsOnlyTheFullRead)
{
    std::vector<TimedWord> words;
    double t = 0.0;
    // Stumble, restart immediately without a clean break.
    speak(words, t, "where the eternal uh where the eternal debate over maids vs bunny girls never ends");

    const auto takes = findLineTakes(words, takeLines());
    ASSERT_EQ(takes.size(), 1u);
    EXPECT_EQ(takes[0].lineNumber, 2);
    EXPECT_FLOAT_EQ(takes[0].coverage, 1.0f);
    EXPECT_EQ(words[static_cast<size_t>(takes[0].firstWord)].text, "where");
    EXPECT_GE(takes[0].firstWord, 4);  // the full read, not the stumble
}

TEST(FindLineTakesTest, IgnoresPartialReadsAndChatter)
{
    std::vector<TimedWord> words;
    double t = 0.0;
    speak(words, t, "okay rolling");
    speak(words, t, "where the eternal");                  // abandoned, < 60% of the line
    speak(words, t, "lets talk about it");

    const auto takes = findLineTakes(words, takeLines());
    ASSERT_EQ(takes.size(), 1u);
    EXPECT_EQ(takes[0].lineNumber, 3);
}

TEST(FindLineTakesTest, ShortLineInsideLongerLineIsNotATake)
{
    std::vector<ScriptLine> lines(2);
    lines[0].lineNumber = 1; lines[0].dialogue = "Let's talk about it.";
    lines[1].lineNumber = 2; lines[1].dialogue = "Before we start, let's talk about it for a minute.";

    std::vector<TimedWord> words;
    double t = 0.0;
    speak(words, t, "before we start lets talk about it for a minute");

    const auto takes = findLineTakes(words, lines);
    ASSERT_EQ(takes.size(), 1u);
    EXPECT_EQ(takes[0].lineNumber, 2);
}

TEST(FindLineTakesTest, TranscriptPunctuationAndCaseIgnored)
{
    std::vector<TimedWord> words;
    double t = 0.0;
    speak(words, t, "Let's Talk, about it!");

    const auto takes = findLineTakes(words, takeLines());
    ASSERT_EQ(takes.size(), 1u);
    EXPECT_EQ(takes[0].lineNumber, 3);
}

// ═══════════════════════════════════════════════════════════════════════════
//  Script parsing — JSON format
// ═══════════════════════════════════════════════════════════════════════════

TEST(ScriptTest, ParseJson)
{
    std::string json = R"({
        "segments": ["INTRO"],
        "lines": [
            {"character": "CROWN", "dialogue": "Hello!", "segment": "INTRO"},
            {"character": "CREW", "dialogue": "Hi!", "segment": "INTRO"}
        ]
    })";

    auto script = Script::fromJson(json);
    EXPECT_EQ(script.lineCount(), 2u);
    EXPECT_EQ(script.lines[0].character, "Crown");
    EXPECT_EQ(script.lines[0].dialogue, "Hello!");
    EXPECT_EQ(script.lines[0].segment, "INTRO");
}

TEST(ScriptTest, ParseJsonEscapesBracesAndNumbers)
{
    // Escaped quotes and braces inside dialogue are text, unicode escapes
    // decode to UTF-8, and a numeric timecode is read.
    std::string json = R"({"lines": [
        {"character": "CROWN", "dialogue": "Say \"cheese\" {now}", "timecode": 12.5},
        {"character": "CREW", "dialogue": "Café \\ 😀", "segment": "OUTRO"}
    ]})";

    auto script = Script::fromJson(json);
    ASSERT_EQ(script.lineCount(), 2u);
    EXPECT_EQ(script.lines[0].dialogue, "Say \"cheese\" {now}");
    ASSERT_TRUE(script.lines[0].timecode.has_value());
    EXPECT_DOUBLE_EQ(*script.lines[0].timecode, 12.5);
    EXPECT_EQ(script.lines[0].segment, "UNTITLED");
    EXPECT_EQ(script.lines[1].dialogue, "Caf\xc3\xa9 \\ \xf0\x9f\x98\x80");
    EXPECT_EQ(script.lines[1].lineNumber, 2);
    EXPECT_EQ(script.lines[1].segment, "OUTRO");
}

// ═══════════════════════════════════════════════════════════════════════════
//  Script auto-detection
// ═══════════════════════════════════════════════════════════════════════════

TEST(ScriptTest, LoadAutoDetectText)
{
    std::string text = "CROWN: Hello!\nCREW: Hi!\n";
    auto script = Script::load(text);
    EXPECT_EQ(script.lineCount(), 2u);
}

TEST(ScriptTest, LoadAutoDetectJson)
{
    std::string json = R"({"lines": [{"character": "CROWN", "dialogue": "Hello!"}]})";
    auto script = Script::load(json);
    EXPECT_EQ(script.lineCount(), 1u);
}

TEST(ScriptTest, LoadAutoDetectHtml)
{
    std::string html = "<html><body><p>CROWN: Hello!</p></body></html>";
    auto script = Script::load(html);
    EXPECT_EQ(script.lineCount(), 1u);
}

// ═══════════════════════════════════════════════════════════════════════════
//  ScriptMatcher — text utilities
// ═══════════════════════════════════════════════════════════════════════════

TEST(ScriptMatcherTest, Normalize)
{
    EXPECT_EQ(ScriptMatcher::normalize("Hello, World!"), "hello world");
    EXPECT_EQ(ScriptMatcher::normalize("  Multiple   Spaces  "), "multiple spaces");
    EXPECT_EQ(ScriptMatcher::normalize("It's a test."), "its a test");
    EXPECT_EQ(ScriptMatcher::normalize(""), "");
}

TEST(ScriptMatcherTest, SequenceRatioIdentical)
{
    float ratio = ScriptMatcher::sequenceRatio("hello world", "hello world");
    EXPECT_FLOAT_EQ(ratio, 1.0f);
}

TEST(ScriptMatcherTest, SequenceRatioEmpty)
{
    float ratio = ScriptMatcher::sequenceRatio("", "");
    EXPECT_FLOAT_EQ(ratio, 1.0f);
}

TEST(ScriptMatcherTest, SequenceRatioOneEmpty)
{
    EXPECT_FLOAT_EQ(ScriptMatcher::sequenceRatio("hello", ""), 0.0f);
    EXPECT_FLOAT_EQ(ScriptMatcher::sequenceRatio("", "hello"), 0.0f);
}

TEST(ScriptMatcherTest, SequenceRatioSimilar)
{
    float ratio = ScriptMatcher::sequenceRatio("hello world", "hello wurld");
    // Very similar — should be high but not 1.0
    EXPECT_GT(ratio, 0.7f);
    EXPECT_LT(ratio, 1.0f);
}

TEST(ScriptMatcherTest, SequenceRatioCompleteDiff)
{
    float ratio = ScriptMatcher::sequenceRatio("abc", "xyz");
    EXPECT_FLOAT_EQ(ratio, 0.0f);
}

TEST(ScriptMatcherTest, Soundex)
{
    // Robert and Rupert should have the same Soundex code
    EXPECT_EQ(ScriptMatcher::soundex("Robert"), ScriptMatcher::soundex("Rupert"));
    // Smith and Smyth
    EXPECT_EQ(ScriptMatcher::soundex("Smith"), ScriptMatcher::soundex("Smyth"));
    // Different names
    EXPECT_NE(ScriptMatcher::soundex("Robert"), ScriptMatcher::soundex("Smith"));
}

TEST(ScriptMatcherTest, SoundexEmpty)
{
    EXPECT_EQ(ScriptMatcher::soundex(""), "0000");
}

TEST(ScriptMatcherTest, SoundexPadding)
{
    // Short words should be padded to 4 characters
    std::string result = ScriptMatcher::soundex("A");
    EXPECT_EQ(result.size(), 4u);
    EXPECT_EQ(result[0], 'A');
}

TEST(ScriptMatcherTest, Metaphone)
{
    // Known values — metaphone produces consistent phonetic codes
    std::string m1 = ScriptMatcher::metaphone("Knight");
    std::string m2 = ScriptMatcher::metaphone("Night");
    // Both should start with N (silent K)
    EXPECT_EQ(m1[0], 'N');
    EXPECT_EQ(m2[0], 'N');
}

TEST(ScriptMatcherTest, MetaphoneEmpty)
{
    EXPECT_TRUE(ScriptMatcher::metaphone("").empty());
}

// ═══════════════════════════════════════════════════════════════════════════
//  ScriptMatcher — matching
// ═══════════════════════════════════════════════════════════════════════════

TEST(ScriptMatcherTest, MatchSingleSegment)
{
    std::string text =
        "CROWN: Welcome everyone to Roundtable Talk!\n"
        "CREW: Thanks for having us.\n";

    auto script = Script::fromText(text);
    ScriptMatcher matcher(script);

    auto [match, confidence] = matcher.matchSegment("Welcome everyone to Roundtable Talk");
    ASSERT_NE(match, nullptr);
    EXPECT_EQ(match->character, "Crown");
    EXPECT_GT(confidence, 0.8f);
}

TEST(ScriptMatcherTest, MatchNoResult)
{
    std::string text = "CROWN: Hello!\n";
    auto script = Script::fromText(text);
    ScriptMatcher matcher(script);

    auto [match, confidence] = matcher.matchSegment("completely unrelated text about nothing");
    EXPECT_EQ(match, nullptr);
    EXPECT_FLOAT_EQ(confidence, 0.0f);
}

TEST(ScriptMatcherTest, MatchAllSegments)
{
    std::string text =
        "CROWN: Welcome everyone!\n"
        "CREW: Thanks for having us.\n"
        "CROWN: Let's get started.\n";

    auto script = Script::fromText(text);
    ScriptMatcher matcher(script);

    std::vector<ScriptMatcher::SegmentInput> segments = {
        {"Welcome everyone", 0.0, 2.0},
        {"Thanks for having us", 2.0, 4.0},
        {"Let's get started", 4.0, 6.0},
    };

    auto results = matcher.matchAllSegments(segments);
    ASSERT_EQ(results.size(), 3u);

    EXPECT_EQ(results[0].character, "Crown");
    EXPECT_EQ(results[1].character, "Crew");
    EXPECT_EQ(results[2].character, "Crown");

    // All should be tentative
    for (const auto& r : results) {
        EXPECT_EQ(r.state, MatchState::Tentative);
        EXPECT_GT(r.confidence, 0.0f);
    }
}

TEST(ScriptMatcherTest, MatchWithSequentialBias)
{
    std::string text =
        "ALICE: First line here\n"
        "BOB: Second line now\n"
        "ALICE: Third line there\n";

    auto script = Script::fromText(text);
    ScriptMatcher matcher(script);

    // First segment matches "First line", so second should get bias toward "Second line"
    std::vector<ScriptMatcher::SegmentInput> segments = {
        {"First line here", 0.0, 2.0},
        {"Second line now", 2.0, 4.0},
    };

    auto results = matcher.matchAllSegments(segments);
    ASSERT_EQ(results.size(), 2u);
    EXPECT_EQ(results[0].character, "Alice");
    EXPECT_EQ(results[1].character, "Bob");
}

TEST(ScriptMatcherTest, MatchWithRetakes)
{
    std::string text =
        "CROWN: Hello there!\n"
        "CREW: Hi!\n";

    auto script = Script::fromText(text);
    ScriptMatcher matcher(script);

    // Two takes of the same line (retakes mode)
    std::vector<ScriptMatcher::SegmentInput> segments = {
        {"Hello there", 0.0, 2.0},
        {"Hello there take two", 2.0, 4.0},
    };

    auto results = matcher.matchAllSegments(segments, /*allowRetakes=*/true);
    ASSERT_EQ(results.size(), 2u);
    // Both should match Crown's line
    EXPECT_EQ(results[0].character, "Crown");
}

TEST(ScriptMatcherTest, MatchWithTimecode)
{
    std::string text =
        "CROWN: [0:05] Hello!\n"
        "CREW: [0:15] Goodbye!\n";

    auto script = Script::fromText(text);
    ScriptMatcher matcher(script);

    std::vector<ScriptMatcher::SegmentInput> segments = {
        {"Hello", 5.0, 7.0},  // Matches timecode 5.0
        {"Goodbye", 15.0, 17.0},  // Matches timecode 15.0
    };

    auto results = matcher.matchAllSegments(segments);
    EXPECT_EQ(results[0].character, "Crown");
    EXPECT_EQ(results[1].character, "Crew");
}

TEST(ScriptMatcherTest, Threshold)
{
    std::string text = "CROWN: Hello!\n";
    auto script = Script::fromText(text);
    ScriptMatcher matcher(script);

    EXPECT_FLOAT_EQ(matcher.threshold(), 0.4f);
    matcher.setThreshold(0.9f);
    EXPECT_FLOAT_EQ(matcher.threshold(), 0.9f);

    // With very high threshold, weak matches should fail
    auto [match, confidence] = matcher.matchSegment("Hell");
    // This might or might not match depending on ratio
    // But with threshold 0.9, marginal matches are filtered
}

TEST(ScriptMatcherTest, Characters)
{
    std::string text =
        "CROWN: Hello!\n"
        "CREW: Hi!\n"
        "ALICE: Hey!\n";

    auto script = Script::fromText(text);
    ScriptMatcher matcher(script);

    ASSERT_EQ(matcher.characters().size(), 3u);
    EXPECT_EQ(matcher.characters()[0], "Alice");
    EXPECT_EQ(matcher.characters()[1], "Crew");
    EXPECT_EQ(matcher.characters()[2], "Crown");
}

TEST(ScriptMatcherTest, ScriptAccessor)
{
    std::string text = "CROWN: Hello!\n";
    auto script = Script::fromText(text);
    ScriptMatcher matcher(script);

    EXPECT_EQ(matcher.script().lineCount(), 1u);
}

// ═══════════════════════════════════════════════════════════════════════════
//  Semantic splitting (via Transcriber)
// ═══════════════════════════════════════════════════════════════════════════

TEST(TranscriberTest, SemanticSplitNoWords)
{
    // With no word-level data, segment should pass through
    Transcriber t;
    t.loadModel(WhisperModelSize::Tiny);
    // Can't easily test private semanticSplit, but we verify
    // the transcriber handles empty segments gracefully
    auto result = t.transcribe("nonexistent.wav");
    EXPECT_TRUE(result.segments.empty());
}

// ═══════════════════════════════════════════════════════════════════════════
//  Match state enum
// ═══════════════════════════════════════════════════════════════════════════

TEST(MatchStateTest, Values)
{
    EXPECT_EQ(static_cast<int>(MatchState::Unmatched), 0);
    EXPECT_EQ(static_cast<int>(MatchState::Tentative), 1);
    EXPECT_EQ(static_cast<int>(MatchState::Confirmed), 2);
}

// ═══════════════════════════════════════════════════════════════════════════
//  SyncClip data
// ═══════════════════════════════════════════════════════════════════════════

TEST(SyncClipTest, Defaults)
{
    // SyncClip is in AudioSync.h which requires Qt — so test manually
    // Just verify MatchResult defaults
    MatchResult mr;
    EXPECT_EQ(mr.segmentIndex, -1);
    EXPECT_TRUE(mr.character.empty());
    EXPECT_FLOAT_EQ(mr.confidence, 0.0f);
    EXPECT_EQ(mr.state, MatchState::Unmatched);
}


// ═══════════════════════════════════════════════════════════════════════════
//  ShotPipeline — framing math, export command, persistence
// ═══════════════════════════════════════════════════════════════════════════

TEST(ShotPipelineTest, HalfScaleOf4kExactlyFills1080p)
{
    const auto p = computeCropPlacement(3840, 2160, ShotFraming{0.5, 0.5, 0.5});
    EXPECT_EQ(p.scaledW, 1920);
    EXPECT_EQ(p.scaledH, 1080);
    EXPECT_EQ(p.cropX, 1920);   // exactly over the scaled source (pad offset)
    EXPECT_EQ(p.cropY, 1080);
}

TEST(ShotPipelineTest, CloseUpCropsAroundCentre)
{
    const auto p = computeCropPlacement(3840, 2160, ShotFraming{0.9, 0.5, 0.4});
    EXPECT_EQ(p.scaledW, 3456);
    EXPECT_EQ(p.scaledH, 1944);
    EXPECT_EQ(p.cropX, 1920 + 1728 - 960);
    EXPECT_EQ(p.cropY, 1080 + static_cast<int>(std::lround(0.4 * 1944)) - 540);
}

TEST(ShotPipelineTest, CropStaysInsidePaddedCanvas)
{
    const auto p = computeCropPlacement(3840, 2160, ShotFraming{0.9, 5.0, -5.0});
    EXPECT_EQ(p.cropX, p.scaledW + 1920);
    EXPECT_EQ(p.cropY, 0);
}

TEST(ShotPipelineTest, ExportArgsTrimFrameAndPad)
{
    ShotExportJob job;
    job.sourceFile = "C:/rec/take 1.mp4";
    job.start = 12.5;
    job.end = 15.0;
    job.tailPadSec = 0.25;
    job.framing = ShotFraming{0.5, 0.5, 0.5};
    job.outputFile = "C:/out/001_INTRO_WIDE_L1.mp4";
    const auto args = buildShotExportArgs(job);

    auto after = [&args](const std::string& flag) {
        auto it = std::find(args.begin(), args.end(), flag);
        return (it != args.end() && it + 1 != args.end()) ? *(it + 1) : std::string{};
    };
    EXPECT_EQ(after("-ss"), "12.500");
    EXPECT_EQ(after("-i"), "C:/rec/take 1.mp4");
    EXPECT_EQ(after("-t"), "2.750");   // take + tail pad
    EXPECT_EQ(after("-c:v"), "h264_nvenc");
    const std::string vf = after("-vf");
    EXPECT_NE(vf.find("scale=1920:1080"), std::string::npos);
    EXPECT_NE(vf.find("color=0x00FF00"), std::string::npos);   // outside source = keyable green
    EXPECT_NE(vf.find("crop=1920:1080:1920:1080"), std::string::npos);
    EXPECT_EQ(args.back(), "C:/out/001_INTRO_WIDE_L1.mp4");
}

TEST(ShotPipelineTest, FallbacksAndOverrides)
{
    ShowPipelineState state;
    state.defaultPadFrames = 3;
    state.recordings["a.mp4"].closeUp = ShotFraming{0.8, 0.45, 0.35};

    EXPECT_EQ(state.framingFor("line", "a.mp4", true), (ShotFraming{0.8, 0.45, 0.35}));
    EXPECT_EQ(state.framingFor("line", "a.mp4", false), RecordingFraming{}.wide);
    EXPECT_EQ(state.framingFor("line", "unknown.mp4", true), RecordingFraming{}.closeUp);
    EXPECT_EQ(state.padFramesFor("line"), 3);
    EXPECT_EQ(state.fpsFor("line"), kScailDefaultFps);

    auto& shot = state.shots["line"];
    shot.hasFraming = true;
    shot.framing = ShotFraming{1.0, 0.5, 0.3};
    shot.padFrames = 0;   // explicit "none" beats the default
    shot.fps = kScailReducedFps;
    EXPECT_EQ(state.framingFor("line", "a.mp4", true), (ShotFraming{1.0, 0.5, 0.3}));
    EXPECT_EQ(state.padFramesFor("line"), 0);
    EXPECT_EQ(state.fpsFor("line"), kScailReducedFps);
}

TEST(ShotPipelineTest, StateRoundTrips)
{
    ShowPipelineState state;
    state.recordings["C:/rec/\xe2\x80\x99take.mp4"].wide = ShotFraming{0.45, 0.52, 0.5};
    auto& shot = state.shots["welcome to gacha is suffering"];
    shot.hasFraming = true;
    shot.framing = ShotFraming{0.95, 0.5, 0.38};
    shot.padFrames = 4;
    shot.expression = "a smug grin";
    shot.fps = 12;
    shot.exportedFile = "C:/out/001.mp4";
    shot.exportedTailPadSec = 0.25;
    state.defaultPadFrames = 2;
    state.defaultExpression = "a calm, attentive expression";
    state.frameCapThreshold = 161;
    state.outputDir = "C:/out";
    state.workflowFile = "F:/ComfyUI/user/default/workflows/SCAIL 2 FINAL V10.json";
    state.wideReferenceImage = "C:/refs/wide.png";
    state.closeUpReferenceImage = "C:/refs/cu.png";
    state.seed = 153;
    state.background = "C:/bg/bkg loop.mp4";
    state.closeUpBackgroundZoom = 1.65;
    state.closeUpBackgroundOffsetX = -3.6;
    state.closeUpBackgroundOffsetY = -1.7;
    state.backgroundFramingRevision = 1;
    state.timelineTemplate = "C:/templates/show.json";
    state.segmentGapSec = 4.5;
    state.noTemplate = true;
    state.direct.shotHeights["welcome to gacha is suffering"] = 2560;
    state.direct.enabled = false;
    state.direct.set("needs retake", true);
    state.direct.looks = DirectFraming{{0.3, 0.5, 0.45}, {0.6, 0.5, 0.3}, -500.0};
    state.direct.recordings["C:/rec/avatar.mov"] = {ShotFraming{0.3, 0.5, 0.5}, ShotFraming{0.8, 0.5, 0.2}, -400.0, 2560};
    state.direct.recordings["C:/rec/other.mov"].closeUp = ShotFraming{0.7, 0.4, 0.2};
    state.direct.shots["welcome to gacha is suffering"] = ShotFraming{0.9, 0.4, 0.3};
    shot.seed = 987654321012LL;
    shot.renders.push_back({"C:/renders/001_v1.mp4", 153, "a smug grin", 16, 0.25, 1790000000});
    shot.renders.push_back({"C:/renders/001_v2.mp4", 777, "a big grin", 12, 0.33, 1790000100});
    shot.chosenRender = 0;
    shot.review = ShotReview::Approved;
    shot.reviewedRender = shot.renders[0].file;
    state.shots["needs retake"].review = ShotReview::Retake;

    BinaryWriter w;
    state.write(w);
    BinaryReader r(w.data().data(), w.data().size());
    ShowPipelineState back;
    back.read(r);
    EXPECT_EQ(back, state);
}

namespace {

// Independent positional fixtures. In particular v2/v3 render records have
// no trim fields and v1 has neither renders nor a chosen-render index.
struct PipelineBlock
{
    BinaryWriter w;
    size_t shotCountAt{}, flagAt{}, padAt{}, renderCountAt{}, reviewCountAt{}, reviewKeyAt{};

    explicit PipelineBlock(uint32_t version)
    {
        w.writeU32(version);
        w.writeU32(1);
        w.writeString("rec");
        w.writeF64(0.65); w.writeF64(-0.2); w.writeF64(1.2);
        w.writeF64(0.9); w.writeF64(0.5); w.writeF64(0.4);
        shotCountAt = w.size();
        w.writeU32(1);
        w.writeString("line");
        flagAt = w.size();
        w.writeU8(1);
        w.writeF64(0.5); w.writeF64(0.5); w.writeF64(0.5);
        padAt = w.size();
        w.writeI64(0); w.writeString("smile"); w.writeI64(12);
        w.writeString("source.mp4"); w.writeF64(0.25);
        if (version >= 2) {
            w.writeI64(-1);
            renderCountAt = w.size();
            w.writeU32(1); w.writeString("take.mp4"); w.writeI64(42);
            w.writeString("smile"); w.writeI64(16); w.writeF64(0.25); w.writeI64(1700000000);
            if (version >= 4) { w.writeF64(0.25); w.writeF64(1.25); }
            w.writeI64(0);
        }
        w.writeI64(2); w.writeString("happy"); w.writeI64(120); w.writeString("out");
        if (version >= 2) {
            w.writeString("flow.json"); w.writeString("wide.png"); w.writeString("cu.png");
            w.writeI64(1234567890123LL);
        }
        if (version >= 3) { w.writeString("bg.mp4"); w.writeF64(2.0); w.writeF64(0.0); }
        if (version >= 5) {
            reviewCountAt = w.size();
            w.writeU32(1);
            reviewKeyAt = w.size() + 4;
            w.writeString("line"); w.writeU8(1); w.writeString("take.mp4");
        }
        if (version >= 6) { w.writeF64(-5.0); w.writeF64(4.0); }
        if (version >= 7) w.writeU32(3);
        if (version >= 8) w.writeString("recipe.json");
        if (version >= 9) {
            w.writeU8(1);
            w.writeU32(1); w.writeString("avatar.mov");
            w.writeF64(0.3); w.writeF64(0.5); w.writeF64(0.5);
            w.writeF64(0.8); w.writeF64(0.5); w.writeF64(0.2);
            w.writeF64(-400.0);
            if (version >= 12) { w.writeU8(1 | 4); w.writeU32(1920); }
            w.writeU32(1); w.writeString("line");
            w.writeF64(0.9); w.writeF64(0.4); w.writeF64(0.3);
            if (version >= 13) w.writeU32(2560);
        }
        if (version >= 10) { w.writeU32(1); w.writeString("line"); }
        if (version >= 11) {
            w.writeU8(1);
            w.writeF64(0.4); w.writeF64(0.5); w.writeF64(0.5);
            w.writeF64(0.7); w.writeF64(0.5); w.writeF64(0.2);
            w.writeF64(-300.0);
        }
        if (version >= 13) w.writeU8(3);
    }
};

void expectPipelineFailure(const std::vector<uint8_t>& bytes)
{
    ShowPipelineState live;
    live.shots["keep"].renders.push_back({"untouched.mp4"});
    const auto before = live;
    BinaryReader reader(bytes.data(), bytes.size());
    size_t budget = 1024 * 1024;
    EXPECT_FALSE(live.read(reader, budget));
    EXPECT_FALSE(reader.ok());
    EXPECT_EQ(live, before);
    EXPECT_EQ(budget, 1024u * 1024u);
}

} // namespace

TEST(ShotPipelineTest, RecordingsAreDefaultAndExplicitSourceChoicesSurviveReopening)
{
    ShowPipelineState state;
    EXPECT_TRUE(state.direct.uses("new line"));
    state.direct.setAll(false);
    state.direct.set("recorded line", true);
    BinaryWriter w;
    state.write(w);
    BinaryReader reader(w.data().data(), w.size());
    ShowPipelineState restored;
    restored.read(reader);
    ASSERT_TRUE(reader.ok());
    EXPECT_FALSE(restored.direct.uses("new line"));
    EXPECT_TRUE(restored.direct.uses("recorded line"));
}

TEST(ShotPipelineTest, ReadsEveryVersionWithOriginalDefaults)
{
    ShowPipelineState state;
    for (uint32_t version = 1; version <= 13; ++version) {
        SCOPED_TRACE(version);
        PipelineBlock block(version);
        state.timelineTemplate = "old";
        BinaryReader r(block.w.data().data(), block.w.size());
        size_t budget = 1024 * 1024;
        ASSERT_TRUE(state.read(r, budget));
        EXPECT_TRUE(r.ok());
        EXPECT_EQ(r.remaining(), 0u);
        EXPECT_EQ(state.recordings.at("rec").wide, (ShotFraming{0.65, -0.2, 1.2}));
        const auto& shot = state.shots.at("line");
        EXPECT_EQ(shot.fps, 12);
        EXPECT_EQ(shot.chosenRender, version >= 2 ? 0 : -1);
        ASSERT_EQ(shot.renders.size(), version >= 2 ? 1u : 0u);
        if (version >= 2) {
            EXPECT_DOUBLE_EQ(shot.renders[0].trimIn, version >= 4 ? 0.25 : 0.0);
            EXPECT_DOUBLE_EQ(shot.renders[0].trimOut, version >= 4 ? 1.25 : -1.0);
        }
        EXPECT_EQ(state.seed, version >= 2 ? 1234567890123LL : -1LL);
        EXPECT_DOUBLE_EQ(state.segmentGapSec, version >= 3 ? 0.0 : 3.0);
        EXPECT_EQ(shot.review, version >= 5 ? ShotReview::Approved : ShotReview::Unreviewed);
        EXPECT_DOUBLE_EQ(state.closeUpBackgroundOffsetX, version >= 6 ? -5.0 : 0.0);
        EXPECT_EQ(state.backgroundFramingRevision, version >= 7 ? 3u : 0u);
        EXPECT_EQ(state.timelineTemplate, version >= 8 ? "recipe.json" : "");
        // v1 has framing but no renders. v2-v8 keep their rendered line
        // without making ComfyUI the default for the rest of the script.
        EXPECT_TRUE(state.direct.enabled);
        EXPECT_TRUE(state.direct.uses("new line"));
        EXPECT_EQ(state.direct.uses("line"), version == 1 || version == 9);
        ASSERT_EQ(state.direct.recordings.size(), version >= 9 ? 1u : 0u);
        if (version >= 9) {
            EXPECT_DOUBLE_EQ(*state.direct.recordings.at("avatar.mov").sideOffsetX, -400.0);
            EXPECT_EQ(state.direct.recordings.at("avatar.mov").closeUp.has_value(), version < 12);
            EXPECT_EQ(state.direct.shots.at("line"), (ShotFraming{0.9, 0.4, 0.3}));
        }
        // A recording's own framing wins over the script's looks, at the height it was made for.
        EXPECT_EQ(state.noBackground && state.noTemplate, version >= 13);
        if (version >= 13)
            EXPECT_DOUBLE_EQ(state.direct.framingFor("line", "avatar.mov", DirectShotType::Wide, 720, 1280).scale, 1.8);
        EXPECT_EQ(state.direct.looks.has_value(), version >= 11);
        if (version >= 9)
            EXPECT_DOUBLE_EQ(state.direct.recordingFraming("avatar.mov", 2160, 3840).wide.scale,
                             version >= 12 ? 0.15 : 0.3);
    }
}

TEST(ShotPipelineTest, RejectsEveryTruncationTrailingDataAndUnsupportedVersions)
{
    for (uint32_t version = 1; version <= 13; ++version) {
        SCOPED_TRACE(version);
        auto bytes = PipelineBlock(version).w.data();
        bytes.push_back(0x42);
        expectPipelineFailure(bytes);
        bytes.pop_back();
        while (!bytes.empty()) {
            bytes.pop_back();
            SCOPED_TRACE(bytes.size());
            expectPipelineFailure(bytes);
        }
    }
    for (const auto version : {uint8_t{0}, uint8_t{14}}) {
        auto bytes = PipelineBlock(8).w.data();
        bytes[0] = version;
        expectPipelineFailure(bytes);
    }
}

TEST(ShotPipelineTest, RejectsImpossibleCountsInvalidFlagsAndNarrowing)
{
    const PipelineBlock block(8);
    for (const auto offset : {size_t{4}, block.shotCountAt, block.renderCountAt,
                              block.reviewCountAt, block.reviewKeyAt - 4}) {
        SCOPED_TRACE(offset);
        auto bytes = block.w.data();
        std::fill_n(bytes.begin() + offset, 4, 0xff);
        expectPipelineFailure(bytes);
    }
    for (const auto offset : {block.flagAt, block.padAt + 4, block.reviewKeyAt}) {
        // The high word of padFrames must not silently narrow to zero.
        auto bytes = block.w.data();
        bytes[offset] = 2;
        expectPipelineFailure(bytes);
    }
    auto bytes = block.w.data();
    bytes[block.renderCountAt] = 100; // within the absolute cap but cannot fit this block
    expectPipelineFailure(bytes);
}

TEST(ShotPipelineTest, RejectsInvalidNumbersReviewAndRenderReferences)
{
    auto reject = [](auto corrupt) {
        ShowPipelineState state;
        auto& shot = state.shots["line"];
        shot.renders.push_back({"render.mp4"});
        corrupt(shot);
        BinaryWriter w;
        state.write(w);
        expectPipelineFailure(w.data());
    };
    reject([](auto& s) { s.framing.scale = 0; });
    reject([](auto& s) { s.framing.centerX = std::numeric_limits<double>::quiet_NaN(); });
    reject([](auto& s) { s.fps = -1; });
    reject([](auto& s) { s.renders[0].tailPadSec = std::numeric_limits<double>::infinity(); });
    reject([](auto& s) { s.renders[0].trimIn = 1.0; s.renders[0].trimOut = 0.5; });
    reject([](auto& s) { s.chosenRender = 1; });
    reject([](auto& s) { s.review = static_cast<ShotReview>(255); });
}

TEST(ShotPipelineTest, SharedBudgetIncludesNestedRendersAndTextAcrossSessions)
{
    ShowPipelineState source;
    source.shots["line"].renders.push_back({"take.mp4", -1, std::string(1024, 'x'), 24});
    BinaryWriter w;
    source.write(w);
    ShowPipelineState first, second;
    size_t budget = 65536;
    BinaryReader a(w.data().data(), w.size());
    ASSERT_TRUE(first.read(a, budget));
    EXPECT_EQ(first, source);
    const size_t charge = 65536 - budget;
    EXPECT_GE(charge, sizeof(ShotSettings) + sizeof(RenderVersion) + 1024);
    budget = charge - 1;
    BinaryReader b(w.data().data(), w.size());
    EXPECT_FALSE(second.read(b, budget));
    EXPECT_FALSE(b.ok());
    EXPECT_EQ(second, ShowPipelineState{});
    EXPECT_EQ(budget, charge - 1);
    ++budget;
    BinaryReader c(w.data().data(), w.size());
    ASSERT_TRUE(second.read(c, budget));
    EXPECT_EQ(budget, 0u);
    EXPECT_EQ(second, source);

    BinaryReader unsupported(nullptr, 0);
    second.read(unsupported);
    EXPECT_FALSE(unsupported.ok());
    EXPECT_EQ(second, source);
}

TEST(ShotPipelineTest, VersionSixBackgroundCanReceiveRevisedDefaults)
{
    ShowPipelineState state;
    state.background = "background.mp4";
    state.closeUpBackgroundZoom = 2.0;
    state.closeUpBackgroundOffsetX = -3.6;
    state.closeUpBackgroundOffsetY = -1.7;
    state.backgroundFramingRevision = 1;
    BinaryWriter w;
    state.write(w);
    // v6 predates the preset revision, the empty v8 template string and the
    // empty v9 recording block (flag + two counts) v10 count, v11 and v13 flags.
    auto legacy = w.data();
    legacy[0] = 6;
    legacy.resize(legacy.size() - 5 * sizeof(uint32_t) - 3 * sizeof(uint8_t));
    BinaryReader r(legacy.data(), legacy.size());
    ShowPipelineState back;
    back.read(r);
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.remaining(), 0u);
    EXPECT_EQ(back.backgroundFramingRevision, 0u);
    state.backgroundFramingRevision = 0;
    EXPECT_EQ(back, state);
}

TEST(ShotPipelineTest, SeedsFramesAndActiveRender)
{
    ShowPipelineState state;
    EXPECT_EQ(state.seedFor("a"), -1);            // workflow's own seed
    state.seed = 153;
    EXPECT_EQ(state.seedFor("a"), 153);
    state.shots["a"].seed = 42;                   // re-rolled shot
    EXPECT_EQ(state.seedFor("a"), 42);

    state.defaultPadFrames = 3;
    EXPECT_EQ(state.renderFramesFor("b", 5.0), 80 + 3);   // 5 s @16 + pad
    state.shots["b"].fps = 12;
    EXPECT_EQ(state.renderFramesFor("b", 5.0), 60 + 3);

    ShotSettings s;
    EXPECT_EQ(s.activeRender(), nullptr);
    s.renders.push_back({"v1.mp4"});
    s.renders.push_back({"v2.mp4"});
    EXPECT_EQ(s.activeRender()->file, "v2.mp4");  // newest by default
    s.chosenRender = 0;
    EXPECT_EQ(s.activeRender()->file, "v1.mp4");
}

TEST(ShotPipelineTest, FreshSeedsAvoidConfiguredAndPreviouslyRenderedSeeds)
{
    ShotSettings s;
    s.seed = 42;
    s.renders = {{"v1.mp4", 43}, {"v2.mp4", 44}};
    s.setFreshSeed(42, 45);
    EXPECT_EQ(s.seed, 46);
    s.setFreshSeed(46, 45);
    EXPECT_EQ(s.seed, 47);
    s.seed = 2147483647;
    s.setFreshSeed(0xffffffffU, 0);
    EXPECT_EQ(s.seed, 1);
}

TEST(ShotPipelineTest, ApprovalBelongsToReviewedFile)
{
    ShotSettings s;
    RenderVersion reviewed{"approved.mp4"}, other{"other.mp4"};
    s.review = ShotReview::Approved;
    s.reviewedRender = reviewed.file;
    EXPECT_EQ(s.reviewFor(&reviewed), ShotReview::Approved);
    EXPECT_EQ(s.reviewFor(&other), ShotReview::Unreviewed);
    EXPECT_EQ(s.reviewFor(nullptr), ShotReview::Unreviewed);
    s.review = ShotReview::Retake;
    EXPECT_EQ(s.reviewFor(nullptr), ShotReview::Retake);
}

TEST(ShotPipelineTest, VersionFourProjectsLoadWithoutReviewFlags)
{
    // A v4 block with one shot, no recordings, and one rendered version.
    BinaryWriter w;
    w.writeU32(4); w.writeU32(0); w.writeU32(1);
    w.writeString("line"); w.writeU8(0);
    w.writeF64(0.5); w.writeF64(0.5); w.writeF64(0.5);
    w.writeI64(-1); w.writeString(""); w.writeI64(0);
    w.writeString("source.mp4"); w.writeF64(0.25); w.writeI64(153);
    w.writeU32(1); w.writeString("render.mp4"); w.writeI64(153);
    w.writeString("happy"); w.writeI64(16); w.writeF64(0.25); w.writeI64(1790000000);
    w.writeF64(0); w.writeF64(-1); w.writeI64(-1);
    w.writeI64(0); w.writeString("happy"); w.writeI64(120); w.writeString("out");
    w.writeString("workflow.json"); w.writeString("wide.png"); w.writeString("close.png"); w.writeI64(-1);
    w.writeString("bg.mp4"); w.writeF64(0); w.writeF64(3);
    BinaryReader r(w.data().data(), w.size());
    ShowPipelineState state;
    state.read(r);
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.remaining(), 0u);
    ASSERT_EQ(state.shots.size(), 1u);
    const auto& shot = state.shots.at("line");
    EXPECT_EQ(shot.review, ShotReview::Unreviewed);
    EXPECT_TRUE(shot.reviewedRender.empty());
    ASSERT_NE(shot.activeRender(), nullptr);
    EXPECT_EQ(shot.activeRender()->file, "render.mp4");
    EXPECT_EQ(state.background, "bg.mp4");
    EXPECT_DOUBLE_EQ(state.closeUpBackgroundOffsetX, 0.0);
    EXPECT_DOUBLE_EQ(state.closeUpBackgroundOffsetY, 0.0);
}

TEST(ShotPipelineTest, DirectFramingPlacesAPortraitRecording)
{
    constexpr int w = 2160, h = 3840;
    // A clip's "cover" fit of 9:16 in 16:9 fills the width: 1920 / 2160.
    const double cover = 1920.0 / w;
    const auto defaults = DirectFraming::defaultsFor(w, h);
    const auto wide = placeFraming(w, h, defaults.wide);
    EXPECT_NEAR(wide.scale * cover * h, 1080.0, 0.01);   // the whole recording, top to bottom
    EXPECT_FLOAT_EQ(wide.posXPx, 0.0f);
    EXPECT_FLOAT_EQ(wide.posYPx, 0.0f);
    // The episodes' CLOSE-UP, at any recording size: belt low and a little left.
    for (const int height : {3840, 2560}) {
        const int width = height * 9 / 16;
        const auto framing = DirectFraming::defaultsFor(width, height).closeUp;
        const auto onScreen = [&](double at, double centre, int size, double half) {
            return half + (at - centre) * size * framing.scale;
        };
        EXPECT_NEAR(onScreen(2113.0 / 3840, framing.centerY, height, 540), 984.0, 2.0);
        EXPECT_NEAR(onScreen(1088.0 / 2160, framing.centerX, width, 960), 915.0, 2.0);
    }
    // The point framed as the centre lands in the middle of the screen.
    const auto close = placeFraming(w, h, {1.0, 0.5, 0.25});
    EXPECT_NEAR(close.scale * cover, 1.0, 1e-6);
    EXPECT_FLOAT_EQ(close.posYPx, 960.0f);   // 0.25 of 3840 below the top, i.e. 960 above the middle
}

TEST(ShotPipelineTest, LooksFitEveryRecordingAndCarryOverToTheNextScript)
{
    DirectRecordingState first;
    first.recordings["old.mov"] = {ShotFraming{0.2, 0.5, 0.5}, ShotFraming{0.4, 0.5, 0.5}, 0.0};
    first.setRecordingFraming("a.mov", DirectShotType::CloseUp, {0.6, 0.5, 0.3}, 2160, 3840);
    // Every recording follows the new CLOSE-UP; what else one sets apart stays.
    EXPECT_FALSE(first.recordings.at("old.mov").closeUp);
    EXPECT_TRUE(first.recordings.at("old.mov").wide);
    // The same picture on a smaller recording, and on one never seen before.
    const auto smaller = first.framingFor("line", "b.mov", DirectShotType::CloseUp, 1440, 2560);
    EXPECT_NEAR(smaller.scale * 2560, 0.6 * 3840, 1e-9);
    EXPECT_DOUBLE_EQ(smaller.centerY, 0.3);

    DirectFraming::setLastUsed(first.looks);
    DirectRecordingState next;
    EXPECT_EQ(next.framingFor("line", "c.mov", DirectShotType::CloseUp, 1440, 2560), smaller);
    next.pinLooks();
    DirectFraming::setLastUsed(std::nullopt);
    EXPECT_EQ(next.framingFor("line", "c.mov", DirectShotType::CloseUp, 1440, 2560), smaller);
    EXPECT_EQ(DirectFraming::defaultsFor(1440, 2560), DirectFraming::builtInFor(2560));
}

TEST(ShotPipelineTest, OneRecordingCanBeFramedApartFromTheOthers)
{
    using enum DirectShotType;
    DirectRecordingState direct;
    const auto of = [&](const char* file, DirectShotType type) { return direct.framingFor("line", file, type, 2160, 3840); };
    direct.setRecordingFraming("a.mov", CloseUp, {0.6, 0.5, 0.3}, 2160, 3840);
    const auto wide = of("a.mov", Wide);

    direct.setRecordingFraming("b.mov", CloseUp, {0.8, 0.4, 0.2}, 2160, 3840, LookScope::ThisRecording);
    EXPECT_EQ(of("a.mov", CloseUp), (ShotFraming{0.6, 0.5, 0.3}));
    EXPECT_EQ(of("b.mov", CloseUp), (ShotFraming{0.8, 0.4, 0.2}));
    EXPECT_EQ(of("new.mov", CloseUp), (ShotFraming{0.6, 0.5, 0.3}));
    EXPECT_TRUE(direct.recordingHasOwn("b.mov", CloseUp));
    EXPECT_FALSE(direct.recordingHasOwn("b.mov", Wide));
    // Its WIDE still follows the script, and a smaller copy of it looks the same.
    direct.setRecordingFraming("a.mov", Wide, {0.35, 0.5, 0.45}, 2160, 3840);
    EXPECT_NE(of("b.mov", Wide), wide);
    EXPECT_EQ(of("b.mov", Wide), of("a.mov", Wide));
    EXPECT_DOUBLE_EQ(direct.framingFor("line", "b.mov", CloseUp, 1080, 1920).scale, 1.6);

    // Framed on b.mov for every video: only what was changed spreads.
    direct.setRecordingFraming("b.mov", Wide, {0.3, 0.5, 0.5}, 2160, 3840);
    EXPECT_EQ(of("a.mov", CloseUp), (ShotFraming{0.6, 0.5, 0.3}));
    EXPECT_EQ(of("b.mov", CloseUp), (ShotFraming{0.8, 0.4, 0.2}));
    direct.clearRecordingFraming("b.mov", CloseUp);
    EXPECT_EQ(of("b.mov", CloseUp), of("a.mov", CloseUp));
    EXPECT_TRUE(direct.recordings.empty());
}

TEST(ShotPipelineTest, DirectSideWidesShareZoomAndHeightButNotPosition)
{
    constexpr int w = 2160, h = 3840;
    DirectRecordingState direct;
    const std::string file = "avatar.mov";
    const auto onScreenX = [&](DirectShotType type) {
        return placeFraming(w, h, direct.framingFor("line", file, type, w, h)).posXPx;
    };
    EXPECT_NEAR(onScreenX(DirectShotType::WideSide), DirectFraming{}.sideOffsetX, 0.01);

    // Reframing a side shot: zoom and height reach every WIDE, its place only its own kind.
    ShotFraming side = direct.framingFor("line", file, DirectShotType::WideSide, w, h);
    side.scale = 0.4;
    side.centerY = 0.45;
    side.centerX = 0.5 + 300.0 / (w * 0.4);
    direct.setRecordingFraming(file, DirectShotType::WideSide, side, w, h);
    const auto wide = direct.framingFor("line", file, DirectShotType::Wide, w, h);
    EXPECT_DOUBLE_EQ(wide.scale, 0.4);
    EXPECT_DOUBLE_EQ(wide.centerY, 0.45);
    EXPECT_DOUBLE_EQ(wide.centerX, 0.5);
    EXPECT_NEAR(onScreenX(DirectShotType::WideSide), -300.0, 0.01);
    // Zooming every WIDE keeps the side shots where they are on screen.
    direct.setRecordingFraming(file, DirectShotType::Wide, {0.5, 0.5, 0.45}, w, h);
    EXPECT_NEAR(onScreenX(DirectShotType::WideSide), -300.0, 0.01);

    // One shot's own framing wins.
    direct.shots["line"] = ShotFraming{1.0, 0.5, 0.5};
    EXPECT_NEAR(onScreenX(DirectShotType::WideSide), 0.0, 0.01);
}

TEST(ShotPipelineTest, RenderFillsWidthOnTheBottomEdge)
{
    // SCAIL renders 1280x704: cover-fit would be 1.534x; width-fit is 1.5x.
    const auto p = fillWidthBottom(1280, 704);
    EXPECT_NEAR(p.scale * (1080.0 / 704.0), 1.5, 1e-6);
    EXPECT_NEAR(p.posYPx, (1080.0 - 704.0 * 1.5) / 2.0, 1e-4);   // 12 px down
    const auto same = fillWidthBottom(1920, 1080);
    EXPECT_FLOAT_EQ(same.scale, 1.0f);
    EXPECT_FLOAT_EQ(same.posYPx, 0.0f);
}

TEST(ShotPipelineTest, AssemblyLaysOutShotsGapsMarkersAndBackgrounds)
{
    const int64_t T = kTicksPerSecond;
    std::vector<AssemblyShot> shots{
        {"INTRO", false, 2.25, 0.25},   // 2 s
        {"INTRO", true,  3.0,  0.0},    // 3 s
        {"INTRO", true,  1.0,  0.0},    // 1 s  (same CU run)
        {"STORY", false, 4.0,  0.0},    // 4 s, after a 2 s gap
    };
    const auto plan = planAssembly(shots, 10 * T, 2.0, /*background loop*/ 3.5);

    ASSERT_EQ(plan.shots.size(), 4u);
    EXPECT_EQ(plan.shots[0].timelineIn, 10 * T);
    EXPECT_EQ(plan.shots[0].duration, 2 * T);        // tail pad trimmed
    EXPECT_EQ(plan.shots[1].timelineIn, 12 * T);
    EXPECT_EQ(plan.shots[2].timelineIn, 15 * T);
    EXPECT_EQ(plan.shots[3].timelineIn, 18 * T);     // 16 + 2 s stinger gap
    EXPECT_EQ(plan.end, 22 * T);

    ASSERT_EQ(plan.markers.size(), 2u);
    EXPECT_EQ(plan.markers[0].time, 10 * T);
    EXPECT_EQ(plan.markers[0].label, "INTRO");
    EXPECT_EQ(plan.markers[1].time, 18 * T);
    EXPECT_EQ(plan.markers[1].label, "STORY");

    // Each shot starts at source zero, including consecutive close-ups.
    // Only the final 4-second shot exceeds the 3.5-second background.
    const int64_t H = T / 2;
    ASSERT_EQ(plan.backgrounds.size(), 5u);
    EXPECT_FALSE(plan.backgrounds[0].closeUp);
    EXPECT_EQ(plan.backgrounds[0].timelineIn, 10 * T);
    EXPECT_EQ(plan.backgrounds[0].duration, 2 * T);
    EXPECT_EQ(plan.backgrounds[0].sourceIn, 0);
    EXPECT_TRUE(plan.backgrounds[1].closeUp);
    EXPECT_EQ(plan.backgrounds[1].firstShot, 1u);
    EXPECT_EQ(plan.backgrounds[1].timelineIn, 12 * T);
    EXPECT_EQ(plan.backgrounds[1].sourceIn, 0);
    EXPECT_EQ(plan.backgrounds[1].duration, 3 * T);
    EXPECT_EQ(plan.backgrounds[2].firstShot, 2u);
    EXPECT_EQ(plan.backgrounds[2].timelineIn, 15 * T);
    EXPECT_EQ(plan.backgrounds[2].sourceIn, 0);
    EXPECT_EQ(plan.backgrounds[2].duration, T);
    EXPECT_FALSE(plan.backgrounds[3].closeUp);
    EXPECT_EQ(plan.backgrounds[3].timelineIn, 18 * T);
    EXPECT_EQ(plan.backgrounds[3].sourceIn, 0);
    EXPECT_EQ(plan.backgrounds[3].duration, 7 * H);
    EXPECT_EQ(plan.backgrounds[4].firstShot, 3u);
    EXPECT_EQ(plan.backgrounds[4].timelineIn, 18 * T + 7 * H);
    EXPECT_EQ(plan.backgrounds[4].sourceIn, 0);
    EXPECT_EQ(plan.backgrounds[4].duration, H);

    // A still image never wraps: one clip per shot.
    const auto still = planAssembly(shots, 0, 2.0, 0.0);
    ASSERT_EQ(still.backgrounds.size(), shots.size());
    for (size_t i = 0; i < shots.size(); ++i) {
        EXPECT_EQ(still.backgrounds[i].firstShot, i);
        EXPECT_EQ(still.backgrounds[i].timelineIn, still.shots[i].timelineIn);
        EXPECT_EQ(still.backgrounds[i].duration, still.shots[i].duration);
        EXPECT_EQ(still.backgrounds[i].sourceIn, 0);
    }
}

TEST(ShotPipelineTest, ConsecutiveWidesRestartBackgroundIncludingLoopWraps)
{
    const int64_t T = kTicksPerSecond;
    std::vector<AssemblyShot> shots{
        {"INTRO", false, 3.0, 0.0},
        {"INTRO", false, 1.0, 0.0},
        {"INTRO", false, 1.0, 0.0},
        {"STORY", false, 1.0, 0.0},
    };
    const auto plan = planAssembly(shots, 10 * T, 2.0, 2.0);
    ASSERT_EQ(plan.backgrounds.size(), 5u);
    // The long opening shot loops. Consecutive later wides each get their
    // own background starting at zero.
    EXPECT_EQ(plan.backgrounds[0].firstShot, 0u);
    EXPECT_EQ(plan.backgrounds[1].firstShot, 0u);
    EXPECT_EQ(plan.backgrounds[1].duration, T);
    EXPECT_EQ(plan.backgrounds[2].firstShot, 1u);
    EXPECT_EQ(plan.backgrounds[2].timelineIn, 13 * T);
    EXPECT_EQ(plan.backgrounds[2].sourceIn, 0);
    EXPECT_EQ(plan.backgrounds[3].firstShot, 2u);
    EXPECT_EQ(plan.backgrounds[3].timelineIn, 14 * T);
    EXPECT_EQ(plan.backgrounds[3].sourceIn, 0);
    EXPECT_EQ(plan.backgrounds[4].firstShot, 3u);
    EXPECT_EQ(plan.backgrounds[4].sourceIn, 0);
}

TEST(ShotPipelineTest, FileNamesSortAndAreSafe)
{
    EXPECT_EQ(shotFileName(7, "STORY", "CLOSE-UP", 12), "007_STORY_CU_L12.mp4");
    EXPECT_EQ(shotFileName(42, "MINI-GAME", "WIDE", 3), "042_MINI-GAME_WIDE_L3.mp4");
    EXPECT_EQ(shotFileName(1, "a/b:c", "WIDE", 1), "001_ABC_WIDE_L1.mp4");
}

TEST(ShotPipelineTest, ExportSignatureChangesOnlyWhenTheShotDoes)
{
    ShotExportJob job;
    job.sourceFile = "C:/rec/take.mp4";
    job.start = 12.5;
    job.end = 15.25;
    job.tailPadSec = 0.25;
    job.outputFile = "C:/shots/001_STORY_WIDE_L1.mp4";
    const std::string base = shotExportSignature(job, 1000, 42);
    EXPECT_EQ(shotExportSignature(job, 1000, 42), base);

    ShotExportJob other = job;
    other.videoEncoder = "libopenh264";            // encoder fallback: same pixels
    EXPECT_EQ(shotExportSignature(other, 1000, 42), base);

    auto differs = [&](auto mutate) {
        ShotExportJob j = job;
        mutate(j);
        return shotExportSignature(j, 1000, 42) != base;
    };
    EXPECT_TRUE(differs([](ShotExportJob& j) { j.end += 1e-6; }));          // trimmed out point
    EXPECT_TRUE(differs([](ShotExportJob& j) { j.start = 12.0; }));
    EXPECT_TRUE(differs([](ShotExportJob& j) { j.tailPadSec = 0.5; }));
    EXPECT_TRUE(differs([](ShotExportJob& j) { j.framing.scale = 0.9; }));   // re-framed
    EXPECT_TRUE(differs([](ShotExportJob& j) { j.framing.centerY = 0.4; }));
    EXPECT_TRUE(differs([](ShotExportJob& j) { j.sourceFile = "C:/rec/take2.mp4"; }));
    EXPECT_TRUE(differs([](ShotExportJob& j) { j.outputFile = "C:/shots/002.mp4"; }));
    EXPECT_NE(shotExportSignature(job, 1001, 42), base);   // source file replaced
    EXPECT_NE(shotExportSignature(job, 1000, 43), base);
}


TEST(ShotPipelineTest, RenderTrimInOutDrivesAssemblyLength)
{
    // 4 s render with a 0.5 s tail pad: automatic = 3.5 s.
    AssemblyShot autoTrim{"STORY", false, 4.0, 0.5};
    // Same render trimmed by hand to 0.25 .. 3.0 = 2.75 s (tail number ignored).
    AssemblyShot manual{"STORY", false, 4.0, 0.5, 0.25, 3.0};
    const AssemblyPlan plan = planAssembly({autoTrim, manual}, 0, 3.0, 0.0);
    ASSERT_EQ(plan.shots.size(), 2u);
    EXPECT_EQ(plan.shots[0].duration, static_cast<int64_t>(std::llround(3.5 * kTicksPerSecond)));
    EXPECT_EQ(plan.shots[1].duration, static_cast<int64_t>(std::llround(2.75 * kTicksPerSecond)));

    RenderVersion r;
    r.tailPadSec = 0.5;
    EXPECT_DOUBLE_EQ(r.effectiveOut(4.0), 3.5);   // automatic
    r.trimOut = 3.2;
    EXPECT_DOUBLE_EQ(r.effectiveOut(4.0), 3.2);   // manual wins
}

TEST(ShotPipelineTest, RenderTrimSurvivesSaveAndLoad)
{
    ShowPipelineState state;
    RenderVersion r;
    r.file = "C:/renders/001.mp4";
    r.tailPadSec = 0.5;
    r.trimIn = 0.125;
    r.trimOut = 3.375;
    state.shots["line"].renders.push_back(r);

    BinaryWriter w;
    state.write(w);
    BinaryReader reader(w.data().data(), w.data().size());
    ShowPipelineState loaded;
    loaded.read(reader);
    ASSERT_EQ(loaded.shots["line"].renders.size(), 1u);
    EXPECT_DOUBLE_EQ(loaded.shots["line"].renders[0].trimIn, 0.125);
    EXPECT_DOUBLE_EQ(loaded.shots["line"].renders[0].trimOut, 3.375);
    EXPECT_EQ(loaded, state);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Transcriber end to end (needs local models; skipped without them)
// ═════════════════════════════════════════════════════════════════════════════

namespace {

/// The models folder the build copies next to the binaries, if it holds
/// what `files` names. Tests never download models.
std::filesystem::path localModelsDir(std::initializer_list<const char*> files)
{
    std::vector<std::filesystem::path> candidates;
#ifdef _WIN32
    wchar_t exe[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0)
        candidates.push_back(std::filesystem::path(exe).parent_path() / "models");
#endif
    candidates.push_back(std::filesystem::current_path() / "models");
    for (const auto& dir : candidates) {
        bool all = true;
        for (const char* file : files)
            all = all && std::filesystem::exists(dir / file);
        if (all) return dir;
    }
    return {};
}

} // namespace

TEST(TranscriberEndToEnd, FailedModelSwitchAndReentryDoNotReuseFreedContext)
{
    const auto models = localModelsDir({"ggml-tiny.bin"});
    if (models.empty()) GTEST_SKIP() << "whisper tiny model not found locally";
    const auto dir = std::filesystem::temp_directory_path() /
        ("rt-model-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(std::filesystem::create_directory(dir));
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove(dir / "ggml-base.bin", ec);
            std::filesystem::remove(dir, ec);
        }
    } cleanup{dir};
    std::ofstream(dir / "ggml-base.bin", std::ios::binary) << "invalid ggml";
    Transcriber transcriber;
    transcriber.setVadEnabled(false);
    transcriber.setModelsDirectory(pathToUtf8(models));
    ASSERT_TRUE(transcriber.loadModel(WhisperModelSize::Tiny));
    ASSERT_TRUE(transcriber.isModelLoaded());
    transcriber.setModelsDirectory(pathToUtf8(dir));
    bool reentered = false;
    EXPECT_FALSE(transcriber.loadModel(WhisperModelSize::Base, [&](float, const std::string&) {
        reentered = true;
        EXPECT_FALSE(transcriber.isModelLoaded());
        EXPECT_FALSE(transcriber.loadModel(WhisperModelSize::Base));
        EXPECT_EQ(transcriber.transcribe("unused.wav").status, TranscriptionStatus::Unavailable);
    }));
    EXPECT_TRUE(reentered);
    EXPECT_FALSE(transcriber.isModelLoaded());
    EXPECT_FALSE(transcriber.isLoading());
    EXPECT_EQ(transcriber.transcribe("unused.wav").error.code, TranscriptionErrorCode::ModelUnavailable);
    transcriber.setModelsDirectory(pathToUtf8(models));
    ASSERT_TRUE(transcriber.loadModel(WhisperModelSize::Tiny));
    EXPECT_TRUE(transcriber.isModelLoaded());
    EXPECT_EQ(transcriber.currentModel(), WhisperModelSize::Tiny);
}

TEST(TranscriberEndToEnd, VoiceActivityDetectionRunsWithoutAborting)
{
    // VAD weights used to be loaded on the GPU in CUDA builds while
    // whisper.cpp always computes VAD on the CPU: ggml aborted the whole
    // process on the first transcription with the VAD model present.
    const auto models = localModelsDir({"ggml-tiny.bin", "ggml-silero-v6.2.0.bin"});
    if (models.empty()) GTEST_SKIP() << "whisper tiny + silero VAD models not found locally";

    // 3 s of 44.1 kHz stereo tone: also exercises the 16 kHz mono load.
    const auto path = std::filesystem::temp_directory_path() / "rt_transcriber_vad_test.wav";
    {
        const uint32_t rate = 44100, frames = rate * 3;
        std::ofstream f(path, std::ios::binary);
        auto w32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
        auto w16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
        f.write("RIFF", 4); w32(36 + frames * 4); f.write("WAVE", 4);
        f.write("fmt ", 4); w32(16); w16(1); w16(2); w32(rate); w32(rate * 4); w16(4); w16(16);
        f.write("data", 4); w32(frames * 4);
        for (uint32_t i = 0; i < frames; ++i) {
            const auto v = static_cast<int16_t>(6000 * std::sin(2.0 * 3.14159265358979 * 220.0 * i / rate));
            w16(static_cast<uint16_t>(v));
            w16(static_cast<uint16_t>(v));
        }
    }

    Transcriber transcriber;
    transcriber.setModelsDirectory(models.string());
    ASSERT_TRUE(transcriber.loadModel(WhisperModelSize::Tiny));
    ASSERT_TRUE(transcriber.isVadEnabled());
    const TranscriptionResult result = transcriber.transcribe(path.string(), "en");
    EXPECT_TRUE(result.succeeded()) << static_cast<int>(result.status);
    EXPECT_NEAR(result.duration, 3.0, 0.01);
    std::filesystem::remove(path);
}
