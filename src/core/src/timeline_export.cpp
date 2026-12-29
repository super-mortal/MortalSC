#include "mortalsc/timeline_export.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/mp4_duration.h"
#include "mortalsc/project.h"
#include "mortalsc/wav_writer.h"
#include "export_shared.h"
#include "mf_scope.h"
#include "motion_pipeline.h"
#include "nv12_normalize.h"
#include "scene_pipeline.h"
#include "source_video_reader.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

using export_detail::kHnsPerSecond;
using export_detail::kOutAudioSampleRate;
using export_detail::kOutAudioChannels;
using export_detail::kOutAudioBitsPerSample;
using export_detail::kOutAudioBlockAlign;
using export_detail::BuildNv12SampleFromBuffer;
using export_detail::BuildPcmSample;
using export_detail::CameraFrameReader;
using export_detail::ExportSink;
using export_detail::ExportVideoCodec;
using export_detail::FillNv12Black;
using export_detail::ResolveExportOutputPath;
using export_detail::ScaleNv12Letterbox;
using export_detail::SourceVideoReader;
using export_detail::TryCreateExportSink;
using export_detail::VideoStreamSpec;

constexpr uint32_t kTimelineExportAudioKbps = 192;
constexpr uint32_t kMaxExportBitrateMbps = 200;
constexpr int64_t kAudioSeekGapFrames = 2LL * kOutAudioSampleRate;
constexpr int64_t kAudioKeepBehindFrames = kOutAudioSampleRate / 2;
constexpr uint32_t kAudioChunkFrames = 960;

std::string LowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

CameraPosition ParsePipPosition(const std::string& s) {
    if (s == "bottom_left") return CameraPosition::BottomLeft;
    if (s == "top_right") return CameraPosition::TopRight;
    if (s == "top_left") return CameraPosition::TopLeft;
    return CameraPosition::BottomRight;
}

CameraSizePreset ParsePipSize(const std::string& s) {
    if (s == "small") return CameraSizePreset::Small;
    if (s == "large") return CameraSizePreset::Large;
    return CameraSizePreset::Medium;
}

// Exact output-clock timestamps: round(frame * 1e7 / fps) computed per frame
// (never accumulated), so markers / events / audio stay drift-free.
int64_t OutputFrameTimeStamp100ns(uint64_t frameIndex, uint32_t fps) {
    return static_cast<int64_t>(
        (frameIndex * static_cast<uint64_t>(kHnsPerSecond) + fps / 2u) / std::max(1u, fps));
}

int64_t OutputAudioChunkTimeStamp100ns(uint64_t framesFed) {
    return static_cast<int64_t>((framesFed * static_cast<uint64_t>(kHnsPerSecond)) / kOutAudioSampleRate);
}

int64_t OutputSampleTime100ns(uint32_t sampleIndex, int64_t chunkStart100ns) {
    return chunkStart100ns + static_cast<int64_t>(
        (static_cast<uint64_t>(sampleIndex) * static_cast<uint64_t>(kHnsPerSecond) + kOutAudioSampleRate / 2u) /
        kOutAudioSampleRate);
}

std::string JoinErrors(const std::vector<ErrorInfo>& errors, size_t maxItems = 5) {
    std::string joined;
    for (size_t i = 0; i < errors.size() && i < maxItems; ++i) {
        if (i) joined += "；";
        joined += errors[i].message;
    }
    if (errors.size() > maxItems) joined += "…";
    return joined;
}

// Per-source video decoder (SourceVideoReader) lives in source_video_reader.h so
// the editor preview (timeline_preview.cpp) applies the identical floor rule.

// ---------------------------------------------------------------------------
// Package WAV track reader (random access, 48 kHz stereo s16 with linear
// interpolation at fractional source positions)
// ---------------------------------------------------------------------------

struct WavTrackReader {
    std::ifstream ifs;
    uint16_t formatTag = 0;
    uint16_t channels = 0;
    uint16_t bitsPerSample = 0;
    uint16_t blockAlign = 0;
    uint32_t sampleRate = 0;
    uint64_t dataOffset = 0;
    uint64_t srcFrames = 0;
    TrackClockModel clock{};
    std::string relPath;
    std::vector<int16_t> cache; // interleaved stereo frames starting at cacheBaseFrame
    uint64_t cacheBaseFrame = 0;

    bool Open(const std::filesystem::path& p, double scale, int64_t offset, std::string& error) {
        const WavInfo info = ParseWavFileInfo(PathToUtf8(p));
        if (!info.valid) {
            error = info.error.empty() ? "无法解析 WAV 文件" : info.error;
            return false;
        }
        if (info.formatTag != 1 && info.formatTag != 3) {
            error = "不支持的 WAV 编码格式（仅支持 PCM/float）";
            return false;
        }
        if (info.formatTag == 3 && info.bitsPerSample != 32) {
            error = "不支持的 WAV 浮点位深";
            return false;
        }
        if (info.formatTag == 1 &&
            info.bitsPerSample != 8 && info.bitsPerSample != 16 &&
            info.bitsPerSample != 24 && info.bitsPerSample != 32) {
            error = "不支持的 WAV PCM 位深";
            return false;
        }
        if (info.channels == 0 || info.sampleRate == 0 || info.blockAlign == 0) {
            error = "WAV 音频参数无效";
            return false;
        }
        const uint64_t effective = info.effectiveDataSize;
        if (effective == 0) {
            error = "WAV 音频轨为空（0 帧）";
            return false;
        }
        formatTag = info.formatTag;
        channels = info.channels;
        sampleRate = info.sampleRate;
        bitsPerSample = info.bitsPerSample;
        blockAlign = info.blockAlign;
        dataOffset = info.dataOffset;
        srcFrames = effective / blockAlign;
        if (srcFrames == 0) {
            error = "WAV 音频轨为空（0 帧）";
            return false;
        }
        clock.sourceTimeScale = (std::isfinite(scale) && scale > 0.0) ? scale : 1.0;
        clock.offset100ns = offset;
        ifs.open(p, std::ios::binary);
        if (!ifs.is_open()) {
            error = "无法打开 WAV 文件";
            return false;
        }
        cache.clear();
        cacheBaseFrame = 0;
        return true;
    }

    void ConvertFrame(const uint8_t* p, int16_t* outL, int16_t* outR) const {
        auto readChannel = [&](uint16_t c) -> double {
            const uint8_t* q = p + static_cast<size_t>(c) * (bitsPerSample / 8);
            if (formatTag == 3) {
                float f = 0.0f;
                std::memcpy(&f, q, 4);
                if (!std::isfinite(f)) f = 0.0f;
                return std::clamp(static_cast<double>(f), -1.0, 1.0);
            }
            switch (bitsPerSample) {
                case 8:
                    return (static_cast<double>(q[0]) - 128.0) / 128.0;
                case 16: {
                    int16_t s = 0;
                    std::memcpy(&s, q, 2);
                    return static_cast<double>(s) / 32768.0;
                }
                case 24: {
                    int32_t s = static_cast<int32_t>(q[0]) |
                                (static_cast<int32_t>(q[1]) << 8) |
                                (static_cast<int32_t>(q[2]) << 16);
                    if (s & 0x800000) s |= ~0xFFFFFF;
                    return static_cast<double>(s) / 8388608.0;
                }
                case 32: {
                    int32_t s = 0;
                    std::memcpy(&s, q, 4);
                    return static_cast<double>(s) / 2147483648.0;
                }
                default:
                    return 0.0;
            }
        };
        double l = 0.0;
        double r = 0.0;
        if (channels == 1) {
            l = r = readChannel(0);
        } else {
            l = readChannel(0);
            r = readChannel(1);
        }
        *outL = static_cast<int16_t>(std::clamp<long>(std::lround(l * 32767.0), -32768, 32767));
        *outR = static_cast<int16_t>(std::clamp<long>(std::lround(r * 32767.0), -32768, 32767));
    }

    bool EnsureRange(uint64_t first, uint64_t needFrames) {
        const uint64_t have = static_cast<uint64_t>(cache.size() / kOutAudioChannels);
        if (first >= cacheBaseFrame) {
            const uint64_t rel = first - cacheBaseFrame;
            if (rel <= have && needFrames <= have - rel) {
                return true;
            }
        }
        if (first >= srcFrames) return false;
        cacheBaseFrame = first;
        cache.clear();
        uint64_t want = std::max<uint64_t>(needFrames, 4096);
        if (want > srcFrames - first) want = srcFrames - first;
        if (blockAlign == 0) return false;
        std::vector<uint8_t> raw(static_cast<size_t>(want) * blockAlign);
        ifs.clear();
        const uint64_t byteOffset = dataOffset + first * blockAlign;
        ifs.seekg(static_cast<std::streamoff>(byteOffset));
        ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
        const std::streamsize got = ifs.gcount();
        if (got <= 0) return false;
        const uint64_t frames = static_cast<uint64_t>(got) / blockAlign;
        cache.resize(static_cast<size_t>(frames) * kOutAudioChannels);
        for (uint64_t i = 0; i < frames; ++i) {
            ConvertFrame(
                raw.data() + static_cast<size_t>(i) * blockAlign,
                &cache[static_cast<size_t>(i) * kOutAudioChannels],
                &cache[static_cast<size_t>(i) * kOutAudioChannels + 1]);
        }
        return frames > 0;
    }

    // Linear-interpolated stereo sample at fractional source frame `pos`
    // (source frames). Returns false when pos lies outside the track.
    bool Sample(double pos, int16_t& outL, int16_t& outR) {
        if (!(pos >= 0.0) || pos >= static_cast<double>(srcFrames)) return false;
        const uint64_t i0 = static_cast<uint64_t>(std::floor(pos));
        double frac = pos - static_cast<double>(i0);
        uint64_t i1 = i0;
        if (frac > 1e-9 && i0 + 1 < srcFrames) {
            i1 = i0 + 1;
        } else {
            frac = 0.0;
        }
        if (!EnsureRange(i0, i1 - i0 + 1)) return false;
        const size_t off = static_cast<size_t>(i0 - cacheBaseFrame) * kOutAudioChannels;
        const int16_t l0 = cache[off];
        const int16_t r0 = cache[off + 1];
        if (i1 == i0) {
            outL = l0;
            outR = r0;
        } else {
            const int16_t l1 = cache[off + 2];
            const int16_t r1 = cache[off + 3];
            outL = static_cast<int16_t>(std::clamp<long>(
                std::lround(static_cast<double>(l0) * (1.0 - frac) + static_cast<double>(l1) * frac), -32768, 32767));
            outR = static_cast<int16_t>(std::clamp<long>(
                std::lround(static_cast<double>(r0) * (1.0 - frac) + static_cast<double>(r1) * frac), -32768, 32767));
        }
        return true;
    }
};

// ---------------------------------------------------------------------------
// External MP4 audio reader: decodes the first audio stream to 48 kHz stereo
// s16 either through Media Foundation's own converter chain (preferred) or via
// the software PcmStereoResampler fallback, exposed as a seekable 48 kHz frame
// buffer with linear interpolation at fractional positions.
// ---------------------------------------------------------------------------

struct Mp4PcmReader {
    ComPtr<IMFSourceReader> reader;
    bool valid = false;
    bool eos = false;
    bool needsSeek = true;
    bool mfConverted = false;      // MF delivers 48k stereo s16 directly
    uint32_t inRate = 0;
    uint32_t inChannels = 0;
    uint32_t inBits = 0;
    bool inFloat = false;
    PcmStereoResampler resampler;
    std::vector<int16_t> buf;      // interleaved stereo frames
    int64_t bufStartFrame = 0;     // 48k frame index of buf[0]
    bool anchored = false;
    int64_t requestedFrame = 0;
    std::string error;

    int64_t BufferedFrames() const { return static_cast<int64_t>(buf.size() / kOutAudioChannels); }

    bool Open(const std::filesystem::path& p) {
        ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 1);
        ComPtr<IMFSourceReader> newReader;
        HRESULT hr = MFCreateSourceReaderFromURL(p.wstring().c_str(), attrs.Get(), &newReader);
        if (FAILED(hr) || !newReader) {
            error = "无法打开外部音频：" + FormatHResult(hr);
            return false;
        }
        ComPtr<IMFMediaType> nativeAud;
        if (FAILED(newReader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &nativeAud)) || !nativeAud) {
            error = "外部媒体没有音轨";
            return false;
        }
        newReader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        newReader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

        ComPtr<IMFMediaType> pcmType;
        MFCreateMediaType(&pcmType);
        pcmType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        pcmType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        pcmType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kOutAudioBitsPerSample);
        pcmType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kOutAudioSampleRate);
        pcmType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kOutAudioChannels);
        pcmType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kOutAudioBlockAlign);
        pcmType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kOutAudioSampleRate * kOutAudioBlockAlign);
        if (SUCCEEDED(newReader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, pcmType.Get()))) {
            mfConverted = true;
        } else {
            // Fallback: native PCM16 / float32 / unconstrained PCM + software resampler.
            auto tryFallback = [&](const GUID& subType, uint32_t bitsHint) -> bool {
                ComPtr<IMFMediaType> fb;
                MFCreateMediaType(&fb);
                fb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                fb->SetGUID(MF_MT_SUBTYPE, subType);
                if (bitsHint > 0) fb->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, bitsHint);
                if (FAILED(newReader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, fb.Get()))) {
                    return false;
                }
                ComPtr<IMFMediaType> cur;
                if (FAILED(newReader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) || !cur) {
                    return false;
                }
                UINT32 rate = 0, ch = 0, bits = 0;
                GUID sub = GUID_NULL;
                if (FAILED(cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate)) ||
                    FAILED(cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch)) ||
                    FAILED(cur->GetGUID(MF_MT_SUBTYPE, &sub))) {
                    return false;
                }
                if (FAILED(cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits)) || bits == 0) {
                    bits = (sub == MFAudioFormat_Float) ? 32u : 16u;
                }
                inRate = rate;
                inChannels = ch;
                inBits = bits;
                inFloat = (sub == MFAudioFormat_Float);
                return inRate > 0 && inChannels > 0;
            };
            if (tryFallback(MFAudioFormat_PCM, 16u) ||
                tryFallback(MFAudioFormat_Float, 32u) ||
                tryFallback(MFAudioFormat_PCM, 0u)) {
                mfConverted = false;
                resampler.Reset(inRate, inChannels, inBits, inFloat, kOutAudioSampleRate);
            } else {
                error = "外部媒体音轨无法协商为可解码 PCM 格式";
                return false;
            }
        }
        reader = newReader;
        valid = true;
        return true;
    }

    void Seek(int64_t frame) {
        requestedFrame = frame;
        if (reader) {
            PROPVARIANT pos;
            PropVariantInit(&pos);
            pos.vt = VT_I8;
            pos.hVal.QuadPart = static_cast<LONGLONG>(
                static_cast<double>(std::max<int64_t>(0, frame)) * 1e7 / static_cast<double>(kOutAudioSampleRate));
            reader->SetCurrentPosition(GUID_NULL, pos);
            PropVariantClear(&pos);
        }
        eos = false;
        needsSeek = false;
        anchored = false;
        buf.clear();
        if (!mfConverted) resampler.Reset(inRate, inChannels, inBits, inFloat, kOutAudioSampleRate);
    }

    // Reads one MF sample and appends its converted frames to buf.
    // Returns false at EOS or on error.
    bool PullOneSample() {
        if (eos || !reader) return false;
        DWORD streamIdx = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        const HRESULT hr = reader->ReadSample(
            MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &streamIdx, &flags, &ts, &sample);
        if (FAILED(hr)) {
            error = "读取外部音频失败：" + FormatHResult(hr);
            eos = true;
            return false;
        }
        if (flags & MF_SOURCE_READERF_ERROR) {
            error = "外部音频解码器报告错误";
            eos = true;
            return false;
        }
        if (!sample) {
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) eos = true;
            return !eos;
        }
        ComPtr<IMFMediaBuffer> bufMf;
        if (FAILED(sample->ConvertToContiguousBuffer(&bufMf)) || !bufMf) {
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) eos = true;
            return !eos;
        }
        BYTE* data = nullptr;
        DWORD len = 0;
        if (FAILED(bufMf->Lock(&data, nullptr, &len)) || !data) {
            error = "无法访问外部音频缓冲";
            eos = true;
            return false;
        }
        std::vector<int16_t> pcm;
        if (mfConverted) {
            const size_t frames = static_cast<size_t>(len) / (kOutAudioChannels * sizeof(int16_t));
            pcm.resize(frames * kOutAudioChannels);
            if (frames) std::memcpy(pcm.data(), data, frames * kOutAudioChannels * sizeof(int16_t));
        } else {
            pcm = resampler.Process(data, len);
        }
        bufMf->Unlock();
        if (!anchored) {
            // Anchor the buffer on the first decoded sample's presentation time.
            bufStartFrame = static_cast<int64_t>(std::llround(
                static_cast<double>(ts) * static_cast<double>(kOutAudioSampleRate) / 1e7));
            // Guard against sources that re-base timestamps after a seek.
            if (std::llabs(bufStartFrame - requestedFrame) > 10LL * kOutAudioSampleRate) {
                bufStartFrame = requestedFrame;
            }
            anchored = true;
        }
        buf.insert(buf.end(), pcm.begin(), pcm.end());
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            eos = true;
            return false;
        }
        return true;
    }

    // Makes [startFrame, startFrame + count) available (or everything up to EOS).
    bool EnsureRange(int64_t startFrame, int64_t count) {
        if (!valid) return false;
        if (needsSeek) {
            Seek(startFrame);
        } else if (anchored && !buf.empty() && startFrame < bufStartFrame) {
            Seek(startFrame); // backwards
        } else if (anchored && !buf.empty() &&
                   startFrame - (bufStartFrame + BufferedFrames()) > kAudioSeekGapFrames) {
            Seek(startFrame); // large forward gap
        }
        // Drop frames that are far behind the request to bound memory.
        if (!buf.empty()) {
            const int64_t keepFrom = startFrame - kAudioKeepBehindFrames;
            if (keepFrom > bufStartFrame) {
                const int64_t drop = std::min<int64_t>(keepFrom - bufStartFrame, BufferedFrames());
                buf.erase(buf.begin(), buf.begin() + static_cast<size_t>(drop) * kOutAudioChannels);
                bufStartFrame += drop;
            }
        }
        while (!eos && !(anchored && bufStartFrame + BufferedFrames() >= startFrame + count)) {
            if (!PullOneSample()) break;
        }
        if (anchored && startFrame >= bufStartFrame && startFrame + count <= bufStartFrame + BufferedFrames()) {
            return true;
        }
        // Partial availability at EOS is fine as long as the first frame exists.
        return anchored && startFrame >= bufStartFrame && startFrame < bufStartFrame + BufferedFrames();
    }

    // Linear-interpolated stereo sample at fractional 48 kHz frame position.
    bool Sample(double pos, int16_t& outL, int16_t& outR) {
        if (!valid || !(pos >= 0.0)) return false;
        const int64_t i0 = static_cast<int64_t>(std::floor(pos));
        double frac = pos - static_cast<double>(i0);
        if (!EnsureRange(i0, frac > 1e-9 ? 2 : 1)) return false;
        const size_t off = static_cast<size_t>(i0 - bufStartFrame) * kOutAudioChannels;
        const int16_t l0 = buf[off];
        const int16_t r0 = buf[off + 1];
        if (frac <= 1e-9 || off + 3 >= buf.size()) {
            outL = l0;
            outR = r0;
        } else {
            const int16_t l1 = buf[off + 2];
            const int16_t r1 = buf[off + 3];
            outL = static_cast<int16_t>(std::clamp<long>(
                std::lround(static_cast<double>(l0) * (1.0 - frac) + static_cast<double>(l1) * frac), -32768, 32767));
            outR = static_cast<int16_t>(std::clamp<long>(
                std::lround(static_cast<double>(r0) * (1.0 - frac) + static_cast<double>(r1) * frac), -32768, 32767));
        }
        return true;
    }
};

// ---------------------------------------------------------------------------
// Export plan & audio mixer
// ---------------------------------------------------------------------------

struct ExportSegment {
    int clipIndex = -1;
    int sourceIndex = -1; // index into plan.sources (-1 for Black)
    EditClipKind kind = EditClipKind::Black;
    int64_t outStart100ns = 0;
    int64_t outEnd100ns = 0;
    int64_t srcStart100ns = 0;
    const EditClip* clip = nullptr;
};

struct TimelineAudioMixer {
    struct SourceAudio {
        std::string sourceId;
        bool isScreen = false;
        TrackClockModel screenClock{}; // screen media time -> project reference clock
        std::vector<WavTrackReader> wavTracks; // package tracks (screen only)
        std::unique_ptr<Mp4PcmReader> mp4;     // external media audio
        bool opened = false;
        bool silent = false;
    };

    std::vector<SourceAudio> sources;
    std::vector<ExportSegment> segments;
    int64_t rangeStart100ns = 0;
    size_t segCursor = 0;
    const std::atomic<bool>* cancelFlag = nullptr;
    std::vector<std::string>* warnings = nullptr;
    std::string screenSourceId;

    SourceAudio* FindById(const std::string& sourceId) {
        for (auto& s : sources) {
            if (s.sourceId == sourceId) return &s;
        }
        return nullptr;
    }

    SourceAudio* FindOrAdd(const std::string& sourceId, bool isScreen) {
        for (auto& s : sources) {
            if (s.sourceId == sourceId) return &s;
        }
        SourceAudio s{};
        s.sourceId = sourceId;
        s.isScreen = isScreen;
        sources.push_back(std::move(s));
        return &sources.back();
    }

    const ExportSegment* SegmentAt(int64_t t100ns) {
        while (segCursor + 1 < segments.size() && segments[segCursor].outEnd100ns <= t100ns) ++segCursor;
        while (segCursor > 0 && segments[segCursor].outStart100ns > t100ns) --segCursor;
        const ExportSegment& s = segments[segCursor];
        if (t100ns >= s.outStart100ns && t100ns < s.outEnd100ns) return &s;
        for (const auto& seg : segments) {
            if (t100ns >= seg.outStart100ns && t100ns < seg.outEnd100ns) return &seg;
        }
        return nullptr;
    }

    // Renders `frames` 48 kHz stereo output frames starting at outStart100ns
    // (relative to the export range start). Every output sample is mapped
    // exactly from its own timestamp: source = MapOutputTimeToClipSource(clip,
    // rangeStart + t); speed != 1 therefore yields a linear pitch-shifting
    // resample. Freeze/Black segments are silent.
    bool Render(int64_t outStart100ns, uint32_t frames, int16_t* stereo) {
        std::memset(stereo, 0, static_cast<size_t>(frames) * kOutAudioChannels * sizeof(int16_t));
        for (uint32_t n = 0; n < frames; ++n) {
            if (cancelFlag && (n & 0xFF) == 0 && cancelFlag->load()) return false;
            const int64_t t = OutputSampleTime100ns(n, outStart100ns);
            const ExportSegment* seg = SegmentAt(t);
            if (!seg || seg->kind != EditClipKind::Media || !seg->clip) continue;
            SourceAudio* saPtr = FindById(seg->clip->sourceId);
            if (!saPtr) continue;
            SourceAudio& sa = *saPtr;
            if (sa.silent) continue;
            if (!sa.opened) {
                if (!OpenSourceAudio(sa)) {
                    sa.silent = true;
                    continue;
                }
            }
            const int64_t srcT = MapOutputTimeToClipSource(*seg->clip, rangeStart100ns + t);
            int32_t accL = 0;
            int32_t accR = 0;
            int16_t l = 0;
            int16_t r = 0;
            if (sa.isScreen) {
                const int64_t ref100ns = sa.screenClock.MapTrackTime100ns(srcT);
                for (auto& track : sa.wavTracks) {
                    const int64_t track100ns = track.clock.InverseMapTrackTime100ns(ref100ns);
                    const double pos = static_cast<double>(track100ns) * static_cast<double>(track.sampleRate) / 1e7;
                    if (track.Sample(pos, l, r)) {
                        accL += l;
                        accR += r;
                    }
                }
            } else if (sa.mp4) {
                const double pos = static_cast<double>(srcT) * static_cast<double>(kOutAudioSampleRate) / 1e7;
                if (sa.mp4->Sample(pos, l, r)) {
                    accL += l;
                    accR += r;
                }
            }
            stereo[n * kOutAudioChannels] = static_cast<int16_t>(std::clamp(accL, -32768, 32767));
            stereo[n * kOutAudioChannels + 1] = static_cast<int16_t>(std::clamp(accR, -32768, 32767));
        }
        return true;
    }

    // Lazily binds a source's audio. `bindScreen` supplies the package WAV
    // tracks for the screen source; `bindExternal` opens the MP4 audio.
    std::function<bool(SourceAudio&)> bindScreen;
    std::function<bool(SourceAudio&)> bindExternal;

    bool OpenSourceAudio(SourceAudio& sa) {
        sa.opened = true;
        if (sa.isScreen ? (bindScreen && bindScreen(sa)) : (bindExternal && bindExternal(sa))) {
            return !sa.silent;
        }
        return false;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Public helpers (pure)
// ---------------------------------------------------------------------------

const char* ToString(TimelineExportResolution value) noexcept {
    switch (value) {
        case TimelineExportResolution::P1080: return "1080p";
        case TimelineExportResolution::P1440: return "1440p";
        case TimelineExportResolution::P2160: return "4k";
        case TimelineExportResolution::Original: break;
    }
    return "original";
}

bool ParseTimelineExportResolution(const std::string& text, TimelineExportResolution& out) noexcept {
    const std::string s = LowerAscii(text);
    if (s == "original" || s == "source" || s == "orig") { out = TimelineExportResolution::Original; return true; }
    if (s == "1080p" || s == "1080" || s == "fhd") { out = TimelineExportResolution::P1080; return true; }
    if (s == "1440p" || s == "1440" || s == "qhd") { out = TimelineExportResolution::P1440; return true; }
    if (s == "4k" || s == "2160p" || s == "2160" || s == "uhd") { out = TimelineExportResolution::P2160; return true; }
    return false;
}

const char* ToString(TimelineExportQuality value) noexcept {
    switch (value) {
        case TimelineExportQuality::Compact: return "compact";
        case TimelineExportQuality::Master: return "master";
        case TimelineExportQuality::High: break;
    }
    return "high";
}

bool ParseTimelineExportQuality(const std::string& text, TimelineExportQuality& out) noexcept {
    const std::string s = LowerAscii(text);
    if (s == "compact" || s == "small" || s == "space" || s == "体积优先" || s == "体积") {
        out = TimelineExportQuality::Compact;
        return true;
    }
    if (s == "high" || s == "quality" || s == "高质量") {
        out = TimelineExportQuality::High;
        return true;
    }
    if (s == "master" || s == "ultimate" || s == "max" || s == "极致") {
        out = TimelineExportQuality::Master;
        return true;
    }
    return false;
}

QualityPreset ToQualityPreset(TimelineExportQuality value) noexcept {
    switch (value) {
        case TimelineExportQuality::Compact: return QualityPreset::Low;
        case TimelineExportQuality::Master: return QualityPreset::Master;
        case TimelineExportQuality::High: break;
    }
    return QualityPreset::High;
}

const char* TimelineExportQualityLabel(TimelineExportQuality value) noexcept {
    switch (value) {
        case TimelineExportQuality::Compact: return "体积优先";
        case TimelineExportQuality::Master: return "极致";
        case TimelineExportQuality::High: break;
    }
    return "高质量";
}

bool ParseVideoCodec(const std::string& text, VideoCodec& out) noexcept {
    const std::string s = LowerAscii(text);
    if (s == "h264" || s == "h.264" || s == "avc" || s == "avc1" || s == "x264") {
        out = VideoCodec::H264;
        return true;
    }
    if (s == "hevc" || s == "h265" || s == "h.265" || s == "hev1" || s == "hvc1" || s == "x265") {
        out = VideoCodec::Hevc;
        return true;
    }
    return false;
}

Dimensions TimelineExportResolutionBox(TimelineExportResolution resolution) noexcept {
    switch (resolution) {
        case TimelineExportResolution::P1080: return Dimensions{1920u, 1080u};
        case TimelineExportResolution::P1440: return Dimensions{2560u, 1440u};
        case TimelineExportResolution::P2160: return Dimensions{3840u, 2160u};
        case TimelineExportResolution::Original: break;
    }
    return Dimensions{0u, 0u};
}

Dimensions ResolveTimelineExportDimensions(
    uint32_t primaryWidth,
    uint32_t primaryHeight,
    TimelineExportResolution resolution) noexcept {
    // A preset is the output frame size (same convention as the v0.7
    // ResolveOutputDimensions + ComputeVideoDestRect pair): the primary source
    // is fitted inside the box (letterbox / pillarbox) by the renderer, so a
    // "1080p" export is always 1920x1080 regardless of the recording's aspect.
    if (resolution != TimelineExportResolution::Original) {
        const Dimensions box = TimelineExportResolutionBox(resolution);
        return AlignEvenDimensions(box.width, box.height);
    }
    uint32_t w = (primaryWidth >= 2) ? primaryWidth : 1920u;
    uint32_t h = (primaryHeight >= 2) ? primaryHeight : 1080u;
    return AlignEvenDimensions(w, h);
}

ResolvedCanvasDimensions ResolveTimelineExportCanvasDimensions(
    const EditTimeline& timeline,
    uint32_t primaryWidth,
    uint32_t primaryHeight,
    TimelineExportResolution resolution,
    VideoCodec codec) noexcept {
    return scene_pipeline::ResolveTimelineCanvasDimensions(
        timeline, primaryWidth, primaryHeight, resolution, codec);
}

FittedRect TimelineExportLetterboxRect(
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    uint32_t outputWidth,
    uint32_t outputHeight) noexcept {
    return export_detail::LetterboxDstRect(sourceWidth, sourceHeight, outputWidth, outputHeight);
}

TimelineExportRange ResolveTimelineExportRange(const EditTimeline& timeline, const TimelineExportOptions& options) noexcept {
    TimelineExportRange range{};
    const int64_t total = timeline.Duration100ns();
    if (options.rangeStart100ns < 0 || options.rangeStart100ns >= total) return range;
    int64_t end = (options.rangeEnd100ns < 0) ? total : std::min(options.rangeEnd100ns, total);
    if (end <= options.rangeStart100ns) return range;
    range.start100ns = options.rangeStart100ns;
    range.end100ns = end;
    return range;
}

ErrorInfo ValidateTimelineExportOptions(const TimelineExportOptions& options, const EditTimeline& timeline) {
    if (options.fps != 30u && options.fps != 60u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出帧率仅支持 30 或 60 fps。");
    }
    if (options.bitrateMbpsOverride > kMaxExportBitrateMbps) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出码率超出允许范围（1–200 Mbps）。");
    }
    const std::vector<ErrorInfo> structural = ValidateEditTimeline(timeline);
    if (!structural.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线结构无效：" + JoinErrors(structural));
    }
    if (timeline.clips.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线为空，没有可导出的片段。");
    }
    const int64_t total = timeline.Duration100ns();
    if (options.rangeStart100ns < 0 || options.rangeStart100ns >= total) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围起点超出时间线（0–" + std::to_string(total) + "）。");
    }
    if (options.rangeEnd100ns >= 0) {
        if (options.rangeEnd100ns <= options.rangeStart100ns) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围终点必须大于起点。");
        }
        if (options.rangeEnd100ns > total) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围终点超出时间线末尾。");
        }
    }
    return ErrorInfo::Success();
}

Result<TimelineExportEstimate> EstimateTimelineExport(
    const EditTimeline& timeline,
    const TimelineExportOptions& options,
    uint32_t primaryWidth,
    uint32_t primaryHeight) {
    const ErrorInfo valid = ValidateTimelineExportOptions(options, timeline);
    if (!valid.Ok()) return Result<TimelineExportEstimate>::Failure(valid);
    const TimelineExportRange range = ResolveTimelineExportRange(timeline, options);
    if (range.Duration100ns() <= 0) {
        return Result<TimelineExportEstimate>::Failure(ErrorCode::InvalidArgument, "导出范围为空。");
    }
    if ((primaryWidth < 2 || primaryHeight < 2) && !timeline.sources.empty()) {
        for (const auto& source : timeline.sources) {
            if (source.kind == EditSourceKind::Screen && source.width >= 2 && source.height >= 2) {
                primaryWidth = source.width;
                primaryHeight = source.height;
                break;
            }
        }
        if (primaryWidth < 2 || primaryHeight < 2) {
            for (const auto& source : timeline.sources) {
                if (source.width >= 2 && source.height >= 2) {
                    primaryWidth = source.width;
                    primaryHeight = source.height;
                    break;
                }
            }
        }
    }
    const ResolvedCanvasDimensions resolvedDims = ResolveTimelineExportCanvasDimensions(
        timeline, primaryWidth, primaryHeight, options.resolution, options.codec);
    const Dimensions dims{resolvedDims.width, resolvedDims.height};
    const bool hevcCompact = (options.quality == TimelineExportQuality::Compact && options.codec == VideoCodec::Hevc);
    const uint32_t bitrate = ComputeTargetBitrateMbps(
        dims.width, dims.height, options.fps, ToQualityPreset(options.quality), options.codec,
        options.bitrateMbpsOverride, hevcCompact);
    const double durationSec = static_cast<double>(range.Duration100ns()) / 1e7;
    const double audioKbps = options.includeAudio ? static_cast<double>(kTimelineExportAudioKbps) : 0.0;
    // +3% container/muxer overhead, matching typical MP4 muxing overhead.
    const double bytes = durationSec * (static_cast<double>(bitrate) * 1'000'000.0 / 8.0 + audioKbps * 1000.0 / 8.0) * 1.03;
    TimelineExportEstimate est{};
    est.duration100ns = range.Duration100ns();
    est.width = dims.width;
    est.height = dims.height;
    est.fps = options.fps;
    est.codec = options.codec;
    est.quality = options.quality;
    est.videoBitrateMbps = bitrate;
    est.audioKbps = options.includeAudio ? kTimelineExportAudioKbps : 0u;
    est.hevcSpaceSaving = hevcCompact;
    est.clampedForCodec = resolvedDims.clampedForCodec;
    est.rawCanvasWidth = resolvedDims.rawWidth;
    est.rawCanvasHeight = resolvedDims.rawHeight;
    est.estimatedSizeBytes = static_cast<uint64_t>(std::clamp<double>(bytes, 0.0, 1e18));
    return Result<TimelineExportEstimate>::Success(est);
}

bool IsTimelineExportFastPathEligible(
    const EditTimeline& timeline,
    const TimelineExportOptions& options,
    uint32_t primaryFpsNum,
    uint32_t primaryFpsDen) noexcept {
    if (options.estimateOnly) return false;
    if (!options.includeAudio || !options.includeCamera) return false;
    if (options.resolution != TimelineExportResolution::Original) return false;
    if (options.codec != VideoCodec::H264) return false;
    if (options.quality != TimelineExportQuality::High) return false;
    if (options.bitrateMbpsOverride != 0) return false;
    if (options.rangeStart100ns != 0 || (options.rangeEnd100ns >= 0 && options.rangeEnd100ns != timeline.Duration100ns())) {
        return false;
    }
    if (timeline.clips.size() != 1) return false;
    const EditClip& clip = timeline.clips.front();
    if (clip.kind != EditClipKind::Media || clip.speed != 1.0 || clip.sourceIn100ns != 0) return false;
    const EditMediaSource* source = timeline.FindSource(clip.sourceId);
    if (!source || source->kind != EditSourceKind::Screen || source->external) return false;
    if (source->duration100ns > 0 && clip.sourceOut100ns != source->duration100ns) return false;
    if (primaryFpsNum == 0) return false;
    // A camera-motion or v0.10 scene track needs the GPU compositor; the v0.7 exporter cannot render it.
    if (!options.disableMotion && !IsMotionIdentity(timeline.motion)) return false;
    if (!IsSceneIdentity(timeline.scene)) return false;
    const uint32_t sourceFps = static_cast<uint32_t>(std::lround(
        static_cast<double>(primaryFpsNum) / static_cast<double>(std::max(1u, primaryFpsDen))));
    return sourceFps == options.fps;
}

// ---------------------------------------------------------------------------
// Export
// ---------------------------------------------------------------------------

TimelineExportResult ExportEditTimelineToMp4(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const std::string& outputPathUtf8,
    const TimelineExportOptions* options)
{
    TimelineExportResult res{};
    const TimelineExportOptions opts = options ? *options : TimelineExportOptions{};
    auto isCancelled = [&]() -> bool {
        return opts.cancelFlag && opts.cancelFlag->load();
    };
    double lastProgress = -1.0;
    auto reportProgress = [&](double p) {
        if (!opts.progressCallback) return;
        p = std::clamp(p, 0.0, 1.0);
        if (p < lastProgress) p = lastProgress;
        if (lastProgress < 0.0 || p >= 1.0 || p - lastProgress >= 0.005) {
            lastProgress = p;
            opts.progressCallback(p);
        }
    };
    if (isCancelled()) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
        return res;
    }
    reportProgress(0.0);

    ErrorInfo valid = ValidateTimelineExportOptions(opts, timeline);
    if (!valid.Ok()) {
        res.error = valid;
        return res;
    }
    const std::vector<ErrorInfo> missing = ValidateEditSourceFiles(timeline, packageDirUtf8);
    if (!missing.empty()) {
        res.error = ErrorInfo::Make(ErrorCode::IoError, "时间线引用的媒体文件缺失或无效：" + JoinErrors(missing) +
            "。请使用 --timeline-relink 重新链接后再导出。");
        return res;
    }

    const std::filesystem::path projectDir = PathFromUtf8(packageDirUtf8);
    std::error_code ec;

    // Probe the primary source (dimensions / fps) once; the estimate needs it
    // and the fast-path check needs the exact source frame rate.
    uint32_t primaryW = 0;
    uint32_t primaryH = 0;
    uint32_t primaryFpsNum = 0;
    uint32_t primaryFpsDen = 1;
    {
        const EditMediaSource* primary = timeline.PrimaryScreenSource();
        const EditMediaSource* probeTarget = primary;
        if (!probeTarget && !timeline.sources.empty()) probeTarget = &timeline.sources.front();
        if (probeTarget) {
            primaryW = probeTarget->width;
            primaryH = probeTarget->height;
            primaryFpsNum = static_cast<uint32_t>(std::lround(probeTarget->fps));
            primaryFpsDen = 1;
            auto probeRes = ResolveEditSourcePathUtf8(*probeTarget, packageDirUtf8);
            if (probeRes.Ok() && std::filesystem::is_regular_file(PathFromUtf8(probeRes.value), ec)) {
                MediaProbeInfo probe = ProbeMp4MediaInfo(probeRes.value, opts.cancelFlag);
                if (probe.valid && probe.hasVideo) {
                    if (probe.videoWidth >= 2 && probe.videoHeight >= 2) {
                        primaryW = probe.videoWidth;
                        primaryH = probe.videoHeight;
                    }
                    if (probe.fpsNum > 0 && probe.fpsDen > 0) {
                        primaryFpsNum = probe.fpsNum;
                        primaryFpsDen = probe.fpsDen;
                    }
                }
            }
        }
    }
    if (isCancelled()) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
        return res;
    }

    auto estRes = EstimateTimelineExport(timeline, opts, primaryW, primaryH);
    if (!estRes.Ok()) {
        res.error = estRes.error;
        return res;
    }
    res.estimate = estRes.value;
    if (opts.estimateOnly) {
        res.success = true;
        return res;
    }

    const TimelineExportRange range = ResolveTimelineExportRange(timeline, opts);

    // Output path (same rules as v0.7: directory -> <stem>.mp4, wrong extension fixed).
    std::string manifestName;
    {
        auto manifestRes = ReadProjectManifest(packageDirUtf8);
        if (manifestRes.Ok()) manifestName = manifestRes.value.name;
    }
    auto outRes = ResolveExportOutputPath(packageDirUtf8, manifestName, outputPathUtf8);
    if (!outRes.Ok()) {
        res.error = outRes.error;
        return res;
    }
    const std::filesystem::path outputPath = PathFromUtf8(outRes.value);
    for (const auto& source : timeline.sources) {
        auto sp = ResolveEditSourcePathUtf8(source, packageDirUtf8);
        if (sp.Ok() && AreSameFilePath(sp.value, outRes.value)) {
            res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "导出 MP4 路径不能与时间线引用的媒体文件相同：" + sp.value);
            return res;
        }
    }
    if (outputPath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(outputPath.parent_path()));
        if (!dirErr.Ok()) {
            res.error = dirErr;
            return res;
        }
    }

    // Fast path: identical to the v0.7 single-segment export -> delegate so the
    // output stays byte-compatible with ExportProjectToMp4.
    if (IsTimelineExportFastPathEligible(timeline, opts, primaryFpsNum, primaryFpsDen)) {
        ProjectExportOptions projOpts{};
        projOpts.cancelFlag = opts.cancelFlag;
        projOpts.progressCallback = opts.progressCallback;
        projOpts.tempFileTag = opts.tempFileTag;
        projOpts.useCompositorOverride = opts.useCompositorOverride;
        projOpts.compositorOverride = opts.compositorOverride;
        ProjectExportResult legacy = ExportProjectToMp4(packageDirUtf8, outRes.value, &projOpts);
        res.success = legacy.success;
        res.cancelled = legacy.cancelled;
        res.error = legacy.error;
        res.outputPath = legacy.outputPath;
        res.fileSizeBytes = legacy.fileSizeBytes;
        res.usedFastPath = true;
        res.compositorApplied = legacy.compositorApplied;
        res.warnings = std::move(legacy.warnings);
        return res;
    }

    // ------------------------------------------------------------------
    // Full multi-segment pipeline
    // ------------------------------------------------------------------
    ScopedMfInit mfGuard;
    if (!mfGuard.MfStarted()) {
        res.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "Media Foundation 初始化失败：" + FormatHResult(mfGuard.MfHresult()));
        return res;
    }

    auto manifestRes = ReadProjectManifest(packageDirUtf8);
    if (!manifestRes.Ok()) {
        res.error = manifestRes.error;
        return res;
    }
    const ProjectManifest& manifest = manifestRes.value;
    const ProjectTrack* screenTrack = FindProjectTrack(manifest, ProjectTrackType::Screen);
    const EditMediaSource* primarySource = timeline.PrimaryScreenSource();

    const ResolvedCanvasDimensions outDims = ResolveTimelineExportCanvasDimensions(
        timeline, primaryW, primaryH, opts.resolution, opts.codec);
    const uint32_t outW = outDims.width;
    const uint32_t outH = outDims.height;
    if (outDims.clampedForCodec) {
        res.warnings.push_back(
            "H.264 编码器边长上限为 4096px，画布已从 " +
            std::to_string(outDims.rawWidth) + "x" + std::to_string(outDims.rawHeight) +
            " 自动等比收敛至 " + std::to_string(outW) + "x" + std::to_string(outH) +
            "（选择 HEVC 可保留原生超高像素）。");
    }
    const bool sceneActive = !IsSceneIdentity(timeline.scene);
    const int64_t totalDur100ns = range.Duration100ns();
    const uint64_t totalVideoFrames = static_cast<uint64_t>(
        (static_cast<uint64_t>(totalDur100ns) * opts.fps + static_cast<uint64_t>(kHnsPerSecond) - 1) /
        static_cast<uint64_t>(kHnsPerSecond));
    const uint64_t totalAudioFrames = static_cast<uint64_t>(std::llround(
        static_cast<double>(totalDur100ns) * static_cast<double>(kOutAudioSampleRate) / 1e7));

    // v0.9 camera motion: every non-black frame goes through the GPU warp, so
    // the compositor is mandatory (no silent degradation) and the camera PiP
    // moves to the GPU path for the whole export to keep one look.
    const bool motionActive = !opts.disableMotion && !IsMotionIdentity(timeline.motion);
    const bool posterWanted = motionActive
        && timeline.motion.opening.preset != OpeningPreset::None
        && timeline.motion.opening.duration100ns > 0
        && timeline.motion.opening.showPoster;
    // The opening poster is the timeline's first non-black picture (what the
    // preview captures at t = 0). A range that starts inside the opening
    // shows it too, so that clip's source needs a reader even when the range
    // itself does not touch the clip.
    const EditClip* posterClip = nullptr;
    if (posterWanted && range.start100ns > 0 && range.start100ns < timeline.motion.opening.duration100ns) {
        for (const EditClip& c : timeline.clips) {
            if (c.kind != EditClipKind::Black && timeline.FindSource(c.sourceId)) {
                posterClip = &c;
                break;
            }
        }
    }
    int posterSourceIndex = -1;

    // Segment plan (clips intersecting the export range, output-clock relative).
    std::vector<ExportSegment> segments;
    std::vector<const EditMediaSource*> planSources;
    std::vector<SourceVideoReader*> readersByPlanIndex;
    std::vector<std::unique_ptr<SourceVideoReader>> readers;
    auto planIndexFor = [&](const EditMediaSource* source) -> int {
        for (size_t i = 0; i < planSources.size(); ++i) {
            if (planSources[i] == source) return static_cast<int>(i);
        }
        planSources.push_back(source);
        readersByPlanIndex.push_back(nullptr);
        return static_cast<int>(planSources.size() - 1);
    };
    for (size_t i = 0; i < timeline.clips.size(); ++i) {
        const EditClip& clip = timeline.clips[i];
        const int64_t cs = clip.timelineStart100ns;
        const int64_t ce = clip.TimelineEnd100ns();
        if (ce <= range.start100ns || cs >= range.end100ns) continue;
        ExportSegment seg{};
        seg.clipIndex = static_cast<int>(i);
        seg.clip = &clip;
        seg.kind = clip.kind;
        seg.outStart100ns = std::max(cs, range.start100ns) - range.start100ns;
        seg.outEnd100ns = std::min(ce, range.end100ns) - range.start100ns;
        seg.srcStart100ns = (clip.kind == EditClipKind::Media)
            ? MapOutputTimeToClipSource(clip, std::max(cs, range.start100ns))
            : clip.sourceIn100ns;
        if (clip.kind != EditClipKind::Black) {
            const EditMediaSource* source = timeline.FindSource(clip.sourceId);
            if (!source) {
                res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "片段 " + clip.id + " 引用了不存在的媒体源。");
                return res;
            }
            seg.sourceIndex = planIndexFor(source);
        }
        segments.push_back(seg);
    }
    if (segments.empty()) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围内没有任何片段。");
        return res;
    }
    if (posterClip) {
        posterSourceIndex = planIndexFor(timeline.FindSource(posterClip->sourceId));
    }

    // Open every referenced source up-front so failures happen before any output is written.
    for (size_t i = 0; i < planSources.size(); ++i) {
        auto sp = ResolveEditSourcePathUtf8(*planSources[i], packageDirUtf8);
        if (!sp.Ok()) {
            res.error = sp.error;
            return res;
        }
        auto reader = std::make_unique<SourceVideoReader>();
        reader->sourceId = planSources[i]->id;
        reader->path = PathFromUtf8(sp.value);
        reader->cancelFlag = opts.cancelFlag;
        ErrorInfo openErr = reader->Open();
        if (!openErr.Ok()) {
            res.error = openErr;
            return res;
        }
        readersByPlanIndex[i] = reader.get();
        readers.push_back(std::move(reader));
    }
    reportProgress(0.03);

    // v0.7 compositor setup (cursor + spring + click + key capsules), evaluated at
    // the mapped source time of the primary screen clip.
    const ResolvedProjectCompositor resolvedCompositor = ResolveEffectiveProjectCompositor(
        manifest, opts.useCompositorOverride ? &opts.compositorOverride : nullptr);
    CompositorSettings compositorSettings = resolvedCompositor.settings;
    const bool screenHasBakedCursor = (screenTrack && screenTrack->cursorMode == "baked");
    const bool hasCaptureMetadata = !resolvedCompositor.legacyCaptureMetadataMissing;
    std::vector<MouseEventRecord> mouseEvents;
    std::vector<KeyEventRecord> keyEvents;
    KeyHintTrack keyHintTrack;
    const bool wantsOverlays = (primarySource != nullptr);
    if (wantsOverlays) {
        const ProjectTrack* mouseTrack = FindProjectTrack(manifest, ProjectTrackType::MouseEvents);
        if (!mouseTrack || mouseTrack->enabled) {
            const std::filesystem::path mousePath = projectDir / PathFromUtf8(
                (mouseTrack && !mouseTrack->path.empty()) ? mouseTrack->path : std::string("events/mouse.jsonl"));
            if (std::filesystem::is_regular_file(mousePath, ec)) {
                auto mEvRes = LoadMouseEventsJsonl(PathToUtf8(mousePath), opts.cancelFlag);
                if (mEvRes.Ok()) {
                    mouseEvents = std::move(mEvRes.value);
                } else if (mEvRes.error.code == ErrorCode::Cancelled) {
                    res.cancelled = true;
                    res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
                    return res;
                }
            }
        }
        const ProjectTrack* keyTrack = FindProjectTrack(manifest, ProjectTrackType::KeyEvents);
        if (!keyTrack || keyTrack->enabled) {
            const std::filesystem::path keyPath = projectDir / PathFromUtf8(
                (keyTrack && !keyTrack->path.empty()) ? keyTrack->path : std::string("events/keys.jsonl"));
            if (std::filesystem::is_regular_file(keyPath, ec)) {
                auto kEvRes = LoadKeyEventsJsonl(PathToUtf8(keyPath), opts.cancelFlag);
                if (kEvRes.Ok()) {
                    keyEvents = std::move(kEvRes.value);
                    keyHintTrack.Build(keyEvents);
                } else if (kEvRes.error.code == ErrorCode::Cancelled) {
                    res.cancelled = true;
                    res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
                    return res;
                }
            }
        }
        if (!resolvedCompositor.notice.empty() && !mouseEvents.empty()) {
            res.warnings.push_back(resolvedCompositor.notice);
        }
        if (screenHasBakedCursor && !compositorSettings.forceCursorOnBakedTrack &&
            compositorSettings.cursorEnabled && !mouseEvents.empty()) {
            res.warnings.push_back("源屏幕轨已包含原始硬件光标（cursorMode=baked），已默认跳过后期矢量光标绘制以避免重影。");
            compositorSettings.cursorEnabled = false;
        }
    }
    const bool cursorOverlayWanted =
        !mouseEvents.empty() && compositorSettings.cursorEnabled &&
        compositorSettings.cursorShape != CursorShapeOverride::Hidden;
    const bool clickOverlayWanted =
        !mouseEvents.empty() && compositorSettings.clickEffect != ClickEffectStyle::None &&
        compositorSettings.clickOpacity > 1e-3f;
    const bool keyHintOverlayWanted =
        !keyHintTrack.IsEmpty() && compositorSettings.keyHintsVisible &&
        compositorSettings.keyHintOpacity > 1e-3f;
    const bool needsCompositing = cursorOverlayWanted || clickOverlayWanted || keyHintOverlayWanted;
    bool posterCaptured = false;

    ZeroPhaseSpringTrack cursorTrack;
    SharedFrameCompositor frameCompositor;
    bool compositorActive = false;
    if (needsCompositing || motionActive || sceneActive) {
        if (cursorOverlayWanted || clickOverlayWanted) {
            CursorCoordinateMapper mapper{};
            mapper.captureOriginX = (screenTrack && hasCaptureMetadata) ? screenTrack->captureOriginX : 0;
            mapper.captureOriginY = (screenTrack && hasCaptureMetadata) ? screenTrack->captureOriginY : 0;
            if (screenTrack && screenTrack->captureWidth > 0 && screenTrack->captureHeight > 0) {
                mapper.captureWidth = screenTrack->captureWidth;
                mapper.captureHeight = screenTrack->captureHeight;
            } else if (screenTrack && screenTrack->width > 0 && screenTrack->height > 0) {
                mapper.captureWidth = screenTrack->width;
                mapper.captureHeight = screenTrack->height;
            } else {
                mapper.captureWidth = sceneActive && primaryW >= 2u ? primaryW : outW;
                mapper.captureHeight = sceneActive && primaryH >= 2u ? primaryH : outH;
            }
            mapper.outputWidth = sceneActive && primaryW >= 2u ? primaryW : outW;
            mapper.outputHeight = sceneActive && primaryH >= 2u ? primaryH : outH;
            double sourceDurationSec = manifest.durationSec;
            if (primarySource && primarySource->duration100ns > 0) {
                sourceDurationSec = std::max(sourceDurationSec, static_cast<double>(primarySource->duration100ns) / 1e7);
            }
            ErrorInfo buildErr = cursorTrack.Build(
                mouseEvents, mapper, compositorSettings.smoothPreset, sourceDurationSec, opts.cancelFlag);
            if (!buildErr.Ok()) {
                res.cancelled = (buildErr.code == ErrorCode::Cancelled);
                res.error = res.cancelled ? ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。") : buildErr;
                return res;
            }
        }
        ErrorInfo initErr = frameCompositor.Initialize(outW, outH);
        if (!initErr.Ok()) {
            if (motionActive || sceneActive) {
                res.error = ErrorInfo::Make(
                    initErr.code, "运镜/场景导出需要 GPU 合成器，初始化失败：" + initErr.message);
                return res;
            }
            res.warnings.push_back("GPU 共享帧合成器初始化失败，已降级为跳过光标与特效合成：" + initErr.message);
        } else {
            compositorActive = true;
        }
    }
    const MotionQuality motionQuality = ResolveMotionQuality(
        compositorActive && frameCompositor.IsHardwareAccelerated(), timeline.motion);

    // Camera PiP follows the primary screen source clock (frozen with Freeze clips).
    const ProjectTrack* cameraTrack = FindProjectTrack(manifest, ProjectTrackType::Camera);
    TrackClockModel screenClock{};
    if (screenTrack) {
        screenClock.sourceTimeScale =
            (std::isfinite(screenTrack->sourceTimeScale) && screenTrack->sourceTimeScale > 0.0)
                ? screenTrack->sourceTimeScale : 1.0;
        screenClock.offset100ns = screenTrack->offset100ns;
    }
    CameraFrameReader cameraReader;
    cameraReader.clock.sourceTimeScale =
        (cameraTrack && std::isfinite(cameraTrack->sourceTimeScale) && cameraTrack->sourceTimeScale > 0.0)
            ? cameraTrack->sourceTimeScale : 1.0;
    cameraReader.clock.offset100ns = cameraTrack ? cameraTrack->offset100ns : 0;
    bool hasCamera = false;
    if (opts.includeCamera && primarySource && cameraTrack && cameraTrack->enabled) {
        const std::filesystem::path cameraPath = projectDir / PathFromUtf8(cameraTrack->path);
        if (std::filesystem::is_regular_file(cameraPath, ec)) {
            std::string camOpenErr;
            if (cameraReader.Open(cameraPath, camOpenErr)) {
                hasCamera = true;
            } else {
                res.warnings.push_back("摄像头轨无法解码，导出为无摄像头画面：" + camOpenErr);
            }
        } else {
            res.warnings.push_back("摄像头轨文件缺失，导出为无摄像头画面：" + cameraTrack->path);
        }
    }
    const CameraPosition parsedCamPos = ParsePipPosition(cameraTrack ? cameraTrack->pipPosition : std::string());
    const CameraSizePreset parsedCamSize = ParsePipSize(cameraTrack ? cameraTrack->pipSize : std::string());
    const PipLayout camPip = ComputePipLayout(outW, outH, parsedCamPos, parsedCamSize);
    const bool camMirror = cameraTrack ? cameraTrack->pipMirror : false;
    const CameraPostLayout legacyCamFallback = scene_pipeline::BuildLegacyCameraPostLayout(
        parsedCamPos, parsedCamSize, camMirror);
    scene_pipeline::WallpaperAssetCache wallpaperCache;
    uint64_t cameraPipFrames = 0;
    uint64_t motionFrames = 0;
    std::vector<uint8_t> cameraBgra; // GPU PiP upload buffer (motion/scene path)

    // Audio mixer: package WAV tracks for the primary screen source, MP4 audio
    // for every other source. The binding follows the primary screen identity
    // (not `kind` alone), exactly like overlays and the camera PiP.
    TimelineAudioMixer mixer;
    mixer.segments = segments;
    mixer.rangeStart100ns = range.start100ns;
    mixer.cancelFlag = opts.cancelFlag;
    mixer.warnings = &res.warnings;
    const bool includeAudio = opts.includeAudio;
    if (includeAudio) {
        for (size_t i = 0; i < planSources.size(); ++i) {
            const EditMediaSource* src = planSources[i];
            const bool isPrimaryScreen = (src == primarySource) || (primarySource && src->id == primarySource->id);
            TimelineAudioMixer::SourceAudio* sa = mixer.FindOrAdd(src->id, isPrimaryScreen);
            if (isPrimaryScreen) {
                sa->screenClock = screenClock;
            }
        }
        mixer.bindScreen = [&](TimelineAudioMixer::SourceAudio& sa) -> bool {
            for (const auto& t : manifest.tracks) {
                if (!t.enabled) continue;
                if (t.type != ProjectTrackType::SystemAudio && t.type != ProjectTrackType::Microphone) continue;
                const std::filesystem::path ap = projectDir / PathFromUtf8(t.path);
                if (!std::filesystem::is_regular_file(ap, ec)) {
                    res.warnings.push_back("音频轨文件缺失，已跳过：" + t.path);
                    continue;
                }
                WavTrackReader r;
                r.relPath = t.path;
                std::string err;
                if (r.Open(ap, t.sourceTimeScale, t.offset100ns, err)) {
                    sa.wavTracks.push_back(std::move(r));
                } else {
                    res.warnings.push_back("音频轨已跳过（" + err + "）：" + t.path);
                }
            }
            sa.silent = sa.wavTracks.empty();
            return !sa.silent;
        };
        mixer.bindExternal = [&](TimelineAudioMixer::SourceAudio& sa) -> bool {
            const EditMediaSource* src = timeline.FindSource(sa.sourceId);
            if (!src) {
                sa.silent = true;
                return false;
            }
            auto sp = ResolveEditSourcePathUtf8(*src, packageDirUtf8);
            if (!sp.Ok()) {
                sa.silent = true;
                return false;
            }
            auto pcm = std::make_unique<Mp4PcmReader>();
            if (pcm->Open(PathFromUtf8(sp.value))) {
                sa.mp4 = std::move(pcm);
                return true;
            }
            sa.silent = true;
            res.warnings.push_back("外部媒体无可用音轨，已按静音处理：" +
                (src->displayName.empty() ? src->path : src->displayName));
            return false;
        };
    }

    // Sink writer (HEVC: hardware first, software fallback, else EncoderUnavailable).
    std::string sanitizedTempTag;
    for (unsigned char ch : opts.tempFileTag) {
        if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '-') {
            sanitizedTempTag.push_back(static_cast<char>(ch));
        }
    }
    const std::string tempSuffix = sanitizedTempTag.empty()
        ? std::string(".partial.mp4")
        : ("." + sanitizedTempTag + ".partial.mp4");
    const std::filesystem::path tempPath = PathFromUtf8(outRes.value + tempSuffix);
    std::filesystem::remove(tempPath, ec);

    VideoStreamSpec vspec{};
    vspec.width = outW;
    vspec.height = outH;
    vspec.fpsNum = opts.fps;
    vspec.fpsDen = 1;
    vspec.bitrateMbps = res.estimate.videoBitrateMbps;
    const ExportVideoCodec codec = (opts.codec == VideoCodec::Hevc) ? ExportVideoCodec::HEVC : ExportVideoCodec::H264;

    ExportSink sink{};
    ErrorInfo sinkErr = TryCreateExportSink(tempPath.wstring(), vspec, includeAudio, true, sink, codec);
    if (!sinkErr.Ok()) {
        sink.writer.Reset();
        std::filesystem::remove(tempPath, ec);
        sinkErr = TryCreateExportSink(tempPath.wstring(), vspec, includeAudio, false, sink, codec);
    }
    if (!sinkErr.Ok()) {
        std::filesystem::remove(tempPath, ec);
        if (codec == ExportVideoCodec::HEVC) {
            res.error = ErrorInfo::Make(
                sinkErr.code,
                "HEVC 编码器不可用（硬件与软件均失败：" + sinkErr.message + "）。请改用 --export-codec h264。",
                sinkErr.hresult);
        } else {
            res.error = sinkErr;
        }
        return res;
    }

    auto failExport = [&](ErrorInfo err) -> TimelineExportResult {
        sink.writer.Reset();
        for (auto& r : readers) r->reader.Reset();
        cameraReader.reader.Reset();
        wallpaperCache.Clear();
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        res.success = false;
        res.cancelled = false;
        res.error = std::move(err);
        return res;
    };
    auto cancelExport = [&]() -> TimelineExportResult {
        TimelineExportResult out = failExport(ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。"));
        out.cancelled = true;
        res.cancelled = true;
        return out;
    };

    // Audio feeding: 20 ms PCM chunks interleaved with video, exactly
    // totalAudioFrames long (last chunk truncated) so A/V durations match.
    std::vector<int16_t> audioChunk(kAudioChunkFrames * kOutAudioChannels);
    uint64_t audioFramesFed = 0;
    auto feedAudioFor = [&](int64_t upToTs100ns, bool tailPhase) -> HRESULT {
        if (!includeAudio) return S_OK;
        while (audioFramesFed < totalAudioFrames) {
            if (isCancelled()) return E_ABORT;
            const int64_t chunkTs = OutputAudioChunkTimeStamp100ns(audioFramesFed);
            if (upToTs100ns >= 0 && chunkTs >= upToTs100ns) break;
            const uint32_t framesThisChunk = static_cast<uint32_t>(
                std::min<uint64_t>(kAudioChunkFrames, totalAudioFrames - audioFramesFed));
            if (tailPhase) {
                const double frac = std::clamp(
                    static_cast<double>(audioFramesFed) / static_cast<double>(std::max<uint64_t>(1, totalAudioFrames)),
                    0.0, 1.0);
                reportProgress(0.88 + 0.04 * frac);
            }
            if (!mixer.Render(chunkTs, framesThisChunk, audioChunk.data())) {
                return E_ABORT;
            }
            const int64_t dur = OutputAudioChunkTimeStamp100ns(audioFramesFed + framesThisChunk) - chunkTs;
            ComPtr<IMFSample> aSample;
            HRESULT ahr = BuildPcmSample(audioChunk.data(), framesThisChunk, chunkTs, dur, aSample);
            if (FAILED(ahr)) return ahr;
            ahr = sink.writer->WriteSample(sink.audioStreamIdx, aSample.Get());
            if (FAILED(ahr)) return ahr;
            audioFramesFed += framesThisChunk;
        }
        return S_OK;
    };

    const size_t frameBytes = static_cast<size_t>(outW) * outH * 3u / 2u;
    std::vector<uint8_t> frame(frameBytes);
    std::vector<uint8_t> freezeFrame; // cached frozen frame for the current Freeze segment
    int freezePlanIndex = -2;         // plan index of the cached freeze (-2 = none)
    int64_t freezeSrcTime = -1;
    uint64_t videoFramesWritten = 0;
    int64_t videoDurationTs = 0;
    size_t segCursor = 0;

    // v0.9: a range starting inside the opening keeps the poster the preview
    // shows -- the timeline's first non-black picture with the source-aligned
    // overlays of that moment under an identity view -- instead of a poster
    // of the range start. Same request shape as the frame loop below.
    if (posterClip && posterWanted && compositorActive && posterSourceIndex >= 0) {
        SourceVideoReader* rd = readersByPlanIndex[static_cast<size_t>(posterSourceIndex)];
        const EditMediaSource* posterSource = planSources[static_cast<size_t>(posterSourceIndex)];
        const int64_t posterTimelineT = std::max<int64_t>(0, posterClip->timelineStart100ns);
        const int64_t posterSrcTime = (posterClip->kind == EditClipKind::Media)
            ? MapOutputTimeToClipSource(*posterClip, posterTimelineT)
            : posterClip->sourceIn100ns;
        const std::vector<uint8_t>* posterSrcFrame = rd->FrameAt(posterSrcTime);
        if (!posterSrcFrame) {
            if (rd->lastError == "cancelled") return cancelExport();
            return failExport(ErrorInfo::Make(
                ErrorCode::MediaFoundationError, "开场海报帧解码失败（" + rd->sourceId + "）：" + rd->lastError));
        }
        std::vector<uint8_t> posterFrame(frameBytes);
        if (posterSrcFrame->size() == frameBytes) {
            std::memcpy(posterFrame.data(), posterSrcFrame->data(), frameBytes);
        } else if (!ScaleNv12Letterbox(
                       posterSrcFrame->data(), rd->frameW, rd->frameH, posterFrame.data(), frameBytes, outW, outH)) {
            return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "开场海报帧缩放失败。"));
        }
        CompositorFrameState posterState{};
        if (posterSource == primarySource && !cursorTrack.IsEmpty()) {
            posterState.cursor = cursorTrack.Evaluate(static_cast<double>(posterSrcTime) / 1e7, compositorSettings);
        }
        MotionCompositeRequest preq{};
        preq.nv12Data = posterFrame.data();
        preq.nv12Bytes = frameBytes;
        preq.width = outW;
        preq.height = outH;
        preq.frame = posterState;
        preq.settings = compositorSettings;
        preq.motion.subframes.push_back(MotionViewState{});
        preq.letterbox = export_detail::LetterboxDstRect(rd->frameW, rd->frameH, outW, outH);
        preq.supersample = 1;
        preq.capturePoster = true;
        preq.writeNv12InPlace = true;   // the composite output itself is discarded
        ErrorInfo posterErr = frameCompositor.CompositeMotionFrame(preq);
        if (!posterErr.Ok()) return failExport(posterErr);
        posterCaptured = true;
    }

    for (uint64_t n = 0; n < totalVideoFrames; ++n) {
        if (isCancelled()) return cancelExport();
        const int64_t outTs = OutputFrameTimeStamp100ns(n, opts.fps);
        const int64_t outDur = OutputFrameTimeStamp100ns(n + 1, opts.fps) - outTs;
        while (segCursor + 1 < segments.size() && segments[segCursor].outEnd100ns <= outTs) ++segCursor;
        const ExportSegment& seg = segments[segCursor];
        int64_t srcTime = seg.srcStart100ns;
        bool primarySegment = false;
        const EditMediaSource* segSource = (seg.sourceIndex >= 0) ? planSources[static_cast<size_t>(seg.sourceIndex)] : nullptr;
        const bool isBlack = (seg.kind == EditClipKind::Black) || !segSource;
        bool havePicture = false;
        const std::vector<uint8_t>* rawSceneSrcFrame = nullptr;
        uint32_t rawSceneSrcW = outW;
        uint32_t rawSceneSrcH = outH;

        if (!isBlack) {
            if (seg.kind == EditClipKind::Media) {
                srcTime = MapOutputTimeToClipSource(*seg.clip, range.start100ns + outTs);
                SourceVideoReader* rd = readersByPlanIndex[static_cast<size_t>(seg.sourceIndex)];
                const std::vector<uint8_t>* srcFrame = rd->FrameAt(srcTime);
                if (!srcFrame) {
                    if (rd->lastError == "cancelled") return cancelExport();
                    return failExport(ErrorInfo::Make(
                        ErrorCode::MediaFoundationError,
                        "源视频 " + segSource->id + " 解码失败：" + rd->lastError));
                }
                if (sceneActive) {
                    rawSceneSrcFrame = srcFrame;
                    rawSceneSrcW = rd->frameW;
                    rawSceneSrcH = rd->frameH;
                } else if (srcFrame->size() == frameBytes) {
                    std::memcpy(frame.data(), srcFrame->data(), frameBytes);
                } else if (!ScaleNv12Letterbox(
                               srcFrame->data(), rd->frameW, rd->frameH, frame.data(), frameBytes, outW, outH)) {
                    return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "源视频帧缩放失败。"));
                }
                havePicture = true;
            } else { // Freeze: hold the frame at clip.sourceIn for the whole segment
                if (freezePlanIndex != seg.sourceIndex || freezeSrcTime != seg.clip->sourceIn100ns) {
                    SourceVideoReader* rd = readersByPlanIndex[static_cast<size_t>(seg.sourceIndex)];
                    const std::vector<uint8_t>* srcFrame = rd->FrameAt(seg.clip->sourceIn100ns);
                    if (!srcFrame) {
                        if (rd->lastError == "cancelled") return cancelExport();
                        return failExport(ErrorInfo::Make(
                            ErrorCode::MediaFoundationError,
                            "定格帧解码失败（" + segSource->id + "）：" + rd->lastError));
                    }
                    if (sceneActive) {
                        freezeFrame = *srcFrame;
                    } else {
                        freezeFrame.resize(frameBytes);
                        if (srcFrame->size() == frameBytes) {
                            std::memcpy(freezeFrame.data(), srcFrame->data(), frameBytes);
                        } else if (!ScaleNv12Letterbox(
                                       srcFrame->data(), rd->frameW, rd->frameH, freezeFrame.data(), frameBytes, outW, outH)) {
                            return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "定格帧缩放失败。"));
                        }
                    }
                    freezePlanIndex = seg.sourceIndex;
                    freezeSrcTime = seg.clip->sourceIn100ns;
                }
                if (sceneActive) {
                    SourceVideoReader* rd = readersByPlanIndex[static_cast<size_t>(seg.sourceIndex)];
                    rawSceneSrcFrame = &freezeFrame;
                    rawSceneSrcW = rd->frameW;
                    rawSceneSrcH = rd->frameH;
                } else {
                    std::memcpy(frame.data(), freezeFrame.data(), frameBytes);
                }
                havePicture = true;
            }
            primarySegment = (segSource == primarySource);
            if (!havePicture && !sceneActive) FillNv12Black(frame.data(), frameBytes, outW, outH);
        } else if (!sceneActive) {
            FillNv12Black(frame.data(), frameBytes, outW, outH);
        }

        // Overlays at the mapped source time (same evaluation for both paths).
        CompositorFrameState frameState{};
        if (compositorActive && !isBlack && primarySegment) {
            const double frameTimeSec = static_cast<double>(srcTime) / 1e7;
            if (!cursorTrack.IsEmpty()) {
                frameState.cursor = cursorTrack.Evaluate(frameTimeSec, compositorSettings);
            }
            if (!keyHintTrack.IsEmpty()) {
                frameState.keyHints = keyHintTrack.Evaluate(frameTimeSec, compositorSettings);
            }
        }
        const bool hasOverlayToDraw =
            frameState.cursor.visible ||
            !frameState.cursor.activeClicks.empty() ||
            !frameState.keyHints.empty();

        // Camera PiP: apply ±10s multi-anchor sync offset when v0.10 scene is active.
        const int64_t absTimelineT = range.start100ns + outTs;
        EvaluatedSceneFrameState prelimScene{};
        if (sceneActive) {
            prelimScene = EvaluateSceneFrame(
                timeline, absTimelineT, outW, outH,
                cameraReader.width > 0 ? cameraReader.width : 1920u,
                cameraReader.height > 0 ? cameraReader.height : 1080u,
                nullptr, &legacyCamFallback);
        }
        bool cameraFrameReady = false;
        if (hasCamera && !isBlack && primarySegment) {
            const int64_t camTargetTs = sceneActive
                ? scene_pipeline::ResolveCameraTargetTimeWithSync100ns(
                      screenClock, cameraReader.clock, srcTime, absTimelineT, prelimScene.cameraSyncCurve)
                : cameraReader.clock.InverseMapTrackTime100ns(
                      screenClock.MapTrackTime100ns(srcTime));
            cameraReader.AdvanceCameraTo(static_cast<LONGLONG>(camTargetTs));
            cameraFrameReady = cameraReader.latest.valid;
        }

        if (sceneActive) {
            motion_pipeline::MotionFramePlan plan{};
            if (motionActive && !isBlack && havePicture) {
                const FittedRect letterbox = export_detail::LetterboxDstRect(rawSceneSrcW, rawSceneSrcH, outW, outH);
                const bool drawPip = hasCamera && primarySegment && cameraFrameReady;
                const EvaluatedCursorState* cursorPtr =
                    (primarySegment && frameState.cursor.visible) ? &frameState.cursor : nullptr;
                const PipLayout* pipPtr = drawPip ? &camPip : nullptr;
                const MotionEvalContext motionCtx = motion_pipeline::BuildMotionEvalContext(
                    outW, outH, letterbox, cursorPtr, pipPtr);
                plan = motion_pipeline::PlanMotionFrame(
                    timeline, frameCompositor, absTimelineT, outDur, motionCtx, true);
            }
            const ScreenFocusRegion focusRegion = scene_pipeline::BuildScreenFocusFromMotion(plan.frame);
            const uint32_t camSrcW = cameraFrameReady ? cameraReader.latest.width : 1920u;
            const uint32_t camSrcH = cameraFrameReady ? cameraReader.latest.height : 1080u;
            const EvaluatedSceneFrameState evalScene = EvaluateSceneFrame(
                timeline, absTimelineT, outW, outH, camSrcW, camSrcH,
                plan.motionActive ? &focusRegion : nullptr, &legacyCamFallback);

            const double timelineSec = static_cast<double>(absTimelineT) / 1e7;
            const uint8_t* wp1 = nullptr;
            uint32_t wp1W = 0, wp1H = 0;
            const uint8_t* wp2 = nullptr;
            uint32_t wp2W = 0, wp2H = 0;
            if (evalScene.backgroundEnabled) {
                wallpaperCache.Fetch(evalScene.background, timelineSec, wp1, wp1W, wp1H, opts.cancelFlag, &res.warnings);
            }
            if (evalScene.hasSecondaryBackground) {
                wallpaperCache.Fetch(evalScene.secondaryBackground, timelineSec, wp2, wp2W, wp2H, opts.cancelFlag, &res.warnings);
            }

            SceneCompositeRequest sreq{};
            sreq.sourceNv12 = (!isBlack && rawSceneSrcFrame) ? rawSceneSrcFrame->data() : nullptr;
            sreq.sourceNv12Bytes = (!isBlack && rawSceneSrcFrame) ? rawSceneSrcFrame->size() : 0u;
            sreq.sourceWidth = rawSceneSrcW;
            sreq.sourceHeight = rawSceneSrcH;
            sreq.blackFrame = isBlack || !havePicture;
            sreq.canvasWidth = outW;
            sreq.canvasHeight = outH;
            sreq.timelineSec = timelineSec;
            sreq.scene = evalScene;
            sreq.wallpaperBgra = wp1;
            sreq.wallpaperWidth = wp1W;
            sreq.wallpaperHeight = wp1H;
            sreq.secondaryWallpaperBgra = wp2;
            sreq.secondaryWallpaperWidth = wp2W;
            sreq.secondaryWallpaperHeight = wp2H;
            sreq.frame = frameState;
            sreq.settings = compositorSettings;
            sreq.cursorInSourcePixels = true;
            sreq.motion = plan.frame;
            sreq.supersample = plan.supersample;
            sreq.capturePoster = posterWanted && !posterCaptured;
            sreq.drawCamera = hasCamera && primarySegment && cameraFrameReady;
            if (sreq.drawCamera) {
                const export_detail::CameraFrameStore& cam = cameraReader.latest;
                ConvertPlanarNv12ToBgraBt709(cam.y.data(), cam.uv.data(), cam.width, cam.height, cameraBgra);
                sreq.cameraBgra = cameraBgra.data();
                sreq.cameraWidth = cam.width;
                sreq.cameraHeight = cam.height;
            }
            sreq.outNv12 = frame.data();
            sreq.outNv12Bytes = frameBytes;
            ErrorInfo sceneErr = frameCompositor.CompositeSceneFrame(sreq);
            if (!sceneErr.Ok()) return failExport(sceneErr);
            if (sreq.capturePoster) posterCaptured = true;
            if (sreq.drawCamera && evalScene.cameraGeometry.visible) ++cameraPipFrames;
            if (plan.motionActive) ++motionFrames;
        } else if (motionActive && !isBlack && havePicture) {
            // v0.9: letterboxed 1x picture + source-aligned overlays -> GPU
            // warp (zoom / 3D / opening, vignette, motion blur, DoF) -> poster
            // -> GPU camera PiP + canvas-aligned key hints. One evaluation for
            // preview and export (motion_pipeline.h); black frames stay black.
            const SourceVideoReader* segRd = (seg.sourceIndex >= 0)
                ? readersByPlanIndex[static_cast<size_t>(seg.sourceIndex)]
                : nullptr;
            const uint32_t picW = segRd ? segRd->frameW : outW;
            const uint32_t picH = segRd ? segRd->frameH : outH;
            const FittedRect letterbox = export_detail::LetterboxDstRect(picW, picH, outW, outH);
            const bool drawPip = hasCamera && primarySegment && cameraFrameReady;
            const EvaluatedCursorState* cursorPtr =
                (primarySegment && frameState.cursor.visible) ? &frameState.cursor : nullptr;
            const PipLayout* pipPtr = drawPip ? &camPip : nullptr;
            const MotionEvalContext motionCtx = motion_pipeline::BuildMotionEvalContext(
                outW, outH, letterbox, cursorPtr, pipPtr);
            const motion_pipeline::MotionFramePlan plan = motion_pipeline::PlanMotionFrame(
                timeline, frameCompositor, range.start100ns + outTs, outDur, motionCtx, true);

            MotionCompositeRequest req{};
            req.nv12Data = frame.data();
            req.nv12Bytes = frameBytes;
            req.width = outW;
            req.height = outH;
            req.frame = frameState;
            req.settings = compositorSettings;
            req.motion = plan.frame;
            req.letterbox = letterbox;
            req.supersample = plan.supersample;
            req.capturePoster = posterWanted && !posterCaptured;
            req.drawCameraPip = drawPip;
            if (drawPip) {
                const export_detail::CameraFrameStore& cam = cameraReader.latest;
                ConvertPlanarNv12ToBgraBt709(cam.y.data(), cam.uv.data(), cam.width, cam.height, cameraBgra);
                req.cameraBgra = cameraBgra.data();
                req.cameraWidth = cam.width;
                req.cameraHeight = cam.height;
                req.pip = camPip;
                req.cameraMirror = camMirror;
            }
            req.writeNv12InPlace = true;
            ErrorInfo motionErr = frameCompositor.CompositeMotionFrame(req);
            if (!motionErr.Ok()) return failExport(motionErr);
            if (req.capturePoster) posterCaptured = true;
            if (drawPip) ++cameraPipFrames;
            ++motionFrames;
        } else {
            if (cameraFrameReady) {
                const bool composed = export_detail::CompositeCameraPipNv12Checked(
                    frame.data(), frameBytes, outW, outH, cameraReader.latest, camPip, camMirror);
                if (composed) ++cameraPipFrames;
            }

            if (compositorActive && !isBlack && primarySegment && hasOverlayToDraw) {
                ErrorInfo compErr = frameCompositor.CompositeNv12FrameInPlace(
                    frame.data(), frameBytes, outW, outH, frameState, compositorSettings);
                if (!compErr.Ok()) return failExport(compErr);
            }
        }

        if (isCancelled()) return cancelExport();
        if (includeAudio) {
            const HRESULT ahr = feedAudioFor(outTs + outDur, false);
            if (isCancelled()) return cancelExport();
            if (FAILED(ahr)) {
                return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "写入音频采样失败：" + FormatHResult(ahr), ahr));
            }
        }
        ComPtr<IMFSample> sample;
        const HRESULT vhr = BuildNv12SampleFromBuffer(frame.data(), outW, outH, outTs, outDur, sample);
        if (FAILED(vhr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "准备导出视频帧失败：" + FormatHResult(vhr), vhr));
        }
        const HRESULT whr = sink.writer->WriteSample(sink.videoStreamIdx, sample.Get());
        if (FAILED(whr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "写入导出视频帧失败：" + FormatHResult(whr), whr));
        }
        videoDurationTs = outTs + outDur;
        ++videoFramesWritten;
        {
            const double frac = std::clamp(static_cast<double>(videoDurationTs) / static_cast<double>(totalDur100ns), 0.0, 1.0);
            reportProgress(0.05 + 0.83 * frac);
        }
    }

    if (includeAudio) {
        const HRESULT ahr = feedAudioFor(-1, true);
        if (isCancelled()) return cancelExport();
        if (FAILED(ahr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "写入尾部音频采样失败：" + FormatHResult(ahr), ahr));
        }
    }
    if (videoFramesWritten == 0) {
        return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "时间线未产生任何视频帧。"));
    }
    if (isCancelled()) return cancelExport();

    HRESULT hr = sink.writer->Finalize();
    sink.writer.Reset();
    for (auto& r : readers) r->reader.Reset();
    cameraReader.reader.Reset();
    wallpaperCache.Clear();
    if (FAILED(hr)) {
        std::filesystem::remove(tempPath, ec);
        res.error = ErrorInfo::Make(ErrorCode::MediaFoundationError, "导出 MP4 收尾失败：" + FormatHResult(hr), hr);
        return res;
    }
    if (hasCamera && cameraPipFrames == 0) {
        res.warnings.push_back("摄像头轨未解码出任何可对齐的视频帧，已仅导出屏幕画面。");
    }

    // Per-track durations on the temp file before the atomic replace.
    {
        const double videoDurationSec = static_cast<double>(videoDurationTs) / 1e7;
        const double audioDurationSec = (includeAudio && audioFramesFed > 0)
            ? static_cast<double>(audioFramesFed) / static_cast<double>(kOutAudioSampleRate)
            : 0.0;
        Mp4DurationFinalizeResult fin = FinalizeMp4TrackDurations(
            PathToUtf8(tempPath), videoDurationSec, audioDurationSec, false);
        if (!fin.success) {
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            res.error = ErrorInfo::Make(
                ErrorCode::IoError,
                "导出 MP4 时长规范化失败：" + (fin.error.empty() ? std::string("未知错误") : fin.error));
            return res;
        }
    }
    reportProgress(0.95);
    if (isCancelled()) return cancelExport();
    {
        ErrorInfo repErr = ReplaceFileAtomically(PathToUtf8(tempPath), PathToUtf8(outputPath));
        if (!repErr.Ok()) {
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            res.error = ErrorInfo::Make(ErrorCode::IoError, "写入导出 MP4 失败：" + repErr.message);
            return res;
        }
    }
    res.success = true;
    res.outputPath = PathToUtf8(outputPath);
    res.fileSizeBytes = std::filesystem::file_size(outputPath, ec);
    res.compositorApplied = compositorActive;
    res.motionApplied = motionActive;
    res.motionFrames = motionFrames;
    res.motionSupersample = motionActive ? motionQuality.supersample : 1;
    res.motionMaxSubframes = motionActive ? motionQuality.maxSubframes : 1;
    res.posterCaptured = posterCaptured;
    res.sceneApplied = sceneActive;
    res.clampedForCodec = outDims.clampedForCodec;
    res.videoFramesWritten = videoFramesWritten;
    res.audioFramesWritten = audioFramesFed;
    reportProgress(1.0);
    return res;
}

} // namespace mortalsc
