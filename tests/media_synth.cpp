#include "media_synth.h"

#include "mortalsc/clip_exporter.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/wav_writer.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>

namespace mortalsc_test {

namespace {

using Microsoft::WRL::ComPtr;

constexpr double kPi = 3.14159265358979323846;

// Balanced COM + Media Foundation lifetime for one helper call.
struct ScopedMf {
    HRESULT comHr = E_FAIL;
    HRESULT mfHr = E_FAIL;
    ScopedMf()
        : comHr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)),
          mfHr(SUCCEEDED(comHr) ? MFStartup(MF_VERSION) : E_FAIL) {}
    ~ScopedMf() {
        if (SUCCEEDED(mfHr)) MFShutdown();
        if (SUCCEEDED(comHr)) CoUninitialize();
    }
    ScopedMf(const ScopedMf&) = delete;
    ScopedMf& operator=(const ScopedMf&) = delete;
    bool Ok() const noexcept { return SUCCEEDED(mfHr); }
};

void SetError(std::string* error, const std::string& message) {
    if (error) *error = message;
}

double ToneAt(const SynthMp4Spec& spec, double sec) {
    for (const auto& w : spec.toneWindows) {
        if (sec >= w.startSec && sec < w.endSec) return w.hz;
    }
    return spec.toneHz;
}

// Generates interleaved stereo samples of a sine whose frequency follows
// `toneHzAt(t)`; phase accumulates across Render() calls and restarts at every
// frequency change so each tone segment begins at sample value 0.
struct ToneGenerator {
    std::function<double(double)> toneHzAt;
    double amplitude = 0.25;
    uint32_t sampleRate = 48000;
    double phase = 0.0;
    double lastHz = -1.0;

    void Render(uint64_t startFrame, uint32_t count, int16_t* stereo) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t n = startFrame + i;
            const double sec = static_cast<double>(n) / static_cast<double>(sampleRate);
            const double hz = toneHzAt(sec);
            if (hz != lastHz) {
                phase = 0.0;
                lastHz = hz;
            }
            double v = 0.0;
            if (hz > 0.0) {
                v = amplitude * std::sin(phase);
                phase += 2.0 * kPi * hz / static_cast<double>(sampleRate);
                if (phase > 2.0 * kPi) phase -= 2.0 * kPi;
            }
            const int16_t s = static_cast<int16_t>(std::clamp<double>(std::lround(v * 32767.0), -32768.0, 32767.0));
            stereo[i * 2] = s;
            stereo[i * 2 + 1] = s;
        }
    }
};

bool WriteMp4WithTone(const std::filesystem::path& outPath, const SynthMp4Spec& spec, bool hardware, std::string* error) {
    std::error_code ec;
    std::filesystem::remove(outPath, ec);
    ComPtr<IMFAttributes> attrs;
    if (FAILED(MFCreateAttributes(&attrs, spec.fragmentedMp4 ? 5 : 3))) return false;
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hardware ? TRUE : FALSE);
    attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    if (spec.fragmentedMp4) {
        // Same container attributes as the recorder (1 s fragments, moov first).
        attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_FMPEG4);
        attrs->SetUINT32(MF_MPEG4SINK_MOOV_BEFORE_MDAT, TRUE);
        attrs->SetUINT64(MF_MPEG4SINK_MIN_FRAGMENT_DURATION, 10'000'000ULL);
    } else {
        attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    }

    ComPtr<IMFSinkWriter> writer;
    HRESULT hr = MFCreateSinkWriterFromURL(outPath.wstring().c_str(), nullptr, attrs.Get(), &writer);
    if (FAILED(hr)) {
        SetError(error, "MFCreateSinkWriterFromURL failed: " + std::to_string(static_cast<unsigned long>(hr)));
        return false;
    }

    const bool hasAudio = spec.toneHz > 0.0 || !spec.toneWindows.empty();
    const double durationSec = static_cast<double>(spec.frameCount) / static_cast<double>(spec.fps);

    ComPtr<IMFMediaType> videoOut;
    MFCreateMediaType(&videoOut);
    videoOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    videoOut->SetUINT32(MF_MT_AVG_BITRATE, 6'000'000u);
    videoOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    videoOut->SetUINT32(MF_MT_MPEG2_PROFILE, static_cast<UINT32>(eAVEncH264VProfile_Main));
    videoOut->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    videoOut->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    MFSetAttributeSize(videoOut.Get(), MF_MT_FRAME_SIZE, spec.width, spec.height);
    MFSetAttributeRatio(videoOut.Get(), MF_MT_FRAME_RATE, spec.fps, 1);
    MFSetAttributeRatio(videoOut.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    DWORD videoStream = 0;
    hr = writer->AddStream(videoOut.Get(), &videoStream);
    if (FAILED(hr)) {
        SetError(error, "AddStream(video) failed: " + std::to_string(static_cast<unsigned long>(hr)));
        return false;
    }

    ComPtr<IMFMediaType> videoIn;
    MFCreateMediaType(&videoIn);
    videoIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    videoIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    videoIn->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    videoIn->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    MFSetAttributeSize(videoIn.Get(), MF_MT_FRAME_SIZE, spec.width, spec.height);
    MFSetAttributeRatio(videoIn.Get(), MF_MT_FRAME_RATE, spec.fps, 1);
    MFSetAttributeRatio(videoIn.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    videoIn->SetUINT32(MF_MT_DEFAULT_STRIDE, spec.width);
    hr = writer->SetInputMediaType(videoStream, videoIn.Get(), nullptr);
    if (FAILED(hr)) {
        SetError(error, "SetInputMediaType(video) failed: " + std::to_string(static_cast<unsigned long>(hr)));
        return false;
    }

    DWORD audioStream = 0;
    if (hasAudio) {
        ComPtr<IMFMediaType> audioOut;
        MFCreateMediaType(&audioOut);
        audioOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        audioOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        audioOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        audioOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, spec.toneSampleRate);
        audioOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        audioOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);
        audioOut->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        audioOut->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
        hr = writer->AddStream(audioOut.Get(), &audioStream);
        if (FAILED(hr)) {
            SetError(error, "AddStream(audio) failed: " + std::to_string(static_cast<unsigned long>(hr)));
            return false;
        }
        ComPtr<IMFMediaType> audioIn;
        MFCreateMediaType(&audioIn);
        audioIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        audioIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        audioIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        audioIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, spec.toneSampleRate);
        audioIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        audioIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        audioIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, spec.toneSampleRate * 4u);
        hr = writer->SetInputMediaType(audioStream, audioIn.Get(), nullptr);
        if (FAILED(hr)) {
            SetError(error, "SetInputMediaType(audio) failed: " + std::to_string(static_cast<unsigned long>(hr)));
            return false;
        }
    }

    hr = writer->BeginWriting();
    if (FAILED(hr)) {
        SetError(error, "BeginWriting failed: " + std::to_string(static_cast<unsigned long>(hr)));
        return false;
    }

    // Audio first: 100 ms chunks, timestamps derived from the global sample index.
    if (hasAudio) {
        const uint64_t totalFrames = static_cast<uint64_t>(std::llround(durationSec * spec.toneSampleRate));
        const uint32_t chunk = spec.toneSampleRate / 10;
        std::vector<int16_t> pcm(static_cast<size_t>(chunk) * 2u);
        ToneGenerator gen;
        gen.toneHzAt = [&](double sec) { return ToneAt(spec, sec); };
        gen.amplitude = spec.toneAmplitude;
        gen.sampleRate = spec.toneSampleRate;
        for (uint64_t fed = 0; fed < totalFrames; fed += chunk) {
            const uint32_t frames = static_cast<uint32_t>(std::min<uint64_t>(chunk, totalFrames - fed));
            gen.Render(fed, frames, pcm.data());
            const int64_t ts = static_cast<int64_t>(fed * 10'000'000ULL / spec.toneSampleRate);
            const int64_t dur = static_cast<int64_t>(frames * 10'000'000ULL / spec.toneSampleRate);
            ComPtr<IMFMediaBuffer> buf;
            MFCreateMemoryBuffer(frames * 4u, &buf);
            BYTE* dst = nullptr;
            buf->Lock(&dst, nullptr, nullptr);
            std::memcpy(dst, pcm.data(), static_cast<size_t>(frames) * 4u);
            buf->Unlock();
            buf->SetCurrentLength(frames * 4u);
            ComPtr<IMFSample> s;
            MFCreateSample(&s);
            s->AddBuffer(buf.Get());
            s->SetSampleTime(ts);
            s->SetSampleDuration(dur);
            hr = writer->WriteSample(audioStream, s.Get());
            if (FAILED(hr)) {
                SetError(error, "WriteSample(audio) failed: " + std::to_string(static_cast<unsigned long>(hr)));
                return false;
            }
        }
    }

    const size_t yBytes = static_cast<size_t>(spec.width) * spec.height;
    const size_t uvBytes = static_cast<size_t>(spec.width) * (spec.height / 2);
    const size_t totalBytes = yBytes + uvBytes;
    const int64_t frameDur = 10'000'000LL / static_cast<int64_t>(spec.fps);
    std::vector<uint8_t> nv12(totalBytes);
    for (uint32_t f = 0; f < spec.frameCount; ++f) {
        const int code = static_cast<int>(f + spec.codeOffset);
        const uint8_t y = spec.greyCoded ? static_cast<uint8_t>(GreyCodeY(code))
            : (spec.lumaCoded ? static_cast<uint8_t>(LumaCodeY(code)) : spec.flatLuma);
        std::memset(nv12.data(), y, yBytes);
        const int splitUvRow = spec.chromaSplitRow >= 0 ? spec.chromaSplitRow / 2 : -1;
        const int uvRows = static_cast<int>(spec.height) / 2;
        for (int uvRow = 0; uvRow < uvRows; ++uvRow) {
            uint8_t* row = nv12.data() + yBytes + static_cast<size_t>(uvRow) * spec.width;
            const uint8_t cb = static_cast<uint8_t>(splitUvRow >= 0 && uvRow >= splitUvRow ? spec.chromaBottomCb
                : (splitUvRow >= 0 ? spec.chromaTopCb
                    : ((spec.lumaCoded && !spec.greyCoded) ? static_cast<uint8_t>(LumaCodeCb(code)) : 128)));
            for (uint32_t x = 0; x < spec.width; x += 2) {
                row[x] = cb;
                row[x + 1] = 128;
            }
        }
        ComPtr<IMFMediaBuffer> buf;
        MFCreateMemoryBuffer(static_cast<DWORD>(totalBytes), &buf);
        BYTE* dst = nullptr;
        buf->Lock(&dst, nullptr, nullptr);
        std::memcpy(dst, nv12.data(), totalBytes);
        buf->Unlock();
        buf->SetCurrentLength(static_cast<DWORD>(totalBytes));
        ComPtr<IMFSample> s;
        MFCreateSample(&s);
        s->AddBuffer(buf.Get());
        // Frame timestamps: exact multiples of the frame interval, like the
        // recorder (the 30 fps interval truncates to 333333 x 100 ns).
        s->SetSampleTime(static_cast<LONGLONG>(f) * frameDur);
        s->SetSampleDuration(frameDur);
        hr = writer->WriteSample(videoStream, s.Get());
        if (FAILED(hr)) {
            SetError(error, "WriteSample(video) failed: " + std::to_string(static_cast<unsigned long>(hr)));
            return false;
        }
    }

    hr = writer->Finalize();
    if (FAILED(hr)) {
        SetError(error, "Finalize failed: " + std::to_string(static_cast<unsigned long>(hr)));
        return false;
    }
    return true;
}

struct Nv12Layout {
    uint32_t width = 0;       // visible width (aperture, or MF_MT_FRAME_SIZE when absent)
    uint32_t height = 0;      // visible height
    uint32_t cropY = 0;       // first visible row inside the coded picture
    uint32_t codedHeight = 0; // storage height of the Y plane (H.264 pads to macroblock rows)
    LONG stride = 0;          // may be negative (bottom-up)
};

const BYTE* Nv12Row(const BYTE* data, const Nv12Layout& l, bool uvPlane, int64_t row) {
    // `row` is a visible row (luma rows for the Y plane, chroma rows for UV).
    const int64_t planeRows = uvPlane ? static_cast<int64_t>(l.codedHeight) / 2 : l.codedHeight;
    const int64_t crop = uvPlane ? static_cast<int64_t>(l.cropY) / 2 : l.cropY;
    int64_t r = crop + row;
    if (l.stride < 0) r = planeRows - 1 - r; // bottom-up: row 0 is the last in memory
    const int64_t absStride = l.stride < 0 ? -static_cast<int64_t>(l.stride) : l.stride;
    const int64_t planeOffset = uvPlane ? absStride * static_cast<int64_t>(l.codedHeight) : 0;
    return data + planeOffset + r * absStride;
}

void MeasureNv12Frame(
    const BYTE* data, size_t len, const Nv12Layout& l, DecodedFrame& out, const LumaProbeRect* probe)
{
    const int64_t w = l.width;
    const int64_t h = l.height;
    const int64_t absStride = l.stride < 0 ? -static_cast<int64_t>(l.stride) : l.stride;
    if (absStride <= 0 || w < 4 || h < 4) return;
    Nv12Layout lay = l;
    // The buffer length is authoritative for the storage height when it is an
    // exact plane multiple (the decoder pads the Y plane to macroblock rows
    // before the current type reports the coded size).
    if ((len * 2) % (static_cast<size_t>(absStride) * 3) == 0) {
        const int64_t storageH = static_cast<int64_t>(len * 2 / (static_cast<size_t>(absStride) * 3));
        if (storageH >= static_cast<int64_t>(l.cropY) + h && storageH >= static_cast<int64_t>(lay.codedHeight)) {
            lay.codedHeight = static_cast<uint32_t>(storageH);
        }
    }
    if (static_cast<int64_t>(len) < absStride * (static_cast<int64_t>(lay.cropY) + h) * 3 / 2) return;
    const Nv12Layout& layout = lay;

    auto meanY = [&](int64_t x0, int64_t y0, int64_t x1, int64_t y1) -> double {
        double sum = 0.0;
        int64_t count = 0;
        for (int64_t y = y0; y < y1; ++y) {
            const BYTE* row = Nv12Row(data, layout, false, y);
            for (int64_t x = x0; x < x1; ++x) {
                sum += row[x];
                ++count;
            }
        }
        return count > 0 ? sum / static_cast<double>(count) : 0.0;
    };
    // Cb over a visible-row window: chroma row y/2, byte x (even index = Cb).
    auto meanCb = [&](int64_t x0, int64_t y0, int64_t x1, int64_t y1) -> double {
        double sum = 0.0;
        int64_t count = 0;
        for (int64_t y = y0; y < y1; y += 2) {
            const BYTE* row = Nv12Row(data, layout, true, y / 2);
            for (int64_t x = x0; x < x1; x += 2) {
                sum += row[x];
                ++count;
            }
        }
        return count > 0 ? sum / static_cast<double>(count) : 0.0;
    };

    out.meanY = meanY(w / 4, h / 4, (w * 3) / 4, (h * 3) / 4);
    out.meanCb = meanCb(w / 4, h / 4, (w * 3) / 4, (h * 3) / 4);
    out.cbRows.clear();
    out.cbRows.reserve(static_cast<size_t>(h / 2));
    for (int64_t cy = 0; cy < h / 2; ++cy) {
        const BYTE* row = Nv12Row(data, layout, true, cy);
        unsigned sum = 0;
        unsigned n = 0;
        for (int64_t x = w / 2 - 8; x < w / 2 + 8; x += 2) {
            sum += row[x];
            ++n;
        }
        out.cbRows.push_back(static_cast<uint8_t>(n ? (sum + n / 2) / n : 0));
    }
    const int64_t bandH = std::max<int64_t>(1, (h * 6) / 100);
    const int64_t bandW = std::max<int64_t>(1, (w * 6) / 100);
    const double top = meanY(0, 0, w, bandH);
    const double bottom = meanY(0, h - bandH, w, h);
    out.bandMeanY = (top + bottom) / 2.0;
    const double left = meanY(0, 0, bandW, h);
    const double right = meanY(w - bandW, 0, w, h);
    out.edgeMeanY = (left + right) / 2.0;
    if (probe) {
        const int64_t px0 = std::clamp<int64_t>(probe->x0, 0, w);
        const int64_t py0 = std::clamp<int64_t>(probe->y0, 0, h);
        const int64_t px1 = std::clamp<int64_t>(probe->x1, px0, w);
        const int64_t py1 = std::clamp<int64_t>(probe->y1, py0, h);
        out.probeMeanY = meanY(px0, py0, px1, py1);
        out.probeMeanCb = meanCb(px0, py0, px1, py1);
        // Mean BGRA colour through the timeline preview's converter: repack
        // the visible picture (stride / aperture) into a packed NV12 frame.
        if ((w & 1) == 0 && (h & 1) == 0) {
            std::vector<uint8_t> packed(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u / 2u);
            for (int64_t y = 0; y < h; ++y) {
                std::memcpy(packed.data() + static_cast<size_t>(y) * static_cast<size_t>(w),
                            Nv12Row(data, layout, false, y), static_cast<size_t>(w));
            }
            for (int64_t cy = 0; cy < h / 2; ++cy) {
                std::memcpy(packed.data() + static_cast<size_t>(w * h + cy * w),
                            Nv12Row(data, layout, true, cy), static_cast<size_t>(w));
            }
            std::vector<uint8_t> bgra;
            mortalsc::ConvertNv12FrameToBgra(packed.data(), static_cast<uint32_t>(w), static_cast<uint32_t>(h), bgra);
            if (bgra.size() == static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
                double sr = 0.0, sg = 0.0, sb = 0.0;
                int64_t count = 0;
                for (int64_t y = py0; y < py1; ++y) {
                    const uint8_t* px = bgra.data() + (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(px0)) * 4u;
                    for (int64_t x = px0; x < px1; ++x, px += 4) {
                        sb += px[0];
                        sg += px[1];
                        sr += px[2];
                        ++count;
                    }
                }
                if (count > 0) {
                    out.probeMeanR = sr / static_cast<double>(count);
                    out.probeMeanG = sg / static_cast<double>(count);
                    out.probeMeanB = sb / static_cast<double>(count);
                }
            }
        }
    }
}

} // namespace

int LumaDecodeFrameIndex(double meanY, double meanCb, double tolerance) {
    const int yCode = static_cast<int>(std::lround((meanY - 16.0) / 5.0));
    if (yCode < 0 || yCode > 39) return -1;
    if (std::abs(meanY - LumaCodeY(yCode)) > tolerance) return -1;
    int cbCode = 0;
    for (int c = 0; c < 4; ++c) {
        if (std::abs(meanCb - LumaCodeCb(c * 40)) <= tolerance) {
            cbCode = c;
            break;
        }
        if (c == 3) return -1;
    }
    return cbCode * 40 + yCode;
}

int GreyDecodeFrameIndex(double meanY, double tolerance) {
    const int code = static_cast<int>(std::lround((meanY - 24.0) / 3.0));
    if (code < 0 || code > 59) return -1;
    if (std::abs(meanY - GreyCodeY(code)) > tolerance) return -1;
    return code;
}

bool CreateSynthMp4(const std::filesystem::path& outPath, const SynthMp4Spec& spec, std::string* error) {
    if (spec.width < 16 || spec.height < 16 || spec.fps == 0 || spec.frameCount == 0) {
        SetError(error, "invalid SynthMp4Spec");
        return false;
    }
    ScopedMf mf;
    if (!mf.Ok()) {
        SetError(error, "MFStartup failed");
        return false;
    }
    if (outPath.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }
    bool ok = WriteMp4WithTone(outPath, spec, true, error);
    if (!ok) ok = WriteMp4WithTone(outPath, spec, false, error);
    return ok;
}

bool DecodeMp4Frames(
    const std::filesystem::path& mp4Path, DecodedVideo& out, uint32_t maxFrames, const LumaProbeRect* probe) {
    out = DecodedVideo{};
    std::error_code ec;
    if (!std::filesystem::is_regular_file(mp4Path, ec)) {
        out.error = "video file not found: " + mortalsc::PathToUtf8(mp4Path);
        return false;
    }
    ScopedMf mf;
    if (!mf.Ok()) {
        out.error = "MFStartup failed";
        return false;
    }
    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 1);
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(mp4Path.wstring().c_str(), attrs.Get(), &reader);
    if (FAILED(hr)) {
        out.error = "MFCreateSourceReaderFromURL failed: " + std::to_string(static_cast<unsigned long>(hr));
        return false;
    }
    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    ComPtr<IMFMediaType> nv12;
    MFCreateMediaType(&nv12);
    nv12->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    nv12->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, nv12.Get());
    if (FAILED(hr)) {
        out.error = "SetCurrentMediaType(NV12) failed: " + std::to_string(static_cast<unsigned long>(hr));
        return false;
    }

    Nv12Layout layout;
    bool layoutKnown = false;
    auto refreshLayout = [&]() {
        ComPtr<IMFMediaType> cur;
        if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) || !cur) return;
        UINT32 cw = 0, ch = 0;
        MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &cw, &ch);
        UINT32 rawStride = 0;
        LONG stride = static_cast<LONG>(cw);
        if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
            stride = static_cast<LONG>(static_cast<INT32>(rawStride));
        }
        // Before the first sample is decoded the type only carries the container
        // size (no aperture); afterwards the decoder reports the SPS coded size
        // (macroblock padded) plus MF_MT_MINIMUM_DISPLAY_APERTURE for the visible
        // picture. MeasureNv12Frame additionally derives the storage height from
        // the buffer length, so both states are handled.
        UINT32 vw = cw, vh = ch, offY = 0;
        MFVideoArea area{};
        UINT32 areaSize = 0;
        if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &areaSize)) &&
            areaSize == sizeof(area) && area.Area.cx >= 2 && area.Area.cy >= 2) {
            vw = area.Area.cx;
            vh = area.Area.cy;
            offY = static_cast<UINT32>(std::max<INT32>(0, area.OffsetY.value)) & ~1u;
        }
        layout.width = vw;
        layout.height = vh;
        layout.cropY = offY;
        layout.codedHeight = ch;
        layout.stride = stride;
        layoutKnown = vw >= 2 && vh >= 2 && ch >= vh + offY && cw >= vw;
        if (layoutKnown) {
            out.width = vw;
            out.height = vh;
        }
    };
    refreshLayout();

    for (;;) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
        if (FAILED(hr)) {
            out.error = "ReadSample(video) failed: " + std::to_string(static_cast<unsigned long>(hr));
            return false;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) refreshLayout();
        if (flags & MF_SOURCE_READERF_ERROR) {
            out.error = "video decoder reported an error";
            return false;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;
        DecodedFrame df;
        df.ts100ns = static_cast<int64_t>(ts);
        if (layoutKnown) {
            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                BYTE* data = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(buf->Lock(&data, nullptr, &len)) && data) {
                    MeasureNv12Frame(data, len, layout, df, probe);
                    buf->Unlock();
                }
            }
        }
        df.encodedFrameIndex = LumaDecodeFrameIndex(df.meanY, df.meanCb);
        out.frames.push_back(df);
        if (maxFrames != 0 && out.frames.size() >= maxFrames) break;
    }
    reader.Reset();
    out.valid = layoutKnown && !out.frames.empty();
    if (!out.valid && out.error.empty()) out.error = "no video frames decoded";
    return out.valid;
}

bool DecodeMp4Audio(const std::filesystem::path& mp4Path, DecodedAudio& out) {
    out = DecodedAudio{};
    std::error_code ec;
    if (!std::filesystem::is_regular_file(mp4Path, ec)) {
        out.error = "audio container not found: " + mortalsc::PathToUtf8(mp4Path);
        return false;
    }
    ScopedMf mf;
    if (!mf.Ok()) {
        out.error = "MFStartup failed";
        return false;
    }
    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 1);
    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(mp4Path.wstring().c_str(), attrs.Get(), &reader);
    if (FAILED(hr)) {
        out.error = "MFCreateSourceReaderFromURL failed: " + std::to_string(static_cast<unsigned long>(hr));
        return false;
    }
    ComPtr<IMFMediaType> native;
    hr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &native);
    if (FAILED(hr) || !native) {
        out.error = "no audio stream";
        return false;
    }
    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

    ComPtr<IMFMediaType> pcm;
    MFCreateMediaType(&pcm);
    pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    pcm->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    pcm->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    pcm->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    pcm->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000u * 4u);
    bool nativePcm = false;
    uint32_t inRate = 0, inChannels = 0, inBits = 16;
    bool inFloat = false;
    if (SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, pcm.Get()))) {
        nativePcm = true;
    } else {
        ComPtr<IMFMediaType> any;
        MFCreateMediaType(&any);
        any->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        any->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        if (SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, any.Get()))) {
            ComPtr<IMFMediaType> cur;
            reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur);
            UINT32 bits = 16;
            cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
            inBits = bits == 0 ? 16 : bits;
        } else {
            ComPtr<IMFMediaType> flt;
            MFCreateMediaType(&flt);
            flt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            flt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
            hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, flt.Get());
            if (FAILED(hr)) {
                out.error = "cannot negotiate a decodable PCM format: " + std::to_string(static_cast<unsigned long>(hr));
                return false;
            }
            ComPtr<IMFMediaType> cur;
            reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur);
            inBits = 32;
            inFloat = true;
        }
        ComPtr<IMFMediaType> cur;
        if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) || !cur ||
            FAILED(cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &inRate)) ||
            FAILED(cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &inChannels)) || inRate == 0 || inChannels == 0) {
            out.error = "cannot read negotiated PCM format";
            return false;
        }
    }

    for (;;) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &ts, &sample);
        if (FAILED(hr)) {
            out.error = "ReadSample(audio) failed: " + std::to_string(static_cast<unsigned long>(hr));
            return false;
        }
        if (flags & MF_SOURCE_READERF_ERROR) {
            out.error = "audio decoder reported an error";
            return false;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) continue;
        BYTE* data = nullptr;
        DWORD len = 0;
        if (FAILED(buf->Lock(&data, nullptr, &len)) || !data) continue;
        if (nativePcm) {
            const size_t frames = len / 4;
            const int16_t* src = reinterpret_cast<const int16_t*>(data);
            out.pcm.insert(out.pcm.end(), src, src + frames * 2);
        } else {
            std::vector<int16_t> conv = mortalsc::ConvertPcmToStereoInt16(data, len, inRate, inChannels, inBits, inFloat, 48000);
            out.pcm.insert(out.pcm.end(), conv.begin(), conv.end());
        }
        buf->Unlock();
    }
    reader.Reset();
    out.valid = !out.pcm.empty();
    if (!out.valid) out.error = "no audio samples decoded";
    return out.valid;
}

namespace {

std::vector<double> MonoMix(const int16_t* stereo, size_t frames) {
    std::vector<double> mono(frames);
    for (size_t i = 0; i < frames; ++i) {
        mono[i] = (static_cast<double>(stereo[i * 2]) + static_cast<double>(stereo[i * 2 + 1])) / (2.0 * 32768.0);
    }
    return mono;
}

double GoertzelMagnitude(const std::vector<double>& x, uint32_t sampleRate, double hz) {
    const double w = 2.0 * kPi * hz / static_cast<double>(sampleRate);
    const double coeff = 2.0 * std::cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    for (double v : x) {
        s0 = v + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return std::sqrt(std::max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)) / static_cast<double>(x.size());
}

} // namespace

double GoertzelDominantHz(const int16_t* stereo, size_t frames, uint32_t sampleRate, double minHz, double maxHz) {
    if (!stereo || frames < 64 || maxHz <= minHz) return 0.0;
    const std::vector<double> mono = MonoMix(stereo, frames);
    auto sweep = [&](double lo, double hi, double step) -> double {
        double bestHz = 0.0;
        double bestMag = -1.0;
        for (double f = lo; f <= hi + 1e-9; f += step) {
            const double m = GoertzelMagnitude(mono, sampleRate, f);
            if (m > bestMag) {
                bestMag = m;
                bestHz = f;
            }
        }
        return bestHz;
    };
    const double coarse = sweep(minHz, maxHz, 25.0);
    const double fine = sweep(std::max(minHz, coarse - 25.0), std::min(maxHz, coarse + 25.0), 2.5);
    return fine;
}

double RmsLinear(const int16_t* stereo, size_t frames) {
    if (!stereo || frames == 0) return 0.0;
    double sum = 0.0;
    for (size_t i = 0; i < frames * 2; ++i) {
        const double v = static_cast<double>(stereo[i]) / 32768.0;
        sum += v * v;
    }
    return std::sqrt(sum / static_cast<double>(frames * 2));
}

std::vector<AudioWindow> AnalyzeAudioWindows(
    const DecodedAudio& audio, double windowSec, double minHz, double maxHz)
{
    std::vector<AudioWindow> out;
    if (!audio.valid || windowSec <= 0.0) return out;
    const int64_t windowFrames = static_cast<int64_t>(std::llround(windowSec * audio.sampleRate));
    if (windowFrames < static_cast<int64_t>(audio.sampleRate / 50)) return out;
    const int64_t total = static_cast<int64_t>(audio.Frames());
    for (int64_t start = 0; start + windowFrames <= total; start += windowFrames) {
        AudioWindow w;
        w.startFrame = start;
        w.endFrame = start + windowFrames;
        w.rms = RmsLinear(audio.pcm.data() + static_cast<size_t>(start) * 2, static_cast<size_t>(windowFrames));
        if (w.rms > 2e-4) {
            w.dominantHz = GoertzelDominantHz(
                audio.pcm.data() + static_cast<size_t>(start) * 2, static_cast<size_t>(windowFrames),
                audio.sampleRate, minHz, maxHz);
        }
        out.push_back(w);
    }
    return out;
}

int64_t FirstLoudFrame(const DecodedAudio& audio, double threshold) {
    const int64_t block = static_cast<int64_t>(audio.sampleRate) / 500; // 2 ms
    const int64_t total = static_cast<int64_t>(audio.Frames());
    for (int64_t start = 0; start + block <= total; start += block) {
        if (RmsLinear(audio.pcm.data() + static_cast<size_t>(start) * 2, static_cast<size_t>(block)) > threshold) {
            return start;
        }
    }
    return -1;
}

int64_t LastLoudFrame(const DecodedAudio& audio, double threshold) {
    const int64_t block = static_cast<int64_t>(audio.sampleRate) / 500; // 2 ms
    const int64_t total = static_cast<int64_t>(audio.Frames());
    for (int64_t start = ((total - block) / block) * block; start >= 0; start -= block) {
        if (RmsLinear(audio.pcm.data() + static_cast<size_t>(start) * 2, static_cast<size_t>(block)) > threshold) {
            return start + block;
        }
    }
    return -1;
}

bool WriteToneWav(
    const std::filesystem::path& path,
    double seconds,
    double hz,
    double amplitude,
    uint32_t sampleRate,
    uint16_t channels)
{
    return WriteToneWavSchedule(path, seconds, {{0.0, seconds, hz}}, amplitude, sampleRate);
}

bool WriteToneWavSchedule(
    const std::filesystem::path& path,
    double seconds,
    const std::vector<SynthToneWindow>& windows,
    double amplitude,
    uint32_t sampleRate)
{
    if (seconds <= 0.0) return false;
    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    mortalsc::WavWriter writer;
    if (!writer.Open(mortalsc::PathToUtf8(path), sampleRate, 2, 16).Ok()) return false;
    const uint64_t total = static_cast<uint64_t>(std::llround(seconds * sampleRate));
    const uint32_t chunk = sampleRate / 10;
    std::vector<int16_t> pcm(static_cast<size_t>(chunk) * 2u);
    ToneGenerator gen;
    gen.toneHzAt = [&](double sec) -> double {
        for (const auto& w : windows) {
            if (sec >= w.startSec && sec < w.endSec) return w.hz;
        }
        return 0.0;
    };
    gen.amplitude = amplitude;
    gen.sampleRate = sampleRate;
    for (uint64_t fed = 0; fed < total; fed += chunk) {
        const uint32_t frames = static_cast<uint32_t>(std::min<uint64_t>(chunk, total - fed));
        gen.Render(fed, frames, pcm.data());
        if (!writer.WritePcm16(pcm.data(), frames).Ok()) return false;
    }
    return writer.Finalize().Ok();
}

bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;
    ifs.seekg(0, std::ios::end);
    const std::streamoff size = ifs.tellg();
    if (size < 0) return false;
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (size > 0) ifs.read(reinterpret_cast<char*>(out.data()), size);
    return ifs.good() || ifs.eof();
}

} // namespace mortalsc_test
