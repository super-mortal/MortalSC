#include "mortalsc/audio_mix_engine.h"

#include "mortalsc/html_motion_audio.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <tuple>

namespace mortalsc {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kFft = AudioMixEngine::kFftSize;
constexpr int kHop = AudioMixEngine::kHopFrames;
constexpr int kBins = kFft / 2 + 1;
constexpr int kHistory = AudioMixEngine::kDenoiseHistoryBlocks;
constexpr int kOlaFrames = 2 * kFft;          // sliding WOLA buffer (4096 frames)
constexpr int kLoudHopFrames = 4800;          // 100 ms loudness hop
constexpr int kLoudMomentaryHops = 4;         // 400 ms momentary window
constexpr int kLoudShortTermHops = 30;        // 3 s short-term window
constexpr double kLoudnessAbsGateLufs = -70.0;
constexpr double kLoudnessRelativeGateLu = -10.0;
constexpr double kLoudGainMinDb = -30.0;
constexpr double kLoudGainMaxDb = 20.0;
constexpr double kFullScale = 32768.0;

double DbToLin(double db) {
    return std::pow(10.0, db / 20.0);
}

// ---------------------------------------------------------------------------
// Radix-2 FFT (double precision, deterministic)
// ---------------------------------------------------------------------------
class Fft {
public:
    explicit Fft(int n) : n_(n) {
        while ((1 << levels_) < n_) ++levels_;
        rev_.resize(static_cast<size_t>(n_));
        for (int i = 0; i < n_; ++i) {
            int r = 0;
            for (int b = 0; b < levels_; ++b) {
                r |= ((i >> b) & 1) << (levels_ - 1 - b);
            }
            rev_[static_cast<size_t>(i)] = r;
        }
        cos_.resize(static_cast<size_t>(n_ / 2));
        sin_.resize(static_cast<size_t>(n_ / 2));
        for (int k = 0; k < n_ / 2; ++k) {
            const double a = -2.0 * kPi * static_cast<double>(k) / static_cast<double>(n_);
            cos_[static_cast<size_t>(k)] = std::cos(a);
            sin_[static_cast<size_t>(k)] = std::sin(a);
        }
    }

    // In-place complex FFT of a real input (im = 0). The inverse run includes
    // the 1/N scaling, so Forward/Inverse round-trip to the exact input.
    void Run(double* re, double* im, bool inverse) const {
        for (int i = 0; i < n_; ++i) {
            const int j = rev_[static_cast<size_t>(i)];
            if (i < j) {
                std::swap(re[i], re[j]);
                std::swap(im[i], im[j]);
            }
        }
        for (int size = 2; size <= n_; size <<= 1) {
            const int half = size / 2;
            const int step = n_ / size;
            for (int start = 0; start < n_; start += size) {
                for (int j = 0; j < half; ++j) {
                    const int tw = j * step;
                    const double c = cos_[static_cast<size_t>(tw)];
                    const double s = inverse ? -sin_[static_cast<size_t>(tw)] : sin_[static_cast<size_t>(tw)];
                    const int a = start + j;
                    const int b = a + half;
                    const double xr = re[b] * c - im[b] * s;
                    const double xi = re[b] * s + im[b] * c;
                    re[b] = re[a] - xr;
                    im[b] = im[a] - xi;
                    re[a] += xr;
                    im[a] += xi;
                }
            }
        }
        if (inverse) {
            const double inv = 1.0 / static_cast<double>(n_);
            for (int i = 0; i < n_; ++i) {
                re[i] *= inv;
                im[i] *= inv;
            }
        }
    }

private:
    int n_;
    int levels_ = 0;
    std::vector<int> rev_;
    std::vector<double> cos_;
    std::vector<double> sin_;
};

// ---------------------------------------------------------------------------
// Microphone denoiser: STFT spectral subtraction over a sliding-median noise
// estimate. The noise floor of every bin is the median of the block powers
// observed during the past kHistory blocks (scaled by 1/ln 2, the median of an
// exponential distribution, to estimate the mean noise power), so the processor
// is fully determined by the block index: a random-access render pre-rolls the
// history (Observe) for the 64 blocks before the first block it needs, then
// processes (Process) the three WOLA blocks that overlap the requested frames.
// Analysis and synthesis both use a Hann window; the per-frame normalization is
// the exact sum of the applied window products (1.5 in the steady state, less
// at the timeline start), so the beginning of the timeline is not attenuated.
// ---------------------------------------------------------------------------
struct Denoiser {
    using MicFetch = std::function<void(int64_t startFrame, uint32_t frames, double* outStereo)>;
    // Median of an exponential distribution relative to its mean.
    static constexpr double kNoiseBias = 1.0 / 0.6931471805599453;

    const Fft fft{kFft};
    double alpha = 2.5;        // over-subtraction factor
    double floorGain = 0.2;    // spectral gain floor (limits musical noise)
    double hann[kFft]{};
    std::vector<float> power[2];          // [ch][bin * kHistory + slot]
    int histCount = 0;                    // valid history slots (<= kHistory)
    int64_t histMinBlock = 0;             // block index of the oldest valid slot
    int64_t nextBlock = 0;                // next block to process
    int64_t olaStart = 0;                 // frame index of ola[0]
    bool started = false;
    std::vector<double> ola;              // kOlaFrames * 2
    std::vector<float> norm;              // kOlaFrames
    // scratch
    std::vector<double> rawBuf;           // kFft * 2 interleaved input
    std::vector<double> re;
    std::vector<double> im;
    std::vector<double> gains;
    std::vector<double> noise;
    std::vector<float> window;            // kHistory powers of one bin (median scratch)

    explicit Denoiser(AudioDenoiseMode mode) {
        switch (mode) {
            case AudioDenoiseMode::Light:    alpha = 1.5; floorGain = 0.40; break;
            case AudioDenoiseMode::Strong:   alpha = 4.0; floorGain = 0.08; break;
            case AudioDenoiseMode::Standard:
            case AudioDenoiseMode::Off:      alpha = 2.5; floorGain = 0.20; break;
        }
        for (int n = 0; n < kFft; ++n) {
            hann[n] = 0.5 - 0.5 * std::cos(2.0 * kPi * static_cast<double>(n) / static_cast<double>(kFft));
        }
        for (int ch = 0; ch < 2; ++ch) power[ch].assign(static_cast<size_t>(kBins) * kHistory, 0.0f);
        ola.assign(static_cast<size_t>(kOlaFrames) * 2, 0.0);
        norm.assign(static_cast<size_t>(kOlaFrames), 0.0f);
        rawBuf.assign(static_cast<size_t>(kFft) * 2, 0.0);
        re.assign(kFft, 0.0);
        im.assign(kFft, 0.0);
        gains.assign(kBins, 0.0);
        noise.assign(kBins, 0.0);
        window.assign(kHistory, 0.0f);
    }

    static int Slot(int64_t block) noexcept {
        const int64_t m = block % kHistory;
        return static_cast<int>(m < 0 ? m + kHistory : m);
    }

    void Reset(int64_t firstBlock, const MicFetch& fetch) {
        firstBlock = std::max<int64_t>(0, firstBlock);
        const int64_t oldest = std::max<int64_t>(0, firstBlock - kHistory);
        histCount = static_cast<int>(firstBlock - oldest);
        histMinBlock = oldest;
        nextBlock = firstBlock;
        olaStart = firstBlock * kHop;
        std::fill(ola.begin(), ola.end(), 0.0);
        std::fill(norm.begin(), norm.end(), 0.0f);
        started = true;
        for (int64_t b = oldest; b < firstBlock; ++b) {
            fetch(b * kHop, static_cast<uint32_t>(kFft), rawBuf.data());
            for (int ch = 0; ch < 2; ++ch) {
                Analyze(rawBuf.data(), ch);
                PushPower(ch, b);
            }
        }
    }

    // Windowed FFT of channel `ch` of the interleaved input into re/im.
    void Analyze(const double* interleaved, int ch) {
        for (int n = 0; n < kFft; ++n) {
            re[static_cast<size_t>(n)] = interleaved[static_cast<size_t>(n) * 2 + static_cast<size_t>(ch)] * hann[n];
            im[static_cast<size_t>(n)] = 0.0;
        }
        fft.Run(re.data(), im.data(), false);
    }

    // Stores the analysed block power of one channel in its ring slot.
    void PushPower(int ch, int64_t block) {
        float* dst = power[ch].data() + Slot(block);
        for (int k = 0; k < kBins; ++k) {
            dst[static_cast<size_t>(k) * kHistory] = static_cast<float>(re[static_cast<size_t>(k)] * re[static_cast<size_t>(k)] +
                                                                      im[static_cast<size_t>(k)] * im[static_cast<size_t>(k)]);
        }
    }

    // Median of the valid history of bin `k` (channel `ch`), scaled to the mean
    // noise power.
    double NoiseEstimate(int ch, int k) {
        const float* base = power[ch].data() + static_cast<size_t>(k) * kHistory;
        const int n = histCount;
        const int first = Slot(histMinBlock);
        const int run = std::min(n, kHistory - first);
        std::copy(base + first, base + first + run, window.begin());
        if (run < n) std::copy(base, base + (n - run), window.begin() + run);
        std::nth_element(window.begin(), window.begin() + n / 2, window.begin() + n);
        return static_cast<double>(window[static_cast<size_t>(n / 2)]) * kNoiseBias;
    }

    // Slides the history window once per block so that it ends at `block`
    // (both channels share one window). Re-processing a block already inside
    // the window leaves it unchanged.
    void AdvanceHistory(int64_t block) noexcept {
        if (block != histMinBlock + histCount) return;
        if (histCount < kHistory) ++histCount;
        else ++histMinBlock;
    }

    // Processes block `block` into the WOLA buffer (also observes it).
    void Process(int64_t block, const MicFetch& fetch) {
        fetch(block * kHop, static_cast<uint32_t>(kFft), rawBuf.data());
        const int64_t base = block * kHop - olaStart;
        AdvanceHistory(block);
        for (int ch = 0; ch < 2; ++ch) {
            Analyze(rawBuf.data(), ch);
            PushPower(ch, block);
            // Sliding-median noise estimate over the valid history.
            double* nz = noise.data();
            for (int k = 0; k < kBins; ++k) nz[k] = NoiseEstimate(ch, k);
            double* g = gains.data();
            for (int k = 0; k < kBins; ++k) {
                const double p = re[static_cast<size_t>(k)] * re[static_cast<size_t>(k)] +
                                 im[static_cast<size_t>(k)] * im[static_cast<size_t>(k)];
                const double g2 = 1.0 - alpha * nz[k] / std::max(p, 1e-12);
                g[k] = std::max(std::sqrt(std::max(0.0, g2)), floorGain);
            }
            // 3-bin gain smoothing against musical noise.
            for (int k = 0; k < kBins; ++k) {
                const int k0 = std::max(0, k - 1);
                const int k1 = std::min(kBins - 1, k + 1);
                const double gs = (g[k0] + g[k] + g[k1]) / 3.0;
                re[static_cast<size_t>(k)] *= gs;
                im[static_cast<size_t>(k)] *= gs;
            }
            // Restore the Hermitian symmetry of the upper half.
            for (int k = 1; k < kFft / 2; ++k) {
                re[static_cast<size_t>(kFft - k)] = re[static_cast<size_t>(k)];
                im[static_cast<size_t>(kFft - k)] = -im[static_cast<size_t>(k)];
            }
            fft.Run(re.data(), im.data(), true);
            double* out = ola.data();
            float* nm = norm.data();
            for (int n = 0; n < kFft; ++n) {
                const size_t idx = static_cast<size_t>(base + n);
                const double w = hann[n];
                out[idx * 2 + static_cast<size_t>(ch)] += w * re[static_cast<size_t>(n)];
                if (ch == 0) nm[idx] += static_cast<float>(w * w);
            }
        }
        nextBlock = block + 1;
    }

    // Keeps the WOLA buffer able to receive block `block`; frames before
    // `keepFrom` have already been extracted and may be discarded.
    void EnsureRoom(int64_t block, int64_t keepFrom) {
        if (block * kHop + kFft <= olaStart + kOlaFrames) return;
        int64_t newStart = std::max<int64_t>(keepFrom, (block - 3) * kHop);
        if (newStart < olaStart) newStart = olaStart;
        const int64_t shiftFrames = newStart - olaStart;
        if (shiftFrames >= kOlaFrames) {
            std::fill(ola.begin(), ola.end(), 0.0);
            std::fill(norm.begin(), norm.end(), 0.0f);
        } else {
            const auto s = static_cast<std::ptrdiff_t>(shiftFrames);
            std::copy(ola.begin() + s * 2, ola.end(), ola.begin());
            std::fill(ola.end() - s * 2, ola.end(), 0.0);
            std::copy(norm.begin() + s, norm.end(), norm.begin());
            std::fill(norm.end() - s, norm.end(), 0.0f);
        }
        olaStart = newStart;
    }

    // Denoised frames [s, s + n) (interleaved). Returns false when cancelled.
    bool Render(int64_t s, uint32_t n, const MicFetch& fetch, double* outStereo, const std::atomic<bool>* cancel) {
        const int64_t sb = s / kHop;
        if (!started || s < olaStart || s > nextBlock * kHop) {
            Reset(sb - 3, fetch);
        }
        int64_t done = 0;
        auto extract = [&](int64_t upto) {
            const int64_t lim = std::min<int64_t>(s + static_cast<int64_t>(n), upto);
            while (s + done < lim) {
                const size_t idx = static_cast<size_t>(s + done - olaStart);
                const double nv = norm[idx];
                if (nv > 1e-9) {
                    outStereo[static_cast<size_t>(done) * 2] = ola[idx * 2] / nv;
                    outStereo[static_cast<size_t>(done) * 2 + 1] = ola[idx * 2 + 1] / nv;
                } else {
                    outStereo[static_cast<size_t>(done) * 2] = 0.0;
                    outStereo[static_cast<size_t>(done) * 2 + 1] = 0.0;
                }
                ++done;
            }
        };
        extract(nextBlock * kHop);
        const int64_t lastBlock = (s + static_cast<int64_t>(n) - 1) / kHop;
        while (nextBlock <= lastBlock) {
            if (cancel && cancel->load()) return false;
            EnsureRoom(nextBlock, s + done);
            Process(nextBlock, fetch);
            extract(nextBlock * kHop);
        }
        return true;
    }
};

// ---------------------------------------------------------------------------
// EBU R128 K-weighting (two RBJ biquads per channel) and the gating meter
// ---------------------------------------------------------------------------
struct Biquad {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    double z1 = 0.0, z2 = 0.0;

    static Biquad HighShelf(double f0, double q, double gainDb, double fs) {
        const double a = std::pow(10.0, gainDb / 40.0);
        const double w0 = 2.0 * kPi * f0 / fs;
        const double c = std::cos(w0);
        const double alpha = std::sin(w0) / (2.0 * q);
        const double sa = std::sqrt(a) * alpha;
        Biquad bq;
        bq.b0 = a * ((a + 1.0) + (a - 1.0) * c + 2.0 * sa);
        bq.b1 = -2.0 * a * ((a - 1.0) + (a + 1.0) * c);
        bq.b2 = a * ((a + 1.0) + (a - 1.0) * c - 2.0 * sa);
        const double a0 = (a + 1.0) - (a - 1.0) * c + 2.0 * sa;
        bq.b0 /= a0;
        bq.b1 /= a0;
        bq.b2 /= a0;
        bq.a1 = 2.0 * ((a - 1.0) - (a + 1.0) * c) / a0;
        bq.a2 = ((a + 1.0) - (a - 1.0) * c - 2.0 * sa) / a0;
        return bq;
    }

    static Biquad HighPass(double f0, double q, double fs) {
        const double w0 = 2.0 * kPi * f0 / fs;
        const double c = std::cos(w0);
        const double alpha = std::sin(w0) / (2.0 * q);
        const double a0 = 1.0 + alpha;
        Biquad bq;
        bq.b0 = (1.0 + c) / 2.0 / a0;
        bq.b1 = -(1.0 + c) / a0;
        bq.b2 = (1.0 + c) / 2.0 / a0;
        bq.a1 = -2.0 * c / a0;
        bq.a2 = (1.0 - alpha) / a0;
        return bq;
    }

    inline double Process(double x) noexcept {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

struct LoudnessMeter {
    Biquad shelfL = Biquad::HighShelf(1681.974450955533, 0.7071752369554196, 3.99984385397, 48000.0);
    Biquad shelfR = shelfL;
    Biquad hpL = Biquad::HighPass(38.13547087602444, 0.5003270373238773, 48000.0);
    Biquad hpR = hpL;
    struct Hop {
        double sumE = 0.0;    // sum of squares over both channels (normalized scale)
        uint32_t frames = 0;
    };
    std::vector<Hop> hops;
    double curSumE = 0.0;
    uint32_t curFrames = 0;

    // `l` / `r` are interleaved stereo samples in int16 scale.
    void Process(const double* stereo, uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) {
            const double x = stereo[static_cast<size_t>(i) * 2] / kFullScale;
            const double y = stereo[static_cast<size_t>(i) * 2 + 1] / kFullScale;
            const double kl = hpL.Process(shelfL.Process(x));
            const double kr = hpR.Process(shelfR.Process(y));
            curSumE += kl * kl + kr * kr;
            if (++curFrames == static_cast<uint32_t>(kLoudHopFrames)) {
                hops.push_back(Hop{curSumE, curFrames});
                curSumE = 0.0;
                curFrames = 0;
            }
        }
    }

    void Flush() {
        if (curFrames > 0) {
            hops.push_back(Hop{curSumE, curFrames});
            curSumE = 0.0;
            curFrames = 0;
        }
    }

    // Channel-summed mean square over hops [first, last] (clamped), normalized
    // scale: sumE already accumulates both channels, so BS.1770 divides by the
    // frame count only (dividing by 2*frames would report stereo 3 dB low).
    double MeanSquare(int first, int last) const {
        double sumE = 0.0;
        uint64_t frames = 0;
        for (int i = std::max(0, first); i <= last && i < static_cast<int>(hops.size()); ++i) {
            sumE += hops[static_cast<size_t>(i)].sumE;
            frames += hops[static_cast<size_t>(i)].frames;
        }
        if (frames == 0) return 0.0;
        return sumE / static_cast<double>(frames);
    }

    static double Loudness(double meanSquare) noexcept {
        if (!(meanSquare > 0.0)) return kLoudnessAbsGateLufs;
        return -0.691 + 10.0 * std::log10(meanSquare);
    }
};

} // namespace

// ---------------------------------------------------------------------------
// AudioMixEngine
// ---------------------------------------------------------------------------

struct AudioMixEngine::Impl {
    struct Voice {
        int64_t startFrame = 0;
        const SynthSound* sound = nullptr;
        double gain = 1.0;
    };
    struct ActiveClip {
        const AudioClip* clip = nullptr;
        IPcmSource* src = nullptr;
        double gain = 1.0;
        int64_t fadeIn = 0;
        int64_t fadeOut = 0;
        bool isVoice = false;
    };

    AudioTrack track;
    int64_t duration100ns = 0;
    int64_t totalFrames = 0;
    bool isOpen = false;
    std::vector<std::string> warnings;
    std::set<std::string> warned;
    AudioSourceResolver resolver;
    std::vector<SynthEvent> synthEvents;
    std::map<std::string, IPcmSource*> clipSources;
    std::vector<Voice> voices;
    std::map<std::tuple<int, int, double>, std::shared_ptr<SynthSound>> synthCache;
    int64_t maxVoiceFrames = 0;
    std::vector<float> duck;      // per hop block, size = blockCount + 1
    bool hasDuck = false;
    double duckState = 0.0;       // analysis-mode running envelope
    AudioMixLoudness loud;
    std::unique_ptr<Denoiser> denoiser;
    double sysGain = 1.0;
    double micGain = 1.0;
    bool sysMuted = false;
    bool micMuted = false;
    double masterGain = 1.0;
    bool limiterOn = false;
    double ceilingLin = 32767.0;
    // scratch
    std::vector<int16_t> scratchSys;
    std::vector<int16_t> scratchMic;
    std::vector<int16_t> scratchMicOnly;   // microphone-only fetches (denoiser pre-roll)
    std::vector<double> sysD;
    std::vector<double> micD;
    std::vector<ActiveClip> active;

    void Warn(const std::string& msg) {
        if (warned.insert(msg).second) warnings.push_back(msg);
    }

    int64_t BlockCount() const noexcept {
        return (totalFrames + kHop - 1) / kHop;
    }

    void UpdateMasterGain() noexcept {
        masterGain = track.loudness.enabled ? DbToLin(loud.gainDb) : 1.0;
    }

    // Gained microphone frames [s, s + n) as interleaved doubles (zero outside).
    // Only the microphone bus is fetched (null system pointer) into a reused
    // buffer: the denoiser pre-roll calls this for every history block.
    void FetchMicGained(IBusSource& buses, int64_t s, uint32_t n, double* out) {
        std::memset(out, 0, static_cast<size_t>(n) * 2 * sizeof(double));
        if (s + static_cast<int64_t>(n) <= 0) return;
        const int64_t a = std::max<int64_t>(0, s);
        const int64_t b = std::min<int64_t>(totalFrames, s + static_cast<int64_t>(n));
        if (b <= a) return;
        const uint32_t c = static_cast<uint32_t>(b - a);
        scratchMicOnly.assign(static_cast<size_t>(c) * 2, 0);
        buses.Fetch(a, c, nullptr, scratchMicOnly.data());
        const double g = micMuted ? 0.0 : micGain;
        double* dst = out + static_cast<size_t>(a - s) * 2;
        for (uint32_t i = 0; i < c; ++i) {
            dst[static_cast<size_t>(i) * 2] = static_cast<double>(scratchMicOnly[static_cast<size_t>(i) * 2]) * g;
            dst[static_cast<size_t>(i) * 2 + 1] = static_cast<double>(scratchMicOnly[static_cast<size_t>(i) * 2 + 1]) * g;
        }
    }

    double DuckGainDb(double d) const noexcept {
        return -track.ducking.depthDb * std::clamp(d, 0.0, 1.0);
    }

    // Duck gain (linear) of an absolute frame from the pre-analyzed envelope.
    double DuckGainAt(int64_t frame) const noexcept {
        if (!hasDuck || !track.ducking.enabled || duck.size() < 2) return 1.0;
        if (frame < 0) frame = 0;
        const int64_t b = frame / kHop;
        if (b >= static_cast<int64_t>(duck.size()) - 1) {
            return DbToLin(DuckGainDb(duck.back()));
        }
        const double frac = static_cast<double>(frame - b * kHop) / static_cast<double>(kHop);
        const double d = duck[static_cast<size_t>(b)] +
            (duck[static_cast<size_t>(b) + 1] - duck[static_cast<size_t>(b)]) * frac;
        return DbToLin(DuckGainDb(d));
    }

    // Pre-master mix of [f0, f0 + n): dry = system + (denoised) microphone +
    // voice-over clips, wet = music / sfx clips + sound synth. In analysis mode
    // the voice-over sum is also returned separately (ducking side-chain) and
    // the running ducking state is updated for the block.
    bool RenderSpan(
        IBusSource& buses,
        int64_t f0,
        uint32_t n,
        bool analysis,
        double* dry,
        double* wet,
        double* voice,
        const std::atomic<bool>* cancel) {
        const size_t cnt = static_cast<size_t>(n) * 2;
        scratchSys.resize(cnt);
        scratchMic.resize(cnt);
        sysD.resize(cnt);
        micD.resize(cnt);
        std::memset(scratchSys.data(), 0, cnt * sizeof(int16_t));
        std::memset(scratchMic.data(), 0, cnt * sizeof(int16_t));
        buses.Fetch(f0, n, scratchSys.data(), scratchMic.data());
        const double sg = sysMuted ? 0.0 : sysGain;
        const double mg = micMuted ? 0.0 : micGain;
        for (size_t i = 0; i < cnt; ++i) {
            sysD[i] = static_cast<double>(scratchSys[i]) * sg;
            micD[i] = static_cast<double>(scratchMic[i]) * mg;
        }
        if (denoiser && !micMuted) {
            auto fetch = [&](int64_t s, uint32_t c, double* out) {
                FetchMicGained(buses, s, c, out);
            };
            if (!denoiser->Render(f0, n, fetch, micD.data(), cancel)) return false;
        }
        std::memcpy(dry, sysD.data(), cnt * sizeof(double));
        for (size_t i = 0; i < cnt; ++i) dry[i] += micD[i];
        std::memset(wet, 0, cnt * sizeof(double));
        if (voice) std::memset(voice, 0, cnt * sizeof(double));

        const int64_t t0 = AudioFrameTime100ns(f0);
        const int64_t t1 = AudioFrameTime100ns(f0 + static_cast<int64_t>(n));
        // Audio clips in sorted order: the accumulation order never depends on
        // the chunking, so chunked and single-shot renders are sample-identical.
        active.clear();
        for (const AudioClip& clip : track.clips) {
            if (clip.muted || clip.End100ns() <= t0 || clip.start100ns >= t1) continue;
            auto it = clipSources.find(clip.sourceId);
            if (it == clipSources.end() || !it->second) continue;
            ActiveClip a{};
            a.clip = &clip;
            a.src = it->second;
            a.gain = DbToLin(clip.gainDb);
            a.fadeIn = std::max<int64_t>(0, clip.fadeIn100ns);
            a.fadeOut = std::max<int64_t>(0, clip.fadeOut100ns);
            a.isVoice = clip.kind == AudioClipKind::Voiceover;
            active.push_back(a);
        }
        if (!active.empty()) {
            for (uint32_t i = 0; i < n; ++i) {
                const int64_t t = AudioFrameTime100ns(f0 + static_cast<int64_t>(i));
                for (const ActiveClip& a : active) {
                    const AudioClip& clip = *a.clip;
                    if (t < clip.start100ns || t >= clip.End100ns()) continue;
                    const double srcT = static_cast<double>(clip.sourceIn100ns) +
                        static_cast<double>(t - clip.start100ns) * clip.speed;
                    const double pos = srcT * static_cast<double>(kPcmSourceSampleRate) / 1e7;
                    int16_t l = 0;
                    int16_t r = 0;
                    if (!a.src->Sample(pos, l, r)) continue;
                    double fade = 1.0;
                    if (a.fadeIn > 0 && t - clip.start100ns < a.fadeIn) {
                        fade = static_cast<double>(t - clip.start100ns) / static_cast<double>(a.fadeIn);
                    }
                    if (a.fadeOut > 0 && clip.End100ns() - t < a.fadeOut) {
                        fade = std::min(fade, static_cast<double>(clip.End100ns() - t) / static_cast<double>(a.fadeOut));
                    }
                    const double g = a.gain * fade;
                    const double dl = static_cast<double>(l) * g;
                    const double dr = static_cast<double>(r) * g;
                    if (a.isVoice) {
                        dry[static_cast<size_t>(i) * 2] += dl;
                        dry[static_cast<size_t>(i) * 2 + 1] += dr;
                        if (voice) {
                            voice[static_cast<size_t>(i) * 2] += dl;
                            voice[static_cast<size_t>(i) * 2 + 1] += dr;
                        }
                    } else {
                        wet[static_cast<size_t>(i) * 2] += dl;
                        wet[static_cast<size_t>(i) * 2 + 1] += dr;
                    }
                }
            }
        }
        // Sound synth voices overlapping the span.
        if (!voices.empty()) {
            Voice key;
            key.startFrame = f0 - maxVoiceFrames;
            auto it = std::lower_bound(voices.begin(), voices.end(), key,
                [](const Voice& a, const Voice& b) { return a.startFrame < b.startFrame; });
            for (; it != voices.end() && it->startFrame < f0 + static_cast<int64_t>(n); ++it) {
                const SynthSound& s = *it->sound;
                const int64_t rel = it->startFrame - f0; // may be negative
                // Span frame i (absolute f0 + i) reads the sound at (i - rel).
                const int64_t i0 = std::max<int64_t>(0, rel);
                const int64_t i1 = std::min<int64_t>(rel + static_cast<int64_t>(s.frames), static_cast<int64_t>(n));
                const double g = it->gain;
                for (int64_t i = i0; i < i1; ++i) {
                    const size_t sp = static_cast<size_t>(i - rel) * 2;
                    wet[static_cast<size_t>(i) * 2] += static_cast<double>(s.pcm[sp]) * g;
                    wet[static_cast<size_t>(i) * 2 + 1] += static_cast<double>(s.pcm[sp + 1]) * g;
                }
            }
        }
        if (analysis && track.ducking.enabled) {
            const int64_t b = f0 / kHop;
            if (b >= 0 && b < static_cast<int64_t>(duck.size())) {
                double sumE = 0.0;
                for (uint32_t i = 0; i < n; ++i) {
                    const double l = micD[static_cast<size_t>(i) * 2] + (voice ? voice[static_cast<size_t>(i) * 2] : 0.0);
                    const double r = micD[static_cast<size_t>(i) * 2 + 1] + (voice ? voice[static_cast<size_t>(i) * 2 + 1] : 0.0);
                    sumE += l * l + r * r;
                }
                const double rms = n > 0 ? std::sqrt(sumE / static_cast<double>(2 * n)) : 0.0;
                const double levelDb = 20.0 * std::log10(std::max(rms, 1e-9) / kFullScale);
                const double target = levelDb > track.ducking.thresholdDb ? 1.0 : 0.0;
                const bool attacking = target > duckState;
                const double tauMs = attacking ? track.ducking.attackMs : track.ducking.releaseMs;
                const double hopMs = static_cast<double>(n) * 1000.0 / static_cast<double>(kPcmSourceSampleRate);
                const double coef = std::exp(-hopMs / std::max(1.0, tauMs));
                duckState = target + (duckState - target) * coef;
                duck[static_cast<size_t>(b)] = static_cast<float>(duckState);
            }
        }
        return true;
    }

    // Full chain for [f0, f0 + n) into int16 output.
    bool RenderMaster(IBusSource& buses, int64_t f0, uint32_t n, int16_t* out, const std::atomic<bool>* cancel) {
        const size_t cnt = static_cast<size_t>(n) * 2;
        std::vector<double> dry(cnt);
        std::vector<double> wet(cnt);
        if (!RenderSpan(buses, f0, n, false, dry.data(), wet.data(), nullptr, cancel)) return false;
        for (uint32_t i = 0; i < n; ++i) {
            const double dg = DuckGainAt(f0 + static_cast<int64_t>(i));
            double l = (dry[static_cast<size_t>(i) * 2] + wet[static_cast<size_t>(i) * 2] * dg) * masterGain;
            double r = (dry[static_cast<size_t>(i) * 2 + 1] + wet[static_cast<size_t>(i) * 2 + 1] * dg) * masterGain;
            if (limiterOn) {
                l = AudioMixEngine::SoftLimit(l, ceilingLin);
                r = AudioMixEngine::SoftLimit(r, ceilingLin);
            }
            out[static_cast<size_t>(i) * 2] = static_cast<int16_t>(std::clamp<long>(std::lround(l), -32768L, 32767L));
            out[static_cast<size_t>(i) * 2 + 1] = static_cast<int16_t>(std::clamp<long>(std::lround(r), -32768L, 32767L));
        }
        return true;
    }
};

AudioMixEngine::AudioMixEngine() : impl_(std::make_unique<Impl>()) {}
AudioMixEngine::~AudioMixEngine() = default;

ErrorInfo AudioMixEngine::Open(
    const AudioTrack& track,
    int64_t duration100ns,
    const AudioSourceResolver& resolver,
    const std::vector<SynthEvent>& synthEvents) {
    Close();
    Impl& im = *impl_;
    if (duration100ns <= 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "音频混音引擎需要正的时间线时长。");
    }
    AudioTrack t = track;
    t.Sort();
    // A clip referencing an unknown source renders silent (warned below) and is
    // not a reason to refuse the mix, so it is left out of the validation.
    AudioTrack checked = t;
    checked.clips.erase(
        std::remove_if(checked.clips.begin(), checked.clips.end(),
            [&](const AudioClip& c) { return !t.FindSource(c.sourceId); }),
        checked.clips.end());
    const std::vector<ErrorInfo> errors = ValidateAudioTrack(checked, duration100ns, {});
    if (!errors.empty()) {
        std::string joined;
        for (size_t i = 0; i < errors.size() && i < 5; ++i) {
            if (i) joined += "；";
            joined += errors[i].message;
        }
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "音频轨无效：" + joined);
    }
    im.track = std::move(t);
    im.duration100ns = duration100ns;
    im.totalFrames = static_cast<int64_t>(std::llround(
        static_cast<double>(duration100ns) * static_cast<double>(kPcmSourceSampleRate) / 1e7));
    im.resolver = resolver;
    im.isOpen = true;

    im.sysGain = DbToLin(im.track.system.gainDb);
    im.micGain = DbToLin(im.track.microphone.gainDb);
    im.sysMuted = im.track.system.muted;
    im.micMuted = im.track.microphone.muted;
    im.limiterOn = im.track.limiter.enabled;
    im.ceilingLin = DbToLin(im.track.limiter.ceilingDb) * 32767.0;
    im.denoiser.reset();
    if (im.track.microphone.denoise != AudioDenoiseMode::Off) {
        im.denoiser = std::make_unique<Denoiser>(im.track.microphone.denoise);
    }

    // Resolve clip sources once; unresolvable ones render silent.
    im.clipSources.clear();
    {
        std::set<std::string> wanted;
        for (const AudioClip& clip : im.track.clips) {
            if (!clip.muted) wanted.insert(clip.sourceId);
        }
        for (const auto& id : wanted) {
            IPcmSource* src = im.resolver ? im.resolver(id) : nullptr;
            im.clipSources[id] = src;
            if (!src) {
                const AudioFileSource* afs = im.track.FindSource(id);
                im.Warn("音频源无法打开，已按静音处理：" +
                    (afs && !afs->displayName.empty() ? afs->displayName : id));
            }
        }
    }

    // Sound synth onsets -> cached voices (identical to RenderSynthEventTrack's
    // frame placement: start = round(t * 48000 / 1e7)).
    im.synthEvents = synthEvents;
    std::stable_sort(im.synthEvents.begin(), im.synthEvents.end(),
        [](const SynthEvent& a, const SynthEvent& b) { return a.time100ns < b.time100ns; });
    im.voices.clear();
    im.synthCache.clear();
    im.maxVoiceFrames = 0;
    for (const SynthEvent& ev : im.synthEvents) {
        if (ev.time100ns < 0 || ev.time100ns >= duration100ns) continue;
        const int64_t start = static_cast<int64_t>(std::llround(
            static_cast<double>(ev.time100ns) * static_cast<double>(kPcmSourceSampleRate) / 1e7));
        if (start >= im.totalFrames) continue;
        const auto key = std::make_tuple(static_cast<int>(ev.kind), ev.variant, ev.pitch);
        auto it = im.synthCache.find(key);
        if (it == im.synthCache.end()) {
            auto sound = std::make_shared<SynthSound>(
                RenderSynthSound(ev.kind, ev.variant, ev.pitch, kPcmSourceSampleRate));
            it = im.synthCache.emplace(key, std::move(sound)).first;
        }
        if (it->second->frames == 0) continue;
        Impl::Voice v{};
        v.startFrame = start;
        v.sound = it->second.get();
        v.gain = DbToLin(ev.gainDb);
        im.maxVoiceFrames = std::max<int64_t>(im.maxVoiceFrames, static_cast<int64_t>(v.sound->frames));
        im.voices.push_back(v);
    }

    im.duck.clear();
    im.hasDuck = false;
    im.duckState = 0.0;
    im.loud = AudioMixLoudness{};
    im.UpdateMasterGain();
    return ErrorInfo::Success();
}

void AudioMixEngine::Close() {
    Impl& im = *impl_;
    im.isOpen = false;
    im.track = AudioTrack{};
    im.duration100ns = 0;
    im.totalFrames = 0;
    im.resolver = nullptr;
    im.synthEvents.clear();
    im.clipSources.clear();
    im.voices.clear();
    im.synthCache.clear();
    im.duck.clear();
    im.hasDuck = false;
    im.denoiser.reset();
    im.loud = AudioMixLoudness{};
    im.active.clear();
    im.warnings.clear();
    im.warned.clear();
}

bool AudioMixEngine::IsOpen() const noexcept { return impl_->isOpen; }
int64_t AudioMixEngine::Duration100ns() const noexcept { return impl_->duration100ns; }
int64_t AudioMixEngine::TotalFrames() const noexcept { return impl_->totalFrames; }
const std::vector<std::string>& AudioMixEngine::warnings() const noexcept { return impl_->warnings; }

AudioMixLoudness AudioMixEngine::AnalyzeLoudness(
    IBusSource& buses,
    bool measureLoudness,
    const std::atomic<bool>* cancelFlag) {
    Impl& im = *impl_;
    // A gain supplied by the cache (SetLoudnessGainDb) survives a ducking-only
    // analysis pass.
    const AudioMixLoudness previous = im.loud;
    im.loud = AudioMixLoudness{};
    const bool needDuck = im.track.ducking.enabled;
    if (!im.isOpen || (!needDuck && !measureLoudness)) {
        im.loud = previous;
        im.loud.analyzed = im.isOpen;
        im.loud.cancelled = false;
        im.UpdateMasterGain();
        return im.loud;
    }
    if (im.denoiser) im.denoiser->started = false; // sequential pass restarts the history
    const int64_t blocks = im.BlockCount();
    im.duck.assign(static_cast<size_t>(blocks + 1), 0.0f);
    im.hasDuck = false;
    im.duckState = 0.0;

    LoudnessMeter meter;
    std::vector<double> dry(static_cast<size_t>(kHop) * 2);
    std::vector<double> wet(static_cast<size_t>(kHop) * 2);
    std::vector<double> voiceBuf(static_cast<size_t>(kHop) * 2);
    std::vector<double> mix(static_cast<size_t>(kHop) * 2);
    std::vector<double> prevDry;
    std::vector<double> prevWet;
    int64_t prevBlock = -1;
    uint32_t prevN = 0;
    auto emit = [&](const std::vector<double>& pd, const std::vector<double>& pw, int64_t b, uint32_t n) {
        // Interpolate the envelope exactly like Render(): block b spans
        // duck[b] -> duck[b + 1].
        const double db0 = im.DuckGainDb(im.duck[static_cast<size_t>(b)]);
        const double db1 = im.DuckGainDb(im.duck[static_cast<size_t>(std::min<int64_t>(blocks, b + 1))]);
        double peak = 0.0;
        for (uint32_t i = 0; i < n; ++i) {
            const double frac = static_cast<double>(i) / static_cast<double>(n);
            const double dg = DbToLin(db0 + (db1 - db0) * frac);
            const double l = pd[static_cast<size_t>(i) * 2] + pw[static_cast<size_t>(i) * 2] * dg;
            const double r = pd[static_cast<size_t>(i) * 2 + 1] + pw[static_cast<size_t>(i) * 2 + 1] * dg;
            mix[static_cast<size_t>(i) * 2] = l;
            mix[static_cast<size_t>(i) * 2 + 1] = r;
            peak = std::max(peak, std::max(std::abs(l), std::abs(r)));
        }
        if (peak > 0.0) {
            im.loud.samplePeakDbfs = std::max(im.loud.samplePeakDbfs, 20.0 * std::log10(peak / kFullScale));
        }
        if (measureLoudness) meter.Process(mix.data(), n);
    };
    auto abort = [&]() {
        im.loud.cancelled = true;
        im.loud.analyzed = false;
        im.hasDuck = false;
        return im.loud;
    };
    for (int64_t b = 0; b < blocks; ++b) {
        if (cancelFlag && cancelFlag->load()) return abort();
        const int64_t f0 = b * kHop;
        const uint32_t n = static_cast<uint32_t>(std::min<int64_t>(kHop, im.totalFrames - f0));
        if (!im.RenderSpan(buses, f0, n, true, dry.data(), wet.data(), voiceBuf.data(), cancelFlag)) return abort();
        if (prevBlock >= 0) emit(prevDry, prevWet, prevBlock, prevN);
        prevDry.assign(dry.begin(), dry.begin() + static_cast<std::ptrdiff_t>(n) * 2);
        prevWet.assign(wet.begin(), wet.begin() + static_cast<std::ptrdiff_t>(n) * 2);
        prevBlock = b;
        prevN = n;
    }
    if (blocks > 0) {
        // Hold the last envelope value so the final block does not ramp to 0.
        im.duck[static_cast<size_t>(blocks)] = im.duck[static_cast<size_t>(blocks - 1)];
        im.hasDuck = true;
    }
    if (prevBlock >= 0) emit(prevDry, prevWet, prevBlock, prevN);
    im.loud.analyzedFrames = im.totalFrames;
    if (measureLoudness) {
        meter.Flush();
        const int hopCount = static_cast<int>(meter.hops.size());
        // Full windows only. A momentary value needs kLoudMomentaryHops hops
        // (400 ms) and a short-term value kLoudShortTermHops hops (3 s); the
        // head windows shorter than that are not measurements and are skipped
        // (otherwise a click in the first 100 ms counts as a momentary
        // maximum). A signal shorter than one window still measures over what
        // exists, so very short clips are not reported as silent.
        const int firstMomentary = (hopCount >= kLoudMomentaryHops) ? (kLoudMomentaryHops - 1) : 0;
        double maxMomentary = 0.0;
        double maxShortTerm = 0.0;
        std::vector<double> momentary(static_cast<size_t>(std::max(0, hopCount - firstMomentary)), 0.0);
        for (int i = firstMomentary; i < hopCount; ++i) {
            const double ms = meter.MeanSquare(i - (kLoudMomentaryHops - 1), i);
            momentary[static_cast<size_t>(i - firstMomentary)] = ms;
            maxMomentary = std::max(maxMomentary, ms);
        }
        if (hopCount >= kLoudShortTermHops) {
            for (int i = kLoudShortTermHops - 1; i < hopCount; ++i) {
                maxShortTerm = std::max(maxShortTerm, meter.MeanSquare(i - (kLoudShortTermHops - 1), i));
            }
        } else {
            // Shorter than one short-term window: the whole signal is the window.
            maxShortTerm = meter.MeanSquare(0, hopCount - 1);
        }
        im.loud.momentaryMaxLufs = LoudnessMeter::Loudness(maxMomentary);
        im.loud.shortTermMaxLufs = LoudnessMeter::Loudness(maxShortTerm);
        const double absGate = std::pow(10.0, (kLoudnessAbsGateLufs + 0.691) / 10.0);
        double sumGated = 0.0;
        int countGated = 0;
        for (double ms : momentary) {
            if (ms > absGate) {
                sumGated += ms;
                ++countGated;
            }
        }
        if (countGated > 0) {
            const double relGate = (sumGated / static_cast<double>(countGated)) *
                std::pow(10.0, kLoudnessRelativeGateLu / 10.0);
            double sumFinal = 0.0;
            int countFinal = 0;
            for (double ms : momentary) {
                if (ms > absGate && ms > relGate) {
                    sumFinal += ms;
                    ++countFinal;
                }
            }
            if (countFinal > 0) {
                im.loud.gated = true;
                im.loud.integratedLufs = LoudnessMeter::Loudness(sumFinal / static_cast<double>(countFinal));
            }
        }
        if (im.loud.gated) {
            im.loud.gainDb = std::clamp(
                im.track.loudness.targetLufs - im.loud.integratedLufs, kLoudGainMinDb, kLoudGainMaxDb);
        } else {
            im.loud.integratedLufs = kLoudnessAbsGateLufs;
            im.loud.gainDb = 0.0;
        }
        im.loud.gainFromCache = false;
    } else {
        // Ducking-only pass: keep whatever gain the caller supplied, and the
        // cached momentary / short-term maxima that came with it.
        im.loud.gainDb = previous.gainDb;
        im.loud.integratedLufs = previous.integratedLufs;
        im.loud.gainFromCache = previous.gainFromCache;
        im.loud.gated = previous.gated;
        if (previous.gainFromCache) {
            im.loud.momentaryMaxLufs = previous.momentaryMaxLufs;
            im.loud.shortTermMaxLufs = previous.shortTermMaxLufs;
        }
    }
    im.loud.analyzed = true;
    im.loud.cancelled = false;
    im.UpdateMasterGain();
    return im.loud;
}

void AudioMixEngine::SetLoudnessGainDb(
    double gainDb,
    double integratedLufs,
    double momentaryMaxLufs,
    double shortTermMaxLufs,
    double samplePeakDbfs,
    bool gated) {
    Impl& im = *impl_;
    im.loud.gainDb = std::clamp(gainDb, kLoudGainMinDb, kLoudGainMaxDb);
    im.loud.integratedLufs = integratedLufs;
    im.loud.momentaryMaxLufs = momentaryMaxLufs;
    im.loud.shortTermMaxLufs = shortTermMaxLufs;
    im.loud.samplePeakDbfs = std::isfinite(samplePeakDbfs) ? samplePeakDbfs : -120.0;
    im.loud.gated = gated;
    im.loud.gainFromCache = true;
    im.loud.analyzed = true;
    im.UpdateMasterGain();
}

const AudioMixLoudness& AudioMixEngine::Loudness() const noexcept {
    return impl_->loud;
}

std::vector<float> AudioMixEngine::DuckEnvelope() const {
    return impl_->duck;
}

void AudioMixEngine::SetDuckEnvelope(std::vector<float> envelope) {
    Impl& im = *impl_;
    const size_t expected = static_cast<size_t>(std::max<int64_t>(0, im.BlockCount()) + 1);
    if (!im.isOpen || envelope.size() != expected) {
        im.hasDuck = false;
        return;
    }
    im.duck = std::move(envelope);
    im.hasDuck = true;
}

bool AudioMixEngine::HasDuckEnvelope() const noexcept {
    return impl_->hasDuck;
}

double DuckMinLinearGain(const std::vector<float>& duckEnvelope, bool duckingOn, double depthDb) {
    if (!duckingOn) return 1.0;
    float maxD = 0.0f;
    for (float d : duckEnvelope) {
        if (d > maxD) maxD = d;
    }
    const double depth = std::isfinite(depthDb) ? std::max(0.0, depthDb) : 0.0;
    return std::pow(10.0, -depth * std::clamp(static_cast<double>(maxD), 0.0, 1.0) / 20.0);
}

double AudioMixEngine::DuckGainAt(int64_t frame) const noexcept {
    return impl_->DuckGainAt(frame);
}

bool AudioMixEngine::Render(
    int64_t startFrame,
    uint32_t frames,
    int16_t* outStereo,
    IBusSource& buses,
    const std::atomic<bool>* cancelFlag) {
    Impl& im = *impl_;
    if (frames == 0) return true;
    if (!im.isOpen) {
        std::memset(outStereo, 0, static_cast<size_t>(frames) * 2 * sizeof(int16_t));
        return true;
    }
    int16_t* out = outStereo;
    if (startFrame < 0) {
        const int64_t skip = -startFrame;
        const int64_t z = std::min<int64_t>(skip, frames);
        std::memset(out, 0, static_cast<size_t>(z) * 2 * sizeof(int16_t));
        out += static_cast<size_t>(z) * 2;
        frames -= static_cast<uint32_t>(z);
        startFrame = 0;
        if (frames == 0) return true;
    }
    uint32_t done = 0;
    while (done < frames) {
        const int64_t f0 = startFrame + static_cast<int64_t>(done);
        if (f0 >= im.totalFrames) break;
        if (cancelFlag && cancelFlag->load()) return false;
        const int64_t inBlock = f0 - (f0 / kHop) * kHop;
        const uint32_t n = static_cast<uint32_t>(std::min<int64_t>(
            {kHop - inBlock, static_cast<int64_t>(frames - done), im.totalFrames - f0}));
        if (!im.RenderMaster(buses, f0, n, out + static_cast<size_t>(done) * 2, cancelFlag)) return false;
        done += n;
    }
    if (done < frames) {
        std::memset(out + static_cast<size_t>(done) * 2, 0, static_cast<size_t>(frames - done) * 2 * sizeof(int16_t));
    }
    return true;
}

ErrorInfo AudioMixEngine::RenderRange(
    int64_t startFrame,
    int64_t endFrame,
    std::vector<int16_t>& outStereo,
    IBusSource& buses,
    const std::atomic<bool>* cancelFlag,
    const std::function<void(double)>& progress) {
    Impl& im = *impl_;
    outStereo.clear();
    if (!im.isOpen) return ErrorInfo::Make(ErrorCode::InvalidArgument, "音频混音引擎尚未打开。");
    if (startFrame < 0 || endFrame < startFrame) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "渲染范围无效。");
    }
    const int64_t end = std::min(endFrame, im.totalFrames);
    outStereo.assign(static_cast<size_t>(std::max<int64_t>(0, end - startFrame)) * 2, 0);
    constexpr int64_t kChunk = 48000;
    int64_t f = startFrame;
    while (f < end) {
        const uint32_t n = static_cast<uint32_t>(std::min<int64_t>(kChunk, end - f));
        if (!Render(f, n, outStereo.data() + static_cast<size_t>(f - startFrame) * 2, buses, cancelFlag)) {
            return ErrorInfo::Make(ErrorCode::Cancelled, "音频渲染已取消。");
        }
        f += n;
        if (progress && end > startFrame) {
            progress(static_cast<double>(f - startFrame) / static_cast<double>(end - startFrame));
        }
    }
    return ErrorInfo::Success();
}

double AudioMixEngine::SoftLimit(double x, double ceilingLinear) noexcept {
    const double c = std::abs(ceilingLinear);
    if (!(c > 0.0) || !std::isfinite(x)) return 0.0;
    const double ax = std::abs(x);
    const double t = 0.7 * c;
    if (ax <= t) return x;
    const double s = (x < 0.0) ? -1.0 : 1.0;
    return s * (t + (c - t) * std::tanh((ax - t) / (c - t)));
}

// ---------------------------------------------------------------------------
// PackageAudioBusSource
// ---------------------------------------------------------------------------

struct PackageAudioBusSource::Impl {
    struct TrackEntry {
        WavTrackReader reader;
        bool microphone = false;
    };
    struct SourceAudio {
        std::string sourceId;            // entry key (media source id; "<id>/overlay/<clip>" for B-Roll)
        std::string mediaSourceId;       // EditMediaSource id (differs from the key for B-Roll entries)
        bool isScreen = false;
        bool isOverlay = false;          // v0.12 B-Roll entry: MP4 audio of the same file, own reader
        TrackClockModel screenClock{};     // screen media time -> project reference clock
        std::vector<TrackEntry> wavTracks; // package tracks (primary screen only)
        std::unique_ptr<IPcmSource> mp4;   // external media audio
        bool opened = false;
        bool silent = false;
    };
    struct OverlayEntry {
        OverlayVideoClip clip;   // copy: never dangles when the caller edits its timeline
        size_t sourceIndex = 0;  // index into `sources`
    };
    struct Segment {
        EditClipKind kind = EditClipKind::Black;
        int64_t outStart100ns = 0;
        int64_t outEnd100ns = 0;
        EditClip clip;    // copy: never dangles when the caller edits its timeline
    };
    std::vector<Segment> segments;
    std::vector<SourceAudio> sources;
    std::vector<OverlayEntry> overlays;   // v0.12 B-Roll audio (independent volume / fades, speed resample)
    EditTimeline timeline;
    ProjectManifest manifest;
    std::string packageDirUtf8;
    std::vector<std::string>* warnings = nullptr;
    size_t segCursor = 0;
    std::error_code ec;

    SourceAudio* FindById(const std::string& sourceId) {
        for (auto& s : sources) {
            if (s.sourceId == sourceId) return &s;
        }
        return nullptr;
    }

    SourceAudio* FindOrAdd(const std::string& sourceId, bool isScreen) {
        return FindOrAdd(sourceId, sourceId, isScreen, false);
    }

    SourceAudio* FindOrAdd(const std::string& key, const std::string& mediaSourceId, bool isScreen, bool isOverlay) {
        if (SourceAudio* s = FindById(key)) return s;
        SourceAudio s{};
        s.sourceId = key;
        s.mediaSourceId = mediaSourceId;
        s.isScreen = isScreen;
        s.isOverlay = isOverlay;
        sources.push_back(std::move(s));
        return &sources.back();
    }

    const Segment* SegmentAt(int64_t t100ns) {
        if (segments.empty()) return nullptr;
        while (segCursor + 1 < segments.size() && segments[segCursor].outEnd100ns <= t100ns) ++segCursor;
        while (segCursor > 0 && segments[segCursor].outStart100ns > t100ns) --segCursor;
        const Segment& s = segments[segCursor];
        if (t100ns >= s.outStart100ns && t100ns < s.outEnd100ns) return &s;
        for (const auto& seg : segments) {
            if (t100ns >= seg.outStart100ns && t100ns < seg.outEnd100ns) return &seg;
        }
        return nullptr;
    }

    void Warn(const std::string& msg) {
        if (warnings) warnings->push_back(msg);
    }

    // Lazily binds a source's audio on first use (Media Foundation must be
    // started on the calling thread, exactly like the export loop).
    bool OpenSourceAudio(SourceAudio& sa) {
        sa.opened = true;
        if (sa.isScreen) {
            for (const auto& t : manifest.tracks) {
                if (!t.enabled) continue;
                if (t.type != ProjectTrackType::SystemAudio && t.type != ProjectTrackType::Microphone) continue;
                const std::filesystem::path ap = PathFromUtf8(packageDirUtf8) / PathFromUtf8(t.path);
                if (!std::filesystem::is_regular_file(ap, ec)) {
                    Warn("音频轨文件缺失，已跳过：" + t.path);
                    continue;
                }
                TrackEntry entry;
                entry.microphone = (t.type == ProjectTrackType::Microphone);
                entry.reader.relPath = t.path;
                std::string err;
                if (entry.reader.Open(ap, t.sourceTimeScale, t.offset100ns, err)) {
                    sa.wavTracks.push_back(std::move(entry));
                } else {
                    Warn("音频轨已跳过（" + err + "）：" + t.path);
                }
            }
            sa.silent = sa.wavTracks.empty();
            return !sa.silent;
        }
        const EditMediaSource* src = timeline.FindSource(sa.mediaSourceId.empty() ? sa.sourceId : sa.mediaSourceId);
        if (!src) {
            sa.silent = true;
            return false;
        }
        auto sp = ResolveEditSourcePathUtf8(*src, packageDirUtf8);
        if (!sp.Ok()) {
            sa.silent = true;
            return false;
        }
        std::string err;
        sa.mp4 = OpenMediaPcmSourceUtf8(sp.value, src->duration100ns, &err);
        if (sa.mp4) return true;
        sa.silent = true;
        // The primary screen track normally carries no MP4 audio (its sound
        // lives in the package WAV tracks), so a B-Roll layer cut from a screen
        // recording is silently expected to be picture-only.
        if (!(sa.isOverlay && src->kind == EditSourceKind::Screen)) {
            Warn("外部媒体无可用音轨，已按静音处理：" +
                (src->displayName.empty() ? src->path : src->displayName));
        }
        return false;
    }
};

PackageAudioBusSource::PackageAudioBusSource() : impl_(std::make_unique<Impl>()) {}
PackageAudioBusSource::~PackageAudioBusSource() = default;
PackageAudioBusSource::PackageAudioBusSource(PackageAudioBusSource&& other) noexcept = default;
PackageAudioBusSource& PackageAudioBusSource::operator=(PackageAudioBusSource&& other) noexcept = default;

void PackageAudioBusSource::Open(
    const EditTimeline& timeline,
    const ProjectManifest& manifest,
    const std::string& packageDirUtf8,
    std::vector<std::string>* warnings) {
    Impl& im = *impl_;
    im.segments.clear();
    im.sources.clear();
    im.overlays.clear();
    im.segCursor = 0;
    im.timeline = timeline;
    im.manifest = manifest;
    im.packageDirUtf8 = packageDirUtf8;
    im.warnings = warnings;
    const EditMediaSource* primarySource = timeline.PrimaryScreenSource();
    TrackClockModel screenClock{};
    if (const ProjectTrack* screenTrack = FindProjectTrack(manifest, ProjectTrackType::Screen)) {
        screenClock.sourceTimeScale =
            (std::isfinite(screenTrack->sourceTimeScale) && screenTrack->sourceTimeScale > 0.0)
                ? screenTrack->sourceTimeScale : 1.0;
        screenClock.offset100ns = screenTrack->offset100ns;
    }
    for (const EditClip& clip : timeline.clips) {
        Impl::Segment seg{};
        seg.kind = clip.kind;
        seg.outStart100ns = clip.timelineStart100ns;
        seg.outEnd100ns = clip.TimelineEnd100ns();
        seg.clip = clip;
        im.segments.push_back(std::move(seg));
    }
    for (const EditClip& clip : timeline.clips) {
        if (clip.kind != EditClipKind::Media) continue;
        const EditMediaSource* src = timeline.FindSource(clip.sourceId);
        const bool isPrimaryScreen = src && primarySource && src->id == primarySource->id;
        Impl::SourceAudio* sa = im.FindOrAdd(clip.sourceId, isPrimaryScreen);
        if (isPrimaryScreen) sa->screenClock = screenClock;
    }
    // v0.12 B-Roll overlays: one reader per layer ("<source>/overlay/<clip>" key,
    // so a source used on both the main track and as an overlay keeps its own
    // reader), sampled per layer at its own speed / volume / fades.
    for (const OverlayVideoClip& ov : timeline.visual.overlays) {
        Impl::SourceAudio* sa = im.FindOrAdd(ov.sourceId + "/overlay/" + ov.id, ov.sourceId, false, true);
        Impl::OverlayEntry entry{};
        entry.clip = ov;
        entry.sourceIndex = static_cast<size_t>(sa - im.sources.data());
        im.overlays.push_back(std::move(entry));
    }
}

uint32_t PackageAudioBusSource::Fetch(int64_t startFrame, uint32_t frames, int16_t* system, int16_t* microphone) {
    Impl& im = *impl_;
    const size_t cnt = static_cast<size_t>(frames) * 2;
    if (system) std::memset(system, 0, cnt * sizeof(int16_t));
    if (microphone) std::memset(microphone, 0, cnt * sizeof(int16_t));
    if (im.segments.empty() && im.overlays.empty()) return 0;
    for (uint32_t n = 0; n < frames && !im.segments.empty(); ++n) {
        const int64_t t = AudioFrameTime100ns(startFrame + static_cast<int64_t>(n));
        const Impl::Segment* seg = im.SegmentAt(t);
        if (!seg || seg->kind != EditClipKind::Media) continue;
        Impl::SourceAudio* sa = im.FindById(seg->clip.sourceId);
        if (!sa) continue;
        if (sa->silent) continue;
        if (!sa->opened && !im.OpenSourceAudio(*sa)) continue;
        const int64_t srcT = MapOutputTimeToClipSource(seg->clip, t);
        int16_t l = 0;
        int16_t r = 0;
        if (sa->isScreen) {
            // Package tracks follow the primary screen source clock.
            const int64_t ref100ns = sa->screenClock.MapTrackTime100ns(srcT);
            int32_t accSysL = 0, accSysR = 0, accMicL = 0, accMicR = 0;
            for (auto& track : sa->wavTracks) {
                if (!system && !track.microphone) continue;   // microphone-only fetch
                const int64_t track100ns = track.reader.clock.InverseMapTrackTime100ns(ref100ns);
                const double pos = static_cast<double>(track100ns) * static_cast<double>(track.reader.sampleRate) / 1e7;
                if (track.reader.Sample(pos, l, r)) {
                    if (track.microphone) {
                        accMicL += l;
                        accMicR += r;
                    } else {
                        accSysL += l;
                        accSysR += r;
                    }
                }
            }
            if (system) {
                system[n * 2] = static_cast<int16_t>(std::clamp(accSysL, -32768, 32767));
                system[n * 2 + 1] = static_cast<int16_t>(std::clamp(accSysR, -32768, 32767));
            }
            if (microphone) {
                microphone[n * 2] = static_cast<int16_t>(std::clamp(accMicL, -32768, 32767));
                microphone[n * 2 + 1] = static_cast<int16_t>(std::clamp(accMicR, -32768, 32767));
            }
        } else if (sa->mp4 && system) {
            // External media audio only feeds the system bus.
            const double pos = static_cast<double>(srcT) * static_cast<double>(kPcmSourceSampleRate) / 1e7;
            if (sa->mp4->Sample(pos, l, r)) {
                system[n * 2] = l;
                system[n * 2 + 1] = r;
            }
        }
    }
    // v0.12 B-Roll overlays feed the system bus only (programme sound, like the
    // external media audio): each layer samples its own source at
    // clip.SourceTimeAt(t) (speed -> inherent linear resample), scaled by its
    // independent volume and fades, and is summed onto the bus.
    if (system && !im.overlays.empty()) {
        for (const Impl::OverlayEntry& ov : im.overlays) {
            Impl::SourceAudio& sa = im.sources[ov.sourceIndex];
            const int64_t clipStart = ov.clip.start100ns;
            const int64_t clipEnd = ov.clip.End100ns();
            if (AudioFrameTime100ns(startFrame + static_cast<int64_t>(frames) - 1) < clipStart ||
                AudioFrameTime100ns(startFrame) >= clipEnd) {
                continue;
            }
            if (sa.silent) continue;
            if (!sa.opened && !im.OpenSourceAudio(sa)) continue;
            if (!sa.mp4) continue;
            const double baseVol = std::clamp(ov.clip.volume, 0.0, 1.0);
            for (uint32_t n = 0; n < frames; ++n) {
                const int64_t t = AudioFrameTime100ns(startFrame + static_cast<int64_t>(n));
                if (t < clipStart || t >= clipEnd) continue;
                const double vol = baseVol *
                    VisualClipFadeAt(t, clipStart, clipEnd, ov.clip.fadeIn100ns, ov.clip.fadeOut100ns);
                if (vol <= 0.0) continue;
                const int64_t srcT = ov.clip.SourceTimeAt(t);
                const double pos = static_cast<double>(srcT) * static_cast<double>(kPcmSourceSampleRate) / 1e7;
                int16_t l = 0;
                int16_t r = 0;
                if (!sa.mp4->Sample(pos, l, r)) continue;
                system[n * 2] = static_cast<int16_t>(std::clamp(
                    static_cast<int32_t>(system[n * 2]) + static_cast<int32_t>(std::lround(l * vol)), -32768, 32767));
                system[n * 2 + 1] = static_cast<int16_t>(std::clamp(
                    static_cast<int32_t>(system[n * 2 + 1]) + static_cast<int32_t>(std::lround(r * vol)), -32768, 32767));
            }
        }
    }
    return 3u;
}

// ---------------------------------------------------------------------------
// Audio source set
// ---------------------------------------------------------------------------

std::shared_ptr<AudioSourceSet> OpenTimelineAudioSources(
    const AudioTrack& track,
    const std::string& packageDirUtf8,
    const std::atomic<bool>* cancelFlag) {
    // Media Foundation must be started on the calling thread (the export
    // thread's ScopedMfInit covers this); the readers stay alive through the
    // resolver closure.
    struct Holder {
        std::vector<std::unique_ptr<IPcmSource>> readers;
        std::map<std::string, IPcmSource*> byId;
    };
    auto set = std::make_shared<AudioSourceSet>();
    auto holder = std::make_shared<Holder>();
    for (const AudioFileSource& src : track.sources) {
        if (cancelFlag && cancelFlag->load()) {
            set->cancelled = true;
            break;
        }
        const std::string label = src.displayName.empty() ? src.path : src.displayName;
        auto p = ResolveAudioSourcePathUtf8(src, packageDirUtf8);
        if (!p.Ok()) {
            set->warnings.push_back("音频源路径无效，已按静音处理：" + label + "（" + p.error.message + "）");
            continue;
        }
        std::string err;
        std::unique_ptr<IPcmSource> reader = OpenMediaPcmSourceUtf8(p.value, src.duration100ns, &err);
        if (!reader) {
            set->warnings.push_back("音频源无法解码，已按静音处理：" + label +
                (err.empty() ? std::string() : "（" + err + "）"));
            continue;
        }
        holder->byId[src.id] = reader.get();
        holder->readers.push_back(std::move(reader));
    }
    set->resolver = [holder](const std::string& sourceId) -> IPcmSource* {
        auto it = holder->byId.find(sourceId);
        return it == holder->byId.end() ? nullptr : it->second;
    };
    return set;
}

std::vector<SynthEvent> BuildTimelineSynthEvents(
    const EditTimeline& timeline,
    const std::vector<KeyEventRecord>& keyEvents,
    const std::vector<MouseEventRecord>& mouseEvents) {
    std::vector<SynthEvent> events;
    if (timeline.audio.synth.enabled) {
        std::vector<KeyEventRecord> keys = RemapKeyEventsToOutputClock(timeline, keyEvents);
        std::vector<MouseEventRecord> mouse = RemapMouseEventsToOutputClock(timeline, mouseEvents);
        std::vector<std::pair<int64_t, int64_t>> zooms;
        zooms.reserve(timeline.motion.zooms.size());
        for (const ZoomClip& z : timeline.motion.zooms) zooms.emplace_back(z.start100ns, z.End100ns());
        SynthEventInputs in;
        in.keyEvents = &keys;
        in.mouseEvents = &mouse;
        in.zoomIntervals = &zooms;
        in.timelineDuration100ns = timeline.Duration100ns();
        events = BuildSynthEvents(timeline.audio.synth, in);
    }
    // v0.14 HTML motion clips carry their own procedural sound design, which
    // is independent of the sound synth switch above.
    std::vector<SynthEvent> html = BuildHtmlMotionSynthEvents(timeline);
    if (!html.empty()) {
        if (events.empty()) {
            events = std::move(html);
        } else {
            events.insert(events.end(), html.begin(), html.end());
            std::stable_sort(events.begin(), events.end(), [](const SynthEvent& a, const SynthEvent& b) { return a.time100ns < b.time100ns; });
        }
    }
    return events;
}

} // namespace mortalsc
