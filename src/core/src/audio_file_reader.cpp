#include "mortalsc/audio_file_reader.h"

#include "mortalsc/audio_mix.h"
#include "mortalsc/wav_writer.h"
#include "mf_scope.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <wrl/client.h>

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
#include <propvarutil.h>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr int64_t kAudioSeekGapFrames = 2LL * kPcmSourceSampleRate;
constexpr int64_t kAudioKeepBehindFrames = kPcmSourceSampleRate / 2;

std::string AudioCodecLabel(const GUID& g) {
    if (g == MFAudioFormat_AAC) return "aac";
    if (g == MFAudioFormat_MP3) return "mp3";
    if (g == MFAudioFormat_PCM) return "pcm";
    if (g == MFAudioFormat_Float) return "float";
    if (g == MFAudioFormat_WMAudioV8 || g == MFAudioFormat_WMAudioV9 || g == MFAudioFormat_WMAudio_Lossless) return "wma";
    if (g == MFAudioFormat_Opus) return "opus";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08lx", static_cast<unsigned long>(g.Data1));
    return std::string("0x") + buf;
}

} // namespace

// ---------------------------------------------------------------------------
// IPcmSource default whole-frame read
// ---------------------------------------------------------------------------

uint32_t IPcmSource::ReadFrames(int64_t startFrame, uint32_t count, int16_t* outStereo) {
    uint32_t got = 0;
    for (; got < count; ++got) {
        int16_t l = 0;
        int16_t r = 0;
        if (!Sample(static_cast<double>(startFrame + static_cast<int64_t>(got)), l, r)) break;
        outStereo[got * 2] = l;
        outStereo[got * 2 + 1] = r;
    }
    return got;
}

// ---------------------------------------------------------------------------
// WavTrackReader
// ---------------------------------------------------------------------------

bool WavTrackReader::Open(const std::filesystem::path& p, double scale, int64_t offset, std::string& error) {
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

void WavTrackReader::ConvertFrame(const uint8_t* p, int16_t* outL, int16_t* outR) const {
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

bool WavTrackReader::EnsureRange(uint64_t first, uint64_t needFrames) {
    const uint64_t have = static_cast<uint64_t>(cache.size() / kPcmSourceChannels);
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
    cache.resize(static_cast<size_t>(frames) * kPcmSourceChannels);
    for (uint64_t i = 0; i < frames; ++i) {
        ConvertFrame(
            raw.data() + static_cast<size_t>(i) * blockAlign,
            &cache[static_cast<size_t>(i) * kPcmSourceChannels],
            &cache[static_cast<size_t>(i) * kPcmSourceChannels + 1]);
    }
    return frames > 0;
}

// Linear-interpolated stereo sample at fractional source frame `pos`
// (source frames). Returns false when pos lies outside the track.
bool WavTrackReader::Sample(double pos, int16_t& outL, int16_t& outR) {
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
    const size_t off = static_cast<size_t>(i0 - cacheBaseFrame) * kPcmSourceChannels;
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

// ---------------------------------------------------------------------------
// Mp4PcmReader
// ---------------------------------------------------------------------------

struct Mp4PcmReader::Impl {
    ComPtr<IMFSourceReader> reader;
};

Mp4PcmReader::Mp4PcmReader() = default;
Mp4PcmReader::~Mp4PcmReader() = default;
Mp4PcmReader::Mp4PcmReader(Mp4PcmReader&&) noexcept = default;
Mp4PcmReader& Mp4PcmReader::operator=(Mp4PcmReader&&) noexcept = default;

void Mp4PcmReader::Close() {
    if (impl_) impl_->reader.Reset();
    buf.clear();
    valid = false;
}

bool Mp4PcmReader::Open(const std::filesystem::path& p) {
    if (!impl_) impl_ = std::make_unique<Impl>();
    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 1);
    ComPtr<IMFSourceReader> newReader;
    HRESULT hr = MFCreateSourceReaderFromURL(p.wstring().c_str(), attrs.Get(), &newReader);
    if (FAILED(hr) || !newReader) {
        error = "无法打开音频文件：" + FormatHResult(hr);
        return false;
    }
    ComPtr<IMFMediaType> nativeAud;
    if (FAILED(newReader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &nativeAud)) || !nativeAud) {
        error = "文件没有音轨";
        return false;
    }
    newReader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    newReader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

    ComPtr<IMFMediaType> pcmType;
    MFCreateMediaType(&pcmType);
    pcmType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    pcmType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    pcmType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    pcmType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kPcmSourceSampleRate);
    pcmType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kPcmSourceChannels);
    pcmType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kPcmSourceChannels * 2);
    pcmType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kPcmSourceSampleRate * kPcmSourceChannels * 2);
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
            resampler.Reset(inRate, inChannels, inBits, inFloat, kPcmSourceSampleRate);
        } else {
            error = "音轨无法协商为可解码 PCM 格式";
            return false;
        }
    }
    impl_->reader = newReader;
    valid = true;
    return true;
}

void Mp4PcmReader::Seek(int64_t frame) {
    requestedFrame = frame;
    if (impl_ && impl_->reader) {
        PROPVARIANT pos;
        PropVariantInit(&pos);
        pos.vt = VT_I8;
        pos.hVal.QuadPart = static_cast<LONGLONG>(
            static_cast<double>(std::max<int64_t>(0, frame)) * 1e7 / static_cast<double>(kPcmSourceSampleRate));
        impl_->reader->SetCurrentPosition(GUID_NULL, pos);
        PropVariantClear(&pos);
    }
    eos = false;
    needsSeek = false;
    anchored = false;
    buf.clear();
    if (!mfConverted) resampler.Reset(inRate, inChannels, inBits, inFloat, kPcmSourceSampleRate);
}

// Reads one MF sample and appends its converted frames to buf.
// Returns false at EOS or on error.
bool Mp4PcmReader::PullOneSample() {
    if (eos || !impl_ || !impl_->reader) return false;
    DWORD streamIdx = 0;
    DWORD flags = 0;
    LONGLONG ts = 0;
    ComPtr<IMFSample> sample;
    const HRESULT hr = impl_->reader->ReadSample(
        MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &streamIdx, &flags, &ts, &sample);
    if (FAILED(hr)) {
        error = "读取音频失败：" + FormatHResult(hr);
        eos = true;
        return false;
    }
    if (flags & MF_SOURCE_READERF_ERROR) {
        error = "音频解码器报告错误";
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
        error = "无法访问音频缓冲";
        eos = true;
        return false;
    }
    std::vector<int16_t> pcm;
    if (mfConverted) {
        const size_t frames = static_cast<size_t>(len) / (kPcmSourceChannels * sizeof(int16_t));
        pcm.resize(frames * kPcmSourceChannels);
        if (frames) std::memcpy(pcm.data(), data, frames * kPcmSourceChannels * sizeof(int16_t));
    } else {
        pcm = resampler.Process(data, len);
    }
    bufMf->Unlock();
    if (!anchored) {
        // Anchor the buffer on the first decoded sample's presentation time.
        bufStartFrame = static_cast<int64_t>(std::llround(
            static_cast<double>(ts) * static_cast<double>(kPcmSourceSampleRate) / 1e7));
        // Guard against sources that re-base timestamps after a seek.
        if (std::llabs(bufStartFrame - requestedFrame) > 10LL * kPcmSourceSampleRate) {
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
bool Mp4PcmReader::EnsureRange(int64_t startFrame, int64_t count) {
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
            buf.erase(buf.begin(), buf.begin() + static_cast<size_t>(drop) * kPcmSourceChannels);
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
bool Mp4PcmReader::Sample(double pos, int16_t& outL, int16_t& outR) {
    if (!valid || !(pos >= 0.0)) return false;
    const int64_t i0 = static_cast<int64_t>(std::floor(pos));
    double frac = pos - static_cast<double>(i0);
    if (!EnsureRange(i0, frac > 1e-9 ? 2 : 1)) return false;
    const size_t off = static_cast<size_t>(i0 - bufStartFrame) * kPcmSourceChannels;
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

int64_t Mp4PcmReader::FrameCount() const noexcept {
    return totalFrames;
}

// ---------------------------------------------------------------------------
// Factories & probing
// ---------------------------------------------------------------------------

std::unique_ptr<IPcmSource> OpenMediaPcmSourceUtf8(
    const std::string& pathUtf8,
    int64_t duration100ns,
    std::string* error)
{
    auto reader = std::make_unique<Mp4PcmReader>();
    if (!reader->Open(PathFromUtf8(pathUtf8))) {
        if (error) *error = reader->error;
        return nullptr;
    }
    reader->totalFrames = duration100ns > 0
        ? static_cast<int64_t>(std::llround(static_cast<double>(duration100ns) * kPcmSourceSampleRate / 1e7))
        : 0;
    return reader;
}

AudioFileInfo ProbeAudioFileInfo(const std::string& pathUtf8, const std::atomic<bool>* cancelFlag) {
    AudioFileInfo info{};
    auto isCancelled = [cancelFlag]() noexcept -> bool {
        return cancelFlag != nullptr && cancelFlag->load(std::memory_order_relaxed);
    };
    if (isCancelled()) {
        info.error = "音频信息探测已取消。";
        return info;
    }
    if (pathUtf8.empty()) {
        info.error = "音频文件路径为空。";
        return info;
    }
    const std::filesystem::path fsPath = PathFromUtf8(pathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(fsPath, ec) || !std::filesystem::is_regular_file(fsPath, ec)) {
        info.error = "音频文件不存在：" + pathUtf8;
        return info;
    }
    if (std::filesystem::file_size(fsPath, ec) == 0) {
        info.error = "音频文件为空：" + pathUtf8;
        return info;
    }

    ScopedMfInit mfGuard;
    if (!mfGuard.MfStarted()) {
        info.error = "Media Foundation 初始化失败：" + FormatHResult(mfGuard.MfHresult());
        return info;
    }

    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(fsPath.wstring().c_str(), nullptr, &reader);
    if (FAILED(hr) || !reader) {
        info.error = "无法解析音频文件：" + FormatHResult(hr);
        return info;
    }
    if (isCancelled()) {
        info.error = "音频信息探测已取消。";
        return info;
    }

    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv))) {
        if (pv.vt == VT_UI8) {
            info.duration100ns = static_cast<int64_t>(pv.uhVal.QuadPart);
        }
    }
    PropVariantClear(&pv);

    ComPtr<IMFMediaType> nativeAud;
    if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &nativeAud)) && nativeAud) {
        GUID sub{};
        if (SUCCEEDED(nativeAud->GetGUID(MF_MT_SUBTYPE, &sub))) {
            info.codec = AudioCodecLabel(sub);
        }
        nativeAud->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &info.sampleRate);
        nativeAud->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &info.channels);
    } else {
        reader.Reset();
        info.error = "未检测到可解码的音频流。";
        return info;
    }
    reader.Reset();
    if (isCancelled()) {
        info.error = "音频信息探测已取消。";
        return info;
    }
    if (info.duration100ns <= 0 || info.sampleRate == 0 || info.channels == 0) {
        info.error = "无法读取有效的音频流参数或时长。";
        return info;
    }
    info.valid = true;
    return info;
}

} // namespace mortalsc
