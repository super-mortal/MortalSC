#pragma once

#include "mortalsc/edit_timeline.h"
#include "mortalsc/subtitle_track.h"
#include "mortalsc/transcript_audio_source.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.13 Compliant Tiered Speech Recognition & Filler Filtering
//
// Licensing & Privacy compliance:
//   - Channel 1 (WindowsOffline): Uses ONLY Windows built-in speech runtime
//     (Windows.Media.SpeechRecognition language pack detection + Windows SAPI
//     offline in-proc recognizer with user-installed Windows language packs).
//     NEVER bundles third-party ASR model binaries or weights.
//     When a requested language pack is absent, guides the user to Windows
//     Settings (ms-settings:speech).
//   - Channel 2 (ExternalCompatibleApi): Optional user-configured compatible
//     audio transcription API (e.g. /v1/audio/transcriptions returning
//     verbose_json word/segment timestamps). Endpoint URL and API key are
//     persisted ONLY in local %USERPROFILE%\.mortalsc\config.json and are
//     never written to the repository, project packages, or logs.
// ---------------------------------------------------------------------------

enum class SpeechRecognitionChannel {
    WindowsOffline = 0,
    ExternalCompatibleApi = 1
};

const char* ToString(SpeechRecognitionChannel channel) noexcept;
bool ParseSpeechRecognitionChannel(const std::string& text, SpeechRecognitionChannel& out) noexcept;

struct SpeechApiConfig {
    bool enabled = false;
    std::string endpointUrl; // e.g. https://api.example.com/v1/audio/transcriptions or http://127.0.0.1:8000/v1/audio/transcriptions
    std::string apiKey;      // Stored ONLY in local user config, never logged or saved in project files
    std::string model = "whisper-1";
    uint32_t timeoutSeconds = 120;
};

struct SpeechLanguagePackInfo {
    std::string languageTag;  // e.g. "zh-CN", "en-US"
    std::string displayName;
    bool winRtAvailable = false;
    bool sapiOfflineAvailable = false;
};

struct WindowsSpeechPackReport {
    bool winRtRuntimeAvailable = false;
    bool sapiRuntimeAvailable = false;
    std::string systemLanguageTag;
    std::vector<SpeechLanguagePackInfo> installedPacks;
    std::string settingsUri = "ms-settings:speech";
};

struct SpeechTranscribeOptions {
    SpeechRecognitionChannel channel = SpeechRecognitionChannel::WindowsOffline;
    std::string languageTag = "zh-CN";
    bool filterFillers = true;
    AudioExtractTrackScope audioScope = AudioExtractTrackScope::AutoPreferMic;
    SpeechApiConfig apiConfig{};
    // Cue segmentation targets
    size_t maxVisualUnitsPerCue = 34;     // ~17 CJK chars or 34 Latin chars
    int64_t splitPauseGap100ns = 450LL * 10'000LL; // 450 ms pause splits into next cue
};

struct RawTranscriptSegment {
    int64_t start100ns = 0;
    int64_t end100ns = 0;
    std::string text;
    std::vector<SubtitleWordTiming> words;
};

struct SpeechTranscribeResult {
    bool success = false;
    bool missingLanguagePack = false;
    std::string settingsUri = "ms-settings:speech";
    SpeechRecognitionChannel channelUsed = SpeechRecognitionChannel::WindowsOffline;
    std::string languageTag;
    bool usedV011AudioMix = false;
    size_t removedFillerCount = 0;
    std::vector<SubtitleCue> cues;
    std::vector<std::string> warnings;
    ErrorInfo error{};
};

// Injectable backend interface for deterministic offline testing.
class ISpeechTranscriptionBackend {
public:
    virtual ~ISpeechTranscriptionBackend() = default;
    virtual Result<std::vector<RawTranscriptSegment>> TranscribeWavFile(
        const std::string& wavPathUtf8,
        const SpeechTranscribeOptions& options,
        const std::atomic<bool>* cancelFlag) = 0;
};

// ---------------------------------------------------------------------------
// Privacy & config helpers
// ---------------------------------------------------------------------------

// Redacts an API secret for safe logging / CLI display (never emits raw secret).
std::string RedactSecretForLog(const std::string& secret);

// Scrubs any occurrence of `secret` from `text` (replaces with RedactSecretForLog(secret)).
std::string RedactSecretsInText(const std::string& text, const std::string& secret);

// Returns scheme://host[:port] without userinfo/query/fragments for safe UI display & logging.
std::string SanitizeEndpointForDisplay(const std::string& endpointUrl);

// Validates user-configured external API settings via WinHttpCrackUrl
// (requires https:// or exact loopback http://localhost|127.0.0.1|[::1]; rejects userinfo & host spoofing).
ErrorInfo ValidateSpeechApiConfig(const SpeechApiConfig& config);

// ---------------------------------------------------------------------------
// Filler filtering & real-speech / numeric-version preservation
// ---------------------------------------------------------------------------

// True when `token` (ignoring leading/trailing punctuation/spaces) is a pure
// meaningless filler interjection (e.g., "嗯", "啊", "呃", "um", "uh", "er").
// Returns false for real words ("金额", "summary", "error") and all numeric /
// version strings ("v0.13.0", "1080p", "4K", "3.14", "H.264").
bool IsPureFillerToken(const std::string& token) noexcept;

// Filters pure filler words from word-level timings; preserves real speech and versions.
std::vector<SubtitleWordTiming> FilterSpeechFillerWords(
    const std::vector<SubtitleWordTiming>& words,
    size_t* outRemovedCount = nullptr);

// Filters standalone filler tokens from a sentence/phrase while preserving
// punctuation, real speech, and numeric/version tokens.
std::string FilterSpeechFillersInText(
    const std::string& text,
    size_t* outRemovedCount = nullptr);

// Groups raw transcript segments/words into balanced, non-overlapping SubtitleCues.
std::vector<SubtitleCue> BuildSubtitleCuesFromTranscript(
    const std::vector<RawTranscriptSegment>& segments,
    const SpeechTranscribeOptions& options,
    size_t* outRemovedFillerCount = nullptr);

// ---------------------------------------------------------------------------
// Windows offline speech language packs
// ---------------------------------------------------------------------------

WindowsSpeechPackReport ProbeWindowsSpeechLanguagePacks();
bool HasWindowsSpeechLanguagePack(
    const WindowsSpeechPackReport& report,
    const std::string& requestedLanguageTag,
    bool requireSapiOffline = false);

// Opens Windows Speech Settings (ms-settings:speech) so the user can install
// missing offline language packs.
bool OpenWindowsSpeechLanguageSettings();

// ---------------------------------------------------------------------------
// Compatible HTTP API response parser (pure function, deterministic & testable)
// ---------------------------------------------------------------------------

Result<std::vector<RawTranscriptSegment>> ParseTranscriptionApiResponseJson(
    const std::string& jsonText);

// ---------------------------------------------------------------------------
// Transcription entry points
// ---------------------------------------------------------------------------

Result<std::vector<RawTranscriptSegment>> TranscribeWavWithWindowsOfflineSpeech(
    const std::string& wavPathUtf8,
    const std::string& languageTag,
    bool* outMissingLanguagePack = nullptr,
    const std::atomic<bool>* cancelFlag = nullptr);

Result<std::vector<RawTranscriptSegment>> TranscribeWavWithCompatibleApi(
    const std::string& wavPathUtf8,
    const SpeechApiConfig& apiConfig,
    const std::string& languageTag,
    const std::atomic<bool>* cancelFlag = nullptr);

// End-to-end timeline transcription: extracts audio via ITranscriptAudioSource
// (Phase 1 legacy default or v0.11 hook), runs selected recognition channel
// (or optional test backend), filters fillers, and builds SubtitleCues.
SpeechTranscribeResult TranscribeTimelineToSubtitles(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const SpeechTranscribeOptions& options = {},
    ITranscriptAudioSource* customAudioSource = nullptr,
    ISpeechTranscriptionBackend* customBackend = nullptr,
    const std::atomic<bool>* cancelFlag = nullptr);

} // namespace mortalsc
