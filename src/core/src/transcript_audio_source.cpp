#include "mortalsc/transcript_audio_source.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/audio_mix_engine.h"
#include "mortalsc/project.h"
#include "mortalsc/recording_events.h"
#include "mortalsc/timeline.h"
#include "mortalsc/wav_writer.h"
#include "mf_scope.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr int64_t kHnsPerSec = 10'000'000LL;
constexpr uint32_t kMinExtractSampleRate = 8000;
constexpr uint32_t kMaxExtractSampleRate = 96000;

std::mutex g_audioSourceMutex;
std::shared_ptr<ITranscriptAudioSource> g_defaultAudioSource;

std::string LowerAscii(std::string s) {
    for (auto& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

// Linear-interpolated resampler from mono float32 at inRate to outRate.
std::vector<float> ResampleMonoLinear(
    const std::vector<float>& inSamples,
    uint32_t inRate,
    uint32_t outRate)
{
    if (inSamples.empty() || inRate == 0 || outRate == 0) return {};
    if (inRate == outRate) return inSamples;
    const double ratio = static_cast<double>(outRate) / static_cast<double>(inRate);
    const size_t outCount = static_cast<size_t>(std::max<int64_t>(
        1, static_cast<int64_t>(std::llround(static_cast<double>(inSamples.size()) * ratio))));
    std::vector<float> out(outCount, 0.0f);
    const double invRatio = static_cast<double>(inRate) / static_cast<double>(outRate);
    const size_t lastIdx = inSamples.size() - 1;
    for (size_t i = 0; i < outCount; ++i) {
        const double pos = static_cast<double>(i) * invRatio;
        const size_t i0 = static_cast<size_t>(pos);
        if (i0 >= lastIdx) {
            out[i] = inSamples[lastIdx];
        } else {
            const double frac = pos - static_cast<double>(i0);
            out[i] = static_cast<float>(
                static_cast<double>(inSamples[i0]) * (1.0 - frac) +
                static_cast<double>(inSamples[i0 + 1]) * frac);
        }
    }
    return out;
}

// Reads a WAV file into mono float32 samples at its native sample rate.
struct LoadedMonoTrack {
    uint32_t sampleRate = 0;
    std::vector<float> samples;
    TrackClockModel clock{};
    std::string label;

    float SampleAtSourceSec(double sourceSec) const noexcept {
        if (samples.empty() || sampleRate == 0) return 0.0f;
        const int64_t ref100ns = static_cast<int64_t>(std::llround(sourceSec * static_cast<double>(kHnsPerSec)));
        const double track100ns = static_cast<double>(ref100ns - clock.offset100ns) /
            ((std::isfinite(clock.sourceTimeScale) && clock.sourceTimeScale > 0.0) ? clock.sourceTimeScale : 1.0);
        const double pos = (track100ns / static_cast<double>(kHnsPerSec)) * static_cast<double>(sampleRate);
        if (!(pos >= 0.0) || pos >= static_cast<double>(samples.size())) return 0.0f;
        const size_t i0 = static_cast<size_t>(pos);
        const size_t i1 = (i0 + 1 < samples.size()) ? (i0 + 1) : i0;
        const double frac = pos - static_cast<double>(i0);
        return static_cast<float>(
            static_cast<double>(samples[i0]) * (1.0 - frac) +
            static_cast<double>(samples[i1]) * frac);
    }
};

Result<LoadedMonoTrack> LoadWavToMonoFloat(
    const std::string& pathUtf8,
    const TrackClockModel& clock,
    const std::string& label,
    const std::atomic<bool>* cancelFlag)
{
    const WavInfo info = ParseWavFileInfo(pathUtf8);
    if (!info.valid) {
        return Result<LoadedMonoTrack>::Failure(
            ErrorCode::IoError,
            info.error.empty() ? ("无法解析 WAV 文件：" + pathUtf8) : info.error);
    }
    if (info.formatTag != 1 && info.formatTag != 3) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::InvalidArgument, "不支持的 WAV 编码格式（仅支持 PCM/Float）。");
    }
    if (info.channels == 0 || info.sampleRate == 0 || info.blockAlign == 0) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::InvalidArgument, "WAV 参数无效。");
    }
    if (info.formatTag == 3 && info.bitsPerSample != 32) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::InvalidArgument, "不支持的浮点 WAV 位深。");
    }
    if (info.formatTag == 1 &&
        info.bitsPerSample != 8 && info.bitsPerSample != 16 &&
        info.bitsPerSample != 24 && info.bitsPerSample != 32) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::InvalidArgument, "不支持的 PCM WAV 位深。");
    }

    const uint64_t totalFrames = info.effectiveDataSize / info.blockAlign;
    if (totalFrames == 0) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::InvalidArgument, "WAV 文件没有音频帧。");
    }

    std::ifstream ifs(PathFromUtf8(pathUtf8), std::ios::binary);
    if (!ifs.is_open()) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::IoError, "无法打开 WAV 文件：" + pathUtf8);
    }
    ifs.seekg(static_cast<std::streamoff>(info.dataOffset));

    LoadedMonoTrack out;
    out.sampleRate = info.sampleRate;
    out.clock = clock;
    out.label = label;
    out.samples.reserve(static_cast<size_t>(totalFrames));

    constexpr uint64_t kChunkFrames = 8192;
    std::vector<uint8_t> raw(static_cast<size_t>(kChunkFrames) * info.blockAlign);
    uint64_t remaining = totalFrames;
    while (remaining > 0) {
        if (cancelFlag && cancelFlag->load()) {
            return Result<LoadedMonoTrack>::Failure(ErrorCode::Cancelled, "音频提取已取消。");
        }
        const uint64_t want = std::min<uint64_t>(remaining, kChunkFrames);
        const size_t bytes = static_cast<size_t>(want) * info.blockAlign;
        ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(bytes));
        const std::streamsize got = ifs.gcount();
        if (got <= 0) break;
        const uint64_t frames = static_cast<uint64_t>(got) / info.blockAlign;
        const uint16_t ch = info.channels;
        const uint16_t bps = info.bitsPerSample;
        const uint16_t bytesPerSample = bps / 8;
        for (uint64_t f = 0; f < frames; ++f) {
            const uint8_t* framePtr = raw.data() + static_cast<size_t>(f) * info.blockAlign;
            double sum = 0.0;
            for (uint16_t c = 0; c < ch; ++c) {
                const uint8_t* p = framePtr + static_cast<size_t>(c) * bytesPerSample;
                double v = 0.0;
                if (info.formatTag == 3) {
                    float fv = 0.0f;
                    std::memcpy(&fv, p, 4);
                    v = std::isfinite(fv) ? std::clamp(static_cast<double>(fv), -1.0, 1.0) : 0.0;
                } else {
                    switch (bps) {
                        case 8:
                            v = (static_cast<double>(p[0]) - 128.0) / 128.0;
                            break;
                        case 16: {
                            int16_t s = 0;
                            std::memcpy(&s, p, 2);
                            v = static_cast<double>(s) / 32768.0;
                            break;
                        }
                        case 24: {
                            int32_t s = static_cast<int32_t>(p[0]) |
                                        (static_cast<int32_t>(p[1]) << 8) |
                                        (static_cast<int32_t>(p[2]) << 16);
                            if (s & 0x800000) s |= ~0xFFFFFF;
                            v = static_cast<double>(s) / 8388608.0;
                            break;
                        }
                        case 32: {
                            int32_t s = 0;
                            std::memcpy(&s, p, 4);
                            v = static_cast<double>(s) / 2147483648.0;
                            break;
                        }
                        default:
                            break;
                    }
                }
                sum += v;
            }
            out.samples.push_back(static_cast<float>(std::clamp(sum / static_cast<double>(ch), -1.0, 1.0)));
        }
        remaining -= frames;
        if (frames < want) break;
    }

    if (out.samples.empty()) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::InvalidArgument, "WAV 音频数据为空。");
    }
    return Result<LoadedMonoTrack>::Success(std::move(out));
}

// Decodes the first audio stream of an MP4/media file via Media Foundation to mono float32.
Result<LoadedMonoTrack> DecodeMediaFileToMonoFloat(
    const std::string& pathUtf8,
    uint32_t preferredSampleRate,
    const std::atomic<bool>* cancelFlag)
{
    ScopedMfInit mfGuard;
    if (!mfGuard.MfStarted()) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::MediaFoundationError, "Media Foundation 初始化失败。");
    }
    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(Utf8ToWide(pathUtf8).c_str(), nullptr, &reader);
    if (FAILED(hr) || !reader) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::MediaFoundationError, "无法打开媒体文件：" + FormatHResult(hr), hr);
    }
    ComPtr<IMFMediaType> nativeType;
    hr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &nativeType);
    if (FAILED(hr) || !nativeType) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::InvalidArgument, "媒体文件不包含音轨。");
    }

    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

    bool useFloat = false;
    uint32_t outRate = preferredSampleRate;
    uint32_t outChannels = 1;
    uint32_t outBits = 16;

    auto trySetType = [&](const GUID& subType, uint32_t sr, uint32_t ch, uint32_t bits) -> bool {
        ComPtr<IMFMediaType> mt;
        if (FAILED(MFCreateMediaType(&mt)) || !mt) return false;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        mt->SetGUID(MF_MT_SUBTYPE, subType);
        if (sr > 0) mt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sr);
        if (ch > 0) mt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
        if (bits > 0) mt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
        if (sr > 0 && ch > 0 && bits > 0) {
            const uint32_t ba = ch * (bits / 8);
            mt->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, ba);
            mt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sr * ba);
        }
        if (FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, mt.Get()))) {
            return false;
        }
        ComPtr<IMFMediaType> cur;
        if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) || !cur) {
            return false;
        }
        GUID curSub{};
        if (FAILED(cur->GetGUID(MF_MT_SUBTYPE, &curSub))) return false;
        useFloat = (curSub == MFAudioFormat_Float);
        outRate = MFGetAttributeUINT32(cur.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        outChannels = MFGetAttributeUINT32(cur.Get(), MF_MT_AUDIO_NUM_CHANNELS, 2);
        outBits = MFGetAttributeUINT32(cur.Get(), MF_MT_AUDIO_BITS_PER_SAMPLE, useFloat ? 32 : 16);
        return outRate > 0 && outChannels > 0 && (outBits == 16 || (useFloat && outBits == 32));
    };

    if (!trySetType(MFAudioFormat_PCM, preferredSampleRate, 1, 16) &&
        !trySetType(MFAudioFormat_PCM, 48000, 2, 16) &&
        !trySetType(MFAudioFormat_PCM, 0, 0, 16) &&
        !trySetType(MFAudioFormat_Float, 0, 0, 32)) {
        return Result<LoadedMonoTrack>::Failure(ErrorCode::MediaFoundationError, "无法配置音频 PCM 解码格式。");
    }

    LoadedMonoTrack track;
    track.sampleRate = outRate;
    track.label = PathToUtf8(PathFromUtf8(pathUtf8).filename());

    for (;;) {
        if (cancelFlag && cancelFlag->load()) {
            return Result<LoadedMonoTrack>::Failure(ErrorCode::Cancelled, "音频解码已取消。");
        }
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &ts, &sample);
        if (FAILED(hr)) {
            return Result<LoadedMonoTrack>::Failure(ErrorCode::MediaFoundationError, "音频解码失败：" + FormatHResult(hr), hr);
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) continue;
        BYTE* ptr = nullptr;
        DWORD len = 0;
        if (FAILED(buf->Lock(&ptr, nullptr, &len)) || !ptr) continue;

        const size_t bytesPerSample = outBits / 8;
        const size_t frameStride = static_cast<size_t>(outChannels) * bytesPerSample;
        const size_t frameCount = frameStride > 0 ? (static_cast<size_t>(len) / frameStride) : 0;
        track.samples.reserve(track.samples.size() + frameCount);

        for (size_t f = 0; f < frameCount; ++f) {
            const uint8_t* fp = ptr + f * frameStride;
            double sum = 0.0;
            for (uint32_t c = 0; c < outChannels; ++c) {
                const uint8_t* p = fp + static_cast<size_t>(c) * bytesPerSample;
                if (useFloat) {
                    float fv = 0.0f;
                    std::memcpy(&fv, p, 4);
                    sum += std::isfinite(fv) ? std::clamp(static_cast<double>(fv), -1.0, 1.0) : 0.0;
                } else {
                    int16_t s = 0;
                    std::memcpy(&s, p, 2);
                    sum += static_cast<double>(s) / 32768.0;
                }
            }
            track.samples.push_back(static_cast<float>(std::clamp(sum / static_cast<double>(outChannels), -1.0, 1.0)));
        }
        buf->Unlock();
    }

    return Result<LoadedMonoTrack>::Success(std::move(track));
}

} // namespace

const char* ToString(AudioExtractTrackScope scope) noexcept {
    switch (scope) {
        case AudioExtractTrackScope::AutoPreferMic: return "auto";
        case AudioExtractTrackScope::MicrophoneOnly: return "mic";
        case AudioExtractTrackScope::SystemAudioOnly: return "system";
        case AudioExtractTrackScope::MixedTimeline: return "mixed";
    }
    return "auto";
}

bool ParseAudioExtractTrackScope(const std::string& text, AudioExtractTrackScope& out) noexcept {
    const std::string l = LowerAscii(text);
    if (l == "auto" || l == "auto_prefer_mic") {
        out = AudioExtractTrackScope::AutoPreferMic;
        return true;
    }
    if (l == "mic" || l == "microphone") {
        out = AudioExtractTrackScope::MicrophoneOnly;
        return true;
    }
    if (l == "system" || l == "sys" || l == "system_audio") {
        out = AudioExtractTrackScope::SystemAudioOnly;
        return true;
    }
    if (l == "mixed" || l == "mix" || l == "all") {
        out = AudioExtractTrackScope::MixedTimeline;
        return true;
    }
    return false;
}

void SetDefaultTranscriptAudioSource(std::shared_ptr<ITranscriptAudioSource> provider) {
    std::lock_guard<std::mutex> lock(g_audioSourceMutex);
    g_defaultAudioSource = std::move(provider);
}

std::shared_ptr<ITranscriptAudioSource> GetDefaultTranscriptAudioSource() {
    std::lock_guard<std::mutex> lock(g_audioSourceMutex);
    if (g_defaultAudioSource) return g_defaultAudioSource;
    return std::make_shared<V011MixTimelineAudioSource>();
}

Result<ExtractedMonoAudio> V011MixTimelineAudioSource::ExtractTimelineAudioForAnalysis(
    const AudioExtractRequest& request)
{
    if (!request.timeline) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::InvalidArgument, "时间线指针为空。");
    }
    if (request.packageDirUtf8.empty()) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::InvalidArgument, "工程目录路径为空。");
    }
    if (request.targetSampleRate < kMinExtractSampleRate || request.targetSampleRate > kMaxExtractSampleRate) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::InvalidArgument, "采样率超出允许范围（8000-96000 Hz）。");
    }
    if (request.cancelFlag && request.cancelFlag->load()) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::Cancelled, "时间线音频提取已取消。");
    }

    const EditTimeline& timeline = *request.timeline;
    const int64_t totalDur100ns = timeline.Duration100ns();
    if (totalDur100ns <= 0) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::InvalidArgument, "时间线时长为 0，无法提取音频。");
    }

    const std::filesystem::path pkgDir = PathFromUtf8(request.packageDirUtf8);
    auto manifestRes = ReadProjectManifest(request.packageDirUtf8);
    const ProjectManifest manifest = manifestRes.Ok() ? manifestRes.value : ProjectManifest{};

    auto hasNonEmptyProjectTrack = [&](ProjectTrackType type) -> bool {
        if (!manifestRes.Ok()) return false;
        const ProjectTrack* tr = FindProjectTrack(manifest, type);
        if (!tr || !tr->enabled || tr->path.empty()) return false;
        const std::filesystem::path wavPath = (pkgDir / PathFromUtf8(tr->path)).lexically_normal();
        std::error_code ec;
        if (!std::filesystem::is_regular_file(wavPath, ec)) return false;
        const uint64_t sz = std::filesystem::file_size(wavPath, ec);
        return !ec && sz > 44u;
    };

    bool hasActiveVoiceover = false;
    for (const auto& clip : timeline.audio.clips) {
        if (clip.kind == AudioClipKind::Voiceover && !clip.muted) {
            hasActiveVoiceover = true;
            break;
        }
    }
    const bool hasActiveMic = hasNonEmptyProjectTrack(ProjectTrackType::Microphone) && !timeline.audio.microphone.muted;

    // Shape a scoped AudioTrack derived from the project's v0.11 mix settings.
    AudioTrack mixTrack = timeline.audio;
    std::string sourceLabel = "v011-mixed";
    auto keepOnlyClipKinds = [&](bool keepVoiceover, bool keepMusic, bool keepSfx) {
        std::vector<AudioClip> filtered;
        filtered.reserve(mixTrack.clips.size());
        for (const auto& c : mixTrack.clips) {
            const bool keep =
                (c.kind == AudioClipKind::Voiceover && keepVoiceover) ||
                (c.kind == AudioClipKind::Music && keepMusic) ||
                (c.kind == AudioClipKind::Sfx && keepSfx);
            if (keep) filtered.push_back(c);
        }
        mixTrack.clips = std::move(filtered);
    };

    if (request.scope == AudioExtractTrackScope::MicrophoneOnly) {
        mixTrack.system.muted = true;
        mixTrack.synth.enabled = false;
        mixTrack.ducking.enabled = false;
        keepOnlyClipKinds(true, false, false);
        sourceLabel = "v011-microphone";
    } else if (request.scope == AudioExtractTrackScope::SystemAudioOnly) {
        mixTrack.microphone.muted = true;
        mixTrack.ducking.enabled = false;
        keepOnlyClipKinds(false, true, true);
        sourceLabel = "v011-system";
    } else if (request.scope == AudioExtractTrackScope::AutoPreferMic) {
        if (hasActiveMic || hasActiveVoiceover) {
            mixTrack.system.muted = true;
            mixTrack.synth.enabled = false;
            mixTrack.ducking.enabled = false;
            keepOnlyClipKinds(true, false, false);
            sourceLabel = hasActiveVoiceover && !hasActiveMic ? "v011-voiceover-auto" : "v011-mic-auto";
        } else {
            sourceLabel = "v011-mixed-auto";
        }
    } else {
        sourceLabel = "v011-mixed";
    }

    ScopedMfInit mfGuard;
    if (!mfGuard.MfStarted()) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::MediaFoundationError, "Media Foundation 初始化失败。");
    }

    std::vector<std::string> warnings;
    PackageAudioBusSource buses;
    buses.Open(timeline, manifest, request.packageDirUtf8, &warnings);

    auto sourceSet = OpenTimelineAudioSources(mixTrack, request.packageDirUtf8, request.cancelFlag);
    if (!sourceSet) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::RuntimeError, "无法打开时间线音频剪辑源。");
    }
    if (sourceSet->cancelled) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::Cancelled, "时间线音频提取已取消。");
    }
    for (const auto& w : sourceSet->warnings) warnings.push_back(w);

    std::vector<SynthEvent> synthEvents;
    if (mixTrack.synth.enabled && manifestRes.Ok()) {
        std::vector<MouseEventRecord> mouseEvents;
        std::vector<KeyEventRecord> keyEvents;
        std::error_code ec;
        const ProjectTrack* mouseTrack = FindProjectTrack(manifest, ProjectTrackType::MouseEvents);
        const std::filesystem::path mousePath = pkgDir / PathFromUtf8(
            (mouseTrack && !mouseTrack->path.empty()) ? mouseTrack->path : std::string("events/mouse.jsonl"));
        if (std::filesystem::is_regular_file(mousePath, ec)) {
            auto r = LoadMouseEventsJsonl(PathToUtf8(mousePath), request.cancelFlag);
            if (r.Ok()) mouseEvents = std::move(r.value);
            else if (r.error.code == ErrorCode::Cancelled) {
                return Result<ExtractedMonoAudio>::Failure(ErrorCode::Cancelled, "时间线音频提取已取消。");
            }
        }
        const ProjectTrack* keyTrack = FindProjectTrack(manifest, ProjectTrackType::KeyEvents);
        const std::filesystem::path keyPath = pkgDir / PathFromUtf8(
            (keyTrack && !keyTrack->path.empty()) ? keyTrack->path : std::string("events/keys.jsonl"));
        if (std::filesystem::is_regular_file(keyPath, ec)) {
            auto r = LoadKeyEventsJsonl(PathToUtf8(keyPath), request.cancelFlag);
            if (r.Ok()) keyEvents = std::move(r.value);
            else if (r.error.code == ErrorCode::Cancelled) {
                return Result<ExtractedMonoAudio>::Failure(ErrorCode::Cancelled, "时间线音频提取已取消。");
            }
        }
        synthEvents = BuildTimelineSynthEvents(timeline, keyEvents, mouseEvents);
    }

    AudioMixEngine engine;
    ErrorInfo openErr = engine.Open(mixTrack, totalDur100ns, sourceSet->resolver, synthEvents);
    if (!openErr.Ok()) {
        return Result<ExtractedMonoAudio>::Failure(openErr);
    }
    for (const auto& w : engine.warnings()) warnings.push_back(w);

    if (mixTrack.ducking.enabled || mixTrack.loudness.enabled) {
        AudioMixLoudness analysis = engine.AnalyzeLoudness(buses, mixTrack.loudness.enabled, request.cancelFlag);
        if (analysis.cancelled) {
            return Result<ExtractedMonoAudio>::Failure(ErrorCode::Cancelled, "时间线音频提取已取消。");
        }
    }

    // Render in bounded 1-second (48 kHz) chunks and stream-resample directly
    // into out.samples so long timelines never materialize full-length 48 kHz
    // stereo + mono intermediate buffers in RAM, while honoring cancellation
    // between every chunk. A cancelled extraction returns Failure, so the
    // partially resampled buffer is discarded with `out` (nothing is written).
    const int64_t totalFrames48k = engine.TotalFrames();
    const size_t expectedSamples = static_cast<size_t>(std::max<uint64_t>(
        1u,
        static_cast<uint64_t>(
            (static_cast<double>(totalDur100ns) / static_cast<double>(kHnsPerSec)) *
            static_cast<double>(request.targetSampleRate) + 0.5)));

    ExtractedMonoAudio out;
    out.sampleRate = request.targetSampleRate;
    out.duration100ns = totalDur100ns;
    out.usedV011MixOutput = true;
    out.sourceLabel = std::move(sourceLabel);
    out.warnings = std::move(warnings);
    out.samples.assign(expectedSamples, 0.0f);

    if (totalFrames48k > 0) {
        constexpr int64_t kChunkFrames = AudioMixEngine::kSampleRate; // 1 s @ 48 kHz (~192 KB stereo)
        std::vector<int16_t> chunkStereo(static_cast<size_t>(kChunkFrames) * 2u, 0);
        std::vector<float> chunkMono(static_cast<size_t>(kChunkFrames), 0.0f);
        const double ratio = static_cast<double>(AudioMixEngine::kSampleRate) /
                             static_cast<double>(request.targetSampleRate);
        int64_t chunkStart = 0;
        size_t outIdx = 0;
        float prevLastSample = 0.0f;

        while (chunkStart < totalFrames48k) {
            if (request.cancelFlag && request.cancelFlag->load()) {
                return Result<ExtractedMonoAudio>::Failure(ErrorCode::Cancelled, "时间线音频提取已取消。");
            }
            const uint32_t n = static_cast<uint32_t>(std::min<int64_t>(kChunkFrames, totalFrames48k - chunkStart));
            if (request.chunkHook) request.chunkHook(AudioExtractChunkPhase::BeforeRender, chunkStart, totalFrames48k);
            if (!engine.Render(chunkStart, n, chunkStereo.data(), buses, request.cancelFlag)) {
                return Result<ExtractedMonoAudio>::Failure(ErrorCode::Cancelled, "时间线音频提取已取消。");
            }
            for (uint32_t i = 0; i < n; ++i) {
                const double l = static_cast<double>(chunkStereo[static_cast<size_t>(i) * 2u]);
                const double r = static_cast<double>(chunkStereo[static_cast<size_t>(i) * 2u + 1u]);
                chunkMono[i] = static_cast<float>(std::clamp(((l + r) * 0.5) / 32768.0, -1.0, 1.0));
            }

            const int64_t chunkEnd = chunkStart + static_cast<int64_t>(n);
            const bool isLastChunk = (chunkEnd >= totalFrames48k);
            auto sampleAt = [&](int64_t frameIdx) -> float {
                if (frameIdx < chunkStart) return prevLastSample;
                const int64_t rel = std::clamp<int64_t>(frameIdx - chunkStart, 0, static_cast<int64_t>(n) - 1);
                return chunkMono[static_cast<size_t>(rel)];
            };

            while (outIdx < expectedSamples) {
                const double srcPos = static_cast<double>(outIdx) * ratio;
                const int64_t i0 = static_cast<int64_t>(std::floor(srcPos));
                const int64_t i1 = std::min<int64_t>(i0 + 1, totalFrames48k - 1);
                if (!isLastChunk && i1 >= chunkEnd) break;
                const double frac = srcPos - static_cast<double>(i0);
                const float s0 = sampleAt(std::min<int64_t>(i0, totalFrames48k - 1));
                const float s1 = sampleAt(i1);
                out.samples[outIdx] = static_cast<float>(s0 + (s1 - s0) * frac);
                ++outIdx;
            }

            prevLastSample = chunkMono[n - 1];
            chunkStart = chunkEnd;
            if (request.chunkHook) request.chunkHook(AudioExtractChunkPhase::AfterRender, chunkStart, totalFrames48k);
        }
    }
    return Result<ExtractedMonoAudio>::Success(std::move(out));
}

Result<ExtractedMonoAudio> ExtractAudioFileToMonoPcm(
    const std::string& audioOrVideoPathUtf8,
    uint32_t targetSampleRate,
    const std::atomic<bool>* cancelFlag)
{
    if (audioOrVideoPathUtf8.empty()) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::InvalidArgument, "音频路径为空。");
    }
    if (targetSampleRate < kMinExtractSampleRate || targetSampleRate > kMaxExtractSampleRate) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::InvalidArgument, "目标采样率超出允许范围（8000-96000 Hz）。");
    }
    std::error_code ec;
    const std::filesystem::path p = PathFromUtf8(audioOrVideoPathUtf8);
    if (!std::filesystem::is_regular_file(p, ec)) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::IoError, "音频/媒体文件不存在：" + audioOrVideoPathUtf8);
    }

    std::string ext = LowerAscii(PathToUtf8(p.extension()));
    Result<LoadedMonoTrack> loaded = (ext == ".wav")
        ? LoadWavToMonoFloat(audioOrVideoPathUtf8, TrackClockModel{}, PathToUtf8(p.filename()), cancelFlag)
        : DecodeMediaFileToMonoFloat(audioOrVideoPathUtf8, targetSampleRate, cancelFlag);
    if (!loaded.Ok()) {
        return Result<ExtractedMonoAudio>::Failure(loaded.error);
    }

    ExtractedMonoAudio out;
    out.sampleRate = targetSampleRate;
    out.samples = ResampleMonoLinear(loaded.value.samples, loaded.value.sampleRate, targetSampleRate);
    out.duration100ns = static_cast<int64_t>(
        (static_cast<uint64_t>(out.samples.size()) * static_cast<uint64_t>(kHnsPerSec)) / targetSampleRate);
    out.sourceLabel = loaded.value.label;
    out.usedV011MixOutput = false;
    return Result<ExtractedMonoAudio>::Success(std::move(out));
}

Result<ExtractedMonoAudio> LegacyTimelineAudioSource::ExtractTimelineAudioForAnalysis(
    const AudioExtractRequest& request)
{
    if (!request.timeline) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::InvalidArgument, "时间线指针为空。");
    }
    if (request.packageDirUtf8.empty()) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::InvalidArgument, "工程目录路径为空。");
    }
    if (request.targetSampleRate < kMinExtractSampleRate || request.targetSampleRate > kMaxExtractSampleRate) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::InvalidArgument, "采样率超出允许范围（8000-96000 Hz）。");
    }

    const EditTimeline& timeline = *request.timeline;
    const int64_t totalDur100ns = timeline.Duration100ns();
    if (totalDur100ns <= 0) {
        return Result<ExtractedMonoAudio>::Failure(ErrorCode::InvalidArgument, "时间线时长为 0，无法提取音频。");
    }

    ExtractedMonoAudio out;
    out.sampleRate = request.targetSampleRate;
    out.duration100ns = totalDur100ns;
    out.usedV011MixOutput = false;

    const uint64_t totalSamples = static_cast<uint64_t>(
        (static_cast<double>(totalDur100ns) / static_cast<double>(kHnsPerSec)) *
        static_cast<double>(request.targetSampleRate) + 0.5);
    out.samples.assign(static_cast<size_t>(std::max<uint64_t>(1, totalSamples)), 0.0f);

    // Load primary package WAV tracks according to manifest + requested scope.
    std::vector<LoadedMonoTrack> primaryTracks;
    auto manifestRes = ReadProjectManifest(request.packageDirUtf8);
    const std::filesystem::path pkgDir = PathFromUtf8(request.packageDirUtf8);

    auto tryLoadProjectTrack = [&](ProjectTrackType type, const char* label) -> bool {
        if (!manifestRes.Ok()) return false;
        const ProjectTrack* tr = FindProjectTrack(manifestRes.value, type);
        if (!tr || !tr->enabled || tr->path.empty()) return false;
        const std::filesystem::path wavPath = (pkgDir / PathFromUtf8(tr->path)).lexically_normal();
        std::error_code ec;
        if (!std::filesystem::is_regular_file(wavPath, ec)) return false;
        TrackClockModel clock{};
        clock.offset100ns = tr->offset100ns;
        clock.sourceTimeScale = (std::isfinite(tr->sourceTimeScale) && tr->sourceTimeScale > 0.0)
            ? tr->sourceTimeScale : 1.0;
        auto res = LoadWavToMonoFloat(PathToUtf8(wavPath), clock, label, request.cancelFlag);
        if (!res.Ok()) {
            out.warnings.push_back(std::string("无法加载音轨 ") + label + "：" + res.error.message);
            return false;
        }
        primaryTracks.push_back(std::move(res.value));
        return true;
    };

    if (request.scope == AudioExtractTrackScope::MicrophoneOnly) {
        tryLoadProjectTrack(ProjectTrackType::Microphone, "microphone");
    } else if (request.scope == AudioExtractTrackScope::SystemAudioOnly) {
        tryLoadProjectTrack(ProjectTrackType::SystemAudio, "system_audio");
    } else if (request.scope == AudioExtractTrackScope::AutoPreferMic) {
        if (!tryLoadProjectTrack(ProjectTrackType::Microphone, "microphone")) {
            tryLoadProjectTrack(ProjectTrackType::SystemAudio, "system_audio");
        }
    } else {
        tryLoadProjectTrack(ProjectTrackType::Microphone, "microphone");
        tryLoadProjectTrack(ProjectTrackType::SystemAudio, "system_audio");
    }

    // Fallback for screen track if it has embedded audio and no sidecar WAV matched.
    std::map<std::string, LoadedMonoTrack> decodedSourceAudio;
    const EditMediaSource* primarySrc = timeline.PrimaryScreenSource();

    auto ensureSourceAudio = [&](const EditMediaSource& src) -> const LoadedMonoTrack* {
        auto it = decodedSourceAudio.find(src.id);
        if (it != decodedSourceAudio.end()) return &it->second;
        auto resolved = ResolveEditSourcePathUtf8(src, request.packageDirUtf8);
        if (!resolved.Ok()) return nullptr;
        auto dec = DecodeMediaFileToMonoFloat(resolved.value, request.targetSampleRate, request.cancelFlag);
        if (!dec.Ok()) return nullptr;
        auto inserted = decodedSourceAudio.emplace(src.id, std::move(dec.value));
        return &inserted.first->second;
    };

    bool anyAudioFound = !primaryTracks.empty();

    // Render each Media clip onto the output timeline clock.
    // Freeze & Black clips stay silent (0.0f).
    for (const EditClip& clip : timeline.clips) {
        if (request.cancelFlag && request.cancelFlag->load()) {
            return Result<ExtractedMonoAudio>::Failure(ErrorCode::Cancelled, "时间线音频提取已取消。");
        }
        if (clip.kind != EditClipKind::Media || clip.duration100ns <= 0) continue;
        const EditMediaSource* src = timeline.FindSource(clip.sourceId);
        if (!src) continue;

        const bool isPrimary = (primarySrc && src->id == primarySrc->id);
        const LoadedMonoTrack* fallbackTrack = nullptr;
        if (!isPrimary || primaryTracks.empty()) {
            if (request.scope != AudioExtractTrackScope::MicrophoneOnly || !isPrimary) {
                fallbackTrack = ensureSourceAudio(*src);
                if (fallbackTrack) anyAudioFound = true;
            }
        }

        const size_t startIdx = static_cast<size_t>(std::max<int64_t>(
            0, static_cast<int64_t>(std::llround(
                (static_cast<double>(clip.timelineStart100ns) / static_cast<double>(kHnsPerSec)) *
                static_cast<double>(request.targetSampleRate)))));
        const size_t endIdx = std::min<size_t>(
            out.samples.size(),
            static_cast<size_t>(std::max<int64_t>(
                0, static_cast<int64_t>(std::llround(
                    (static_cast<double>(clip.TimelineEnd100ns()) / static_cast<double>(kHnsPerSec)) *
                    static_cast<double>(request.targetSampleRate))))));

        for (size_t i = startIdx; i < endIdx; ++i) {
            const int64_t outTime100ns = static_cast<int64_t>(
                (static_cast<uint64_t>(i) * static_cast<uint64_t>(kHnsPerSec)) / request.targetSampleRate);
            const int64_t srcTime100ns = MapOutputTimeToClipSource(clip, outTime100ns);
            const double srcSec = static_cast<double>(srcTime100ns) / static_cast<double>(kHnsPerSec);

            double mixed = 0.0;
            int contrib = 0;
            if (isPrimary && !primaryTracks.empty()) {
                for (const auto& pt : primaryTracks) {
                    mixed += pt.SampleAtSourceSec(srcSec);
                    ++contrib;
                }
            } else if (fallbackTrack) {
                mixed += fallbackTrack->SampleAtSourceSec(srcSec);
                ++contrib;
            }
            if (contrib > 1) {
                mixed /= static_cast<double>(contrib);
            }
            out.samples[i] = static_cast<float>(std::clamp(mixed, -1.0, 1.0));
        }
    }

    if (!anyAudioFound) {
        out.warnings.push_back("工程中未检测到可用音轨，已返回静音缓冲。");
        out.sourceLabel = "silence";
    } else if (!primaryTracks.empty()) {
        out.sourceLabel = primaryTracks.size() == 1 ? primaryTracks[0].label : "mic+system";
    } else {
        out.sourceLabel = "embedded_media_audio";
    }

    return Result<ExtractedMonoAudio>::Success(std::move(out));
}

Result<ExtractedMonoAudio> ExtractTimelineAudioForAnalysis(
    const AudioExtractRequest& request,
    ITranscriptAudioSource* customSource)
{
    if (customSource) {
        return customSource->ExtractTimelineAudioForAnalysis(request);
    }
    auto provider = GetDefaultTranscriptAudioSource();
    return provider->ExtractTimelineAudioForAnalysis(request);
}

ErrorInfo CheckTimelineAudioAvailableForAnalysis(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    AudioExtractTrackScope scope)
{
    if (packageDirUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "工程目录路径为空。");
    }
    if (timeline.Duration100ns() <= 0 || timeline.clips.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线为空，缺少可用音频内容。");
    }

    const std::filesystem::path pkgDir = PathFromUtf8(packageDirUtf8);
    auto manifestRes = ReadProjectManifest(packageDirUtf8);
    auto hasNonEmptyProjectTrack = [&](ProjectTrackType type) -> bool {
        if (!manifestRes.Ok()) return false;
        const ProjectTrack* tr = FindProjectTrack(manifestRes.value, type);
        if (!tr || !tr->enabled || tr->path.empty()) return false;
        const std::filesystem::path wavPath = (pkgDir / PathFromUtf8(tr->path)).lexically_normal();
        std::error_code ec;
        if (!std::filesystem::is_regular_file(wavPath, ec)) return false;
        // A valid non-empty PCM WAV file contains more than the 44-byte RIFF header.
        const uint64_t sz = std::filesystem::file_size(wavPath, ec);
        return !ec && sz > 44u;
    };

    const bool micTrackPresent = hasNonEmptyProjectTrack(ProjectTrackType::Microphone);
    const bool sysTrackPresent = hasNonEmptyProjectTrack(ProjectTrackType::SystemAudio);
    const bool micBusActive = micTrackPresent && !timeline.audio.microphone.muted;
    const bool sysBusActive = sysTrackPresent && !timeline.audio.system.muted;

    bool foundPrimary = false;
    if (scope == AudioExtractTrackScope::MicrophoneOnly) {
        foundPrimary = micBusActive;
    } else if (scope == AudioExtractTrackScope::SystemAudioOnly) {
        foundPrimary = sysBusActive;
    } else {
        foundPrimary = micBusActive || sysBusActive;
    }
    if (foundPrimary) return ErrorInfo::Success();

    // Also accept v0.11 imported audio clips (e.g. punched-in voiceover / music / sfx).
    {
        std::error_code ec;
        for (const auto& clip : timeline.audio.clips) {
            if (clip.muted) continue;
            const bool scopeMatch =
                (scope == AudioExtractTrackScope::MixedTimeline) ||
                (scope == AudioExtractTrackScope::AutoPreferMic) ||
                (scope == AudioExtractTrackScope::MicrophoneOnly && clip.kind == AudioClipKind::Voiceover) ||
                (scope == AudioExtractTrackScope::SystemAudioOnly && clip.kind != AudioClipKind::Voiceover);
            if (!scopeMatch) continue;
            const AudioFileSource* src = timeline.audio.FindSource(clip.sourceId);
            if (!src || src->path.empty()) continue;
            std::filesystem::path p = PathFromUtf8(src->path);
            if (p.is_relative()) p = (pkgDir / p).lexically_normal();
            if (std::filesystem::is_regular_file(p, ec)) {
                return ErrorInfo::Success();
            }
        }
    }

    bool mutedSystemHasBroll = false;
    bool mutedSystemHasMedia = false;
    if (scope == AudioExtractTrackScope::AutoPreferMic ||
        scope == AudioExtractTrackScope::MixedTimeline ||
        scope == AudioExtractTrackScope::SystemAudioOnly) {
        std::error_code ec;
        const bool systemMuted = timeline.audio.system.muted;
        // v0.8+ media clips (non-screen sources) and v0.12 B-Roll overlay video
        // audio both route through the system bus: with the bus muted they render
        // silent, so they only feed the "muted" diagnosis below, never the OK path.
        for (const auto& c : timeline.clips) {
            if (c.kind != EditClipKind::Media) continue;
            const EditMediaSource* src = timeline.FindSource(c.sourceId);
            if (!src || src->kind == EditSourceKind::Screen || src->path.empty()) continue;
            std::filesystem::path p = PathFromUtf8(src->path);
            if (p.is_relative()) p = (pkgDir / p).lexically_normal();
            if (!std::filesystem::is_regular_file(p, ec)) continue;
            if (!systemMuted) {
                return ErrorInfo::Success();
            }
            mutedSystemHasMedia = true;
        }
        for (const auto& ov : timeline.visual.overlays) {
            if (ov.volume <= 1e-6) continue;
            const EditMediaSource* src = timeline.FindSource(ov.sourceId);
            if (!src || src->path.empty()) continue;
            std::filesystem::path p = PathFromUtf8(src->path);
            if (p.is_relative()) p = (pkgDir / p).lexically_normal();
            if (std::filesystem::is_regular_file(p, ec)) {
                if (!systemMuted) {
                    return ErrorInfo::Success();
                }
                mutedSystemHasBroll = true;
            }
        }
    }

    const bool mutedOnly =
        (scope == AudioExtractTrackScope::MicrophoneOnly && micTrackPresent && timeline.audio.microphone.muted) ||
        (scope == AudioExtractTrackScope::SystemAudioOnly && (sysTrackPresent || mutedSystemHasBroll || mutedSystemHasMedia) && timeline.audio.system.muted) ||
        ((scope == AudioExtractTrackScope::AutoPreferMic || scope == AudioExtractTrackScope::MixedTimeline) &&
         ((micTrackPresent && timeline.audio.microphone.muted) ||
          ((sysTrackPresent || mutedSystemHasBroll || mutedSystemHasMedia) && timeline.audio.system.muted)));
    if (mutedOnly) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            std::string("当前工程在音轨范围 (") + ToString(scope) + ") 下对应的音轨总线已被静音，无法执行语音识别或停顿分析。");
    }

    return ErrorInfo::Make(
        ErrorCode::InvalidArgument,
        std::string("当前工程在音轨范围 (") + ToString(scope) + ") 下没有可用的非空音频轨，无法执行语音识别。");
}

ErrorInfo WriteMonoFloatToPcm16Wav(
    const ExtractedMonoAudio& audio,
    const std::string& wavPathUtf8)
{
    if (wavPathUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "输出 WAV 路径为空。");
    }
    if (audio.sampleRate < kMinExtractSampleRate || audio.sampleRate > kMaxExtractSampleRate) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "音频采样率无效。");
    }

    WavWriter writer;
    ErrorInfo err = writer.Open(wavPathUtf8, audio.sampleRate, 1, 16);
    if (!err.Ok()) return err;

    constexpr size_t kChunk = 8192;
    std::vector<int16_t> pcm(kChunk);
    size_t offset = 0;
    while (offset < audio.samples.size()) {
        const size_t n = std::min<size_t>(kChunk, audio.samples.size() - offset);
        for (size_t i = 0; i < n; ++i) {
            const float clamped = std::clamp(audio.samples[offset + i], -1.0f, 1.0f);
            pcm[i] = static_cast<int16_t>(std::clamp<long>(std::lround(static_cast<double>(clamped) * 32767.0), -32768, 32767));
        }
        err = writer.WritePcm16(pcm.data(), static_cast<uint32_t>(n));
        if (!err.Ok()) return err;
        offset += n;
    }
    return writer.Finalize();
}

} // namespace mortalsc
