#include "mortalsc/media_cache.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/json_lite.h"
#include "mf_scope.h"
#include "nv12_normalize.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <list>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr uint32_t kCacheFormatVersion = 1;
constexpr const char kWaveformMagic[4] = {'M', 'S', 'C', 'W'};
constexpr const char kThumbMagic[4] = {'M', 'S', 'C', 'T'};
constexpr const char* kWaveformSubdir = "waveform";
constexpr const char* kThumbSubdir = "thumbs";
constexpr int64_t kHnsPerSecond = 10'000'000LL;
constexpr uint32_t kMaxThumbsPerStrip = 500;
constexpr uint32_t kMinThumbWidth = 16;
constexpr uint32_t kMaxThumbWidth = 4096;
constexpr uint32_t kMinBinsPerSecond = 1;
constexpr uint32_t kMaxBinsPerSecond = 1000;
constexpr uint32_t kMinMaxBins = 100;

uint64_t Fnv1a64(const std::string& s) noexcept {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string ToHex(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
}

bool IsCancelled(const std::atomic<bool>* flag) noexcept {
    return flag && flag->load();
}

ErrorInfo CancelledError(const char* what) {
    return ErrorInfo::Make(ErrorCode::Cancelled, std::string(what) + "已取消。");
}

struct FileIdentity {
    bool ok = false;
    uint64_t sizeBytes = 0;
    int64_t mtime100ns = 0;  // FILETIME (100 ns since 1601-01-01)
};

FileIdentity IdentifyFile(const std::filesystem::path& p) {
    FileIdentity id{};
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) {
        return id;
    }
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return id;
    id.sizeBytes = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    ULARGE_INTEGER ft{};
    ft.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    ft.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    id.mtime100ns = static_cast<int64_t>(ft.QuadPart);
    id.ok = true;
    return id;
}

bool ReadAllBytes(const std::filesystem::path& p, std::vector<uint8_t>& out) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;
    ifs.seekg(0, std::ios::end);
    const std::streamoff n = ifs.tellg();
    if (n < 0) return false;
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(n));
    if (n > 0) ifs.read(reinterpret_cast<char*>(out.data()), n);
    return ifs.good() || ifs.eof();
}

void WriteU32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}
void WriteU64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}
bool ReadU32(const std::vector<uint8_t>& b, size_t& pos, uint32_t& v) {
    if (pos + 4 > b.size()) return false;
    v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(b[pos + static_cast<size_t>(i)]) << (8 * i);
    pos += 4;
    return true;
}
bool ReadU64(const std::vector<uint8_t>& b, size_t& pos, uint64_t& v) {
    if (pos + 8 > b.size()) return false;
    v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(b[pos + static_cast<size_t>(i)]) << (8 * i);
    pos += 8;
    return true;
}

// Single-file cache blob: magic | version | keyHash | keyLen key | metaLen meta | payloadLen payload
struct CacheBlob {
    std::string key;
    std::string metaJson;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> EncodeBlob(const char magic[4], const std::string& key, const std::string& metaJson,
                                const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    out.reserve(24 + key.size() + metaJson.size() + payload.size());
    out.insert(out.end(), magic, magic + 4);
    WriteU32(out, kCacheFormatVersion);
    WriteU64(out, Fnv1a64(key));
    WriteU32(out, static_cast<uint32_t>(key.size()));
    out.insert(out.end(), key.begin(), key.end());
    WriteU32(out, static_cast<uint32_t>(metaJson.size()));
    out.insert(out.end(), metaJson.begin(), metaJson.end());
    WriteU32(out, static_cast<uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

bool DecodeBlob(const char magic[4], const std::vector<uint8_t>& bytes, const std::string& expectedKey, CacheBlob& out) {
    size_t pos = 0;
    if (bytes.size() < 24) return false;
    if (std::memcmp(bytes.data(), magic, 4) != 0) return false;
    pos = 4;
    uint32_t version = 0;
    uint64_t keyHash = 0;
    uint32_t keyLen = 0, metaLen = 0, payloadLen = 0;
    if (!ReadU32(bytes, pos, version) || version != kCacheFormatVersion) return false;
    if (!ReadU64(bytes, pos, keyHash) || keyHash != Fnv1a64(expectedKey)) return false;
    if (!ReadU32(bytes, pos, keyLen)) return false;
    if (pos + keyLen > bytes.size()) return false;
    out.key.assign(reinterpret_cast<const char*>(bytes.data() + pos), keyLen);
    pos += keyLen;
    if (out.key != expectedKey) return false;
    if (!ReadU32(bytes, pos, metaLen)) return false;
    if (pos + metaLen > bytes.size()) return false;
    out.metaJson.assign(reinterpret_cast<const char*>(bytes.data() + pos), metaLen);
    pos += metaLen;
    if (!ReadU32(bytes, pos, payloadLen)) return false;
    if (pos + payloadLen > bytes.size()) return false;
    out.payload.assign(bytes.begin() + static_cast<std::ptrdiff_t>(pos),
                       bytes.begin() + static_cast<std::ptrdiff_t>(pos + payloadLen));
    return true;
}

// Atomic disk write: temp file in the same directory, then replace.
ErrorInfo WriteBlobAtomically(const std::filesystem::path& finalPath, const std::vector<uint8_t>& bytes) {
    std::error_code ec;
    if (finalPath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(finalPath.parent_path()));
        if (!dirErr.Ok()) return dirErr;
    }
    static std::atomic<uint32_t> counter{0};
    const std::filesystem::path tmp = finalPath.wstring() + L"." + std::to_wstring(GetCurrentProcessId()) +
        L"." + std::to_wstring(++counter) + L".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return ErrorInfo::Make(ErrorCode::IoError, "无法创建缓存临时文件：" + PathToUtf8(tmp));
        }
        if (!bytes.empty()) ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmp, ec);
            return ErrorInfo::Make(ErrorCode::IoError, "写入缓存临时文件失败：" + PathToUtf8(tmp));
        }
    }
    ErrorInfo rep = ReplaceFileAtomically(PathToUtf8(tmp), PathToUtf8(finalPath));
    if (!rep.Ok()) {
        std::filesystem::remove(tmp, ec);
        return rep;
    }
    return ErrorInfo::Success();
}

// ---------------------------------------------------------------------------
// WIC PNG in-memory codec (same pixel format as SaveBgraBufferToPng).
// ---------------------------------------------------------------------------

ErrorInfo EncodePngMemory(const uint8_t* bgra, uint32_t width, uint32_t height, std::vector<uint8_t>& outPng) {
    outPng.clear();
    if (!bgra || width == 0 || height == 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "PNG 编码参数无效。");
    }
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr) || !wic) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 WIC 工厂失败：" + FormatHResult(hr), hr);

    ComPtr<IStream> mem;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &mem);
    if (FAILED(hr) || !mem) return ErrorInfo::Make(ErrorCode::IoError, "创建内存流失败：" + FormatHResult(hr), hr);

    ComPtr<IWICStream> stream;
    hr = wic->CreateStream(&stream);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "创建 WIC 流失败：" + FormatHResult(hr), hr);
    hr = stream->InitializeFromIStream(mem.Get());
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "初始化 WIC 内存流失败：" + FormatHResult(hr), hr);

    ComPtr<IWICBitmapEncoder> encoder;
    hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 PNG 编码器失败：" + FormatHResult(hr), hr);
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "初始化 PNG 编码器失败：" + FormatHResult(hr), hr);
    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 PNG 帧失败：" + FormatHResult(hr), hr);
    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "初始化 PNG 帧失败：" + FormatHResult(hr), hr);
    hr = frame->SetSize(width, height);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "设置 PNG 尺寸失败：" + FormatHResult(hr), hr);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&fmt);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "设置 PNG 像素格式失败：" + FormatHResult(hr), hr);
    const UINT stride = width * 4u;
    hr = frame->WritePixels(height, stride, stride * height, const_cast<BYTE*>(bgra));
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "写入 PNG 像素失败：" + FormatHResult(hr), hr);
    hr = frame->Commit();
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "提交 PNG 帧失败：" + FormatHResult(hr), hr);
    hr = encoder->Commit();
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "提交 PNG 容器失败：" + FormatHResult(hr), hr);

    HGLOBAL hGlobal = nullptr;
    hr = GetHGlobalFromStream(mem.Get(), &hGlobal);
    if (FAILED(hr) || !hGlobal) return ErrorInfo::Make(ErrorCode::IoError, "读取 PNG 内存流失败：" + FormatHResult(hr), hr);
    SIZE_T size = GlobalSize(hGlobal);
    const void* data = GlobalLock(hGlobal);
    if (!data || size == 0) {
        if (data) GlobalUnlock(hGlobal);
        return ErrorInfo::Make(ErrorCode::IoError, "PNG 内存流为空。");
    }
    outPng.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    GlobalUnlock(hGlobal);
    return ErrorInfo::Success();
}

ErrorInfo DecodePngMemory(const uint8_t* png, size_t len, uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outBgra) {
    outW = 0;
    outH = 0;
    outBgra.clear();
    if (!png || len == 0) return ErrorInfo::Make(ErrorCode::InvalidArgument, "PNG 数据为空。");
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr) || !wic) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 WIC 工厂失败：" + FormatHResult(hr), hr);
    ComPtr<IStream> mem;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &mem);
    if (FAILED(hr) || !mem) return ErrorInfo::Make(ErrorCode::IoError, "创建 PNG 内存流失败：" + FormatHResult(hr), hr);
    hr = mem->Write(png, static_cast<ULONG>(len), nullptr);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "写入 PNG 内存流失败：" + FormatHResult(hr), hr);
    hr = mem->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "重置 PNG 内存流失败：" + FormatHResult(hr), hr);
    ComPtr<IWICBitmapDecoder> decoder;
    hr = wic->CreateDecoderFromStream(mem.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr) || !decoder) return ErrorInfo::Make(ErrorCode::IoError, "解析缩略图 PNG 失败：" + FormatHResult(hr), hr);
    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) return ErrorInfo::Make(ErrorCode::RuntimeError, "读取缩略图帧失败：" + FormatHResult(hr), hr);
    UINT w = 0, h = 0;
    hr = frame->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0) return ErrorInfo::Make(ErrorCode::RuntimeError, "缩略图尺寸无效。");
    ComPtr<IWICFormatConverter> conv;
    hr = wic->CreateFormatConverter(&conv);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 WIC 转换器失败：" + FormatHResult(hr), hr);
    hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "转换缩略图为 BGRA32 失败：" + FormatHResult(hr), hr);
    const UINT stride = w * 4u;
    outBgra.resize(static_cast<size_t>(stride) * h);
    hr = conv->CopyPixels(nullptr, stride, static_cast<UINT>(outBgra.size()), outBgra.data());
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "复制缩略图像素失败：" + FormatHResult(hr), hr);
    outW = w;
    outH = h;
    return ErrorInfo::Success();
}

// ---------------------------------------------------------------------------
// NV12 -> BGRA (BT.709 limited) with area-average downscale.
// ---------------------------------------------------------------------------

inline uint8_t ClampByte(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

bool DownscaleNv12ToBgra(
    const uint8_t* nv12, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, std::vector<uint8_t>& outBgra)
{
    if (!nv12 || sw < 2 || sh < 2 || dw < 2 || dh < 2) return false;
    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + static_cast<size_t>(sw) * sh;
    outBgra.assign(static_cast<size_t>(dw) * dh * 4u, 0);
    uint8_t* dst = outBgra.data();
    if (sw == dw && sh == dh) {
        for (uint32_t y = 0; y < sh; ++y) {
            const uint8_t* yRow = yPlane + static_cast<size_t>(y) * sw;
            const uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * sw;
            uint8_t* d = dst + static_cast<size_t>(y) * dw * 4u;
            for (uint32_t x = 0; x < sw; ++x) {
                const int Y = static_cast<int>(yRow[x]) - 16;
                const int U = static_cast<int>(uvRow[(x & ~1u)]) - 128;
                const int V = static_cast<int>(uvRow[(x & ~1u) + 1u]) - 128;
                const int c = Y * 298;
                d[x * 4u + 0u] = ClampByte((c + 541 * U + 128) >> 8);
                d[x * 4u + 1u] = ClampByte((c - 55 * U - 136 * V + 128) >> 8);
                d[x * 4u + 2u] = ClampByte((c + 459 * V + 128) >> 8);
                d[x * 4u + 3u] = 255;
            }
        }
        return true;
    }
    const double scaleX = static_cast<double>(sw) / dw;
    const double scaleY = static_cast<double>(sh) / dh;
    for (uint32_t dy = 0; dy < dh; ++dy) {
        const uint32_t y0 = std::min<uint32_t>(sh - 1, static_cast<uint32_t>(std::floor(dy * scaleY)));
        const uint32_t y1 = std::min<uint32_t>(sh, std::max(y0 + 1, static_cast<uint32_t>(std::floor((dy + 1) * scaleY))));
        const uint32_t cy0 = y0 / 2;
        const uint32_t cy1 = std::max(cy0 + 1, (y1 + 1) / 2);
        uint8_t* d = dst + static_cast<size_t>(dy) * dw * 4u;
        for (uint32_t dx = 0; dx < dw; ++dx) {
            const uint32_t x0 = std::min<uint32_t>(sw - 1, static_cast<uint32_t>(std::floor(dx * scaleX)));
            const uint32_t x1 = std::min<uint32_t>(sw, std::max(x0 + 1, static_cast<uint32_t>(std::floor((dx + 1) * scaleX))));
            const uint32_t cx0 = x0 / 2;
            const uint32_t cx1 = std::max(cx0 + 1, (x1 + 1) / 2);
            uint64_t sumY = 0;
            uint64_t cntY = 0;
            for (uint32_t y = y0; y < y1; ++y) {
                const uint8_t* yRow = yPlane + static_cast<size_t>(y) * sw;
                for (uint32_t x = x0; x < x1; ++x) {
                    sumY += yRow[x];
                }
                cntY += (x1 - x0);
            }
            uint64_t sumU = 0, sumV = 0, cntC = 0;
            for (uint32_t y = cy0; y < cy1; ++y) {
                const uint8_t* uvRow = uvPlane + static_cast<size_t>(y) * sw;
                for (uint32_t x = cx0; x < cx1; ++x) {
                    sumU += uvRow[x * 2u];
                    sumV += uvRow[x * 2u + 1u];
                }
                cntC += (cx1 - cx0);
            }
            if (cntY == 0 || cntC == 0) return false;
            const int Y = static_cast<int>(sumY / cntY) - 16;
            const int U = static_cast<int>(sumU / cntC) - 128;
            const int V = static_cast<int>(sumV / cntC) - 128;
            const int c = Y * 298;
            d[dx * 4u + 0u] = ClampByte((c + 541 * U + 128) >> 8);
            d[dx * 4u + 1u] = ClampByte((c - 55 * U - 136 * V + 128) >> 8);
            d[dx * 4u + 2u] = ClampByte((c + 459 * V + 128) >> 8);
            d[dx * 4u + 3u] = 255;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Media Foundation extraction
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Timed asynchronous source reader
// ---------------------------------------------------------------------------
// Both extractions drive an asynchronous IMFSourceReader (one read in flight)
// through TimedReader::Read, which waits for the result in short slices while
// polling the job's cancel flag: a cancelled job leaves a pending read within
// kReadPollMs, and a read that does not complete within its timeout is
// abandoned -- the stalled reader is released off the worker thread and the
// extraction rebuilds it (see ExtractWaveform / ExtractThumbnails). Without
// this, one stuck ReadSample would block the only cache worker forever and
// the static cache destructor could never join it at process exit.

constexpr uint32_t kReadPollMs = 50;
constexpr uint32_t kDefaultReadTimeoutMs = 10'000;
constexpr int kMaxReaderRebuilds = 2;
// A refused seek (MF_E_INVALIDREQUEST from the asynchronous reader although no
// read is in flight) is transient: retry with this backoff, rebuilding the
// reader before the third and fifth attempt. The wait polls the cancel flag
// in fixed steps so a cancelled job leaves the backoff within one step.
constexpr int kMaxSeekAttempts = 6;
constexpr DWORD kSeekRetryDelayMs[kMaxSeekAttempts - 1] = {25, 50, 100, 200, 200};
constexpr DWORD kSeekRetryPollMs = 50;
constexpr int kShutdownWaitSec = 5;

// Sleeps `ms` in kSeekRetryPollMs steps; false when the job was cancelled.
bool SleepSeekRetry(DWORD ms, const std::atomic<bool>* cancelFlag) noexcept {
    DWORD waited = 0;
    for (;;) {
        if (IsCancelled(cancelFlag)) return false;
        const DWORD step = (std::min)(kSeekRetryPollMs, ms - waited);
        Sleep(step);
        waited += step;
        if (waited >= ms) return !IsCancelled(cancelFlag);
    }
}

// Test seams (0 = production behaviour).
std::atomic<uint32_t> g_readTimeoutMsForTest{0};
std::atomic<uint32_t> g_stallNextReads{0};
std::atomic<uint32_t> g_failNextSeeks{0};

// Timeout of a stalled read (test seam; 0 = the normal per-read timeout).
uint32_t StallReadTimeoutMs() noexcept {
    return g_readTimeoutMsForTest.load(std::memory_order_relaxed);
}

enum class ReadOutcome { Ok, Failed, Cancelled, TimedOut };

// Refcounted IMFSourceReaderCallback holding the result of the one read in
// flight (hand-rolled IUnknown, like the camera reader callback). It never
// references the reader, so the reader's reference to it is not a cycle, and a
// result delivered after its read was abandoned (pending == false) is simply
// dropped: such a reader is never reused.
class ReaderCallback final : public IMFSourceReaderCallback {
public:
    ReaderCallback() = default;
    ReaderCallback(const ReaderCallback&) = delete;
    ReaderCallback& operator=(const ReaderCallback&) = delete;

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFSourceReaderCallback)) {
            *ppv = static_cast<IMFSourceReaderCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(refs_.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG c = static_cast<ULONG>(refs_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP OnReadSample(
        HRESULT hrStatus, DWORD /*streamIndex*/, DWORD streamFlags, LONGLONG timestamp, IMFSample* sample) override {
        std::lock_guard<std::mutex> lock(mutex);
        if (pending) {
            pending = false;
            if (stalled) {
                stalled = false; // test seam: the result is dropped as if never delivered
            } else {
                hr = hrStatus;
                flags = streamFlags;
                ts = timestamp;
                result = sample;
                haveResult = true;
            }
        }
        cv.notify_all();
        return S_OK;
    }
    STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }
    STDMETHODIMP OnFlush(DWORD) override { return S_OK; }

    std::mutex mutex;
    std::condition_variable cv;
    bool pending = false;     // a read is issued and still awaited
    bool stalled = false;     // test seam: drop the next result
    bool haveResult = false;
    HRESULT hr = S_OK;
    DWORD flags = 0;
    LONGLONG ts = 0;
    ComPtr<IMFSample> result;

private:
    ~ReaderCallback() = default;
    std::atomic<ULONG> refs_{1};
};

class TimedReader {
public:
    TimedReader() = default;
    TimedReader(const TimedReader&) = delete;
    TimedReader& operator=(const TimedReader&) = delete;
    ~TimedReader() { Close(); }

    // Creates the asynchronous reader for `path`; the callback attribute is
    // added to `attrs` (which keeps its other attributes) and `what` names the
    // stream kind in the error message. Closes a previously open reader.
    ErrorInfo Open(const std::filesystem::path& path, IMFAttributes* attrs, const char* what) {
        Close();
        callback.Attach(new ReaderCallback());
        attrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, static_cast<IMFSourceReaderCallback*>(callback.Get()));
        HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), attrs, reader.GetAddressOf());
        if (FAILED(hr) || !reader) {
            reader.Reset();
            callback.Reset();
            return ErrorInfo::Make(
                ErrorCode::MediaFoundationError, std::string("无法打开媒体文件") + what + "：" + FormatHResult(hr), hr);
        }
        return ErrorInfo::Success();
    }

    IMFSourceReader* Get() const noexcept { return reader.Get(); }
    IMFSourceReader* operator->() const noexcept { return reader.Get(); }
    bool IsOpen() const noexcept { return reader != nullptr; }
    // Timeout that applied to the last read (for diagnostics).
    uint32_t LastTimeoutMs() const noexcept { return lastTimeoutMs; }

    // Issues one read and waits for its result, polling `cancelFlag` every
    // kReadPollMs (timeout `timeoutMs`; a stalled test-seam read uses the
    // stall timeout instead, see LastTimeoutMs). Cancelled / TimedOut leave no
    // read in flight: the reader is abandoned (see Abandon) and the caller has
    // to rebuild it.
    ReadOutcome Read(
        DWORD streamIndex, DWORD* flags, LONGLONG* ts, ComPtr<IMFSample>& sample, HRESULT* hrOut,
        const std::atomic<bool>* cancelFlag, uint32_t timeoutMs) {
        *flags = 0;
        *ts = 0;
        sample.Reset();
        *hrOut = S_OK;
        if (!reader || !callback) {
            *hrOut = E_UNEXPECTED;
            return ReadOutcome::Failed;
        }
        bool stalled = false;
        {
            std::lock_guard<std::mutex> lock(callback->mutex);
            callback->pending = true;
            callback->haveResult = false;
            callback->result.Reset();
            // Test seam: consume one stall token (the read is issued but its
            // answer is dropped, like a decoder that never completes).
            uint32_t stalls = g_stallNextReads.load(std::memory_order_relaxed);
            while (stalls > 0 &&
                   !g_stallNextReads.compare_exchange_weak(stalls, stalls - 1, std::memory_order_relaxed)) {
            }
            stalled = stalls > 0;
            callback->stalled = stalled;
        }
        if (stalled) {
            timeoutMs = StallReadTimeoutMs() ? StallReadTimeoutMs() : timeoutMs;
        }
        lastTimeoutMs = timeoutMs;
        const HRESULT issued = reader->ReadSample(streamIndex, 0, nullptr, nullptr, nullptr, nullptr);
        if (FAILED(issued)) {
            std::lock_guard<std::mutex> lock(callback->mutex);
            callback->pending = false;
            callback->stalled = false;
            *hrOut = issued;
            return ReadOutcome::Failed;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            std::unique_lock<std::mutex> lock(callback->mutex);
            if (callback->haveResult) {
                *hrOut = callback->hr;
                *flags = callback->flags;
                *ts = callback->ts;
                sample = std::move(callback->result);
                return FAILED(callback->hr) ? ReadOutcome::Failed : ReadOutcome::Ok;
            }
            if (IsCancelled(cancelFlag)) {
                lock.unlock();
                Abandon();
                *hrOut = E_ABORT;
                return ReadOutcome::Cancelled;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                lock.unlock();
                Abandon();
                *hrOut = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
                return ReadOutcome::TimedOut;
            }
            callback->cv.wait_until(lock, std::min(now + std::chrono::milliseconds(kReadPollMs), deadline));
        }
    }

    // Releases a reader whose read did not complete off the worker thread:
    // the teardown of a stalled reader (dead network share, wedged decoder)
    // may itself block, which must not stall the worker or process exit.
    void Abandon() noexcept {
        ComPtr<IMFSourceReader> stalledReader = std::move(reader);
        ComPtr<ReaderCallback> stalledCallback = std::move(callback);
        if (!stalledReader && !stalledCallback) return;
        try {
            std::thread([stalledReader = std::move(stalledReader), stalledCallback = std::move(stalledCallback)]() mutable {
                const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                const HRESULT mf = MFStartup(MF_VERSION);
                stalledReader.Reset();
                stalledCallback.Reset();
                if (SUCCEEDED(mf)) MFShutdown();
                if (SUCCEEDED(com)) CoUninitialize();
            }).detach();
        } catch (...) {
            // No thread could be started: the closure was already destroyed,
            // which released both objects inline (last resort).
        }
    }

    // Releases a reader with no read in flight (inline, fast).
    void Close() noexcept {
        reader.Reset();
        callback.Reset();
    }

private:
    ComPtr<IMFSourceReader> reader;
    ComPtr<ReaderCallback> callback;
    uint32_t lastTimeoutMs = 0;
};

struct AudioFormat {
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint16_t bitsPerSample = 16;
    bool isFloat = false;
    uint32_t BlockAlign() const noexcept { return channels * (bitsPerSample / 8); }
};

ErrorInfo OpenAudioReader(const std::filesystem::path& path, TimedReader& reader, AudioFormat& fmt) {
    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 2);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::MediaFoundationError, "创建音频读取属性失败：" + FormatHResult(hr), hr);
    attrs->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, TRUE);
    ErrorInfo err = reader.Open(path, attrs.Get(), "（音频）");
    if (!err.Ok()) return err;
    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "媒体文件不包含音频轨。");
    }
    ComPtr<IMFMediaType> native;
    hr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &native);
    if (FAILED(hr) || !native) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "媒体文件不包含可解码的音频轨。");
    }
    UINT32 ch = 0, sr = 0;
    native->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
    native->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
    if (ch == 0 || ch > 64) ch = 2;
    if (sr < 8000 || sr > 768000) sr = 48000;

    ComPtr<IMFMediaType> req;
    MFCreateMediaType(&req);
    req->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    req->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    req->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    req->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sr);
    req->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
    req->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, ch * 2u);
    req->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sr * ch * 2u);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, req.Get());
    ComPtr<IMFMediaType> cur;
    if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) || !cur) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "无法协商音频解码格式：" + FormatHResult(hr), hr);
    }
    GUID sub = GUID_NULL;
    cur->GetGUID(MF_MT_SUBTYPE, &sub);
    UINT32 bits = 16;
    cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
    fmt.channels = ch;
    fmt.sampleRate = sr;
    fmt.isFloat = (sub == MFAudioFormat_Float) || bits == 32;
    fmt.bitsPerSample = static_cast<uint16_t>(fmt.isFloat ? 32 : 16);
    return ErrorInfo::Success();
}

struct BinAccum {
    std::vector<float> minV, maxV;
    std::vector<double> sum, sumSq;
    std::vector<uint64_t> count;
    void Ensure(size_t bin) {
        if (bin < minV.size()) return;
        size_t nsz = std::max(bin + 1, minV.size() * 2);
        minV.resize(nsz, 1.0f);
        maxV.resize(nsz, -1.0f);
        sum.resize(nsz, 0.0);
        sumSq.resize(nsz, 0.0);
        count.resize(nsz, 0);
    }
    void Add(size_t bin, double v) {
        Ensure(bin);
        const float f = static_cast<float>(v);
        if (f < minV[bin]) minV[bin] = f;
        if (f > maxV[bin]) maxV[bin] = f;
        sum[bin] += v;
        sumSq[bin] += v * v;
        ++count[bin];
    }
};

Result<WaveformEnvelope> ExtractWaveform(
    const WaveformRequest& reqIn, const std::string& key, const FileIdentity& id, const std::atomic<bool>* cancelFlag)
{
    WaveformRequest req = reqIn;
    req.binsPerSecond = std::clamp(req.binsPerSecond, kMinBinsPerSecond, kMaxBinsPerSecond);
    req.maxBins = std::max(req.maxBins, kMinMaxBins);

    ScopedMfInit mf;
    if (!mf.ComOk()) {
        return Result<WaveformEnvelope>::Failure(ErrorCode::RuntimeError, "COM 初始化失败：" + FormatHResult(mf.ComHresult()), mf.ComHresult());
    }
    if (!mf.MfStarted()) {
        return Result<WaveformEnvelope>::Failure(ErrorCode::MediaFoundationError, "Media Foundation 初始化失败。");
    }
    const std::filesystem::path path = PathFromUtf8(req.pathUtf8);

    WaveformEnvelope env{};
    env.pathUtf8 = req.pathUtf8;
    env.cacheKey = key;
    env.sourceSizeBytes = id.sizeBytes;
    env.sourceMtime100ns = id.mtime100ns;
    env.binsPerSecond = req.binsPerSecond;

    // One pass per reader. A read that stalls (no result within its timeout)
    // abandons the reader and the pass restarts on a rebuilt one, up to
    // kMaxReaderRebuilds times; a cancelled job leaves the pending read within
    // kReadPollMs.
    TimedReader reader;
    BinAccum acc;
    uint64_t frameIndex = 0;
    for (int attempt = 0;; ++attempt) {
        AudioFormat fmt;
        ErrorInfo openErr = OpenAudioReader(path, reader, fmt);
        if (!openErr.Ok()) return Result<WaveformEnvelope>::Failure(openErr);
        if (req.channel > fmt.channels) {
            return Result<WaveformEnvelope>::Failure(
                ErrorCode::InvalidArgument,
                "请求的音频通道 " + std::to_string(req.channel) + " 超出媒体通道数 " + std::to_string(fmt.channels) + "。");
        }
        const int wantChannel = static_cast<int>(req.channel) - 1; // -1 = mix
        const uint32_t blockAlign = fmt.BlockAlign();
        if (blockAlign == 0) return Result<WaveformEnvelope>::Failure(ErrorCode::RuntimeError, "音频块对齐无效。");
        env.sampleRate = fmt.sampleRate;
        env.channels = fmt.channels;

        acc = BinAccum{};
        frameIndex = 0;
        bool firstSample = true;
        constexpr int kMaxEmptyReads = 64;
        int emptyReads = 0;
        bool stalled = false;
        while (!stalled) {
            if (IsCancelled(cancelFlag)) return Result<WaveformEnvelope>::Failure(CancelledError("波形分析"));
            DWORD flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = S_OK;
            switch (reader.Read(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &flags, &ts, sample, &hr, cancelFlag, kDefaultReadTimeoutMs)) {
                case ReadOutcome::Ok: break;
                case ReadOutcome::Failed:
                    return Result<WaveformEnvelope>::Failure(
                        ErrorCode::MediaFoundationError, "解码音频失败：" + FormatHResult(hr), hr);
                case ReadOutcome::Cancelled:
                    return Result<WaveformEnvelope>::Failure(CancelledError("波形分析"));
                case ReadOutcome::TimedOut:
                    stalled = true;
                    continue;
            }
            if (flags & MF_SOURCE_READERF_ERROR) {
                return Result<WaveformEnvelope>::Failure(ErrorCode::MediaFoundationError, "音频解码器报告错误。");
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            if (!sample) {
                if (++emptyReads > kMaxEmptyReads) break;
                continue;
            }
            emptyReads = 0;
            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) continue;
            BYTE* data = nullptr;
            DWORD len = 0;
            if (FAILED(buf->Lock(&data, nullptr, &len)) || !data) {
                buf->Unlock();
                continue;
            }
            if (firstSample) {
                firstSample = false;
                if (ts > 0) {
                    // Honor a non-zero start timestamp (edit list / priming) so bins line up with media time.
                    frameIndex = static_cast<uint64_t>(static_cast<double>(ts) * fmt.sampleRate / 1e7);
                }
            }
            const uint32_t frames = len / blockAlign;
            for (uint32_t f = 0; f < frames; ++f, ++frameIndex) {
                const BYTE* p = data + static_cast<size_t>(f) * blockAlign;
                double v = 0.0;
                if (fmt.isFloat) {
                    if (wantChannel < 0) {
                        double s = 0.0;
                        for (uint32_t c = 0; c < fmt.channels; ++c) {
                            float fv = 0.0f;
                            std::memcpy(&fv, p + static_cast<size_t>(c) * 4u, 4);
                            if (!std::isfinite(fv)) fv = 0.0f;
                            s += fv;
                        }
                        v = s / fmt.channels;
                    } else {
                        float fv = 0.0f;
                        std::memcpy(&fv, p + static_cast<size_t>(wantChannel) * 4u, 4);
                        v = std::isfinite(fv) ? fv : 0.0;
                    }
                } else {
                    if (wantChannel < 0) {
                        double s = 0.0;
                        for (uint32_t c = 0; c < fmt.channels; ++c) {
                            int16_t sv = 0;
                            std::memcpy(&sv, p + static_cast<size_t>(c) * 2u, 2);
                            s += sv;
                        }
                        v = s / (fmt.channels * 32768.0);
                    } else {
                        int16_t sv = 0;
                        std::memcpy(&sv, p + static_cast<size_t>(wantChannel) * 2u, 2);
                        v = static_cast<double>(sv) / 32768.0;
                    }
                }
                const size_t bin = static_cast<size_t>((frameIndex * static_cast<uint64_t>(req.binsPerSecond)) / fmt.sampleRate);
                acc.Add(bin, v);
            }
            buf->Unlock();
        }
        if (!stalled) break;
        if (attempt >= kMaxReaderRebuilds) {
            return Result<WaveformEnvelope>::Failure(
                ErrorCode::MediaFoundationError,
                "解码音频超时：单次读取超过 " + std::to_string(reader.LastTimeoutMs()) + " ms 未完成（已重建读取器 " +
                    std::to_string(attempt) + " 次）。",
                HRESULT_FROM_WIN32(WAIT_TIMEOUT));
        }
    }

    size_t binCount = acc.count.size();
    while (binCount > 0 && acc.count[binCount - 1] == 0) --binCount;
    if (binCount == 0 || frameIndex == 0) {
        return Result<WaveformEnvelope>::Failure(ErrorCode::InvalidArgument, "音频轨未解码出任何采样。");
    }
    env.decodedFrames = frameIndex;
    env.duration100ns = static_cast<int64_t>(frameIndex * static_cast<uint64_t>(kHnsPerSecond) / env.sampleRate);

    std::vector<float> mins(binCount), maxs(binCount), rmss(binCount);
    for (size_t i = 0; i < binCount; ++i) {
        if (acc.count[i] == 0) {
            mins[i] = 0.0f;
            maxs[i] = 0.0f;
            rmss[i] = 0.0f;
        } else {
            mins[i] = acc.minV[i];
            maxs[i] = acc.maxV[i];
            rmss[i] = static_cast<float>(std::sqrt(acc.sumSq[i] / static_cast<double>(acc.count[i])));
        }
    }
    if (binCount > req.maxBins) {
        // Merge groups of base bins so the envelope fits the cap. The time
        // base stays exact: one envelope bin spans `group` base bins
        // (binGroup), i.e. group / binsPerSecond seconds -- no integer
        // "effective bins per second" approximation.
        const size_t group = (binCount + req.maxBins - 1) / req.maxBins;
        std::vector<float> m2, M2, r2;
        m2.reserve(binCount / group + 1);
        M2.reserve(binCount / group + 1);
        r2.reserve(binCount / group + 1);
        for (size_t i = 0; i < binCount; i += group) {
            const size_t e = std::min(binCount, i + group);
            float mn = 1.0f, mx = -1.0f;
            double sr = 0.0;
            uint64_t ct = 0;
            for (size_t j = i; j < e; ++j) {
                mn = std::min(mn, mins[j]);
                mx = std::max(mx, maxs[j]);
                sr += static_cast<double>(rmss[j]) * static_cast<double>(acc.count[j]);
                ct += acc.count[j];
            }
            m2.push_back(ct ? mn : 0.0f);
            M2.push_back(ct ? mx : 0.0f);
            r2.push_back(ct ? static_cast<float>(sr / static_cast<double>(ct)) : 0.0f);
        }
        mins = std::move(m2);
        maxs = std::move(M2);
        rmss = std::move(r2);
        env.binGroup = static_cast<uint32_t>(std::max<size_t>(1, group));
    }
    env.minValues = std::move(mins);
    env.maxValues = std::move(maxs);
    env.rmsValues = std::move(rmss);
    return Result<WaveformEnvelope>::Success(std::move(env));
}

Result<ThumbnailStrip> ExtractThumbnails(
    const ThumbnailRequest& reqIn, const std::string& key, const FileIdentity& id, const std::atomic<bool>* cancelFlag)
{
    ThumbnailRequest req = reqIn;
    req.width = std::clamp(req.width, kMinThumbWidth, kMaxThumbWidth);
    req.count = std::clamp(req.count, 1u, kMaxThumbsPerStrip);

    ScopedMfInit mf;
    if (!mf.ComOk()) {
        return Result<ThumbnailStrip>::Failure(ErrorCode::RuntimeError, "COM 初始化失败：" + FormatHResult(mf.ComHresult()), mf.ComHresult());
    }
    if (!mf.MfStarted()) {
        return Result<ThumbnailStrip>::Failure(ErrorCode::MediaFoundationError, "Media Foundation 初始化失败。");
    }
    const std::filesystem::path path = PathFromUtf8(req.pathUtf8);

    // The reader is asynchronous and timed (TimedReader): a read that stalls
    // abandons it and openReader() rebuilds it for the current target (up to
    // kMaxReaderRebuilds times), so one stuck decode cannot block the only
    // cache worker forever; a cancelled job leaves the pending read within
    // kReadPollMs.
    TimedReader reader;
    int64_t duration = 0;
    UINT32 codedW = 0, codedH = 0, cropX = 0, cropY = 0;
    LONG stride = 0;
    int64_t frameDur = kHnsPerSecond / 30;
    uint32_t srcW = 0, srcH = 0;
    // Storage layout (coded size / stride / crop origin) of the decoder output.
    // Until the first sample is decoded the decoder reports the container size
    // without an aperture; it then switches to the SPS coded size plus the
    // display aperture (e.g. 1920x1088 + 1920x1080@0,0), signalled through
    // MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED. Normalizing with the stale
    // layout would read the UV plane from the wrong offset (chroma shifted
    // down, neutral/zero chroma band at the top), so re-inspect on that flag.
    // The visible size stays fixed: the strip geometry derives from it.
    auto inspectLayout = [&]() {
        ComPtr<IMFMediaType> mt;
        if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &mt)) || !mt) return;
        UINT32 cw = codedW, ch = codedH, cx = cropX, cy = cropY, vw = srcW, vh = srcH;
        LONG st = stride;
        InspectMfVideoType(mt.Get(), cw, ch, st, cx, cy, vw, vh);
        if (cw >= 2 && ch >= 2) {
            codedW = cw;
            codedH = ch;
            stride = st;
            cropX = (static_cast<size_t>(cx) + srcW <= cw) ? cx : 0u;
            cropY = (static_cast<size_t>(cy) + srcH <= ch) ? cy : 0u;
        }
        UINT32 fn = 0, fd = 1;
        if (SUCCEEDED(MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &fn, &fd)) && fn > 0 && fd > 0) {
            frameDur = kHnsPerSecond * fd / fn;
        }
    };
    // Opens (or re-opens after a stalled read) the video reader: stream
    // selection, NV12 output, layout and duration. The first open fixes the
    // visible size the strip geometry derives from; a rebuild must report it
    // again.
    auto openReader = [&]() -> ErrorInfo {
        ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 2);
        // Identical reader attributes to the export / preview decode paths (software NV12).
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        ErrorInfo err = reader.Open(path, attrs.Get(), "（视频）");
        if (!err.Ok()) return err;
        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        if (FAILED(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE))) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "媒体文件不包含视频轨。");
        }
        ComPtr<IMFMediaType> reqType;
        MFCreateMediaType(&reqType);
        reqType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        reqType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        HRESULT hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, reqType.Get());
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::MediaFoundationError, "无法解码为 NV12：" + FormatHResult(hr), hr);
        }
        ComPtr<IMFMediaType> cur;
        if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) || !cur) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "无法读取解码后的视频格式。");
        }
        UINT32 visW = 0, visH = 0;
        InspectMfVideoType(cur.Get(), codedW, codedH, stride, cropX, cropY, visW, visH);
        if (visW < 2 || visH < 2) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "视频分辨率无效。");
        }
        if (srcW == 0) {
            srcW = visW & ~1u;
            srcH = visH & ~1u;
        } else if ((visW & ~1u) != srcW || (visH & ~1u) != srcH) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "重建视频读取器后分辨率不一致，不能生成缩略图。");
        }
        UINT32 fpsNum = 0, fpsDen = 1;
        MFGetAttributeRatio(cur.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen);
        frameDur = (fpsNum > 0) ? (kHnsPerSecond * fpsDen / fpsNum) : (kHnsPerSecond / 30);
        duration = 0;
        {
            // The MP4 presentation descriptor reports MF_PD_DURATION as VT_UI8
            // (same handling as the v0.7 clip exporter); accept VT_I8 too.
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv))) {
                if (pv.vt == VT_UI8 && pv.uhVal.QuadPart <= static_cast<ULONGLONG>(INT64_MAX)) {
                    duration = static_cast<int64_t>(pv.uhVal.QuadPart);
                } else if (pv.vt == VT_I8) {
                    duration = pv.hVal.QuadPart;
                }
            }
            PropVariantClear(&pv);
        }
        if (duration <= 0) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "无法获取媒体时长，不能生成缩略图。");
        }
        inspectLayout();
        return ErrorInfo::Success();
    };
    {
        ErrorInfo openErr = openReader();
        if (!openErr.Ok()) return Result<ThumbnailStrip>::Failure(openErr);
    }

    uint32_t dw = req.width & ~1u;
    uint32_t dh = 0;
    if (dw >= srcW) {
        dw = srcW;
        dh = srcH;
    } else {
        dh = static_cast<uint32_t>(std::llround(static_cast<double>(srcH) * dw / srcW)) & ~1u;
        if (dh < 2) dh = 2;
    }

    ThumbnailStrip strip{};
    strip.pathUtf8 = req.pathUtf8;
    strip.cacheKey = key;
    strip.sourceSizeBytes = id.sizeBytes;
    strip.sourceMtime100ns = id.mtime100ns;
    strip.sourceWidth = srcW;
    strip.sourceHeight = srcH;
    strip.duration100ns = duration;
    strip.width = dw;
    strip.height = dh;
    strip.thumbs.reserve(req.count);

    const size_t nv12Bytes = static_cast<size_t>(srcW) * srcH * 3u / 2u;
    std::vector<uint8_t> nv12(nv12Bytes);
    std::vector<uint8_t> bgra;
    std::vector<uint8_t> png;
    int rebuilds = 0;

    // Positions the reader. Test seam: a pending token refuses the seek like
    // an asynchronous reader that rejects SetCurrentPosition.
    auto seekTo = [&](int64_t pos100ns) -> HRESULT {
        uint32_t refused = g_failNextSeeks.load(std::memory_order_relaxed);
        while (refused > 0 &&
               !g_failNextSeeks.compare_exchange_weak(refused, refused - 1, std::memory_order_relaxed)) {
        }
        if (refused > 0) return MF_E_INVALIDREQUEST;
        PROPVARIANT pos;
        PropVariantInit(&pos);
        pos.vt = VT_I8;
        pos.hVal.QuadPart = pos100ns;
        const HRESULT hr = reader->SetCurrentPosition(GUID_NULL, pos);
        PropVariantClear(&pos);
        return hr;
    };

    for (uint32_t i = 0; i < req.count; ++i) {
        if (IsCancelled(cancelFlag)) return Result<ThumbnailStrip>::Failure(CancelledError("缩略图提取"));
        const int64_t target = static_cast<int64_t>(static_cast<int64_t>(i) * duration / req.count);
        ComPtr<IMFSample> chosen;
        int64_t chosenTs = -1;
        bool redo = false;
        do {
            redo = false;
            HRESULT hr = seekTo(target);
            for (int attempt = 1; FAILED(hr) && hr == MF_E_INVALIDREQUEST && attempt < kMaxSeekAttempts; ++attempt) {
                if (!SleepSeekRetry(kSeekRetryDelayMs[attempt - 1], cancelFlag)) {
                    return Result<ThumbnailStrip>::Failure(CancelledError("缩略图提取"));
                }
                if ((attempt == 2 || attempt == 4) && rebuilds < kMaxReaderRebuilds) {
                    ++rebuilds;
                    ErrorInfo openErr = openReader();
                    if (!openErr.Ok()) return Result<ThumbnailStrip>::Failure(openErr);
                }
                hr = seekTo(target);
            }
            if (FAILED(hr)) {
                return Result<ThumbnailStrip>::Failure(ErrorCode::MediaFoundationError, "视频定位失败：" + FormatHResult(hr), hr);
            }
            // Per target: only frames read for this target may serve as the
            // fallback, so a target that decodes nothing new never repeats the
            // previous thumbnail (and its timestamp).
            ComPtr<IMFSample> lastSample;
            int64_t lastTs = 0;
            for (int guard = 0; guard < 100000; ++guard) {
                if ((guard & 63) == 0 && IsCancelled(cancelFlag)) {
                    return Result<ThumbnailStrip>::Failure(CancelledError("缩略图提取"));
                }
                DWORD flags = 0;
                LONGLONG ts = 0;
                ComPtr<IMFSample> sample;
                HRESULT readHr = S_OK;
                switch (reader.Read(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &flags, &ts, sample, &readHr, cancelFlag, kDefaultReadTimeoutMs)) {
                    case ReadOutcome::Ok: break;
                    case ReadOutcome::Failed:
                        return Result<ThumbnailStrip>::Failure(
                            ErrorCode::MediaFoundationError, "读取视频帧失败：" + FormatHResult(readHr), readHr);
                    case ReadOutcome::Cancelled:
                        return Result<ThumbnailStrip>::Failure(CancelledError("缩略图提取"));
                    case ReadOutcome::TimedOut:
                        if (++rebuilds > kMaxReaderRebuilds) {
                            return Result<ThumbnailStrip>::Failure(
                                ErrorCode::MediaFoundationError,
                                "解码视频超时：单次读取超过 " + std::to_string(reader.LastTimeoutMs()) + " ms 未完成（已重建读取器 " +
                                    std::to_string(kMaxReaderRebuilds) + " 次）。",
                                HRESULT_FROM_WIN32(WAIT_TIMEOUT));
                        }
                        {
                            ErrorInfo openErr = openReader();
                            if (!openErr.Ok()) return Result<ThumbnailStrip>::Failure(openErr);
                        }
                        redo = true;
                        break;
                }
                if (redo) break;
                if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                    inspectLayout();
                }
                if (flags & MF_SOURCE_READERF_ERROR) {
                    return Result<ThumbnailStrip>::Failure(ErrorCode::MediaFoundationError, "视频解码器报告错误。");
                }
                if (sample) {
                    lastSample = sample;
                    lastTs = ts;
                    // Nearest frame to the target: accept once we reach its interval.
                    if (ts >= target - frameDur / 2) {
                        chosen = sample;
                        chosenTs = ts;
                        break;
                    }
                }
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            }
            if (!redo && !chosen && lastSample) {
                chosen = lastSample;
                chosenTs = lastTs;
            }
        } while (redo);
        if (!chosen) continue;

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(chosen->ConvertToContiguousBuffer(&buf)) || !buf) continue;
        BYTE* data = nullptr;
        DWORD len = 0;
        if (FAILED(buf->Lock(&data, nullptr, &len)) || !data) continue;
        const bool normalized = NormalizeNv12Buffer(
            data, static_cast<size_t>(len), srcW, srcH, codedW, codedH, stride, cropX, cropY, nv12.data(), nv12.size());
        buf->Unlock();
        if (!normalized) continue;
        if (!DownscaleNv12ToBgra(nv12.data(), srcW, srcH, dw, dh, bgra)) continue;

        ThumbnailImage img{};
        img.time100ns = std::max<int64_t>(0, chosenTs);
        img.width = dw;
        img.height = dh;
        img.bgra = bgra;
        ErrorInfo pngErr = EncodePngMemory(bgra.data(), dw, dh, png);
        if (!pngErr.Ok()) {
            return Result<ThumbnailStrip>::Failure(pngErr);
        }
        strip.thumbs.push_back(std::move(img));
        // Keep the PNG next to the image in the payload build step (see below).
        png.clear();
    }
    if (strip.thumbs.empty()) {
        return Result<ThumbnailStrip>::Failure(ErrorCode::RuntimeError, "视频轨未解码出任何帧，无法生成缩略图。");
    }
    return Result<ThumbnailStrip>::Success(std::move(strip));
}

// ---------------------------------------------------------------------------
// Blob (de)serialization for the two entry kinds
// ---------------------------------------------------------------------------

std::vector<uint8_t> EncodeWaveformPayload(const WaveformEnvelope& env) {
    const size_t n = env.minValues.size();
    std::vector<uint8_t> out;
    out.resize(n * 3 * sizeof(float));
    uint8_t* p = out.data();
    std::memcpy(p, env.minValues.data(), n * sizeof(float));
    p += n * sizeof(float);
    std::memcpy(p, env.maxValues.data(), n * sizeof(float));
    p += n * sizeof(float);
    std::memcpy(p, env.rmsValues.data(), n * sizeof(float));
    return out;
}

std::string WaveformMetaJson(const WaveformEnvelope& env) {
    JsonValue m = JsonValue::MakeObject();
    m["sampleRate"] = JsonValue::MakeNumber(env.sampleRate);
    m["channels"] = JsonValue::MakeNumber(env.channels);
    m["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(env.duration100ns));
    m["binsPerSecond"] = JsonValue::MakeNumber(env.binsPerSecond);
    m["binGroup"] = JsonValue::MakeNumber(env.binGroup);
    m["decodedFrames"] = JsonValue::MakeNumber(static_cast<double>(env.decodedFrames));
    m["binCount"] = JsonValue::MakeNumber(static_cast<double>(env.minValues.size()));
    m["size"] = JsonValue::MakeNumber(static_cast<double>(env.sourceSizeBytes));
    m["mtime"] = JsonValue::MakeNumber(static_cast<double>(env.sourceMtime100ns));
    return SerializeJson(m, 0);
}

bool DecodeWaveformMeta(const std::string& metaJson, WaveformEnvelope& env) {
    JsonValue m;
    if (!ParseJson(metaJson, m) || !m.IsObject()) return false;
    env.sampleRate = static_cast<uint32_t>(m.GetInt("sampleRate"));
    env.channels = static_cast<uint32_t>(m.GetInt("channels"));
    env.duration100ns = m.GetInt("duration100ns");
    env.binsPerSecond = static_cast<uint32_t>(m.GetInt("binsPerSecond"));
    // Entries written before binGroup was recorded carry the old integer
    // "effective" rate and no group (1).
    env.binGroup = std::max<uint32_t>(1, static_cast<uint32_t>(std::max<int64_t>(0, m.GetInt("binGroup"))));
    env.decodedFrames = static_cast<uint64_t>(m.GetInt("decodedFrames"));
    const int64_t binCount = m.GetInt("binCount");
    if (binCount <= 0 || env.sampleRate == 0) return false;
    return true;
}

bool DecodeWaveformPayload(const std::vector<uint8_t>& payload, size_t binCount, WaveformEnvelope& env) {
    const size_t need = binCount * 3 * sizeof(float);
    if (payload.size() != need) return false;
    const float* p = reinterpret_cast<const float*>(payload.data());
    env.minValues.assign(p, p + binCount);
    env.maxValues.assign(p + binCount, p + 2 * binCount);
    env.rmsValues.assign(p + 2 * binCount, p + 3 * binCount);
    for (size_t i = 0; i < binCount; ++i) {
        if (!std::isfinite(env.minValues[i]) || !std::isfinite(env.maxValues[i]) || !std::isfinite(env.rmsValues[i])) return false;
    }
    return true;
}

std::vector<uint8_t> EncodeThumbPayload(const std::vector<std::vector<uint8_t>>& pngs) {
    std::vector<uint8_t> out;
    for (const auto& png : pngs) {
        WriteU32(out, static_cast<uint32_t>(png.size()));
        out.insert(out.end(), png.begin(), png.end());
    }
    return out;
}

std::string ThumbMetaJson(const ThumbnailStrip& strip) {
    JsonValue m = JsonValue::MakeObject();
    m["sourceWidth"] = JsonValue::MakeNumber(strip.sourceWidth);
    m["sourceHeight"] = JsonValue::MakeNumber(strip.sourceHeight);
    m["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(strip.duration100ns));
    m["width"] = JsonValue::MakeNumber(strip.width);
    m["height"] = JsonValue::MakeNumber(strip.height);
    m["size"] = JsonValue::MakeNumber(static_cast<double>(strip.sourceSizeBytes));
    m["mtime"] = JsonValue::MakeNumber(static_cast<double>(strip.sourceMtime100ns));
    JsonValue times = JsonValue::MakeArray();
    for (const auto& t : strip.thumbs) times.Push(JsonValue::MakeNumber(static_cast<double>(t.time100ns)));
    m["times"] = std::move(times);
    return SerializeJson(m, 0);
}

} // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

struct MediaCache::Impl {
    std::string waveformDir;
    std::string thumbDir;

    mutable std::mutex memMutex;
    size_t memLimit = 64;
    // key -> entry, LRU order (front = most recent)
    std::list<std::string> wfLru;
    std::unordered_map<std::string, std::pair<std::shared_ptr<const WaveformEnvelope>, std::list<std::string>::iterator>> wfMem;
    std::list<std::string> thLru;
    std::unordered_map<std::string, std::pair<std::shared_ptr<const ThumbnailStrip>, std::list<std::string>::iterator>> thMem;

    // Per-key extraction locks so concurrent identical requests share one extraction.
    std::mutex inflightMutex;
    std::unordered_map<std::string, std::pair<std::shared_ptr<std::mutex>, uint32_t>> inflight;

    // Background worker. Every job carries its cooperative cancel flag so
    // CancelAllAsync() and shutdown can flag it; the worker then completes the
    // job with a Cancelled result (its callback runs exactly once, on the
    // worker thread, and IsDone() becomes true) instead of dropping it
    // silently. Jobs and the worker keep Impl alive through a shared_ptr, so
    // no job ever runs for a destroyed cache and the worker never joins
    // itself.
    struct Job {
        std::function<void()> run;               // honours `flag` before extracting
        std::shared_ptr<std::atomic<bool>> flag; // request cancel flag
    };
    std::mutex qMutex;
    std::condition_variable qCv;
    std::deque<Job> queue;
    std::shared_ptr<std::atomic<bool>> currentFlag; // flag of the running job
    std::thread worker;
    bool stopping = false;
    bool workerExited = false;
    bool shutdownDone = false;

    mutable std::mutex statsMutex;
    MediaCacheStats stats;

    explicit Impl(const std::string& cacheDir) {
        waveformDir = PathToUtf8(PathFromUtf8(cacheDir) / PathFromUtf8(kWaveformSubdir));
        thumbDir = PathToUtf8(PathFromUtf8(cacheDir) / PathFromUtf8(kThumbSubdir));
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    ~Impl() {
        if (!shutdownDone) Shutdown();
    }

    // Starts the worker; `self` keeps Impl alive for the thread's lifetime.
    void Start(const std::shared_ptr<Impl>& self) {
        worker = std::thread([self]() { self->WorkerLoop(); });
    }

    void WorkerLoop() {
        // COM + Media Foundation once for the thread's lifetime: the jobs' own
        // ScopedMfInit nest as balanced no-ops instead of a MFStartup /
        // MFShutdown cycle per job.
        ScopedMfInit mf;
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(qMutex);
                qCv.wait(lock, [this]() { return stopping || !queue.empty(); });
                if (queue.empty()) break; // stopping: the flagged jobs were completed above
                job = std::move(queue.front());
                queue.pop_front();
                currentFlag = job.flag;
            }
            if (job.run) job.run();
            {
                std::lock_guard<std::mutex> lock(qMutex);
                currentFlag.reset();
            }
        }
        {
            std::lock_guard<std::mutex> lock(qMutex);
            workerExited = true;
        }
        qCv.notify_all();
    }

    // Posts a job. Once stopping (the cache is being destroyed and no worker
    // will run it) the job is completed right away with Cancelled on the
    // calling thread -- the only case where a callback does not run on the
    // worker, which no longer exists.
    void Post(Job job) {
        bool refuse = false;
        {
            std::lock_guard<std::mutex> lock(qMutex);
            if (stopping) {
                refuse = true;
            } else {
                queue.push_back(std::move(job));
            }
        }
        if (refuse) {
            if (job.flag) job.flag->store(true);
            if (job.run) job.run();
        } else {
            qCv.notify_one();
        }
    }

    // Stops the worker: every queued/running job is flagged and completed with
    // Cancelled by the worker (a running extraction observes the flag at its
    // next read, i.e. within kReadPollMs), then the worker is joined. If it has
    // not exited after kShutdownWaitSec (e.g. blocked in disk I/O) it is
    // detached: it keeps Impl alive through its shared_ptr and detaches itself
    // when it finishes, so shutdown -- and with it process exit -- is never
    // blocked by a stuck worker. Idempotent.
    void Shutdown() {
        if (shutdownDone) return;
        {
            std::lock_guard<std::mutex> lock(qMutex);
            stopping = true;
            for (auto& job : queue) {
                if (job.flag) job.flag->store(true);
            }
            if (currentFlag) currentFlag->store(true);
        }
        qCv.notify_all();
        if (worker.joinable() && worker.get_id() != std::this_thread::get_id()) {
            std::unique_lock<std::mutex> lock(qMutex);
            qCv.wait_for(lock, std::chrono::seconds(kShutdownWaitSec), [this]() { return workerExited; });
        }
        if (worker.joinable()) {
            if (worker.get_id() == std::this_thread::get_id()) {
                // Destroyed from the worker itself (a callback released the
                // last owner): the thread cannot join itself.
                worker.detach();
            } else {
                bool exited = false;
                {
                    std::lock_guard<std::mutex> lock(qMutex);
                    exited = workerExited;
                }
                if (exited) {
                    worker.join();
                } else {
                    worker.detach();
                }
            }
        }
        shutdownDone = true;
    }

    void Bump(uint64_t MediaCacheStats::*field) {
        std::lock_guard<std::mutex> lock(statsMutex);
        ++(stats.*field);
    }

    std::shared_ptr<std::mutex> AcquireKeyLock(const std::string& key) {
        std::lock_guard<std::mutex> lock(inflightMutex);
        auto it = inflight.find(key);
        if (it == inflight.end()) {
            auto m = std::make_shared<std::mutex>();
            inflight[key] = {m, 1};
            return m;
        }
        ++it->second.second;
        return it->second.first;
    }

    void ReleaseKeyLock(const std::string& key) {
        std::lock_guard<std::mutex> lock(inflightMutex);
        auto it = inflight.find(key);
        if (it == inflight.end()) return;
        if (--it->second.second == 0) inflight.erase(it);
    }

    std::shared_ptr<const WaveformEnvelope> MemGetWaveform(const std::string& key) {
        std::lock_guard<std::mutex> lock(memMutex);
        auto it = wfMem.find(key);
        if (it == wfMem.end()) return nullptr;
        wfLru.splice(wfLru.begin(), wfLru, it->second.second);
        return it->second.first;
    }

    void MemPutWaveform(const std::string& key, std::shared_ptr<const WaveformEnvelope> env) {
        std::lock_guard<std::mutex> lock(memMutex);
        auto it = wfMem.find(key);
        if (it != wfMem.end()) {
            it->second.first = std::move(env);
            wfLru.splice(wfLru.begin(), wfLru, it->second.second);
            return;
        }
        wfLru.push_front(key);
        wfMem[key] = {std::move(env), wfLru.begin()};
        while (wfMem.size() > memLimit && !wfLru.empty()) {
            wfMem.erase(wfLru.back());
            wfLru.pop_back();
        }
    }

    std::shared_ptr<const ThumbnailStrip> MemGetThumbs(const std::string& key) {
        std::lock_guard<std::mutex> lock(memMutex);
        auto it = thMem.find(key);
        if (it == thMem.end()) return nullptr;
        thLru.splice(thLru.begin(), thLru, it->second.second);
        return it->second.first;
    }

    void MemPutThumbs(const std::string& key, std::shared_ptr<const ThumbnailStrip> strip) {
        std::lock_guard<std::mutex> lock(memMutex);
        auto it = thMem.find(key);
        if (it != thMem.end()) {
            it->second.first = std::move(strip);
            thLru.splice(thLru.begin(), thLru, it->second.second);
            return;
        }
        thLru.push_front(key);
        thMem[key] = {std::move(strip), thLru.begin()};
        while (thMem.size() > memLimit && !thLru.empty()) {
            thMem.erase(thLru.back());
            thLru.pop_back();
        }
    }

    // Core of MediaCache::GetWaveform / GetThumbnails. Members of Impl (not of
    // MediaCache) so the asynchronous jobs, which only hold Impl, run them.
    Result<WaveformEnvelope> GetWaveform(const WaveformRequest& request, const std::atomic<bool>* cancelFlag);
    Result<ThumbnailStrip> GetThumbnails(const ThumbnailRequest& request, const std::atomic<bool>* cancelFlag);
};

Result<WaveformEnvelope> MediaCache::Impl::GetWaveform(const WaveformRequest& request, const std::atomic<bool>* cancelFlag) {
    if (request.pathUtf8.empty()) {
        return Result<WaveformEnvelope>::Failure(ErrorCode::InvalidArgument, "波形分析：媒体路径为空。");
    }
    if (IsCancelled(cancelFlag)) return Result<WaveformEnvelope>::Failure(CancelledError("波形分析"));
    const std::filesystem::path path = PathFromUtf8(request.pathUtf8);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return Result<WaveformEnvelope>::Failure(ErrorCode::IoError, "波形分析：媒体文件不存在：" + request.pathUtf8);
    }
    const FileIdentity id = IdentifyFile(path);
    if (!id.ok) {
        return Result<WaveformEnvelope>::Failure(ErrorCode::IoError, "波形分析：无法读取媒体文件属性：" + request.pathUtf8);
    }
    const std::string key = MediaCache::ComputeWaveformCacheKey(request, id.sizeBytes, id.mtime100ns);

    if (auto mem = MemGetWaveform(key)) {
        Bump(&MediaCacheStats::memoryHits);
        WaveformEnvelope copy = *mem;
        copy.fromMemoryCache = true;
        return Result<WaveformEnvelope>::Success(std::move(copy));
    }

    std::shared_ptr<std::mutex> keyLock = AcquireKeyLock(key);
    std::lock_guard<std::mutex> lock(*keyLock);
    // Another thread may have finished the identical extraction while we waited.
    if (auto mem = MemGetWaveform(key)) {
        Bump(&MediaCacheStats::memoryHits);
        ReleaseKeyLock(key);
        WaveformEnvelope copy = *mem;
        copy.fromMemoryCache = true;
        return Result<WaveformEnvelope>::Success(std::move(copy));
    }
    if (IsCancelled(cancelFlag)) {
        Bump(&MediaCacheStats::cancelled);
        ReleaseKeyLock(key);
        return Result<WaveformEnvelope>::Failure(CancelledError("波形分析"));
    }

    // Disk cache
    const std::filesystem::path file = PathFromUtf8(waveformDir) / PathFromUtf8(MediaCache::HashKeyToFileName(key) + ".bin");
    std::vector<uint8_t> bytes;
    if (ReadAllBytes(file, bytes)) {
        CacheBlob blob;
        if (DecodeBlob(kWaveformMagic, bytes, key, blob)) {
            WaveformEnvelope env{};
            env.pathUtf8 = request.pathUtf8;
            env.cacheKey = key;
            int64_t binCount = 0;
            if (DecodeWaveformMeta(blob.metaJson, env)) {
                JsonValue m;
                if (ParseJson(blob.metaJson, m)) binCount = m.GetInt("binCount");
            }
            if (binCount > 0 && DecodeWaveformPayload(blob.payload, static_cast<size_t>(binCount), env)) {
                env.sourceSizeBytes = id.sizeBytes;
                env.sourceMtime100ns = id.mtime100ns;
                env.fromDiskCache = true;
                auto shared = std::make_shared<WaveformEnvelope>(env);
                MemPutWaveform(key, shared);
                Bump(&MediaCacheStats::diskHits);
                ReleaseKeyLock(key);
                return Result<WaveformEnvelope>::Success(std::move(env));
            }
        }
        Bump(&MediaCacheStats::diskReadFailures);
    }

    Bump(&MediaCacheStats::misses);
    Bump(&MediaCacheStats::extractions);
    auto extracted = ExtractWaveform(request, key, id, cancelFlag);
    if (!extracted.Ok()) {
        if (extracted.error.code == ErrorCode::Cancelled) Bump(&MediaCacheStats::cancelled);
        ReleaseKeyLock(key);
        return extracted;
    }
    // Persist (atomic; nothing partial is ever written). Disk failures are non-fatal.
    {
        std::vector<uint8_t> payload = EncodeWaveformPayload(extracted.value);
        std::vector<uint8_t> blob = EncodeBlob(kWaveformMagic, key, WaveformMetaJson(extracted.value), payload);
        if (WriteBlobAtomically(file, blob).Ok()) {
            Bump(&MediaCacheStats::diskWrites);
        }
    }
    auto shared = std::make_shared<WaveformEnvelope>(extracted.value);
    MemPutWaveform(key, shared);
    ReleaseKeyLock(key);
    return extracted;
}

Result<ThumbnailStrip> MediaCache::Impl::GetThumbnails(const ThumbnailRequest& request, const std::atomic<bool>* cancelFlag) {
    if (request.pathUtf8.empty()) {
        return Result<ThumbnailStrip>::Failure(ErrorCode::InvalidArgument, "缩略图：媒体路径为空。");
    }
    if (IsCancelled(cancelFlag)) return Result<ThumbnailStrip>::Failure(CancelledError("缩略图提取"));
    const std::filesystem::path path = PathFromUtf8(request.pathUtf8);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return Result<ThumbnailStrip>::Failure(ErrorCode::IoError, "缩略图：媒体文件不存在：" + request.pathUtf8);
    }
    const FileIdentity id = IdentifyFile(path);
    if (!id.ok) {
        return Result<ThumbnailStrip>::Failure(ErrorCode::IoError, "缩略图：无法读取媒体文件属性：" + request.pathUtf8);
    }
    const std::string key = MediaCache::ComputeThumbnailCacheKey(request, id.sizeBytes, id.mtime100ns);

    if (auto mem = MemGetThumbs(key)) {
        Bump(&MediaCacheStats::memoryHits);
        ThumbnailStrip copy = *mem;
        copy.fromMemoryCache = true;
        return Result<ThumbnailStrip>::Success(std::move(copy));
    }

    std::shared_ptr<std::mutex> keyLock = AcquireKeyLock(key);
    std::lock_guard<std::mutex> lock(*keyLock);
    if (auto mem = MemGetThumbs(key)) {
        Bump(&MediaCacheStats::memoryHits);
        ReleaseKeyLock(key);
        ThumbnailStrip copy = *mem;
        copy.fromMemoryCache = true;
        return Result<ThumbnailStrip>::Success(std::move(copy));
    }
    if (IsCancelled(cancelFlag)) {
        Bump(&MediaCacheStats::cancelled);
        ReleaseKeyLock(key);
        return Result<ThumbnailStrip>::Failure(CancelledError("缩略图提取"));
    }

    // The disk entry is stored as PNGs, so both decoding a cached strip and
    // encoding a freshly extracted one need WIC, i.e. COM on this thread. The
    // CLI and the cache worker thread do not initialize COM themselves (the
    // extraction scopes its own init), so scope it here; on an already
    // initialized thread this nests as a balanced no-op.
    ScopedMfInit com;

    const std::filesystem::path file = PathFromUtf8(thumbDir) / PathFromUtf8(MediaCache::HashKeyToFileName(key) + ".bin");
    std::vector<uint8_t> bytes;
    if (ReadAllBytes(file, bytes)) {
        CacheBlob blob;
        if (DecodeBlob(kThumbMagic, bytes, key, blob)) {
            JsonValue m;
            if (ParseJson(blob.metaJson, m) && m.IsObject()) {
                ThumbnailStrip strip{};
                strip.pathUtf8 = request.pathUtf8;
                strip.cacheKey = key;
                strip.sourceWidth = static_cast<uint32_t>(m.GetInt("sourceWidth"));
                strip.sourceHeight = static_cast<uint32_t>(m.GetInt("sourceHeight"));
                strip.duration100ns = m.GetInt("duration100ns");
                strip.width = static_cast<uint32_t>(m.GetInt("width"));
                strip.height = static_cast<uint32_t>(m.GetInt("height"));
                strip.sourceSizeBytes = id.sizeBytes;
                strip.sourceMtime100ns = id.mtime100ns;
                const JsonValue* times = m.Find("times");
                size_t pos = 0;
                bool ok = times && times->IsArray();
                for (const auto& tv : (ok ? times->arrayVal : std::vector<JsonValue>())) {
                    uint32_t len = 0;
                    if (!ReadU32(blob.payload, pos, len) || pos + len > blob.payload.size()) { ok = false; break; }
                    ThumbnailImage img{};
                    if (!TryNumberToInt64(tv.numberVal, img.time100ns)) { ok = false; break; }
                    if (!DecodePngMemory(blob.payload.data() + pos, len, img.width, img.height, img.bgra).Ok()) { ok = false; break; }
                    pos += len;
                    strip.thumbs.push_back(std::move(img));
                }
                if (ok && pos == blob.payload.size() && !strip.thumbs.empty()) {
                    strip.fromDiskCache = true;
                    auto shared = std::make_shared<ThumbnailStrip>(strip);
                    MemPutThumbs(key, shared);
                    Bump(&MediaCacheStats::diskHits);
                    ReleaseKeyLock(key);
                    return Result<ThumbnailStrip>::Success(std::move(strip));
                }
            }
        }
        Bump(&MediaCacheStats::diskReadFailures);
    }

    Bump(&MediaCacheStats::misses);
    Bump(&MediaCacheStats::extractions);
    auto extracted = ExtractThumbnails(request, key, id, cancelFlag);
    if (!extracted.Ok()) {
        if (extracted.error.code == ErrorCode::Cancelled) Bump(&MediaCacheStats::cancelled);
        ReleaseKeyLock(key);
        return extracted;
    }
    {
        std::vector<std::vector<uint8_t>> pngs;
        pngs.reserve(extracted.value.thumbs.size());
        for (const auto& t : extracted.value.thumbs) {
            std::vector<uint8_t> png;
            if (!EncodePngMemory(t.bgra.data(), t.width, t.height, png).Ok()) {
                pngs.clear();
                break;
            }
            pngs.push_back(std::move(png));
        }
        if (pngs.size() == extracted.value.thumbs.size()) {
            std::vector<uint8_t> blob = EncodeBlob(kThumbMagic, key, ThumbMetaJson(extracted.value), EncodeThumbPayload(pngs));
            if (WriteBlobAtomically(file, blob).Ok()) {
                Bump(&MediaCacheStats::diskWrites);
            }
        }
    }
    auto shared = std::make_shared<ThumbnailStrip>(extracted.value);
    MemPutThumbs(key, shared);
    ReleaseKeyLock(key);
    return extracted;
}

// ---------------------------------------------------------------------------
// MediaCache public API
// ---------------------------------------------------------------------------

const ThumbnailImage* ThumbnailStrip::NearestTo(int64_t time100ns) const noexcept {
    if (thumbs.empty()) return nullptr;
    size_t best = 0;
    int64_t bestDist = INT64_MAX;
    for (size_t i = 0; i < thumbs.size(); ++i) {
        const int64_t d = std::llabs(thumbs[i].time100ns - time100ns);
        if (d < bestDist) {
            bestDist = d;
            best = i;
        }
    }
    return &thumbs[best];
}

MediaCache::MediaCache(std::string cacheDirUtf8)
    : impl_(std::make_shared<Impl>(cacheDirUtf8)), cacheDir_(std::move(cacheDirUtf8)) {
    impl_->Start(impl_);
}

MediaCache::~MediaCache() {
    // Stops the worker (bounded, never blocks on a stuck read) before the
    // last owner of Impl goes away; a worker that could not exit in time
    // keeps Impl alive through its own shared_ptr until it does.
    if (impl_) impl_->Shutdown();
}

MediaCache& MediaCache::Shared() {
    static MediaCache instance(GetMediaCacheDirUtf8());
    return instance;
}

std::string MediaCache::HashKeyToFileName(const std::string& cacheKey) {
    return ToHex(Fnv1a64(cacheKey));
}

std::string MediaCache::ComputeWaveformCacheKey(const WaveformRequest& request, uint64_t sizeBytes, int64_t mtime100ns) {
    std::ostringstream oss;
    oss << "wf|v" << kCacheFormatVersion << '|' << PathToUtf8(PathFromUtf8(request.pathUtf8).lexically_normal())
        << '|' << sizeBytes << '|' << mtime100ns
        << "|bps=" << std::clamp(request.binsPerSecond, kMinBinsPerSecond, kMaxBinsPerSecond)
        << "|ch=" << request.channel
        << "|max=" << std::max(request.maxBins, kMinMaxBins);
    return oss.str();
}

std::string MediaCache::ComputeThumbnailCacheKey(const ThumbnailRequest& request, uint64_t sizeBytes, int64_t mtime100ns) {
    std::ostringstream oss;
    oss << "th|v" << kCacheFormatVersion << '|' << PathToUtf8(PathFromUtf8(request.pathUtf8).lexically_normal())
        << '|' << sizeBytes << '|' << mtime100ns
        << "|w=" << std::clamp(request.width, kMinThumbWidth, kMaxThumbWidth)
        << "|n=" << std::clamp(request.count, 1u, kMaxThumbsPerStrip);
    return oss.str();
}

Result<WaveformEnvelope> MediaCache::GetWaveform(const WaveformRequest& request, const std::atomic<bool>* cancelFlag) {
    return impl_->GetWaveform(request, cancelFlag);
}

Result<ThumbnailStrip> MediaCache::GetThumbnails(const ThumbnailRequest& request, const std::atomic<bool>* cancelFlag) {
    return impl_->GetThumbnails(request, cancelFlag);
}

Result<WaveformView> MediaCache::QueryWaveform(
    const std::string& pathUtf8, int64_t start100ns, int64_t end100ns, uint32_t maxBins, uint32_t channel,
    const std::atomic<bool>* cancelFlag)
{
    if (end100ns <= start100ns || start100ns < 0) {
        return Result<WaveformView>::Failure(ErrorCode::InvalidArgument, "波形查询范围无效。");
    }
    if (maxBins < 1) maxBins = 1;
    // Choose an envelope resolution fine enough for the requested view.
    const double spanSec = static_cast<double>(end100ns - start100ns) / 1e7;
    uint32_t bps = static_cast<uint32_t>(std::clamp<double>(std::ceil(maxBins / std::max(1e-3, spanSec)), kMinBinsPerSecond, kMaxBinsPerSecond));
    WaveformRequest req;
    req.pathUtf8 = pathUtf8;
    req.binsPerSecond = bps;
    req.channel = channel;
    auto env = GetWaveform(req, cancelFlag);
    if (!env.Ok()) return Result<WaveformView>::Failure(env.error);

    const WaveformEnvelope& e = env.value;
    WaveformView view;
    view.start100ns = start100ns;
    view.end100ns = end100ns;
    const int64_t binDur = e.BinDuration100ns();
    if (binDur <= 0) {
        return Result<WaveformView>::Failure(ErrorCode::RuntimeError, "波形数据无效（binsPerSecond=0）。");
    }
    // Exact time base of the envelope (merged envelopes: binGroup base bins
    // per bin) selects the bin range [firstBin, lastBin) covering the view.
    const int64_t firstBin = std::max<int64_t>(0, e.BinIndexAt(start100ns));
    int64_t lastBin = std::max<int64_t>(firstBin, e.BinIndexAt(end100ns));
    if (e.BinStart100ns(lastBin) < end100ns) ++lastBin;
    const int64_t span = lastBin - firstBin;
    const int64_t group = std::max<int64_t>(1, (span + static_cast<int64_t>(maxBins) - 1) / static_cast<int64_t>(maxBins));
    view.binDuration100ns = binDur * group;
    for (int64_t i = firstBin; i < lastBin; i += group) {
        const int64_t end = std::min(lastBin, i + group);
        float mn = 1.0f, mx = -1.0f;
        double sr = 0.0;
        size_t ct = 0;
        for (int64_t j = i; j < end && j < static_cast<int64_t>(e.minValues.size()); ++j) {
            const size_t k = static_cast<size_t>(j);
            mn = std::min(mn, e.minValues[k]);
            mx = std::max(mx, e.maxValues[k]);
            sr += e.rmsValues[k];
            ++ct;
        }
        if (ct == 0) { mn = 0.0f; mx = 0.0f; }
        view.minValues.push_back(mn);
        view.maxValues.push_back(mx);
        view.rmsValues.push_back(ct ? static_cast<float>(sr / ct) : 0.0f);
    }
    view.binCount = static_cast<uint32_t>(view.minValues.size());
    return Result<WaveformView>::Success(std::move(view));
}

Result<ThumbnailImage> MediaCache::QueryThumbnail(
    const std::string& pathUtf8, int64_t time100ns, uint32_t width, const std::atomic<bool>* cancelFlag)
{
    ThumbnailRequest req;
    req.pathUtf8 = pathUtf8;
    req.width = std::clamp(width, kMinThumbWidth, kMaxThumbWidth);
    req.count = 48;
    auto strip = GetThumbnails(req, cancelFlag);
    if (!strip.Ok()) return Result<ThumbnailImage>::Failure(strip.error);
    const ThumbnailImage* nearest = strip.value.NearestTo(std::max<int64_t>(0, time100ns));
    if (!nearest) {
        return Result<ThumbnailImage>::Failure(ErrorCode::RuntimeError, "缩略图条为空。");
    }
    return Result<ThumbnailImage>::Success(*nearest);
}

std::shared_ptr<MediaCacheRequest> MediaCache::RequestWaveformAsync(const WaveformRequest& request, WaveformCallback callback) {
    auto handle = std::make_shared<MediaCacheRequest>();
    auto cancel = handle->cancel_;
    auto done = handle->done_;
    // The job keeps Impl alive (never `this`): the worker holds Impl too, so a
    // callback may drop the last MediaCache reference without the worker ever
    // joining itself (see Impl::Shutdown).
    std::shared_ptr<Impl> impl = impl_;
    impl->Bump(&MediaCacheStats::asyncJobs);
    Impl::Job job;
    job.flag = cancel;
    job.run = [impl, request, callback, cancel, done]() {
        if (!cancel->load()) {
            auto result = impl->GetWaveform(request, cancel.get());
            // IsDone() turns true before the callback runs, so a waiter signalled
            // from inside the callback already observes the finished state.
            done->store(true);
            if (callback) callback(std::move(result));
        } else {
            impl->Bump(&MediaCacheStats::cancelled);
            done->store(true);
            if (callback) callback(Result<WaveformEnvelope>::Failure(CancelledError("波形分析")));
        }
    };
    impl->Post(std::move(job));
    return handle;
}

std::shared_ptr<MediaCacheRequest> MediaCache::RequestThumbnailsAsync(const ThumbnailRequest& request, ThumbnailCallback callback) {
    auto handle = std::make_shared<MediaCacheRequest>();
    auto cancel = handle->cancel_;
    auto done = handle->done_;
    std::shared_ptr<Impl> impl = impl_;
    impl->Bump(&MediaCacheStats::asyncJobs);
    Impl::Job job;
    job.flag = cancel;
    job.run = [impl, request, callback, cancel, done]() {
        if (!cancel->load()) {
            auto result = impl->GetThumbnails(request, cancel.get());
            done->store(true); // before the callback (see RequestWaveformAsync)
            if (callback) callback(std::move(result));
        } else {
            impl->Bump(&MediaCacheStats::cancelled);
            done->store(true);
            if (callback) callback(Result<ThumbnailStrip>::Failure(CancelledError("缩略图提取")));
        }
    };
    impl->Post(std::move(job));
    return handle;
}

// Number of jobs waiting in the queue (a job that is running is not included).
size_t MediaCache::PendingAsyncJobs() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->qMutex);
    return impl_->queue.size();
}

void MediaCache::SetReadStallTimeoutMsForTest(uint32_t timeoutMs) noexcept {
    g_readTimeoutMsForTest.store(timeoutMs, std::memory_order_relaxed);
}

void MediaCache::StallNextReadsForTest(uint32_t count) noexcept {
    g_stallNextReads.store(count, std::memory_order_relaxed);
}

void MediaCache::FailNextSeeksForTest(uint32_t count) noexcept {
    g_failNextSeeks.store(count, std::memory_order_relaxed);
}

void MediaCache::SetMemoryCacheLimit(size_t maxEntries) {
    std::lock_guard<std::mutex> lock(impl_->memMutex);
    impl_->memLimit = std::max<size_t>(1, maxEntries);
    while (impl_->wfMem.size() > impl_->memLimit && !impl_->wfLru.empty()) {
        impl_->wfMem.erase(impl_->wfLru.back());
        impl_->wfLru.pop_back();
    }
    while (impl_->thMem.size() > impl_->memLimit && !impl_->thLru.empty()) {
        impl_->thMem.erase(impl_->thLru.back());
        impl_->thLru.pop_back();
    }
}

void MediaCache::ClearMemoryCache() {
    std::lock_guard<std::mutex> lock(impl_->memMutex);
    impl_->wfMem.clear();
    impl_->wfLru.clear();
    impl_->thMem.clear();
    impl_->thLru.clear();
}

void MediaCache::CancelAllAsync() {
    // Marks every queued/running job cancelled. The worker then completes the
    // queued jobs with Cancelled right away -- on the worker thread, never on
    // the caller's (no callback runs inside this call) -- and the running job
    // exits at its next read (within kReadPollMs). Every callback runs exactly
    // once and IsDone() becomes true; PendingAsyncJobs() drops to 0 as the
    // worker drains the flagged jobs.
    std::lock_guard<std::mutex> lock(impl_->qMutex);
    for (auto& job : impl_->queue) {
        if (job.flag) job.flag->store(true);
    }
    if (impl_->currentFlag) impl_->currentFlag->store(true);
}

MediaCacheStats MediaCache::Stats() const {
    std::lock_guard<std::mutex> lock(impl_->statsMutex);
    return impl_->stats;
}

ErrorInfo MediaCache::PurgeDiskCache(
    const std::string& cacheDirUtf8, bool includeWaveform, bool includeThumbnails,
    uint64_t* outRemovedFiles, uint64_t* outRemovedBytes)
{
    if (outRemovedFiles) *outRemovedFiles = 0;
    if (outRemovedBytes) *outRemovedBytes = 0;
    if (cacheDirUtf8.empty()) return ErrorInfo::Make(ErrorCode::InvalidArgument, "缓存目录为空。");
    const std::filesystem::path root = PathFromUtf8(cacheDirUtf8);
    auto purge = [&](const char* sub) {
        const std::filesystem::path dir = root / PathFromUtf8(sub);
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) return;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) return;
            if (!entry.is_regular_file(ec)) continue;
            std::string ext = PathToUtf8(entry.path().extension());
            if (ext != ".bin" && ext != ".tmp") continue;
            const uint64_t sz = entry.file_size(ec);
            if (std::filesystem::remove(entry.path(), ec)) {
                if (outRemovedFiles) ++*outRemovedFiles;
                if (outRemovedBytes && !ec) *outRemovedBytes += sz;
            }
        }
    };
    if (includeWaveform) purge(kWaveformSubdir);
    if (includeThumbnails) purge(kThumbSubdir);
    return ErrorInfo::Success();
}

ErrorInfo MediaCache::SaveBgraPngMemory(const uint8_t* bgra, uint32_t width, uint32_t height, std::vector<uint8_t>& outPng) {
    ScopedMfInit com; // COM only (MF startup is harmless)
    if (!com.ComOk()) return ErrorInfo::Make(ErrorCode::RuntimeError, "COM 初始化失败。");
    return EncodePngMemory(bgra, width, height, outPng);
}

ErrorInfo MediaCache::SaveBgraPng(const uint8_t* bgra, uint32_t width, uint32_t height, const std::string& pngPathUtf8) {
    std::vector<uint8_t> png;
    ErrorInfo err = SaveBgraPngMemory(bgra, width, height, png);
    if (!err.Ok()) return err;
    const std::filesystem::path p = PathFromUtf8(pngPathUtf8);
    if (p.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(p.parent_path()));
        if (!dirErr.Ok()) return dirErr;
    }
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return ErrorInfo::Make(ErrorCode::IoError, "无法创建 PNG 文件：" + pngPathUtf8);
    ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    ofs.flush();
    if (!ofs.good()) return ErrorInfo::Make(ErrorCode::IoError, "写入 PNG 文件失败：" + pngPathUtf8);
    return ErrorInfo::Success();
}

std::vector<uint8_t> MediaCache::RenderWaveformBgra(const WaveformEnvelope& envelope, uint32_t width, uint32_t height) {
    width = std::clamp(width, 16u, 8192u);
    height = std::clamp(height, 16u, 4096u);
    std::vector<uint8_t> img(static_cast<size_t>(width) * height * 4u, 0);
    // Background: dark slate, B=36 G=32 R=30 (B,G,R,A byte order)
    for (size_t i = 0; i < img.size(); i += 4) {
        img[i] = 36; img[i + 1] = 32; img[i + 2] = 30; img[i + 3] = 255;
    }
    const size_t n = envelope.minValues.size();
    const int mid = static_cast<int>(height / 2);
    // center line: warm grey R=70 G=64 B=60
    for (uint32_t x = 0; x < width; ++x) {
        uint8_t* p = img.data() + (static_cast<size_t>(mid) * width + x) * 4u;
        p[0] = 60; p[1] = 64; p[2] = 70;
    }
    for (uint32_t x = 0; x < width; ++x) {
        const size_t b0 = static_cast<size_t>(static_cast<double>(x) * n / width);
        const size_t b1 = std::max(b0 + 1, static_cast<size_t>(static_cast<double>(x + 1) * n / width));
        float mn = 1.0f, mx = -1.0f;
        for (size_t b = b0; b < b1 && b < n; ++b) {
            mn = std::min(mn, envelope.minValues[b]);
            mx = std::max(mx, envelope.maxValues[b]);
        }
        if (n == 0) break;
        if (mn > mx) { mn = 0.0f; mx = 0.0f; }
        int y0 = mid - static_cast<int>(std::lround(std::clamp(mx, 0.0f, 1.0f) * mid));
        int y1 = mid - static_cast<int>(std::lround(std::clamp(mn, -1.0f, 0.0f) * mid));
        if (y1 < y0) std::swap(y0, y1);
        if (y0 == y1) y1 = y0 + 1;
        for (int y = std::max(0, y0); y < std::min<int>(height, y1); ++y) {
            uint8_t* p = img.data() + (static_cast<size_t>(y) * width + x) * 4u;
            p[0] = 0x35; p[1] = 0x6B; p[2] = 0xFF;  // warm orange #FF6B35 -> B,G,R
        }
    }
    return img;
}

} // namespace mortalsc
