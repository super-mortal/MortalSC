#include "mortalsc/acoustic_pause.h"
#include "mortalsc/app_config.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/edit_history.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/mp4_verifier.h"
#include "mortalsc/project.h"
#include "mortalsc/speech_transcriber.h"
#include "mortalsc/subtitle_track.h"
#include "mortalsc/timeline_export.h"
#include "mortalsc/timeline_preview.h"
#include "mortalsc/transcript_audio_source.h"
#include "mortalsc/wav_writer.h"
#include "media_synth.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

using namespace mortalsc;

namespace {

constexpr int64_t kSec = 10'000'000LL;
constexpr int64_t kMs = 10'000LL;

int g_passed = 0;
int g_failed = 0;
int g_cases = 0;

void Check(bool cond, const char* expr, const char* file, int line) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] " << file << ":" << line << " -> " << expr << "\n";
    }
}

#define EXPECT_TRUE(x) Check((x), #x, __FILE__, __LINE__)
#define EXPECT_FALSE(x) Check(!(x), "!(" #x ")", __FILE__, __LINE__)
#define EXPECT_EQ(a, b) Check(((a) == (b)), #a " == " #b, __FILE__, __LINE__)
#define EXPECT_NEAR(a, b, eps) Check((std::abs((a) - (b)) <= (eps)), #a " ~= " #b, __FILE__, __LINE__)

ExtractedMonoAudio MakeSyntheticSpeechAudio(
    uint32_t sampleRate,
    double totalSec,
    const std::vector<std::pair<double, double>>& speechIntervalsSec,
    const std::vector<std::pair<double, double>>& noiseSpikesSec = {},
    float noiseFloorAmp = 0.002f,
    float speechAmp = 0.35f)
{
    ExtractedMonoAudio a{};
    a.sampleRate = sampleRate;
    const size_t n = static_cast<size_t>(std::llround(totalSec * static_cast<double>(sampleRate)));
    a.samples.resize(n, 0.0f);
    a.duration100ns = static_cast<int64_t>(std::llround(totalSec * static_cast<double>(kSec)));
    a.sourceLabel = "synthetic-mic";

    for (size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(sampleRate);
        // Deterministic low-amplitude ambient floor
        float v = noiseFloorAmp * std::sin(2.0 * 3.14159265358979 * 110.0 * t);
        for (const auto& sp : speechIntervalsSec) {
            if (t >= sp.first && t < sp.second) {
                v = speechAmp * std::sin(2.0 * 3.14159265358979 * 440.0 * t);
                break;
            }
        }
        for (const auto& nk : noiseSpikesSec) {
            if (t >= nk.first && t < nk.second) {
                v = 0.25f * std::sin(2.0 * 3.14159265358979 * 1200.0 * t);
                break;
            }
        }
        a.samples[i] = v;
    }
    return a;
}

EditTimeline MakePaperTimeline(double secDuration) {
    EditTimeline tl{};
    EditMediaSource src{};
    src.id = "src-1";
    src.kind = EditSourceKind::Screen;
    src.path = "tracks/screen.mp4";
    src.displayName = "口播主轨";
    src.width = 1920;
    src.height = 1080;
    src.fps = 30.0;
    src.duration100ns = static_cast<int64_t>(std::llround(secDuration * static_cast<double>(kSec)));
    tl.sources.push_back(src);

    EditClip clip{};
    clip.id = "clip-1";
    clip.kind = EditClipKind::Media;
    clip.sourceId = "src-1";
    clip.sourceIn100ns = 0;
    clip.sourceOut100ns = src.duration100ns;
    clip.speed = 1.0;
    clip.timelineStart100ns = 0;
    clip.duration100ns = src.duration100ns;
    tl.clips.push_back(clip);
    return tl;
}

// ---------------------------------------------------------------------------
// 1. 10 ms Acoustic Frame Energy, Pause Grouping, <= 20 ms Noise Bridging &
//    Symmetric 2..4 Frame Breath Padding
// ---------------------------------------------------------------------------
void TestAcousticPauseDetectionAndTightening() {
    ++g_cases;

    // 6.0 s timeline:
    //   [0.0, 1.0): speech
    //   [1.0, 2.2): 1.2 s silence with a 20 ms transient click at [1.50, 1.52) -> MUST bridge into 1 pause!
    //   [2.2, 3.0): speech
    //   [3.0, 3.25): 0.25 s brief breath (< 0.35 s) -> MUST NOT be flagged as pause!
    //   [3.25, 4.0): speech
    //   [4.0, 5.0): 1.0 s silence with a 60 ms real syllable at [4.45, 4.51) -> MUST NOT bridge (splits into two 0.45s/0.49s pauses)!
    //   [5.0, 6.0): speech
    const auto audio = MakeSyntheticSpeechAudio(
        16000, 6.0,
        {{0.0, 1.0}, {2.2, 3.0}, {3.25, 4.0}, {5.0, 6.0}},
        {{1.50, 1.52}, {4.45, 4.51}});

    const auto frames = Compute10msFrameEnergies(audio.samples, audio.sampleRate, 10);
    EXPECT_EQ(frames.size(), 600u);
    EXPECT_TRUE(frames[10].dbfs > -20.0);  // speech
    EXPECT_TRUE(frames[110].dbfs < -45.0); // ambient silence

    EditTimeline tl = MakePaperTimeline(6.0);
    AcousticPauseConfig cfg{};
    cfg.frameMs = 10;
    cfg.minPauseDurationMs = 350;
    cfg.maxTransientNoiseMs = 20;
    cfg.keepFramesPerSide = 3;
    cfg.referenceFps = 30.0; // 3 frames @ 30 fps = 100 ms per side

    auto repRes = AnalyzeAcousticPauses(audio, cfg, &tl);
    EXPECT_TRUE(repRes.Ok());
    const AcousticPauseReport& rep = repRes.value;
    // Expect 3 pauses: [1.0, 2.2] (bridged over 20ms click), [4.0, 4.45], [4.51, 5.0]
    EXPECT_EQ(rep.pauses.size(), 3u);
    EXPECT_EQ(rep.perSource.size(), 1u);
    EXPECT_EQ(rep.perSource[0].sourceId, std::string("src-1"));
    EXPECT_EQ(rep.perSource[0].pauseCount, 3u);

    if (rep.pauses.size() == 3u) {
        EXPECT_NEAR(static_cast<double>(rep.pauses[0].start100ns) / 1e7, 1.0, 0.02);
        EXPECT_NEAR(static_cast<double>(rep.pauses[0].end100ns) / 1e7, 2.2, 0.02);
        // Symmetric breath padding: 3 frames @ 30 fps = 0.1 s on each side
        EXPECT_EQ(rep.padEachSide100ns, 100 * kMs);
        EXPECT_EQ(rep.pauses[0].trimStart100ns - rep.pauses[0].start100ns, rep.padEachSide100ns);
        EXPECT_EQ(rep.pauses[0].end100ns - rep.pauses[0].trimEnd100ns, rep.padEachSide100ns);
        EXPECT_NEAR(static_cast<double>(rep.pauses[0].reducibleDuration100ns) / 1e7, 1.0, 0.02);
    }

    // Verify symmetric 2-frame and 4-frame padding plans
    for (uint32_t keepFrames : {2u, 3u, 4u}) {
        AcousticPauseConfig pc = cfg;
        pc.keepFramesPerSide = keepFrames;
        auto planRes = PlanPauseTightenCuts(rep, pc);
        EXPECT_TRUE(planRes.Ok());
        const int64_t expectedPad = ComputeBreathPadding100ns(keepFrames, 30.0);
        EXPECT_EQ(planRes.value.padEachSide100ns, expectedPad);
        EXPECT_EQ(planRes.value.cuts.size(), 3u);
        for (size_t i = 0; i < planRes.value.cuts.size(); ++i) {
            EXPECT_EQ(planRes.value.cuts[i].start100ns, rep.pauses[i].start100ns + expectedPad);
            EXPECT_EQ(planRes.value.cuts[i].end100ns, rep.pauses[i].end100ns - expectedPad);
        }
    }

    // Invalid configs must be rejected strictly
    {
        AcousticPauseConfig bad = cfg;
        bad.keepFramesPerSide = 1;
        EXPECT_FALSE(ValidateAcousticPauseConfig(bad).Ok());
        bad.keepFramesPerSide = 5;
        EXPECT_FALSE(ValidateAcousticPauseConfig(bad).Ok());
        bad = cfg;
        bad.minPauseDurationMs = 50;
        EXPECT_FALSE(ValidateAcousticPauseConfig(bad).Ok());
        bad = cfg;
        bad.maxTransientNoiseMs = 200;
        EXPECT_FALSE(ValidateAcousticPauseConfig(bad).Ok());
    }

    // Apply tightening to timeline + verify single-step undo/redo via EditHistory
    auto planRes = PlanPauseTightenCuts(rep, cfg);
    EXPECT_TRUE(planRes.Ok());
    EditHistory history;
    history.Reset(std::make_shared<EditTimeline>(tl));

    auto tightened = ApplyPauseTightenToTimeline(tl, planRes.value);
    EXPECT_TRUE(tightened.Ok());
    EXPECT_EQ(tightened.value.Duration100ns(), tl.Duration100ns() - planRes.value.totalRemoved100ns);
    EXPECT_TRUE(tightened.value.clips.size() > 1u);

    history.Push(std::make_shared<EditTimeline>(tightened.value));
    EXPECT_TRUE(history.CanUndo());
    EXPECT_TRUE(history.Undo());
    EXPECT_TRUE(history.Current() != nullptr);
    EXPECT_EQ(history.Current()->Duration100ns(), tl.Duration100ns());
    EXPECT_TRUE(history.Redo());
    EXPECT_TRUE(history.Current() != nullptr);
    EXPECT_EQ(history.Current()->Duration100ns(), tightened.value.Duration100ns());
}

// ---------------------------------------------------------------------------
// 2. Standard .srt Round-Trip (BOM / CRLF / LF / Bilingual / Precision / Punctuation)
// ---------------------------------------------------------------------------
void TestSrtRoundTripAndValidation() {
    ++g_cases;

    std::vector<SubtitleCue> cues;
    {
        SubtitleCue c1{};
        c1.id = "sub-1";
        c1.start100ns = 123 * kMs;
        c1.end100ns = 2'456 * kMs;
        c1.primaryText = "大家好，欢迎使用 MortalSC v0.13.0！";
        c1.secondaryText = "Hello everyone, welcome to MortalSC v0.13.0!";
        cues.push_back(c1);

        SubtitleCue c2{};
        c2.id = "sub-2";
        c2.start100ns = 3'601'009 * kMs; // 01:00:01,009
        c2.end100ns = 3'605'999 * kMs;   // 01:00:05,999
        c2.primaryText = "支持中英双语字幕、精确毫秒时间轴与一键停顿收紧。";
        c2.secondaryText = "Supports bilingual subtitles, millisecond precision, and pause tightening.";
        cues.push_back(c2);
    }

    // Round-trip bilingual with UTF-8 BOM + CRLF
    SrtSerializeOptions serOpts{};
    serOpts.slot = SrtLanguageSlot::Bilingual;
    serOpts.includeUtf8Bom = true;
    serOpts.useCrlf = true;
    const std::string srtBomCrlf = SerializeSrtText(cues, serOpts);
    EXPECT_TRUE(srtBomCrlf.size() > 3);
    EXPECT_EQ(static_cast<unsigned char>(srtBomCrlf[0]), 0xEF);
    EXPECT_EQ(static_cast<unsigned char>(srtBomCrlf[1]), 0xBB);
    EXPECT_EQ(static_cast<unsigned char>(srtBomCrlf[2]), 0xBF);
    EXPECT_TRUE(srtBomCrlf.find("\r\n") != std::string::npos);
    EXPECT_TRUE(srtBomCrlf.find("00:00:00,123 --> 00:00:02,456") != std::string::npos);
    EXPECT_TRUE(srtBomCrlf.find("01:00:01,009 --> 01:00:05,999") != std::string::npos);

    auto parsedBi = ParseSrtText(srtBomCrlf, SrtParseOptions{SrtLanguageSlot::Bilingual});
    EXPECT_TRUE(parsedBi.Ok());
    EXPECT_EQ(parsedBi.value.size(), 2u);
    if (parsedBi.value.size() == 2u) {
        EXPECT_EQ(parsedBi.value[0].start100ns, 123 * kMs);
        EXPECT_EQ(parsedBi.value[0].end100ns, 2'456 * kMs);
        EXPECT_EQ(parsedBi.value[0].primaryText, cues[0].primaryText);
        EXPECT_EQ(parsedBi.value[0].secondaryText, cues[0].secondaryText);
        EXPECT_EQ(parsedBi.value[1].start100ns, 3'601'009 * kMs);
        EXPECT_EQ(parsedBi.value[1].end100ns, 3'605'999 * kMs);
        EXPECT_EQ(parsedBi.value[1].primaryText, cues[1].primaryText);
        EXPECT_EQ(parsedBi.value[1].secondaryText, cues[1].secondaryText);
    }

    // Primary-only LF without BOM round-trip
    serOpts.slot = SrtLanguageSlot::Primary;
    serOpts.includeUtf8Bom = false;
    serOpts.useCrlf = false;
    const std::string srtPrimaryLf = SerializeSrtText(cues, serOpts);
    EXPECT_TRUE(srtPrimaryLf.find("\r\n") == std::string::npos);
    EXPECT_TRUE(srtPrimaryLf.find(cues[0].secondaryText) == std::string::npos);
    auto parsedPrimary = ParseSrtText(srtPrimaryLf, SrtParseOptions{SrtLanguageSlot::Primary});
    EXPECT_TRUE(parsedPrimary.Ok());
    EXPECT_EQ(parsedPrimary.value.size(), 2u);
    EXPECT_EQ(parsedPrimary.value[0].primaryText, cues[0].primaryText);
    EXPECT_TRUE(parsedPrimary.value[0].secondaryText.empty());

    // Secondary-only merge onto existing primary timeline via ImportSrtIntoTimeline
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "mortalsc_v013_srt_test";
    std::filesystem::create_directories(tmpDir);
    const std::string secSrtPath = PathToUtf8(tmpDir / "secondary.srt");
    serOpts.slot = SrtLanguageSlot::Secondary;
    serOpts.includeUtf8Bom = true;
    serOpts.useCrlf = true;
    EXPECT_TRUE(ExportSrtFile(cues, secSrtPath, serOpts).Ok());

    EditTimeline tl = MakePaperTimeline(4000.0);
    auto r1 = ReplaceTimelineSubtitleCues(tl, parsedPrimary.value);
    EXPECT_TRUE(r1.Ok());
    auto rMerged = ImportSrtIntoTimeline(r1.value, secSrtPath, SrtLanguageSlot::Secondary);
    EXPECT_TRUE(rMerged.Ok());
    EXPECT_EQ(rMerged.value.subtitles.cues.size(), 2u);
    EXPECT_EQ(rMerged.value.subtitles.cues[0].primaryText, cues[0].primaryText);
    EXPECT_EQ(rMerged.value.subtitles.cues[0].secondaryText, cues[0].secondaryText);
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    // Malformed SRT rejected cleanly
    EXPECT_FALSE(ParseSrtText("1\n00:00:02,000 --> 00:00:01,000\nreversed\n").Ok());
    EXPECT_FALSE(ParseSrtText("abc\n00:00:01,000 --> 00:00:02,000\nbad seq\n").Ok());
    EXPECT_FALSE(ParseSrtText("1\nnot-a-timestamp\ntext\n").Ok());
}

// ---------------------------------------------------------------------------
// 3. Semantic Split Hints, Silence Edge Snapping & Subtitle Animations + holdToNext
// ---------------------------------------------------------------------------
void TestSubtitleDiagnosticsAnimationsAndSnapping() {
    ++g_cases;

    EditTimeline tl = MakePaperTimeline(10.0);
    SubtitleCue longCue{};
    longCue.start100ns = 1 * kSec;
    longCue.end100ns = 5 * kSec;
    longCue.primaryText = "这是一条非常长的口播主字幕，用来测试超长行检测与异常标点提示，，以及一键语义拆分功能。";
    longCue.secondaryText = "This is a very long secondary subtitle line, designed to trigger overlong warnings and semantic splitting.";

    const auto diag = AnalyzeSubtitleCueDiagnostic(longCue);
    EXPECT_TRUE(diag.overlongPrimary);
    EXPECT_TRUE(diag.overlongSecondary);
    EXPECT_TRUE(diag.abnormalPunctuation);
    EXPECT_TRUE(diag.canSemanticSplit);

    auto added = AddTimelineSubtitleCue(tl, longCue);
    EXPECT_TRUE(added.Ok());
    const std::string cid = added.value.subtitles.cues[0].id;
    auto split = SplitTimelineSubtitleCue(added.value, cid);
    EXPECT_TRUE(split.Ok());
    EXPECT_EQ(split.value.subtitles.cues.size(), 2u);
    EXPECT_EQ(split.value.subtitles.cues[0].end100ns, split.value.subtitles.cues[1].start100ns);
    EXPECT_FALSE(split.value.subtitles.cues[0].primaryText.empty());
    EXPECT_FALSE(split.value.subtitles.cues[1].primaryText.empty());

    // Snap subtitle edges to silence boundaries
    DetectedPause pHead{};
    pHead.id = "p-1";
    pHead.start100ns = 800 * kMs;
    pHead.end100ns = 1500 * kMs;
    DetectedPause pTail{};
    pTail.id = "p-2";
    pTail.start100ns = 4400 * kMs;
    pTail.end100ns = 5200 * kMs;
    auto snapped = SnapTimelineSubtitleCueToSilence(added.value, cid, {pHead, pTail}, 100 * kMs);
    EXPECT_TRUE(snapped.Ok());
    EXPECT_EQ(snapped.value.subtitles.cues[0].start100ns, 1400 * kMs);
    EXPECT_EQ(snapped.value.subtitles.cues[0].end100ns, 4500 * kMs);

    // Entrance animations & holdToNext evaluation
    SubtitleTrack track{};
    track.enabled = true;
    SubtitleCue cA{};
    cA.id = "sub-a";
    cA.start100ns = 1 * kSec;
    cA.end100ns = 2 * kSec;
    cA.primaryText = "你好世界";
    cA.secondaryText = "Hello World";
    SubtitleCue cB{};
    cB.id = "sub-b";
    cB.start100ns = 3 * kSec;
    cB.end100ns = 4 * kSec;
    cB.primaryText = "第二句";
    track.cues = {cA, cB};

    track.style.animation = SubtitleAnimationStyle::FadeIn;
    track.style.animationIn100ns = 200 * kMs;
    auto efFadeMid = EvaluateSubtitleFrame(track, 1050 * kMs);
    EXPECT_TRUE(efFadeMid.visible);
    EXPECT_TRUE(efFadeMid.opacity > 0.0 && efFadeMid.opacity < 1.0);

    track.style.animation = SubtitleAnimationStyle::SlideUp;
    auto efSlideMid = EvaluateSubtitleFrame(track, 1050 * kMs);
    EXPECT_TRUE(efSlideMid.offsetYPxAt1080 > 0.0);

    track.style.animation = SubtitleAnimationStyle::Pop;
    auto efPopMid = EvaluateSubtitleFrame(track, 1120 * kMs);
    EXPECT_TRUE(efPopMid.scale > 0.8);

    track.style.animation = SubtitleAnimationStyle::Typewriter;
    auto efTypeEarly = EvaluateSubtitleFrame(track, 1050 * kMs);
    EXPECT_TRUE(efTypeEarly.visible);
    EXPECT_TRUE(CountUtf8Codepoints(efTypeEarly.primaryText) >= 1 &&
                CountUtf8Codepoints(efTypeEarly.primaryText) < CountUtf8Codepoints(cA.primaryText));

    // holdToNext keeps cA visible across gap [2.0s, 3.0s)
    track.style.holdToNext = false;
    EXPECT_FALSE(EvaluateSubtitleFrame(track, 2500 * kMs).visible);
    track.style.holdToNext = true;
    auto efHeld = EvaluateSubtitleFrame(track, 2500 * kMs);
    EXPECT_TRUE(efHeld.visible);
    EXPECT_TRUE(efHeld.heldUntilNext);
    EXPECT_EQ(efHeld.cueId, std::string("sub-a"));
}

// ---------------------------------------------------------------------------
// 4. Filler Filtering + Numeric/Version Preservation + Speech Recognition API
// ---------------------------------------------------------------------------
void TestFillerFilteringAndSpeechRecognition() {
    ++g_cases;

    // Pure fillers removed
    EXPECT_TRUE(IsPureFillerToken("嗯"));
    EXPECT_TRUE(IsPureFillerToken("啊，"));
    EXPECT_TRUE(IsPureFillerToken("呃"));
    EXPECT_TRUE(IsPureFillerToken("Um,"));
    EXPECT_TRUE(IsPureFillerToken("uh"));
    EXPECT_TRUE(IsPureFillerToken("hmm..."));

    // Real words & numeric/version tokens strictly preserved
    EXPECT_FALSE(IsPureFillerToken("金额"));
    EXPECT_FALSE(IsPureFillerToken("额度"));
    EXPECT_FALSE(IsPureFillerToken("阿拉斯加"));
    EXPECT_FALSE(IsPureFillerToken("summary"));
    EXPECT_FALSE(IsPureFillerToken("number"));
    EXPECT_FALSE(IsPureFillerToken("error"));
    EXPECT_FALSE(IsPureFillerToken("v0.13.0"));
    EXPECT_FALSE(IsPureFillerToken("1080p"));
    EXPECT_FALSE(IsPureFillerToken("4K"));
    EXPECT_FALSE(IsPureFillerToken("3.14"));
    EXPECT_FALSE(IsPureFillerToken("H.264"));
    EXPECT_FALSE(IsPureFillerToken("C++20"));

    size_t removed = 0;
    const std::string filteredCn = FilterSpeechFillersInText(
        "嗯，今天我们发布 MortalSC v0.13.0，呃，支持 4K 和 1080p 导出，金额 100%，啊，非常自然。",
        &removed);
    EXPECT_TRUE(removed >= 3u);
    EXPECT_TRUE(filteredCn.find("v0.13.0") != std::string::npos);
    EXPECT_TRUE(filteredCn.find("4K") != std::string::npos);
    EXPECT_TRUE(filteredCn.find("1080p") != std::string::npos);
    EXPECT_TRUE(filteredCn.find("金额") != std::string::npos);
    EXPECT_TRUE(filteredCn.find("100%") != std::string::npos);
    EXPECT_TRUE(filteredCn.find("呃") == std::string::npos);

    size_t removedEn = 0;
    const std::string filteredEn = FilterSpeechFillersInText(
        "Um, welcome to C++20 v0.13.0, uh, here is the summary with 3.14 and zero error.",
        &removedEn);
    EXPECT_EQ(removedEn, 2u);
    EXPECT_TRUE(filteredEn.find("C++20") != std::string::npos);
    EXPECT_TRUE(filteredEn.find("v0.13.0") != std::string::npos);
    EXPECT_TRUE(filteredEn.find("summary") != std::string::npos);
    EXPECT_TRUE(filteredEn.find("3.14") != std::string::npos);
    EXPECT_TRUE(filteredEn.find("error") != std::string::npos);

    // Compatible API verbose_json parsing (word timestamps)
    const std::string apiJson = R"({
      "text": "um hello v0.13.0 world",
      "words": [
        {"word": "um", "start": 0.0, "end": 0.2},
        {"word": "hello", "start": 0.25, "end": 0.65},
        {"word": "v0.13.0", "start": 0.70, "end": 1.20},
        {"word": "world", "start": 2.00, "end": 2.40}
      ]
    })";
    auto parsedApi = ParseTranscriptionApiResponseJson(apiJson);
    EXPECT_TRUE(parsedApi.Ok());
    EXPECT_EQ(parsedApi.value.size(), 1u);
    SpeechTranscribeOptions topts{};
    topts.filterFillers = true;
    topts.splitPauseGap100ns = 450 * kMs;
    size_t cueRemoved = 0;
    const auto builtCues = BuildSubtitleCuesFromTranscript(parsedApi.value, topts, &cueRemoved);
    EXPECT_EQ(cueRemoved, 1u);
    EXPECT_EQ(builtCues.size(), 2u); // split at 0.80 s gap between v0.13.0 and world
    EXPECT_EQ(builtCues[0].primaryText, std::string("hello v0.13.0"));
    EXPECT_EQ(builtCues[1].primaryText, std::string("world"));

    // Privacy redaction & API config validation
    const std::string secret = "sk-live-super-secret-token-9999";
    const std::string redacted = RedactSecretForLog(secret);
    EXPECT_TRUE(redacted.find("super-secret") == std::string::npos);
    EXPECT_TRUE(redacted.find("****") != std::string::npos);

    SpeechApiConfig badApi{};
    badApi.endpointUrl = "http://remote.example.com/v1/audio/transcriptions";
    badApi.apiKey = secret;
    EXPECT_FALSE(ValidateSpeechApiConfig(badApi).Ok()); // plaintext remote HTTP rejected

    SpeechApiConfig localApi{};
    localApi.endpointUrl = "http://127.0.0.1:8080/v1/audio/transcriptions";
    localApi.model = "whisper-1";
    EXPECT_TRUE(ValidateSpeechApiConfig(localApi).Ok());

    // Windows speech pack probe + missing language pack detection
    const WindowsSpeechPackReport packRep = ProbeWindowsSpeechLanguagePacks();
    EXPECT_EQ(packRep.settingsUri, std::string("ms-settings:speech"));
    EXPECT_FALSE(HasWindowsSpeechLanguagePack(packRep, "zz-ZZ", true));

    // Injectable ITranscriptAudioSource + ISpeechTranscriptionBackend end-to-end test
    struct MockAudioSource final : ITranscriptAudioSource {
        std::string ProviderName() const override { return "mock-v011-future-mix"; }
        Result<ExtractedMonoAudio> ExtractTimelineAudioForAnalysis(const AudioExtractRequest& req) override {
            ExtractedMonoAudio a = MakeSyntheticSpeechAudio(req.targetSampleRate, 3.0, {{0.2, 2.5}});
            a.usedV011MixOutput = true;
            return Result<ExtractedMonoAudio>::Success(std::move(a));
        }
    };
    struct MockAsrBackend final : ISpeechTranscriptionBackend {
        Result<std::vector<RawTranscriptSegment>> TranscribeWavFile(
            const std::string& wavPathUtf8, const SpeechTranscribeOptions&, const std::atomic<bool>*) override
        {
            WavInfo wi = ParseWavFileInfo(wavPathUtf8);
            if (!wi.valid || wi.sampleRate != 16000 || wi.channels != 1) {
                return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::InvalidArgument, "bad wav");
            }
            RawTranscriptSegment s{};
            s.start100ns = 200 * kMs;
            s.end100ns = 2200 * kMs;
            s.words = {
                {"嗯", 200 * kMs, 400 * kMs, 0.9f},
                {"欢迎使用", 450 * kMs, 1100 * kMs, 0.98f},
                {"v0.13.0", 1150 * kMs, 2000 * kMs, 0.99f}
            };
            return Result<std::vector<RawTranscriptSegment>>::Success({s});
        }
    };
    MockAudioSource mockSrc;
    MockAsrBackend mockAsr;
    EditTimeline tl = MakePaperTimeline(3.0);
    auto trRes = TranscribeTimelineToSubtitles("dummy_pkg", tl, topts, &mockSrc, &mockAsr);
    EXPECT_TRUE(trRes.success);
    EXPECT_TRUE(trRes.usedV011AudioMix);
    EXPECT_EQ(trRes.removedFillerCount, 1u);
    EXPECT_EQ(trRes.cues.size(), 1u);
    EXPECT_TRUE(trRes.cues[0].primaryText.find("v0.13.0") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 5. Subtitle Persistence (schema 6 since v0.13, saved at the current schema since v0.14),
//    Backward Compatibility (1/2/3/4/5), Future Schema Rejection,
//    Preservation of v0.11 audio & v0.12 visual blocks, and Ripple Remapping of Subtitle Cues
// ---------------------------------------------------------------------------
void TestTimelineSchemaPersistenceAndRippleRemap() {
    ++g_cases;

    EXPECT_EQ(kCurrentEditTimelineSchemaVersion, 7);   // v0.13 = 6 (subtitles), v0.14 = 7 (HTML motion)

    // Schema 1, 2, 3, 4, 5 all load cleanly with identity subtitle track
    for (int v : {1, 2, 3, 4, 5}) {
        const std::string j =
            "{\"schemaVersion\": " + std::to_string(v) +
            ", \"sources\": [{\"id\":\"src-1\",\"kind\":\"screen\",\"path\":\"tracks/screen.mp4\",\"name\":\"屏\",\"width\":320,\"height\":180,\"fps\":30,\"duration100ns\":50000000}]"
            ", \"clips\": [{\"id\":\"clip-1\",\"kind\":\"media\",\"source\":\"src-1\",\"sourceIn100ns\":0,\"sourceOut100ns\":50000000,\"speed\":1}], \"markers\": []}";
        auto parsed = ParseEditTimelineJson(j);
        EXPECT_TRUE(parsed.Ok());
        if (parsed.Ok()) {
            EXPECT_EQ(parsed.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
            EXPECT_TRUE(IsAudioIdentity(parsed.value.audio));
            EXPECT_TRUE(IsVisualIdentity(parsed.value.visual));
            EXPECT_TRUE(IsSubtitleTrackIdentity(parsed.value.subtitles));
            const std::string ser = SerializeEditTimelineJson(parsed.value);
            EXPECT_TRUE(ser.find("\"audio\"") == std::string::npos);
            EXPECT_TRUE(ser.find("\"visual\"") == std::string::npos);
            EXPECT_TRUE(ser.find("\"subtitles\"") == std::string::npos);
        }
    }

    // Schema 5 file carrying v0.11 audio + v0.12 visual preserves both blocks when normalized to the current schema
    {
        EditTimeline combo = MakePaperTimeline(5.0);
        combo.audio.system.gainDb = -4.0;
        BlurRegionClip br{};
        br.id = "blur-1";
        br.start100ns = 500 * kMs;
        br.duration100ns = 1000 * kMs;
        br.rect = NormalizedRect2D{0.1, 0.1, 0.3, 0.3};
        combo.visual.blurRegions.push_back(br);
        std::string j5 = SerializeEditTimelineJson(combo);
        const std::string currentKey = "\"schemaVersion\": " + std::to_string(kCurrentEditTimelineSchemaVersion);
        const size_t pos = j5.find(currentKey);
        EXPECT_TRUE(pos != std::string::npos);
        if (pos != std::string::npos) {
            j5.replace(pos, currentKey.size(), "\"schemaVersion\": 5");
        }
        auto parsed5 = ParseEditTimelineJson(j5);
        EXPECT_TRUE(parsed5.Ok());
        if (parsed5.Ok()) {
            EXPECT_EQ(parsed5.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
            EXPECT_NEAR(parsed5.value.audio.system.gainDb, -4.0, 1e-9);
            EXPECT_EQ(parsed5.value.visual.blurRegions.size(), 1u);
            EXPECT_TRUE(IsSubtitleTrackIdentity(parsed5.value.subtitles));
            EXPECT_TRUE(SerializeEditTimelineJson(parsed5.value).find("\"subtitles\"") == std::string::npos);
        }
    }

    // Future schema (current + 1) rejected with SchemaUnsupported
    auto pFuture = ParseEditTimelineJson("{\"schemaVersion\": " + std::to_string(kCurrentEditTimelineSchemaVersion + 1) +
        ", \"sources\": [], \"clips\": [], \"markers\": []}");
    EXPECT_FALSE(pFuture.Ok());
    EXPECT_EQ(pFuture.error.code, ErrorCode::SchemaUnsupported);

    // Round-trip non-identity subtitle track + ripple delete remapping
    EditTimeline tl = MakePaperTimeline(6.0);
    SubtitleStyle st{};
    st.fontSizeScale = 1.25;
    st.bottomMarginRatio = 0.08;
    st.primaryColorHex = "#FFFBEB";
    st.secondaryColorHex = "#93C5FD";
    st.backdropOpacity = 0.75;
    st.bold = true;
    st.animation = SubtitleAnimationStyle::Pop;
    st.holdToNext = true;
    auto rSt = SetTimelineSubtitleStyle(tl, st);
    EXPECT_TRUE(rSt.Ok());

    SubtitleCue c1{};
    c1.start100ns = 500 * kMs;
    c1.end100ns = 1500 * kMs;
    c1.primaryText = "第一句";
    c1.secondaryText = "First sentence";
    auto rA = AddTimelineSubtitleCue(rSt.value, c1);
    EXPECT_TRUE(rA.Ok());

    SubtitleCue c2{};
    c2.start100ns = 3500 * kMs;
    c2.end100ns = 5000 * kMs;
    c2.primaryText = "第二句";
    c2.secondaryText = "Second sentence";
    auto rB = AddTimelineSubtitleCue(rA.value, c2);
    EXPECT_TRUE(rB.Ok());

    // Verify JSON round-trip preserves everything & contains zero API secrets
    const std::string json = SerializeEditTimelineJson(rB.value, 2);
    EXPECT_TRUE(json.find("\"subtitles\"") != std::string::npos);
    EXPECT_TRUE(json.find("speechApiKey") == std::string::npos);
    auto reparsed = ParseEditTimelineJson(json);
    EXPECT_TRUE(reparsed.Ok());
    EXPECT_EQ(reparsed.value.subtitles.cues.size(), 2u);
    EXPECT_EQ(reparsed.value.subtitles.style.animation, SubtitleAnimationStyle::Pop);
    EXPECT_TRUE(reparsed.value.subtitles.style.holdToNext);
    EXPECT_TRUE(reparsed.value.subtitles.style.bold);

    // Ripple delete [2.0s, 3.0s) shifts second cue left by 1.0 s!
    auto rDel = RippleDeleteRange(reparsed.value, 2 * kSec, 3 * kSec);
    EXPECT_TRUE(rDel.Ok());
    EXPECT_EQ(rDel.value.subtitles.cues.size(), 2u);
    EXPECT_EQ(rDel.value.subtitles.cues[0].start100ns, 500 * kMs);
    EXPECT_EQ(rDel.value.subtitles.cues[1].start100ns, 2500 * kMs);
    EXPECT_EQ(rDel.value.subtitles.cues[1].end100ns, 4000 * kMs);
}

// ---------------------------------------------------------------------------
// 6. GPU Compositor Bilingual Subtitle Rendering (1080p & 4K) + Real Project
//    Preview/Export Parity & LegacyTimelineAudioSource
// ---------------------------------------------------------------------------
void TestCompositorRenderingAndPreviewExportParity() {
    ++g_cases;

    // Verify DirectWrite system font enumeration returns installed Windows fonts
    const auto fonts = EnumerateSystemFontFamilies();
    EXPECT_FALSE(fonts.empty());

    // Render bilingual subtitle on 1080p & 4K canvases and check visible pixels in bottom band
    auto renderAt = [&](uint32_t w, uint32_t h, SubtitleAnimationStyle anim, int64_t t100ns) -> std::vector<uint8_t> {
        SharedFrameCompositor comp;
        EXPECT_TRUE(comp.Initialize(w, h).Ok());
        std::vector<uint8_t> base(static_cast<size_t>(w) * h * 4u, 0u);
        for (size_t i = 3; i < base.size(); i += 4) base[i] = 255u;

        SubtitleTrack tr{};
        tr.style.animation = anim;
        tr.style.animationIn100ns = 200 * kMs;
        tr.style.backdropOpacity = 0.72;
        tr.style.fontSizeScale = 1.1;
        SubtitleCue c{};
        c.id = "sub-1";
        c.start100ns = 0;
        c.end100ns = 2 * kSec;
        c.primaryText = "双语字幕清晰度验证";
        c.secondaryText = "Bilingual subtitle clarity check";
        tr.cues.push_back(c);

        CompositorFrameState st{};
        st.subtitle = EvaluateSubtitleFrame(tr, t100ns);
        std::vector<uint8_t> out;
        EXPECT_TRUE(comp.CompositeBgraFrame(base.data(), base.size(), w, h, st, CompositorSettings{}, out).Ok());
        return out;
    };

    auto countLitBottomPixels = [](const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h) -> uint64_t {
        uint64_t lit = 0;
        for (uint32_t y = h * 65 / 100; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t* p = bgra.data() + (static_cast<size_t>(y) * w + x) * 4u;
                if (p[0] > 40 || p[1] > 40 || p[2] > 40) ++lit;
            }
        }
        return lit;
    };

    const auto img1080 = renderAt(1920, 1080, SubtitleAnimationStyle::FadeIn, 500 * kMs);
    const uint64_t lit1080 = countLitBottomPixels(img1080, 1920, 1080);
    EXPECT_TRUE(lit1080 > 5000u);

    const auto img4k = renderAt(3840, 2160, SubtitleAnimationStyle::FadeIn, 500 * kMs);
    const uint64_t lit4k = countLitBottomPixels(img4k, 3840, 2160);
    EXPECT_TRUE(lit4k > lit1080 * 2u); // proportionally scaled up for 4K!

    // Synthetic .mortalsc project: real screen MP4 + WAV audio with speech & silence ->
    // verify LegacyTimelineAudioSource, pause tightening, preview & MP4 export parity!
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "mortalsc_v013_e2e_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    const std::filesystem::path pkgDir = tmpDir / "demo.mortalsc";
    std::filesystem::create_directories(pkgDir / "tracks", ec);

    const std::string screenPath = PathToUtf8(pkgDir / "tracks" / "screen.mp4");
    const std::string micPath = PathToUtf8(pkgDir / "tracks" / "microphone.wav");
    {
        mortalsc_test::SynthMp4Spec spec{};
        spec.width = 320;
        spec.height = 180;
        spec.fps = 30;
        spec.frameCount = 90;
        spec.lumaCoded = false;
        spec.flatLuma = 20;
        std::string synthErr;
        EXPECT_TRUE(mortalsc_test::CreateSynthMp4(pkgDir / "tracks" / "screen.mp4", spec, &synthErr));
    }

    // Write 3.0 s mic WAV with speech [0.0, 0.8), silence [0.8, 2.0), speech [2.0, 3.0)
    const auto micAudio = MakeSyntheticSpeechAudio(16000, 3.0, {{0.0, 0.8}, {2.0, 3.0}});
    EXPECT_TRUE(WriteMonoFloatToPcm16Wav(micAudio, micPath).Ok());

    ProjectManifest m{};
    m.schemaVersion = 1;
    m.name = "v013_e2e";
    m.width = 320;
    m.height = 180;
    m.fps = 30;
    m.durationSec = 3.0;
    m.videoCodec = "h264";
    ProjectTrack st{};
    st.id = "screen";
    st.type = ProjectTrackType::Screen;
    st.path = "tracks/screen.mp4";
    st.width = 320;
    st.height = 180;
    st.fps = 30.0;
    st.enabled = true;
    m.tracks.push_back(st);
    ProjectTrack mt{};
    mt.id = "microphone";
    mt.type = ProjectTrackType::Microphone;
    mt.path = "tracks/microphone.wav";
    mt.enabled = true;
    m.tracks.push_back(mt);
    EXPECT_TRUE(SaveProjectManifest(PathToUtf8(pkgDir), m, true).Ok());

    auto loaded = LoadEditTimeline(PathToUtf8(pkgDir));
    EXPECT_TRUE(loaded.Ok());

    // Analyze pauses directly from the package via LegacyTimelineAudioSource
    AcousticPauseConfig pcfg{};
    pcfg.keepFramesPerSide = 3;
    pcfg.referenceFps = 30.0;
    auto pauseRep = AnalyzeTimelineAcousticPauses(PathToUtf8(pkgDir), loaded.value, AudioExtractTrackScope::AutoPreferMic, pcfg);
    EXPECT_TRUE(pauseRep.Ok());
    EXPECT_EQ(pauseRep.value.pauses.size(), 1u);

    // Add a bilingual subtitle cue & export MP4 + render preview at the same timestamp
    SubtitleCue cue{};
    cue.start100ns = 200 * kMs;
    cue.end100ns = 2500 * kMs;
    cue.primaryText = "预览与导出一致";
    cue.secondaryText = "Preview export parity";
    auto withSub = AddTimelineSubtitleCue(loaded.value, cue);
    EXPECT_TRUE(withSub.Ok());
    EXPECT_TRUE(SaveEditTimeline(PathToUtf8(pkgDir), withSub.value, true).Ok());

    // Preview render at 1.0 s
    TimelinePreviewSession preview;
    TimelinePreviewOpenOptions popts{};
    popts.width = 320;
    popts.height = 180;
    popts.fps = 30.0;
    EXPECT_TRUE(preview.Open(PathToUtf8(pkgDir), withSub.value, popts).Ok());
    EXPECT_TRUE(preview.HasSubtitles());
    auto pf = preview.RenderFrame(1 * kSec);
    EXPECT_TRUE(pf.success);
    EXPECT_TRUE(pf.compositorApplied);
    EXPECT_TRUE(countLitBottomPixels(pf.bgraPixels, 320, 180) > 100u);
    preview.Close();

    // Export MP4 & verify subtitlesApplied == true and MP4 is valid
    const std::string outMp4 = PathToUtf8(tmpDir / "subtitled.mp4");
    TimelineExportOptions eopts{};
    eopts.fps = 30;
    eopts.resolution = TimelineExportResolution::Original;
    eopts.codec = VideoCodec::H264;
    eopts.quality = TimelineExportQuality::High;
    auto expRes = ExportEditTimelineToMp4(PathToUtf8(pkgDir), withSub.value, outMp4, &eopts);
    EXPECT_TRUE(expRes.success);
    EXPECT_FALSE(expRes.usedFastPath);
    EXPECT_TRUE(expRes.subtitlesApplied);
    EXPECT_TRUE(expRes.subtitleFrames > 30u);
    EXPECT_TRUE(VerifyMp4File(outMp4).valid);

    // Verify decoded exported frame at 1.0 s shows bright subtitle pixels in bottom band matching preview
    {
        mortalsc_test::DecodedVideo dec{};
        mortalsc_test::LumaProbeRect subBand{20, 120, 300, 176};
        EXPECT_TRUE(mortalsc_test::DecodeMp4Frames(PathFromUtf8(outMp4), dec, 45, &subBand));
        EXPECT_TRUE(dec.frames.size() >= 35u);
        if (dec.frames.size() >= 35u) {
            // Frame 30 (t = 1.0 s) sits squarely inside the cue; flat background was Y=20 -> subtitle raises mean luma!
            EXPECT_TRUE(dec.frames[30].probeMeanY > 24.0);
        }
    }

    std::filesystem::remove_all(tmpDir, ec);
}

// ---------------------------------------------------------------------------
// 7. Security & Privacy Compliance: URL Prefix Bypass Rejection (P1-2),
//    DPAPI Secret Protection & Legacy Migration (P1-3), Secret Redaction (P3-7)
// ---------------------------------------------------------------------------
void TestSecurityDpapiUrlAndRedaction() {
    ++g_cases;

    const std::string secret = "sk-live-very-secret-key-987654321";

    // P1-2: WinHttpCrackUrl exact loopback & userinfo / host-spoofing rejection
    auto checkUrl = [&](const std::string& url, const std::string& key, bool expectOk) {
        SpeechApiConfig c{};
        c.endpointUrl = url;
        c.apiKey = key;
        c.model = "whisper-1";
        if (expectOk) {
            EXPECT_TRUE(ValidateSpeechApiConfig(c).Ok());
        } else {
            EXPECT_FALSE(ValidateSpeechApiConfig(c).Ok());
        }
    };
    checkUrl("http://localhost.evil.com/v1/audio/transcriptions", secret, false);
    checkUrl("http://127.0.0.1.evil.com/v1/audio/transcriptions", secret, false);
    checkUrl("http://localhost@evil.com/v1/audio/transcriptions", secret, false);
    checkUrl("http://user:pass@localhost:8000/v1/audio/transcriptions", secret, false);
    checkUrl("https://user:pass@api.example.com/v1/audio/transcriptions", secret, false);
    checkUrl("ftp://api.example.com/v1/audio/transcriptions", secret, false);
    checkUrl("http://192.168.1.10:8000/v1/audio/transcriptions", secret, false);
    checkUrl("https://api.example.com/v1/audio/transcriptions", "", false); // HTTPS requires key
    checkUrl("https://api.example.com/v1/audio/transcriptions", secret, true);
    checkUrl("http://localhost:8000/v1/audio/transcriptions", "", true);
    checkUrl("http://127.0.0.1:8080/v1/audio/transcriptions", "", true);
    checkUrl("http://[::1]:8080/v1/audio/transcriptions", "", true);

    // P1-3: DPAPI encryption round-trip, never writes plaintext to config.json,
    // auto-migrates legacy plaintext config, and clears cleanly.
    const std::string cipher = ProtectLocalSecretDpapi(secret);
    EXPECT_FALSE(cipher.empty());
    EXPECT_TRUE(cipher.rfind("dpapi:", 0) == 0);
    EXPECT_TRUE(cipher.find(secret) == std::string::npos);
    std::string decrypted;
    EXPECT_TRUE(UnprotectLocalSecretDpapi(cipher, decrypted));
    EXPECT_EQ(decrypted, secret);
    EXPECT_FALSE(UnprotectLocalSecretDpapi("not-dpapi-blob", decrypted));

    std::error_code ec;
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path(ec) /
        ("mortalsc_v13_sec_" + std::to_string(NowQpc100ns()));
    std::filesystem::create_directories(tmpDir, ec);
    const std::string cfgPath = PathToUtf8(tmpDir / "config.json");

    {
        AppConfig cfg = MakeDefaultAppConfig();
        cfg.speechChannel = "api";
        cfg.speechApiEnabled = true;
        cfg.speechApiEndpoint = "https://api.example.com/v1/audio/transcriptions";
        cfg.speechApiKey = secret;
        EXPECT_TRUE(SaveAppConfig(cfg, cfgPath).Ok());

        std::ifstream ifs(PathFromUtf8(cfgPath), std::ios::binary);
        const std::string disk((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        EXPECT_TRUE(disk.find(secret) == std::string::npos);
        EXPECT_TRUE(disk.find("\"speechApiKeyProtected\": \"dpapi:") != std::string::npos);
        EXPECT_TRUE(disk.find("\"speechApiKey\"") == std::string::npos);

        auto loaded = LoadAppConfig(cfgPath);
        EXPECT_TRUE(loaded.Ok());
        EXPECT_EQ(loaded.value.speechApiKey, secret);
    }

    // Legacy plaintext migration: read-only mode (P3-3) does NOT touch disk; default mode migrates to DPAPI
    {
        std::ofstream ofs(PathFromUtf8(cfgPath), std::ios::binary | std::ios::trunc);
        ofs << "{\n  \"speechChannel\": \"api\",\n  \"speechApiKey\": \"" << secret << "\"\n}\n";
        ofs.close();

        // P3-3: autoMigrateLegacySecrets = false (--dry-run read-only path) reads key without modifying config.json
        auto roLoaded = LoadAppConfig(cfgPath, false);
        EXPECT_TRUE(roLoaded.Ok());
        EXPECT_EQ(roLoaded.value.speechApiKey, secret);
        {
            std::ifstream ifsRo(PathFromUtf8(cfgPath), std::ios::binary);
            const std::string diskRo((std::istreambuf_iterator<char>(ifsRo)), std::istreambuf_iterator<char>());
            EXPECT_TRUE(diskRo.find("\"speechApiKey\"") != std::string::npos);
        }

        auto migrated = LoadAppConfig(cfgPath, true);
        EXPECT_TRUE(migrated.Ok());
        EXPECT_EQ(migrated.value.speechApiKey, secret);

        std::ifstream ifs(PathFromUtf8(cfgPath), std::ios::binary);
        const std::string diskAfter((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        EXPECT_TRUE(diskAfter.find(secret) == std::string::npos);
        EXPECT_TRUE(diskAfter.find("\"speechApiKey\"") == std::string::npos);
        EXPECT_TRUE(diskAfter.find("\"speechApiKeyProtected\": \"dpapi:") != std::string::npos);

        // Clearing key removes ciphertext blob
        AppConfig cleared = migrated.value;
        cleared.speechApiKey.clear();
        EXPECT_TRUE(SaveAppConfig(cleared, cfgPath).Ok());
        auto reloaded = LoadAppConfig(cfgPath);
        EXPECT_TRUE(reloaded.Ok());
        EXPECT_TRUE(reloaded.value.speechApiKey.empty());
    }

    // P3-7: Secret scrubbing in text & URL display sanitization & backend error scrubbing
    const std::string scrubbed = RedactSecretsInText("Authorization: Bearer " + secret + " failed for " + secret, secret);
    EXPECT_TRUE(scrubbed.find(secret) == std::string::npos);
    EXPECT_TRUE(scrubbed.find("****") != std::string::npos);
    EXPECT_EQ(SanitizeEndpointForDisplay("https://api.example.com:8443/v1/audio?token=abc"), std::string("https://api.example.com:8443"));

    struct LeakingBackend final : ISpeechTranscriptionBackend {
        std::string leakKey;
        Result<std::vector<RawTranscriptSegment>> TranscribeWavFile(
            const std::string&, const SpeechTranscribeOptions&, const std::atomic<bool>*) override {
            return Result<std::vector<RawTranscriptSegment>>::Failure(
                ErrorCode::RuntimeError, "Upstream echoed key " + leakKey);
        }
    };
    struct DummyAudio final : ITranscriptAudioSource {
        std::string ProviderName() const override { return "dummy"; }
        Result<ExtractedMonoAudio> ExtractTimelineAudioForAnalysis(const AudioExtractRequest& req) override {
            return Result<ExtractedMonoAudio>::Success(MakeSyntheticSpeechAudio(req.targetSampleRate, 1.0, {{0.1, 0.8}}));
        }
    };
    LeakingBackend leaky;
    leaky.leakKey = secret;
    DummyAudio dummyAudio;
    SpeechTranscribeOptions topts{};
    topts.channel = SpeechRecognitionChannel::ExternalCompatibleApi;
    topts.apiConfig.endpointUrl = "https://api.example.com/v1/audio/transcriptions";
    topts.apiConfig.apiKey = secret;
    EditTimeline tl = MakePaperTimeline(1.0);
    auto trLeak = TranscribeTimelineToSubtitles("dummy", tl, topts, &dummyAudio, &leaky);
    EXPECT_FALSE(trLeak.success);
    EXPECT_TRUE(trLeak.error.message.find(secret) == std::string::npos);
    EXPECT_TRUE(trLeak.error.message.find("****") != std::string::npos);

    std::filesystem::remove_all(tmpDir, ec);
}

// ---------------------------------------------------------------------------
// 8. Regression Coverage: SRT Sequence Numbers (P2-3), 1-Char Semantic Split (P2-4),
//    Small-Canvas Compositor Clamp (P2-5), Low-Dynamic-Range Pause & Full-Span Skip (P2-6),
//    Typewriter Words (P3-1), Inward-Only Snap (P3-2), Unit Preservation (P3-3), Locked Cues (P3-6)
// ---------------------------------------------------------------------------
void TestReviewRegressionsSrtSplitPauseClampLocked() {
    ++g_cases;

    // P2-3: SRT non-1 start & gap sequence number round-trip + invalid sequence rejection
    {
        const std::string gapSrt =
            "\xEF\xBB\xBF"
            "10\r\n"
            "00:00:01,000 --> 00:00:02,000\r\n"
            "第一句\r\n"
            "First\r\n"
            "\r\n"
            "25\r\n"
            "00:00:03,000 --> 00:00:04,500\r\n"
            "第二句\r\n"
            "Second\r\n";
        auto parsed = ParseSrtText(gapSrt, SrtParseOptions{SrtLanguageSlot::Bilingual});
        EXPECT_TRUE(parsed.Ok());
        EXPECT_EQ(parsed.value.size(), 2u);
        EXPECT_EQ(parsed.value[0].srtIndex, 10);
        EXPECT_EQ(parsed.value[1].srtIndex, 25);

        const std::string out = SerializeSrtText(parsed.value, SrtSerializeOptions{SrtLanguageSlot::Bilingual, true, true});
        EXPECT_TRUE(out.find("\xEF\xBB\xBF" "10\r\n") == 0u);
        EXPECT_TRUE(out.find("\r\n\r\n25\r\n") != std::string::npos);

        // Reject zero, duplicate, and decreasing sequence numbers
        EXPECT_FALSE(ParseSrtText("0\n00:00:01,000 --> 00:00:02,000\nhi\n").Ok());
        EXPECT_FALSE(ParseSrtText("1\n00:00:01,000 --> 00:00:02,000\na\n\n1\n00:00:03,000 --> 00:00:04,000\nb\n").Ok());
        EXPECT_FALSE(ParseSrtText("3\n00:00:01,000 --> 00:00:02,000\na\n\n2\n00:00:03,000 --> 00:00:04,000\nb\n").Ok());
    }

    // P2-4: Semantic split never drops a 1-codepoint side
    {
        EditTimeline tl = MakePaperTimeline(6.0);
        SubtitleCue c1{};
        c1.start100ns = 500 * kMs;
        c1.end100ns = 3500 * kMs;
        c1.primaryText = "今天演示双语字幕，欢迎体验";
        c1.secondaryText = "嗯"; // single codepoint secondary
        auto rAdd = AddTimelineSubtitleCue(tl, c1);
        EXPECT_TRUE(rAdd.Ok());
        auto rSplit = SplitTimelineSubtitleCue(rAdd.value, rAdd.value.subtitles.cues[0].id);
        EXPECT_TRUE(rSplit.Ok());
        EXPECT_EQ(rSplit.value.subtitles.cues.size(), 2u);
        EXPECT_EQ(rSplit.value.subtitles.cues[0].secondaryText + rSplit.value.subtitles.cues[1].secondaryText, std::string("嗯"));

        SubtitleCue c2{};
        c2.start100ns = 500 * kMs;
        c2.end100ns = 3500 * kMs;
        c2.primaryText = "好"; // single codepoint primary
        c2.secondaryText = "Welcome to MortalSC, enjoy bilingual subtitles";
        auto rAdd2 = AddTimelineSubtitleCue(tl, c2);
        EXPECT_TRUE(rAdd2.Ok());
        auto rSplit2 = SplitTimelineSubtitleCue(rAdd2.value, rAdd2.value.subtitles.cues[0].id);
        EXPECT_TRUE(rSplit2.Ok());
        EXPECT_EQ(rSplit2.value.subtitles.cues.size(), 2u);
        EXPECT_EQ(rSplit2.value.subtitles.cues[0].primaryText + rSplit2.value.subtitles.cues[1].primaryText, std::string("好"));
    }

    // P2-5: Small-canvas + max fontSizeScale (2.5) compositor rendering without std::clamp UB
    {
        SubtitleTrack st{};
        st.style.fontSizeScale = 2.5;
        st.style.bottomMarginRatio = 0.45;
        st.style.animation = SubtitleAnimationStyle::None;
        SubtitleCue cue{};
        cue.id = "sub-1";
        cue.start100ns = 0;
        cue.end100ns = 3 * kSec;
        cue.primaryText = "极小画布大字号双语字幕压力测试";
        cue.secondaryText = "Tiny canvas max font scale bilingual stress test";
        st.cues.push_back(cue);

        CompositorFrameState fs{};
        fs.subtitle = EvaluateSubtitleFrame(st, 1 * kSec);
        for (auto dims : std::vector<std::pair<uint32_t, uint32_t>>{{12, 12}, {160, 90}, {320, 180}}) {
            SharedFrameCompositor comp;
            EXPECT_TRUE(comp.Initialize(dims.first, dims.second).Ok());
            std::vector<uint8_t> bgra(static_cast<size_t>(dims.first) * dims.second * 4, 24);
            for (size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;
            std::vector<uint8_t> out;
            EXPECT_TRUE(comp.CompositeBgraFrame(bgra.data(), bgra.size(), dims.first, dims.second, fs, CompositorSettings{}, out).Ok());
        }
    }

    // P2-6: Low-dynamic-range quiet speech NOT misclassified as full silence;
    // full-silence timeline safely skips impossible full-span cut and reports actual 0 cuts/0 saved.
    {
        // Construct quiet audio: floor -60 dBFS (amp 0.001), quiet speech -54 dBFS (amp 0.002) -> 6 dB dynamic range
        ExtractedMonoAudio quiet{};
        quiet.sampleRate = 16000;
        quiet.samples.assign(16000 * 3, 0.0f);
        for (size_t i = 0; i < quiet.samples.size(); ++i) {
            const double t = static_cast<double>(i) / 16000.0;
            const bool isSpeech = (t >= 0.5 && t <= 2.5);
            const float amp = isSpeech ? 0.0028f : 0.0010f; // ~ -54 dBFS speech vs -63 dBFS floor
            quiet.samples[i] = amp * std::sin(2.0 * 3.14159265 * 440.0 * t);
        }
        quiet.duration100ns = 3 * kSec;
        AcousticPauseConfig cfg{};
        auto rep = AnalyzeAcousticPauses(quiet, cfg, nullptr);
        EXPECT_TRUE(rep.Ok());
        // Must NOT merge the entire 3s quiet recording into 1 full-duration pause!
        EXPECT_TRUE(rep.value.totalPauseDuration100ns < 2 * kSec);

        // Pure digital silence timeline & explicit full-span cut protection (P2-6 / P3-8)
        ExtractedMonoAudio allSilent{};
        allSilent.sampleRate = 16000;
        allSilent.samples.assign(16000 * 2, 0.0f);
        allSilent.duration100ns = 2 * kSec;
        EditTimeline silTl = MakePaperTimeline(2.0);
        auto silRep = AnalyzeAcousticPauses(allSilent, cfg, &silTl);
        EXPECT_TRUE(silRep.Ok());
        auto silPlan = PlanPauseTightenCuts(silRep.value, cfg);
        EXPECT_TRUE(silPlan.Ok());
        auto silApplied = ApplyPauseTightenToTimelineDetailed(silTl, silPlan.value);
        EXPECT_TRUE(silApplied.Ok());
        EXPECT_EQ(silApplied.value.appliedCuts, silPlan.value.cuts.size());
        EXPECT_EQ(silApplied.value.actualRemoved100ns, silTl.Duration100ns() - silApplied.value.timeline.Duration100ns());

        // Explicit full-span pause where cut would leave < kEditMinClipDuration100ns (1 ms):
        // PlanPauseTightenCuts must skip it (skippedFullSpanCount == 1, cuts empty),
        // AND ApplyPauseTightenToTimelineDetailed must also skip a manually crafted full-span cut.
        AcousticPauseReport fullSpanRep{};
        fullSpanRep.totalDuration100ns = 800 * kMs;
        fullSpanRep.timelineFingerprint = ComputeTimelineAudioTopologyFingerprint(MakePaperTimeline(0.8));
        DetectedPause fpPause{};
        fpPause.id = "pause-1";
        fpPause.start100ns = 0;
        fpPause.end100ns = 1000 * kMs;
        fpPause.duration100ns = 1000 * kMs;
        fpPause.selected = true;
        fullSpanRep.pauses.push_back(fpPause);
        AcousticPauseConfig fullPadCfg{};
        fullPadCfg.keepFramesPerSide = 3;
        fullPadCfg.referenceFps = 30.0; // pad = 100ms per side -> cut [100ms, 900ms] removes 800ms >= totalDuration - 1ms
        auto fpPlan = PlanPauseTightenCuts(fullSpanRep, fullPadCfg);
        EXPECT_TRUE(fpPlan.Ok());
        EXPECT_TRUE(fpPlan.value.cuts.empty());
        EXPECT_EQ(fpPlan.value.skippedFullSpanCount, 1u);

        EditTimeline oneSecTl = MakePaperTimeline(1.0);
        PauseTightenPlan manualFullPlan{};
        manualFullPlan.timelineFingerprint = ComputeTimelineAudioTopologyFingerprint(oneSecTl);
        PauseTightenCut fullCut{};
        fullCut.pauseId = "pause-1";
        fullCut.start100ns = 0;
        fullCut.end100ns = 1 * kSec; // removes 100% of timeline -> must be skipped!
        fullCut.removedDuration100ns = 1 * kSec;
        manualFullPlan.cuts.push_back(fullCut);
        auto manualRes = ApplyPauseTightenToTimelineDetailed(oneSecTl, manualFullPlan);
        EXPECT_TRUE(manualRes.Ok());
        EXPECT_EQ(manualRes.value.appliedCuts, 0u);
        EXPECT_EQ(manualRes.value.skippedCuts, 1u);
        EXPECT_EQ(manualRes.value.actualRemoved100ns, 0);
        EXPECT_EQ(manualRes.value.timeline.Duration100ns(), oneSecTl.Duration100ns());
    }

    // Re-review P2-1: Stale async pause plan MUST be refused if main timeline was edited,
    // while subtitle-only edits preserve audio topology fingerprint and still apply cleanly.
    {
        EditTimeline baseTl = MakePaperTimeline(4.0);
        ExtractedMonoAudio speechWithPause = MakeSyntheticSpeechAudio(16000, 4.0, {{0.1, 1.0}, {2.5, 3.8}});
        AcousticPauseConfig pcfg{};
        pcfg.keepFramesPerSide = 3;
        pcfg.referenceFps = 30.0;
        auto rep = AnalyzeAcousticPauses(speechWithPause, pcfg, &baseTl);
        EXPECT_TRUE(rep.Ok());
        EXPECT_TRUE(rep.value.timelineFingerprint != 0u);
        auto plan = PlanPauseTightenCuts(rep.value, pcfg);
        EXPECT_TRUE(plan.Ok());
        EXPECT_EQ(plan.value.timelineFingerprint, rep.value.timelineFingerprint);
        EXPECT_EQ(plan.value.cuts.size(), 1u);

        // Main-track edit (SplitClip / SetClipSpeed) changes audio topology fingerprint -> stale plan refused!
        auto splitTl = SplitClip(baseTl, baseTl.clips[0].id, 2 * kSec);
        EXPECT_TRUE(splitTl.Ok());
        EXPECT_TRUE(ComputeTimelineAudioTopologyFingerprint(splitTl.value) != plan.value.timelineFingerprint);
        auto staleRes1 = ApplyPauseTightenToTimelineDetailed(splitTl.value, plan.value);
        EXPECT_FALSE(staleRes1.Ok());

        auto fastTl = SetClipSpeed(baseTl, baseTl.clips[0].id, 2.0);
        EXPECT_TRUE(fastTl.Ok());
        auto staleRes2 = ApplyPauseTightenToTimelineDetailed(fastTl.value, plan.value);
        EXPECT_FALSE(staleRes2.Ok());

        // Subtitle-only edit does NOT change audio topology fingerprint -> plan applies cleanly!
        SubtitleCue sub{};
        sub.start100ns = 200 * kMs;
        sub.end100ns = 900 * kMs;
        sub.primaryText = "仅改字幕不使停顿计划失效";
        auto subEditedTl = AddTimelineSubtitleCue(baseTl, sub);
        EXPECT_TRUE(subEditedTl.Ok());
        EXPECT_EQ(ComputeTimelineAudioTopologyFingerprint(subEditedTl.value), plan.value.timelineFingerprint);
        auto okRes = ApplyPauseTightenToTimelineDetailed(subEditedTl.value, plan.value);
        EXPECT_TRUE(okRes.Ok());
        EXPECT_EQ(okRes.value.appliedCuts, 1u);
        EXPECT_TRUE(okRes.value.actualRemoved100ns > 1 * kSec);
    }

    // P3-1: Typewriter follows cue.words timestamps when present
    {
        SubtitleTrack tw{};
        tw.style.animation = SubtitleAnimationStyle::Typewriter;
        SubtitleCue c{};
        c.id = "sub-1";
        c.start100ns = 0;
        c.end100ns = 2 * kSec;
        c.primaryText = "HelloWorld";
        c.words = {
            {"Hello", 0, 500 * kMs, 1.0f},
            {"World", 1500 * kMs, 2000 * kMs, 1.0f}
        };
        tw.cues.push_back(c);
        const auto atMid = EvaluateSubtitleFrame(tw, 800 * kMs);
        EXPECT_EQ(atMid.primaryText, std::string("Hello"));
        const auto atEnd = EvaluateSubtitleFrame(tw, 1999 * kMs);
        EXPECT_EQ(atEnd.primaryText, std::string("HelloWorld"));
    }

    // P3-2: SnapTimelineSubtitleCueToSilence never expands cue when pause < breathPad
    {
        EditTimeline tl = MakePaperTimeline(5.0);
        SubtitleCue c{};
        c.start100ns = 1200 * kMs;
        c.end100ns = 2800 * kMs;
        c.primaryText = "不扩边测试";
        auto rAdd = AddTimelineSubtitleCue(tl, c);
        EXPECT_TRUE(rAdd.Ok());
        DetectedPause shortStartPause{};
        shortStartPause.id = "p1";
        shortStartPause.start100ns = 1000 * kMs;
        shortStartPause.end100ns = 1350 * kMs; // 350 ms < 1000 ms huge breathPad
        DetectedPause shortEndPause{};
        shortEndPause.id = "p2";
        shortEndPause.start100ns = 2650 * kMs;
        shortEndPause.end100ns = 3000 * kMs;
        auto snapped = SnapTimelineSubtitleCueToSilence(
            rAdd.value, rAdd.value.subtitles.cues[0].id, {shortStartPause, shortEndPause}, 1000 * kMs);
        EXPECT_TRUE(snapped.Ok());
        EXPECT_TRUE(snapped.value.subtitles.cues[0].start100ns >= 1200 * kMs);
        EXPECT_TRUE(snapped.value.subtitles.cues[0].end100ns <= 2800 * kMs);
    }

    // P3-3: Unit & abbreviation preservation ("5 mm", "er", "hm") while still filtering "um"/"uh"
    {
        size_t rm = 0;
        const std::string res = FilterSpeechFillersInText("Um, length is 5 mm and tolerance is 2 hm, uh, done.", &rm);
        EXPECT_EQ(rm, 2u);
        EXPECT_TRUE(res.find("5 mm") != std::string::npos);
        EXPECT_TRUE(res.find("2 hm") != std::string::npos);
        EXPECT_TRUE(res.find("Um") == std::string::npos);

        size_t wRm = 0;
        std::vector<SubtitleWordTiming> words = {
            {"um", 0, 100 * kMs, 1.0f},
            {"5", 100 * kMs, 200 * kMs, 1.0f},
            {"mm", 200 * kMs, 300 * kMs, 1.0f}
        };
        const auto fw = FilterSpeechFillerWords(words, &wRm);
        EXPECT_EQ(wRm, 1u);
        EXPECT_EQ(fw.size(), 2u);
        EXPECT_EQ(fw[1].text, std::string("mm"));
    }

    // P3-2 / P3-6: Locked subtitle cue refuses ALL edits & batch replacements/SRT merges until explicitly unlocked
    {
        EditTimeline tl = MakePaperTimeline(5.0);
        SubtitleCue c{};
        c.start100ns = 500 * kMs;
        c.end100ns = 2500 * kMs;
        c.primaryText = "锁定字幕保护测试，拒绝误删";
        c.locked = true;
        auto rAdd = AddTimelineSubtitleCue(tl, c);
        EXPECT_TRUE(rAdd.Ok());
        const std::string id = rAdd.value.subtitles.cues[0].id;
        EXPECT_FALSE(MoveOrTrimTimelineSubtitleCue(rAdd.value, id, 600 * kMs, 2400 * kMs).Ok());
        EXPECT_FALSE(SplitTimelineSubtitleCue(rAdd.value, id).Ok());
        EXPECT_FALSE(RemoveTimelineSubtitleCue(rAdd.value, id).Ok());
        EXPECT_FALSE(SnapTimelineSubtitleCueToSilence(rAdd.value, id, {}, 100 * kMs).Ok());

        // Cannot bypass lock in one UpdateTimelineSubtitleCue call by passing locked=false!
        SubtitleCue bypassAttempt = rAdd.value.subtitles.cues[0];
        bypassAttempt.locked = false;
        bypassAttempt.primaryText = "企图一次调用绕过锁定";
        EXPECT_FALSE(UpdateTimelineSubtitleCue(rAdd.value, bypassAttempt).Ok());

        // Batch ReplaceTimelineSubtitleCues & SRT import (replace + secondary merge) refuse when locked cues exist!
        EXPECT_FALSE(ReplaceTimelineSubtitleCues(rAdd.value, {}).Ok());
        {
            std::error_code ec;
            const std::filesystem::path srtTmp = std::filesystem::temp_directory_path(ec) /
                ("mortalsc_v13_lock_" + std::to_string(NowQpc100ns()) + ".srt");
            std::ofstream ofs(srtTmp, std::ios::binary | std::ios::trunc);
            ofs << "1\n00:00:00,500 --> 00:00:02,500\nSecondary override\n";
            ofs.close();
            EXPECT_FALSE(ImportSrtIntoTimeline(rAdd.value, PathToUtf8(srtTmp), SrtLanguageSlot::Bilingual).Ok());
            EXPECT_FALSE(ImportSrtIntoTimeline(rAdd.value, PathToUtf8(srtTmp), SrtLanguageSlot::Secondary).Ok());
            std::filesystem::remove(srtTmp, ec);
        }

        // Explicit SetTimelineSubtitleCueLocked(..., false) unlocks cleanly
        auto rUnlock = SetTimelineSubtitleCueLocked(rAdd.value, id, false);
        EXPECT_TRUE(rUnlock.Ok());
        EXPECT_FALSE(rUnlock.value.subtitles.cues[0].locked);
        EXPECT_TRUE(UpdateTimelineSubtitleCue(rUnlock.value, bypassAttempt).Ok());
        EXPECT_TRUE(RemoveTimelineSubtitleCue(rUnlock.value, id).Ok());
    }

    // P3-7: CheckTimelineAudioAvailableForAnalysis rejects audio-less packages and accepts valid WAV tracks
    {
        std::error_code ec;
        const std::filesystem::path tmpPkg = std::filesystem::temp_directory_path(ec) /
            ("mortalsc_v13_audioprobe_" + std::to_string(NowQpc100ns()) + ".mortalsc");
        std::filesystem::create_directories(tmpPkg / "tracks", ec);
        ProjectManifest pm{};
        pm.projectId = "probe-test";
        ProjectTrack screenTr{};
        screenTr.id = "screen";
        screenTr.type = ProjectTrackType::Screen;
        screenTr.path = "tracks/screen.mp4";
        screenTr.enabled = true;
        pm.tracks.push_back(screenTr);
        EXPECT_TRUE(SaveProjectManifest(PathToUtf8(tmpPkg), pm, true).Ok());

        EditTimeline tl = MakePaperTimeline(2.0);
        // No audio track -> fails pre-flight check!
        EXPECT_FALSE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(tmpPkg), tl, AudioExtractTrackScope::AutoPreferMic).Ok());
        EXPECT_FALSE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(tmpPkg), tl, AudioExtractTrackScope::MicrophoneOnly).Ok());

        // Add non-empty microphone.wav -> passes AutoPreferMic & MicrophoneOnly, still fails SystemAudioOnly
        ExtractedMonoAudio wavAudio = MakeSyntheticSpeechAudio(16000, 1.0, {{0.1, 0.9}});
        EXPECT_TRUE(WriteMonoFloatToPcm16Wav(wavAudio, PathToUtf8(tmpPkg / "tracks" / "microphone.wav")).Ok());
        ProjectTrack micTr{};
        micTr.id = "microphone";
        micTr.type = ProjectTrackType::Microphone;
        micTr.path = "tracks/microphone.wav";
        micTr.enabled = true;
        pm.tracks.push_back(micTr);
        EXPECT_TRUE(SaveProjectManifest(PathToUtf8(tmpPkg), pm, true).Ok());

        EXPECT_TRUE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(tmpPkg), tl, AudioExtractTrackScope::AutoPreferMic).Ok());
        EXPECT_TRUE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(tmpPkg), tl, AudioExtractTrackScope::MicrophoneOnly).Ok());
        EXPECT_FALSE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(tmpPkg), tl, AudioExtractTrackScope::SystemAudioOnly).Ok());
        std::filesystem::remove_all(tmpPkg, ec);
    }
}

// ---------------------------------------------------------------------------
// 9. CLI v0.13 Negative / Orphan / Conflict Validation Subprocess Tests (P1-1, P2-7, P2-8)
// ---------------------------------------------------------------------------
void TestCliV13NegativeAndOrphanValidation() {
    ++g_cases;

    wchar_t exePathBuf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, exePathBuf, MAX_PATH);
    EXPECT_TRUE(n > 0);
    const std::filesystem::path cliExe = std::filesystem::path(exePathBuf).parent_path() / L"mortalsc-cli.exe";
    EXPECT_TRUE(std::filesystem::exists(cliExe));
    if (!std::filesystem::exists(cliExe)) return;

    std::error_code ec;
    const std::filesystem::path workDir = std::filesystem::temp_directory_path(ec) /
        ("mortalsc_v13_cli_neg_" + std::to_string(NowQpc100ns()));
    std::filesystem::create_directories(workDir, ec);

    auto runCliExpectExit1 = [&](const std::wstring& argLine) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE hRead = nullptr, hWrite = nullptr;
        CreatePipe(&hRead, &hWrite, &sa, 0);
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hWrite;
        si.hStdError = hWrite;
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + cliExe.wstring() + L"\" " + argLine;
        const BOOL ok = CreateProcessW(
            cliExe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
            nullptr, workDir.c_str(), &si, &pi);
        CloseHandle(hWrite);
        EXPECT_TRUE(ok != FALSE);
        DWORD exitCode = 999;
        std::string output;
        if (ok) {
            constexpr size_t kMaxCaptureBytes = 64u * 1024u;
            const ULONGLONG deadlineMs = GetTickCount64() + 15000ULL;
            char buf[512];
            bool timedOut = false;
            for (;;) {
                DWORD avail = 0;
                while (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                    const DWORD toRead = std::min<DWORD>(static_cast<DWORD>(sizeof(buf)), avail);
                    DWORD readBytes = 0;
                    if (!ReadFile(hRead, buf, toRead, &readBytes, nullptr) || readBytes == 0) break;
                    if (output.size() < kMaxCaptureBytes) {
                        const size_t keep = std::min<size_t>(readBytes, kMaxCaptureBytes - output.size());
                        output.append(buf, keep);
                    }
                }
                const DWORD waitRes = WaitForSingleObject(pi.hProcess, 25);
                if (waitRes == WAIT_OBJECT_0) {
                    // Drain any remaining pipe data after process exit
                    while (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                        const DWORD toRead = std::min<DWORD>(static_cast<DWORD>(sizeof(buf)), avail);
                        DWORD readBytes = 0;
                        if (!ReadFile(hRead, buf, toRead, &readBytes, nullptr) || readBytes == 0) break;
                        if (output.size() < kMaxCaptureBytes) {
                            const size_t keep = std::min<size_t>(readBytes, kMaxCaptureBytes - output.size());
                            output.append(buf, keep);
                        }
                    }
                    break;
                }
                if (GetTickCount64() >= deadlineMs) {
                    timedOut = true;
                    TerminateProcess(pi.hProcess, 99);
                    WaitForSingleObject(pi.hProcess, 2000);
                    break;
                }
            }
            EXPECT_FALSE(timedOut);
            GetExitCodeProcess(pi.hProcess, &exitCode);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        CloseHandle(hRead);
        EXPECT_EQ(exitCode, 1u);
        EXPECT_FALSE(output.empty());
    };

    // P1-1: --audio-scope alone MUST exit 1 and NEVER trigger recording
    runCliExpectExit1(L"--audio-scope mic");
    runCliExpectExit1(L"--audio-scope bogus");

    // Orphan options & out-of-range values
    runCliExpectExit1(L"--pause-pad-frames 3");
    runCliExpectExit1(L"--pause-pad-frames 1");
    runCliExpectExit1(L"--pause-pad-frames 5");
    runCliExpectExit1(L"--sub-font-scale 1.0");
    runCliExpectExit1(L"--sub-font-scale 3.0");
    runCliExpectExit1(L"--sub-animation unknown");
    runCliExpectExit1(L"--srt-slot invalid");
    runCliExpectExit1(L"--srt-bom 1");
    runCliExpectExit1(L"--speech-channel api");

    // P2-7: Conflicting v0.13 commands & empty --timeline-subtitles & orphan --sub-primary
    runCliExpectExit1(L"--timeline-analyze-pauses a --timeline-tighten-pauses b");
    runCliExpectExit1(L"--speech-check-packs --timeline-transcribe a");
    runCliExpectExit1(L"--timeline-import-srt a b.srt --sub-bold 1");
    runCliExpectExit1(L"--timeline-import-srt a b.srt --srt-bom 1");
    runCliExpectExit1(L"--timeline-subtitles a");
    runCliExpectExit1(L"--timeline-subtitles a --sub-primary hello");
    runCliExpectExit1(L"--speech-check-packs --dry-run");

    // Cross-version mutual exclusion (v0.13 vs v0.11/v0.12/v0.8)
    runCliExpectExit1(L"--timeline-subtitles a --sub-bold 1 --timeline-visual a --visual-above-camera 1");
    runCliExpectExit1(L"--timeline-subtitles a --sub-bold 1 --timeline-audio a --audio-mic-mute 1");
    runCliExpectExit1(L"--timeline-analyze-pauses a --export-audio-m4a a out.m4a");
    runCliExpectExit1(L"--timeline-export-srt a out.srt --sound-synth-render s.wav --synth-kind click");
    runCliExpectExit1(L"--timeline-tighten-pauses a --timeline-info a");

    // Verify ZERO files (no accidental recordings) were created in workDir
    size_t entries = 0;
    for (const auto& entry : std::filesystem::directory_iterator(workDir, ec)) {
        (void)entry;
        ++entries;
    }
    EXPECT_EQ(entries, 0u);

    std::filesystem::remove_all(workDir, ec);
}

// ---------------------------------------------------------------------------
// 10. v0.11 AudioMixEngine + v0.12 Visual + v0.13 Cross-Integration
// ---------------------------------------------------------------------------
void TestV011AudioMixAndCrossVersionIntegration() {
    ++g_cases;

    // Default provider is now V011MixTimelineAudioSource
    auto defProvider = GetDefaultTranscriptAudioSource();
    EXPECT_TRUE(defProvider != nullptr);
    if (defProvider) {
        EXPECT_EQ(defProvider->ProviderName(), std::string("v011-audio-mix-engine"));
    }

    std::error_code ec;
    const std::filesystem::path root = std::filesystem::temp_directory_path(ec) /
        ("mortalsc_v13_v11mix_" + std::to_string(NowQpc100ns()));
    const std::filesystem::path pkg = root / L"mix_demo.mortalsc";
    std::filesystem::create_directories(pkg / L"tracks", ec);
    std::filesystem::create_directories(pkg / L"audio", ec);

    // Build a 2.0 s screen video (silent; no mic/system WAV in manifest)
    mortalsc_test::SynthMp4Spec spec{};
    spec.width = 160;
    spec.height = 90;
    spec.fps = 30;
    spec.frameCount = 60;
    spec.lumaCoded = false;
    spec.flatLuma = 48;
    std::string mp4Err;
    const bool mp4Ok = mortalsc_test::CreateSynthMp4(pkg / L"tracks" / L"screen.mp4", spec, &mp4Err);
    EXPECT_TRUE(mp4Ok);
    if (!mp4Ok) {
        std::filesystem::remove_all(root, ec);
        return;
    }

    ProjectManifest mf{};
    mf.schemaVersion = 1;
    mf.projectId = "v13-v11mix";
    mf.name = "V13Mix";
    mf.durationSec = 2.0;
    ProjectTrack st{};
    st.id = "screen";
    st.type = ProjectTrackType::Screen;
    st.path = "tracks/screen.mp4";
    st.codec = "h264";
    st.width = 160;
    st.height = 90;
    st.fps = 30;
    mf.tracks.push_back(st);
    EXPECT_TRUE(SaveProjectManifest(PathToUtf8(pkg), mf, true).Ok());

    // Create a punched-in v0.11 voiceover WAV: [0.0..0.55) 440Hz tone, [0.55..1.25) silence (700ms), [1.25..1.90) 660Hz tone
    const std::filesystem::path voWav = pkg / L"audio" / L"vo_1.wav";
    {
        ExtractedMonoAudio vo{};
        vo.sampleRate = 16000;
        vo.samples.assign(32000, 0.0f);
        vo.duration100ns = 2 * kSec;
        for (size_t i = 0; i < vo.samples.size(); ++i) {
            const double t = static_cast<double>(i) / 16000.0;
            if (t < 0.55) {
                vo.samples[i] = static_cast<float>(0.35 * std::sin(2.0 * 3.14159265358979 * 440.0 * t));
            } else if (t >= 1.25 && t < 1.90) {
                vo.samples[i] = static_cast<float>(0.35 * std::sin(2.0 * 3.14159265358979 * 660.0 * t));
            }
        }
        EXPECT_TRUE(WriteMonoFloatToPcm16Wav(vo, PathToUtf8(voWav)).Ok());
    }

    EditTimeline tl = BuildLegacyTimelineFromManifest(mf);

    // Attach v0.11 voiceover clip + EBU R128 loudness normalization + v0.12 blur + v0.13 subtitle cue
    AudioFileSource voSrc{};
    voSrc.id = "asrc-1";
    voSrc.path = "audio/vo_1.wav";
    voSrc.displayName = "旁白";
    voSrc.duration100ns = 2 * kSec;
    voSrc.sampleRate = 16000;
    voSrc.channels = 1;
    tl.audio.sources.push_back(voSrc);

    AudioClip voClip{};
    voClip.id = "aclip-1";
    voClip.kind = AudioClipKind::Voiceover;
    voClip.sourceId = "asrc-1";
    voClip.lane = 0;
    voClip.start100ns = 0;
    voClip.sourceIn100ns = 0;
    voClip.sourceOut100ns = 2 * kSec;
    voClip.speed = 1.0;
    voClip.duration100ns = 2 * kSec;
    tl.audio.clips.push_back(voClip);
    tl.audio.loudness.enabled = true;
    tl.audio.loudness.targetLufs = -16.0;

    BlurRegionClip br{};
    br.id = "blur-1";
    br.start100ns = 200 * kMs;
    br.duration100ns = 800 * kMs;
    br.rect = NormalizedRect2D{0.1, 0.1, 0.3, 0.3};
    tl.visual.blurRegions.push_back(br);

    // Also create a real v0.12 B-Roll MP4 (880 Hz stereo AAC tone, 2 s) routed through
    // PackageAudioBusSource's system bus so scope isolation (mic vs system vs mixed)
    // and system.muted pre-flight checks are verified end-to-end.
    const std::filesystem::path brollMp4 = root / L"broll_880.mp4";
    {
        mortalsc_test::SynthMp4Spec bspec{};
        bspec.width = 160;
        bspec.height = 90;
        bspec.fps = 30;
        bspec.frameCount = 60;
        bspec.lumaCoded = false;
        bspec.flatLuma = 100;
        bspec.toneHz = 880.0;
        bspec.toneAmplitude = 0.35;
        EXPECT_TRUE(mortalsc_test::CreateSynthMp4(brollMp4, bspec));
    }

    EditMediaSource brollSrc{};
    brollSrc.id = "src-broll";
    brollSrc.kind = EditSourceKind::External;
    brollSrc.path = PathToUtf8(brollMp4);
    brollSrc.external = true;
    brollSrc.displayName = "B-Roll";
    brollSrc.width = 160;
    brollSrc.height = 90;
    brollSrc.fps = 30.0;
    brollSrc.duration100ns = 2 * kSec;
    brollSrc.hasAudio = true;
    brollSrc.videoCodec = "h264";
    brollSrc.audioCodec = "aac";
    tl.sources.push_back(brollSrc);

    OverlayVideoClip brollOv{};
    brollOv.id = "ovl-broll";
    brollOv.sourceId = "src-broll";
    brollOv.start100ns = 0;
    brollOv.duration100ns = 2 * kSec;
    brollOv.sourceIn100ns = 0;
    brollOv.speed = 1.0;
    brollOv.volume = 0.8;
    brollOv.rect = NormalizedRect2D{0.55, 0.55, 0.3, 0.3};
    tl.visual.overlays.push_back(brollOv);

    SubtitleCue cue{};
    cue.id = "sub-1";
    cue.start100ns = 100 * kMs;
    cue.end100ns = 1800 * kMs;
    cue.primaryText = "整合测试字幕";
    cue.secondaryText = "Integrated subtitle";
    tl.subtitles.cues.push_back(cue);

    auto normRes = NormalizeEditTimeline(tl);
    EXPECT_TRUE(normRes.Ok());
    tl = normRes.value;
    EXPECT_EQ(tl.schemaVersion, kCurrentEditTimelineSchemaVersion);
    EXPECT_TRUE(SaveEditTimeline(PathToUtf8(pkg), tl).Ok());

    auto windowRms = [](const ExtractedMonoAudio& a, double startSec, double endSec) -> double {
        const size_t i0 = std::min<size_t>(a.samples.size(), static_cast<size_t>(std::max(0.0, startSec) * a.sampleRate));
        const size_t i1 = std::min<size_t>(a.samples.size(), static_cast<size_t>(std::max(0.0, endSec) * a.sampleRate));
        if (i1 <= i0) return 0.0;
        double sumSq = 0.0;
        for (size_t i = i0; i < i1; ++i) sumSq += static_cast<double>(a.samples[i]) * static_cast<double>(a.samples[i]);
        return std::sqrt(sumSq / static_cast<double>(i1 - i0));
    };

    // Pre-flight audio availability check accepts voiceover (mic) and B-Roll (system) scopes
    EXPECT_TRUE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), tl, AudioExtractTrackScope::AutoPreferMic).Ok());
    EXPECT_TRUE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), tl, AudioExtractTrackScope::MicrophoneOnly).Ok());
    EXPECT_TRUE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), tl, AudioExtractTrackScope::SystemAudioOnly).Ok());
    EXPECT_TRUE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), tl, AudioExtractTrackScope::MixedTimeline).Ok());

    // Extract through default V011MixTimelineAudioSource: AutoPreferMic prefers voiceover and mutes B-Roll
    AudioExtractRequest req{};
    req.packageDirUtf8 = PathToUtf8(pkg);
    req.timeline = &tl;
    req.targetSampleRate = 16000;
    req.scope = AudioExtractTrackScope::AutoPreferMic;
    auto extracted = ExtractTimelineAudioForAnalysis(req);
    EXPECT_TRUE(extracted.Ok());
    if (extracted.Ok()) {
        EXPECT_TRUE(extracted.value.usedV011MixOutput);
        EXPECT_EQ(extracted.value.sampleRate, 16000u);
        EXPECT_TRUE(extracted.value.samples.size() >= 31000u);
        EXPECT_TRUE(windowRms(extracted.value, 0.05, 0.45) > 0.05);
        EXPECT_TRUE(windowRms(extracted.value, 0.65, 1.15) < 0.01); // B-Roll excluded in AutoPreferMic
    }

    // MicrophoneOnly scope isolates voiceover (keeps the [0.55..1.25) gap silent)
    req.scope = AudioExtractTrackScope::MicrophoneOnly;
    auto micOnly = ExtractTimelineAudioForAnalysis(req);
    EXPECT_TRUE(micOnly.Ok());
    if (micOnly.Ok()) {
        EXPECT_TRUE(micOnly.value.usedV011MixOutput);
        EXPECT_TRUE(windowRms(micOnly.value, 0.05, 0.45) > 0.05);
        EXPECT_TRUE(windowRms(micOnly.value, 0.65, 1.15) < 0.01);
    }

    // SystemAudioOnly scope routes v0.12 B-Roll 880 Hz audio through PackageAudioBusSource system bus
    req.scope = AudioExtractTrackScope::SystemAudioOnly;
    auto sysOnly = ExtractTimelineAudioForAnalysis(req);
    EXPECT_TRUE(sysOnly.Ok());
    if (sysOnly.Ok()) {
        EXPECT_TRUE(sysOnly.value.usedV011MixOutput);
        EXPECT_TRUE(windowRms(sysOnly.value, 0.65, 1.15) > 0.03); // B-Roll present during voiceover gap
    }

    // MixedTimeline scope combines both voiceover and B-Roll
    req.scope = AudioExtractTrackScope::MixedTimeline;
    auto mixedRes = ExtractTimelineAudioForAnalysis(req);
    EXPECT_TRUE(mixedRes.Ok());
    if (mixedRes.Ok()) {
        EXPECT_TRUE(mixedRes.value.usedV011MixOutput);
        EXPECT_TRUE(windowRms(mixedRes.value, 0.05, 0.45) > 0.05);
        EXPECT_TRUE(windowRms(mixedRes.value, 0.65, 1.15) > 0.03);
    }

    // Muted bus pre-flight check (P3-3): muting system bus rejects SystemAudioOnly pre-flight & renders silence
    {
        EditTimeline mutedSys = tl;
        mutedSys.audio.system.muted = true;
        auto chk = CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), mutedSys, AudioExtractTrackScope::SystemAudioOnly);
        EXPECT_TRUE(!chk.Ok());
        EXPECT_TRUE(chk.message.find("静音") != std::string::npos);

        AudioExtractRequest mreq = req;
        mreq.timeline = &mutedSys;
        mreq.scope = AudioExtractTrackScope::SystemAudioOnly;
        auto mext = ExtractTimelineAudioForAnalysis(mreq);
        EXPECT_TRUE(mext.Ok());
        if (mext.Ok()) {
            EXPECT_TRUE(windowRms(mext.value, 0.65, 1.15) < 0.005);
        }
    }
    // Muted recorded microphone bus pre-flight check (P3-3)
    {
        const std::filesystem::path micWav = pkg / L"audio" / L"mic_rec.wav";
        ExtractedMonoAudio tone{};
        tone.sampleRate = 16000;
        tone.samples.assign(16000, 0.25f);
        tone.duration100ns = kSec;
        EXPECT_TRUE(WriteMonoFloatToPcm16Wav(tone, PathToUtf8(micWav)).Ok());

        ProjectManifest mfMic = mf;
        ProjectTrack mt{};
        mt.id = "mic";
        mt.type = ProjectTrackType::Microphone;
        mt.path = "audio/mic_rec.wav";
        mt.enabled = true;
        mfMic.tracks.push_back(mt);
        EXPECT_TRUE(SaveProjectManifest(PathToUtf8(pkg), mfMic, true).Ok());

        EditTimeline tlNoVo = tl;
        tlNoVo.audio.clips.clear();
        tlNoVo.audio.microphone.muted = false;
        EXPECT_TRUE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), tlNoVo, AudioExtractTrackScope::MicrophoneOnly).Ok());
        tlNoVo.audio.microphone.muted = true;
        auto chkMic = CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), tlNoVo, AudioExtractTrackScope::MicrophoneOnly);
        EXPECT_TRUE(!chkMic.Ok());
        EXPECT_TRUE(chkMic.message.find("静音") != std::string::npos);

        // Restore original manifest without mic track for subsequent assertions
        EXPECT_TRUE(SaveProjectManifest(PathToUtf8(pkg), mf, true).Ok());
    }

    // Cancellation of the chunked V011MixTimelineAudioSource extraction. The 2.0 s
    // timeline renders as two 48000-frame chunks; the optional chunkHook observes
    // both chunk boundaries deterministically and raises the flag at a chosen one.
    {
        // Entry early exit: the flag is already set, no chunk is ever touched.
        std::atomic<bool> cancelFlag{ true };
        int hookCalls = 0;
        AudioExtractRequest creq = req;
        creq.scope = AudioExtractTrackScope::MixedTimeline;
        creq.cancelFlag = &cancelFlag;
        creq.chunkHook = [&hookCalls](AudioExtractChunkPhase, int64_t, int64_t) { ++hookCalls; };
        auto cres = ExtractTimelineAudioForAnalysis(creq);
        EXPECT_TRUE(!cres.Ok());
        EXPECT_EQ(cres.error.code, ErrorCode::Cancelled);
        EXPECT_EQ(hookCalls, 0);
        EXPECT_TRUE(cres.value.samples.empty());   // no half-finished buffer leaks out

        // Progress semantics without cancellation: Before/AfterRender per chunk,
        // 48000 then 96000 of 96000 frames, and a complete result.
        cancelFlag.store(false);
        std::vector<std::pair<AudioExtractChunkPhase, int64_t>> phases;
        AudioExtractRequest preq = creq;
        preq.chunkHook = [&phases](AudioExtractChunkPhase ph, int64_t rendered, int64_t total) {
            EXPECT_EQ(total, 96000);
            phases.emplace_back(ph, rendered);
        };
        auto pres = ExtractTimelineAudioForAnalysis(preq);
        EXPECT_TRUE(pres.Ok());
        EXPECT_TRUE(phases.size() == 4u);   // 2 chunks x (Before, After)
        if (phases.size() == 4u) {
            EXPECT_TRUE(phases[0].first == AudioExtractChunkPhase::BeforeRender && phases[0].second == 0);
            EXPECT_TRUE(phases[1].first == AudioExtractChunkPhase::AfterRender && phases[1].second == 48000);
            EXPECT_TRUE(phases[2].first == AudioExtractChunkPhase::BeforeRender && phases[2].second == 48000);
            EXPECT_TRUE(phases[3].first == AudioExtractChunkPhase::AfterRender && phases[3].second == 96000);
        }
        if (pres.Ok()) {
            EXPECT_TRUE(pres.value.samples.size() >= 31000u);
            EXPECT_TRUE(windowRms(pres.value, 0.05, 0.45) > 0.05);
        }

        // Cancel between the chunks: the flag is raised after chunk 1 was rendered
        // and resampled, so the between-chunks check of chunk 2 returns Cancelled
        // before Render() is called again.
        {
            std::atomic<bool> flag{ false };
            int before = 0, after = 0;
            AudioExtractRequest r = creq;
            r.cancelFlag = &flag;
            r.chunkHook = [&](AudioExtractChunkPhase ph, int64_t rendered, int64_t) {
                if (ph == AudioExtractChunkPhase::AfterRender) { ++after; if (rendered >= 48000) flag.store(true); }
                else ++before;
            };
            auto res = ExtractTimelineAudioForAnalysis(r);
            EXPECT_TRUE(!res.Ok());
            EXPECT_EQ(res.error.code, ErrorCode::Cancelled);
            EXPECT_TRUE(res.error.message.find("取消") != std::string::npos);
            EXPECT_EQ(before, 1);
            EXPECT_EQ(after, 1);
            EXPECT_TRUE(res.value.samples.empty());
        }

        // Cancel inside Render(): the flag is raised right before chunk 2 is handed
        // to AudioMixEngine::Render, which aborts on its first hop (Render -> false
        // maps to Cancelled); chunk 2 is never resampled.
        {
            std::atomic<bool> flag{ false };
            int before = 0, after = 0;
            AudioExtractRequest r = creq;
            r.cancelFlag = &flag;
            r.chunkHook = [&](AudioExtractChunkPhase ph, int64_t rendered, int64_t) {
                if (ph == AudioExtractChunkPhase::BeforeRender) { ++before; if (rendered >= 48000) flag.store(true); }
                else ++after;
            };
            auto res = ExtractTimelineAudioForAnalysis(r);
            EXPECT_TRUE(!res.Ok());
            EXPECT_EQ(res.error.code, ErrorCode::Cancelled);
            EXPECT_EQ(before, 2);
            EXPECT_EQ(after, 1);
            EXPECT_TRUE(res.value.samples.empty());
        }

        // A cancelled pass leaves nothing behind: the same request renders
        // completely once the flag is cleared again.
        AudioExtractRequest cleanReq = creq;
        cleanReq.cancelFlag = &cancelFlag;   // stored false above
        cleanReq.chunkHook = nullptr;
        auto cleanRes = ExtractTimelineAudioForAnalysis(cleanReq);
        EXPECT_TRUE(cleanRes.Ok());
        if (cleanRes.Ok()) {
            EXPECT_TRUE(cleanRes.value.samples.size() >= 31000u);
            EXPECT_TRUE(windowRms(cleanRes.value, 0.05, 0.45) > 0.05);
            EXPECT_TRUE(windowRms(cleanRes.value, 1.65, 1.95) > 0.03);
        }
    }

    // Pre-flight diagnosis (P3-D): a project whose only audio is a media clip
    // (non-screen source, routed through the system bus) is reported as muted for
    // the system scope when that bus is muted, not as "no usable track"; the same
    // timeline unmuted passes, and the microphone scope keeps the generic message.
    {
        EditTimeline mediaOnly = tl;
        mediaOnly.audio.clips.clear();
        mediaOnly.visual.overlays.clear();
        EditMediaSource mediaSrc{};
        mediaSrc.id = "src-media";
        mediaSrc.kind = EditSourceKind::External;
        mediaSrc.path = PathToUtf8(brollMp4);   // an existing media file with audio
        mediaSrc.external = true;
        mediaSrc.displayName = "Media";
        mediaSrc.width = 160;
        mediaSrc.height = 90;
        mediaSrc.fps = 30.0;
        mediaSrc.duration100ns = 2 * kSec;
        mediaSrc.hasAudio = true;
        mediaOnly.sources.push_back(mediaSrc);
        EditClip mc = mediaOnly.clips.front();
        mc.id = "clip-media";
        mc.sourceId = "src-media";
        mc.kind = EditClipKind::Media;
        mediaOnly.clips.push_back(mc);
        mediaOnly.audio.system.muted = true;

        auto sysChk = CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), mediaOnly, AudioExtractTrackScope::SystemAudioOnly);
        EXPECT_TRUE(!sysChk.Ok());
        EXPECT_TRUE(sysChk.message.find("静音") != std::string::npos);
        EXPECT_TRUE(sysChk.message.find("没有可用的非空音频轨") == std::string::npos);
        auto mixChk = CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), mediaOnly, AudioExtractTrackScope::MixedTimeline);
        EXPECT_TRUE(!mixChk.Ok());
        EXPECT_TRUE(mixChk.message.find("静音") != std::string::npos);
        auto micChk = CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), mediaOnly, AudioExtractTrackScope::MicrophoneOnly);
        EXPECT_TRUE(!micChk.Ok());
        EXPECT_TRUE(micChk.message.find("没有可用的非空音频轨") != std::string::npos);

        mediaOnly.audio.system.muted = false;
        EXPECT_TRUE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), mediaOnly, AudioExtractTrackScope::SystemAudioOnly).Ok());
        EXPECT_TRUE(CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), mediaOnly, AudioExtractTrackScope::MixedTimeline).Ok());

        // A missing media file is not an audio source at all: the generic message stays.
        mediaOnly.audio.system.muted = true;
        mediaOnly.sources.back().path = PathToUtf8(root / L"missing_media.mp4");
        auto goneChk = CheckTimelineAudioAvailableForAnalysis(PathToUtf8(pkg), mediaOnly, AudioExtractTrackScope::SystemAudioOnly);
        EXPECT_TRUE(!goneChk.Ok());
        EXPECT_TRUE(goneChk.message.find("没有可用的非空音频轨") != std::string::npos);
    }

    // Acoustic pause analysis over the v0.11 voiceover mix detects the 700 ms silent gap
    AcousticPauseConfig pcfg{};
    pcfg.minPauseDurationMs = 350;
    pcfg.maxTransientNoiseMs = 20;
    pcfg.keepFramesPerSide = 3;
    auto report = AnalyzeTimelineAcousticPauses(PathToUtf8(pkg), tl, AudioExtractTrackScope::AutoPreferMic, pcfg);
    EXPECT_TRUE(report.Ok());
    if (report.Ok()) {
        EXPECT_TRUE(report.value.pauses.size() >= 1u);
        bool foundMidPause = false;
        for (const auto& p : report.value.pauses) {
            if (p.start100ns >= 450 * kMs && p.end100ns <= 1350 * kMs && p.duration100ns >= 500 * kMs) {
                foundMidPause = true;
            }
        }
        EXPECT_TRUE(foundMidPause);
    }

    // TIMELINE_INFO reports audio + visual + subtitle fields together on the current schema
    wchar_t exeBuf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    const std::filesystem::path cliExe = std::filesystem::path(exeBuf).parent_path() / L"mortalsc-cli.exe";
    if (std::filesystem::is_regular_file(cliExe, ec)) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE hRead = nullptr, hWrite = nullptr;
        CreatePipe(&hRead, &hWrite, &sa, 0);
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hWrite;
        si.hStdError = hWrite;
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + cliExe.wstring() + L"\" --timeline-info \"" + pkg.wstring() + L"\"";
        const BOOL ok = CreateProcessW(cliExe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                       nullptr, root.c_str(), &si, &pi);
        CloseHandle(hWrite);
        std::string infoOut;
        DWORD exitCode = 999;
        if (ok) {
            char buf[512];
            DWORD readBytes = 0;
            while (ReadFile(hRead, buf, sizeof(buf), &readBytes, nullptr) && readBytes > 0) {
                infoOut.append(buf, readBytes);
            }
            WaitForSingleObject(pi.hProcess, 10000);
            GetExitCodeProcess(pi.hProcess, &exitCode);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        CloseHandle(hRead);
        EXPECT_EQ(exitCode, 0u);
        EXPECT_TRUE(infoOut.find("audioActive=1") != std::string::npos);
        EXPECT_TRUE(infoOut.find("visualActive=1") != std::string::npos);
        EXPECT_TRUE(infoOut.find("subtitleCues=1") != std::string::npos);
        EXPECT_TRUE(infoOut.find("subtitleEnabled=1") != std::string::npos);
        EXPECT_TRUE(infoOut.find("subtitleActive=1") != std::string::npos);
    }

    std::filesystem::remove_all(root, ec);
}

} // namespace

int main() {
    TestAcousticPauseDetectionAndTightening();
    TestSrtRoundTripAndValidation();
    TestSubtitleDiagnosticsAnimationsAndSnapping();
    TestFillerFilteringAndSpeechRecognition();
    TestTimelineSchemaPersistenceAndRippleRemap();
    TestCompositorRenderingAndPreviewExportParity();
    TestSecurityDpapiUrlAndRedaction();
    TestReviewRegressionsSrtSplitPauseClampLocked();
    TestCliV13NegativeAndOrphanValidation();
    TestV011AudioMixAndCrossVersionIntegration();

    std::cout << "=== MortalSC v0.13 Subtitle & Acoustic Unit Tests ===\n";
    std::cout << "Cases: " << g_cases << " | Passed: " << g_passed << " | Failed: " << g_failed << "\n";
    return g_failed == 0 ? 0 : 1;
}
