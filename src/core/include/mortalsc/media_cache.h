#pragma once

#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.8 Media Analysis Cache: asynchronous waveform peak envelopes and video
// thumbnail strips with a bounded memory cache and an on-disk cache under
// <UserProfile>\.mortalsc\cache\{waveform,thumbs}. Entries are keyed by media
// path + size + mtime + request parameters; corrupt/missing entries are rebuilt
// transparently. Extraction is cancel-safe (nothing partial is ever written),
// stall-safe (every decoder read is bounded: cancelled within ~50 ms, timed
// out after ~10 s with the reader rebuilt) and concurrency-safe (identical
// in-flight requests share one extraction).
// ---------------------------------------------------------------------------

struct WaveformRequest {
    std::string pathUtf8;
    uint32_t binsPerSecond = 50;   // envelope resolution per second of media
    uint32_t channel = 0;          // 0 = mono mix of all channels; 1..N = specific channel
    uint32_t maxBins = 200000;     // cap for very long media (bins are merged to fit, see binGroup)
};

struct WaveformEnvelope {
    std::string pathUtf8;
    std::string cacheKey;
    uint64_t sourceSizeBytes = 0;
    int64_t sourceMtime100ns = 0;  // Windows FILETIME epoch, 100 ns
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    int64_t duration100ns = 0;
    uint32_t binsPerSecond = 0;    // base resolution the envelope was built with
    // Envelope bins merged per base bin when the base bin count exceeded the
    // request's maxBins (1 = not merged): one envelope bin spans binGroup
    // base bins, i.e. exactly binGroup / binsPerSecond seconds.
    uint32_t binGroup = 1;
    uint64_t decodedFrames = 0;
    std::vector<float> minValues;  // per bin, normalized [-1, 1]
    std::vector<float> maxValues;
    std::vector<float> rmsValues;
    bool fromDiskCache = false;
    bool fromMemoryCache = false;

    uint32_t BinCount() const noexcept { return static_cast<uint32_t>(minValues.size()); }
    // Duration of one envelope bin: binGroup / binsPerSecond seconds rounded
    // to the nearest 100 ns (0 without a time base).
    int64_t BinDuration100ns() const noexcept {
        if (binsPerSecond == 0) return 0;
        return (static_cast<int64_t>(binGroup) * 10'000'000LL + binsPerSecond / 2) / static_cast<int64_t>(binsPerSecond);
    }
    // Exact time base of bin `index` (no accumulated rounding): its start
    // time, and conversely the index of the bin containing time100ns (>= 0;
    // may reach past BinCount() for times beyond the media).
    int64_t BinStart100ns(int64_t index) const noexcept {
        if (binsPerSecond == 0 || index < 0) return 0;
        return static_cast<int64_t>(static_cast<uint64_t>(index) * binGroup * 10'000'000ULL / binsPerSecond);
    }
    int64_t BinIndexAt(int64_t time100ns) const noexcept {
        if (binsPerSecond == 0) return 0;
        const int64_t t = time100ns > 0 ? time100ns : 0;
        return static_cast<int64_t>(static_cast<uint64_t>(t) * binsPerSecond /
            (static_cast<uint64_t>(binGroup) * 10'000'000ULL));
    }
};

// A resampled view of an envelope over [start100ns, end100ns] with at most
// maxBins bins (each view bin aggregates the underlying envelope bins).
struct WaveformView {
    int64_t start100ns = 0;
    int64_t end100ns = 0;
    uint32_t binCount = 0;
    int64_t binDuration100ns = 0;
    std::vector<float> minValues;
    std::vector<float> maxValues;
    std::vector<float> rmsValues;
};

struct ThumbnailRequest {
    std::string pathUtf8;
    uint32_t width = 160;          // output width in pixels (height follows aspect)
    uint32_t count = 20;           // number of evenly spaced thumbnails
};

struct ThumbnailImage {
    int64_t time100ns = 0;         // actual frame timestamp
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bgra;     // tightly packed B8G8R8A8
};

struct ThumbnailStrip {
    std::string pathUtf8;
    std::string cacheKey;
    uint64_t sourceSizeBytes = 0;
    int64_t sourceMtime100ns = 0;
    uint32_t sourceWidth = 0;
    uint32_t sourceHeight = 0;
    int64_t duration100ns = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<ThumbnailImage> thumbs;
    bool fromDiskCache = false;
    bool fromMemoryCache = false;

    const ThumbnailImage* NearestTo(int64_t time100ns) const noexcept;
};

struct MediaCacheStats {
    uint64_t memoryHits = 0;
    uint64_t diskHits = 0;
    uint64_t misses = 0;
    uint64_t extractions = 0;
    uint64_t diskWrites = 0;
    uint64_t diskReadFailures = 0;
    uint64_t cancelled = 0;
    uint64_t asyncJobs = 0;
};

// Handle for an asynchronous request. Cancel() is cooperative: the worker
// observes it at the next decode step -- every decode read polls the flag, so
// a job blocked in a read reacts within ~50 ms -- and returns
// ErrorCode::Cancelled. IsDone() turns true once the job finished its work,
// right before its callback is invoked (a waiter signalled from inside the
// callback already sees it).
class MediaCacheRequest {
public:
    void Cancel() noexcept { cancel_->store(true); }
    bool IsCancelled() const noexcept { return cancel_->load(); }
    bool IsDone() const noexcept { return done_->load(); }

private:
    friend class MediaCache;
    std::shared_ptr<std::atomic<bool>> cancel_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> done_ = std::make_shared<std::atomic<bool>>(false);
};

using WaveformCallback = std::function<void(Result<WaveformEnvelope>)>;
using ThumbnailCallback = std::function<void(Result<ThumbnailStrip>)>;

class MediaCache {
public:
    explicit MediaCache(std::string cacheDirUtf8 = {});
    // Stops the worker first: queued/running jobs are completed with Cancelled
    // (callbacks on the worker) and the worker is joined, unless it is still
    // busy after a bounded wait (e.g. disk I/O), in which case it is detached
    // so destruction -- and process exit -- never blocks on it.
    ~MediaCache();

    MediaCache(const MediaCache&) = delete;
    MediaCache& operator=(const MediaCache&) = delete;

    // Process-wide instance rooted at GetMediaCacheDirUtf8().
    static MediaCache& Shared();

    const std::string& CacheDirUtf8() const noexcept { return cacheDir_; }

    // --- synchronous API (blocking; safe to call from any thread) ---
    // Every decoder read is bounded: it polls `cancelFlag` and times out
    // after ~10 s (the reader is rebuilt up to twice, then the extraction
    // fails with a timeout error), so a stalled decoder never blocks the
    // caller indefinitely.
    Result<WaveformEnvelope> GetWaveform(const WaveformRequest& request, const std::atomic<bool>* cancelFlag = nullptr);
    Result<ThumbnailStrip> GetThumbnails(const ThumbnailRequest& request, const std::atomic<bool>* cancelFlag = nullptr);

    // Stable query API: envelope for a time range at a resolution (channel 0 = mix),
    // and the cached thumbnail nearest to a time at a given width. Both reuse
    // cached entries and extract on demand.
    Result<WaveformView> QueryWaveform(
        const std::string& pathUtf8,
        int64_t start100ns,
        int64_t end100ns,
        uint32_t maxBins,
        uint32_t channel = 0,
        const std::atomic<bool>* cancelFlag = nullptr);
    Result<ThumbnailImage> QueryThumbnail(
        const std::string& pathUtf8,
        int64_t time100ns,
        uint32_t width,
        const std::atomic<bool>* cancelFlag = nullptr);

    // --- asynchronous API ---
    // Jobs run on the cache's single worker thread; every callback runs
    // exactly once on that worker (never on the caller's thread and never
    // inside another API call), even when the job is cancelled or the cache
    // is destroyed with the job still queued.
    std::shared_ptr<MediaCacheRequest> RequestWaveformAsync(const WaveformRequest& request, WaveformCallback callback);
    std::shared_ptr<MediaCacheRequest> RequestThumbnailsAsync(const ThumbnailRequest& request, ThumbnailCallback callback);
    // Jobs still waiting in the queue (a running job is not included).
    size_t PendingAsyncJobs() const noexcept;

    void SetMemoryCacheLimit(size_t maxEntries);
    void ClearMemoryCache();
    // Marks every queued/running job cancelled: the worker completes queued
    // jobs with Cancelled immediately (callbacks on the worker, so they are
    // pending when this returns and PendingAsyncJobs() reaches 0 only as they
    // run); the running job exits at its next read.
    void CancelAllAsync();
    MediaCacheStats Stats() const;

    // --- test seams for the read-stall handling (production: both 0) ---
    // Number of upcoming decoder reads that never complete (emulates a
    // stalled decoder so the timeout / cancel / rebuild paths are covered
    // deterministically) and the timeout applied to those stalled reads
    // (0 = the normal per-read timeout). Reads that answer keep the normal
    // timeout.
    static void SetReadStallTimeoutMsForTest(uint32_t timeoutMs) noexcept;
    static void StallNextReadsForTest(uint32_t count) noexcept;
    // Number of upcoming thumbnail seeks the reader refuses with
    // MF_E_INVALIDREQUEST (emulates the asynchronous reader rejecting
    // SetCurrentPosition although no read is in flight, so the rebuild and
    // re-seek path is covered deterministically).
    static void FailNextSeeksForTest(uint32_t count) noexcept;

    // --- disk cache maintenance ---
    // Removes cache files (waveform / thumbnails) under cacheDirUtf8.
    static ErrorInfo PurgeDiskCache(
        const std::string& cacheDirUtf8,
        bool includeWaveform,
        bool includeThumbnails,
        uint64_t* outRemovedFiles = nullptr,
        uint64_t* outRemovedBytes = nullptr);

    // --- key helpers (public for tests / diagnostics) ---
    static std::string ComputeWaveformCacheKey(const WaveformRequest& request, uint64_t sizeBytes, int64_t mtime100ns);
    static std::string ComputeThumbnailCacheKey(const ThumbnailRequest& request, uint64_t sizeBytes, int64_t mtime100ns);
    static std::string HashKeyToFileName(const std::string& cacheKey);

    // Renders an envelope as a waveform image (BGRA) - used by CLI --waveform-out.
    static std::vector<uint8_t> RenderWaveformBgra(const WaveformEnvelope& envelope, uint32_t width, uint32_t height);
    static ErrorInfo SaveBgraPng(const uint8_t* bgra, uint32_t width, uint32_t height, const std::string& pngPathUtf8);
    static ErrorInfo SaveBgraPngMemory(const uint8_t* bgra, uint32_t width, uint32_t height, std::vector<uint8_t>& outPng);

private:
    struct Impl;
    // Shared with the worker thread and the queued jobs: the worker keeps the
    // cache's state alive until it exits, even if it outlives MediaCache
    // (detached after the bounded shutdown wait).
    std::shared_ptr<Impl> impl_;
    std::string cacheDir_;
};

} // namespace mortalsc
