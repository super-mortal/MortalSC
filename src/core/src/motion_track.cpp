// v0.9 camera motion model: easing, zoom / 3D / opening evaluation, Auto-Zoom
// generation, motion clip copy / paste, ripple remap, validation and
// persistence.
//
// Every evaluation is a pure function of (track, output time, context) and
// uses closed-form math (plus fixed-iteration bisection where no closed form
// exists), so the editor preview and the MP4 exporter compute exactly the
// same per-frame state on every machine.

#include "mortalsc/motion_track.h"

#include "mortalsc/edit_timeline.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace mortalsc {

namespace {

constexpr double kTiny = 1e-12;
constexpr double kSpringSettleEpsilon = 0.01;   // within 1 % of the target at t = 1
constexpr int kSpringBisectionIterations = 80;
constexpr double kViewCompareEpsilon = 1e-6;

std::string TrimCopy(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= ' ') ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
    return s.substr(a, b - a);
}

std::string LowerCopy(const std::string& s) {
    std::string r = s;
    for (char& c : r) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return r;
}

bool SameToken(const std::string& text, std::initializer_list<const char*> tokens) {
    const std::string t = LowerCopy(TrimCopy(text));
    for (const char* token : tokens) {
        if (t == token) return true;
    }
    return false;
}

inline double Clamp01(double v) noexcept {
    if (!(v > 0.0)) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

// ---------------------------------------------------------------------------
// Easing
// ---------------------------------------------------------------------------

// Step response of a unit-natural-frequency damped oscillator at scaled time
// tau = omega * t: 1 - e^(-z tau) (cos(s tau) + z/s sin(s tau)).
double SpringStepResponse(double tau, double damping) noexcept {
    if (tau <= 0.0) return 0.0;
    const double z = damping;
    const double e = std::exp(-z * tau);
    if (z < 1.0 - 1e-9) {
        const double s = std::sqrt(1.0 - z * z);
        return 1.0 - e * (std::cos(s * tau) + (z / s) * std::sin(s * tau));
    }
    if (z > 1.0 + 1e-9) {
        const double s = std::sqrt(z * z - 1.0);
        return 1.0 - e * (std::cosh(s * tau) + (z / s) * std::sinh(s * tau));
    }
    return 1.0 - e * (1.0 + tau);
}

// Natural frequency so that the response is within kSpringSettleEpsilon of 1
// at t = 1. Under-damped: the decay envelope e^(-z w) reaches the epsilon at
// t = 1 (closed form). Critically / over-damped: the response is monotone,
// so w is found by bisection on 1 - x(1) == epsilon.
double SpringNaturalFrequency(double damping) noexcept {
    const double z = std::clamp(damping, 0.5, 2.0);
    if (z < 1.0) {
        return std::log(1.0 / kSpringSettleEpsilon) / z;
    }
    double lo = 1.0;
    double hi = 64.0;
    for (int i = 0; i < kSpringBisectionIterations; ++i) {
        const double mid = 0.5 * (lo + hi);
        if (1.0 - SpringStepResponse(mid, z) > kSpringSettleEpsilon) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return 0.5 * (lo + hi);
}

double EvaluateSpring(double t, double damping) noexcept {
    const double w = SpringNaturalFrequency(damping);
    const double end = SpringStepResponse(w, damping);
    if (std::fabs(end) < kTiny) return t;
    return SpringStepResponse(w * t, damping) / end;
}

inline double BezierTerm1D(double v1, double v2, double u) noexcept {
    const double m = 1.0 - u;
    return 3.0 * m * m * u * v1 + 3.0 * m * u * u * v2 + u * u * u;
}

// CSS cubic-bezier: control points (x1, y1) and (x2, y2) between (0, 0) and
// (1, 1). Solves x(u) = t (x is monotone for x1, x2 in [0, 1]) and returns
// y(u); the eased value may overshoot for y outside [0, 1].
double EvaluateBezier(double t, const MotionEasingParams& p) noexcept {
    const double x1 = std::clamp(p.bezierX1, 0.0, 1.0);
    const double x2 = std::clamp(p.bezierX2, 0.0, 1.0);
    const double y1 = p.bezierY1;
    const double y2 = p.bezierY2;
    double u = t;
    bool converged = false;
    for (int i = 0; i < 8; ++i) {
        const double x = BezierTerm1D(x1, x2, u) - t;
        if (std::fabs(x) < 1e-7) {
            converged = true;
            break;
        }
        const double m = 1.0 - u;
        const double dx = 3.0 * m * m * x1 + 6.0 * m * u * (x2 - x1) + 3.0 * u * u * (1.0 - x2);
        if (std::fabs(dx) < 1e-9) break;
        const double next = u - x / dx;
        if (next < 0.0 || next > 1.0) break;
        u = next;
    }
    if (!converged) {
        double lo = 0.0;
        double hi = 1.0;
        for (int i = 0; i < 48; ++i) {
            u = 0.5 * (lo + hi);
            if (BezierTerm1D(x1, x2, u) < t) lo = u; else hi = u;
        }
        u = 0.5 * (lo + hi);
    }
    return BezierTerm1D(y1, y2, u);
}

// ---------------------------------------------------------------------------
// View interpolation
// ---------------------------------------------------------------------------

struct ZoomView {
    double zoom = 1.0;
    double cx = 0.5;
    double cy = 0.5;
};

// Zoom is interpolated in log space so the perceived speed is uniform.
ZoomView LerpZoomView(const ZoomView& a, const ZoomView& b, double e) noexcept {
    ZoomView r{};
    const double la = std::log(std::max(a.zoom, kMotionMinZoom));
    const double lb = std::log(std::max(b.zoom, kMotionMinZoom));
    r.zoom = std::exp(la + (lb - la) * e);
    r.cx = a.cx + (b.cx - a.cx) * e;
    r.cy = a.cy + (b.cy - a.cy) * e;
    return r;
}

Motion3dValues Lerp3dValues(const Motion3dValues& a, const Motion3dValues& b, double e) noexcept {
    Motion3dValues r{};
    r.pitchDeg = a.pitchDeg + (b.pitchDeg - a.pitchDeg) * e;
    r.yawDeg = a.yawDeg + (b.yawDeg - a.yawDeg) * e;
    r.rollDeg = a.rollDeg + (b.rollDeg - a.rollDeg) * e;
    r.perspective = a.perspective + (b.perspective - a.perspective) * e;
    r.zoom = a.zoom + (b.zoom - a.zoom) * e;
    r.offsetX = a.offsetX + (b.offsetX - a.offsetX) * e;
    r.offsetY = a.offsetY + (b.offsetY - a.offsetY) * e;
    return r;
}

template <typename TClip>
bool IsSeamlessPair(const TClip& prev, const TClip& next) noexcept {
    const int64_t gap = next.start100ns - prev.End100ns();
    return gap >= 0 && gap <= kMotionSeamlessRefocusGap100ns;
}

template <typename TClip>
int64_t ClampedTransitionIn(const TClip& c) noexcept {
    return std::clamp<int64_t>(c.transitionIn100ns, 0, c.duration100ns / 2);
}

template <typename TClip>
int64_t ClampedTransitionOut(const TClip& c) noexcept {
    return std::clamp<int64_t>(c.transitionOut100ns, 0, c.duration100ns / 2);
}

template <typename TClip>
size_t ActiveClipIndex(const std::vector<TClip>& clips, int64_t t) noexcept {
    // Latest clip whose start <= t (clips are sorted); 0 when t is before all.
    size_t lo = 0;
    size_t hi = clips.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (clips[mid].start100ns <= t) lo = mid + 1; else hi = mid;
    }
    return lo == 0 ? 0 : lo - 1;
}

// ---------------------------------------------------------------------------
// Auto-Zoom evaluation
// ---------------------------------------------------------------------------

// Hold state of a zoom clip at absolute time t (SlowPush keeps zooming across
// the whole clip so the entry / exit transitions stay continuous).
ZoomView ZoomHoldView(const ZoomClip& c, int64_t t) noexcept {
    ZoomView v{};
    v.zoom = c.zoom;
    if (c.holdMode == ZoomHoldMode::SlowPush && c.duration100ns > 0) {
        const double p = Clamp01(static_cast<double>(t - c.start100ns) / static_cast<double>(c.duration100ns));
        v.zoom *= 1.0 + (c.pushZoom - 1.0) * p;
    }
    v.cx = Clamp01(c.focusX);
    v.cy = Clamp01(c.focusY);
    if (!(v.zoom >= kMotionMinZoom)) v.zoom = kMotionMinZoom;
    return v;
}

ZoomView ZoomClipViewAt(
    const std::vector<ZoomClip>& clips,
    size_t idx,
    const ZoomView& incoming,
    int64_t t) noexcept
{
    const ZoomClip& c = clips[idx];
    const int64_t in = ClampedTransitionIn(c);
    const int64_t out = ClampedTransitionOut(c);
    const int64_t coreStart = c.start100ns + in;
    const int64_t coreEnd = c.End100ns() - out;

    ZoomView target{};   // identity
    int64_t segEnd = c.End100ns();
    if (idx + 1 < clips.size() && IsSeamlessPair(c, clips[idx + 1])) {
        const ZoomClip& n = clips[idx + 1];
        target = ZoomHoldView(n, n.start100ns + ClampedTransitionIn(n));
        segEnd = n.start100ns + ClampedTransitionIn(n);
    }
    if (t < c.start100ns) return incoming;
    if (t < coreStart) {
        const double e = EvaluateMotionEasing(
            c.easing,
            static_cast<double>(t - c.start100ns) / static_cast<double>(in),
            c.easingParams);
        return LerpZoomView(incoming, ZoomHoldView(c, t), e);
    }
    if (t < coreEnd) return ZoomHoldView(c, t);
    if (t < segEnd && segEnd > coreEnd) {
        const double e = EvaluateMotionEasing(
            c.easing,
            static_cast<double>(t - coreEnd) / static_cast<double>(segEnd - coreEnd),
            c.easingParams);
        return LerpZoomView(ZoomHoldView(c, t), target, e);
    }
    return target;
}

ZoomView EvaluateZoomView(const std::vector<ZoomClip>& clips, int64_t t) noexcept {
    const ZoomView identity{};
    if (clips.empty() || t < clips.front().start100ns) return identity;
    const size_t j = ActiveClipIndex(clips, t);
    // Incoming state of clip j: the previous clip's value at clips[j].start
    // when the two are seamless (the previous clip's own incoming state is
    // computed the same way, so the chain stays continuous).
    ZoomView prevIncoming = identity;
    ZoomView incoming = identity;
    for (size_t i = 1; i <= j; ++i) {
        if (IsSeamlessPair(clips[i - 1], clips[i])) {
            incoming = ZoomClipViewAt(clips, i - 1, prevIncoming, clips[i].start100ns);
        } else {
            incoming = identity;
        }
        prevIncoming = incoming;
    }
    return ZoomClipViewAt(clips, j, incoming, t);
}

// ---------------------------------------------------------------------------
// 3D clip evaluation
// ---------------------------------------------------------------------------

Motion3dValues KeyframeValuesAt(const Motion3dClip& c, int64_t tLocal) noexcept {
    const auto& kf = c.keyframes;
    if (kf.empty()) return Motion3dValues{};
    if (tLocal <= kf.front().time100ns) return kf.front().values;
    for (size_t i = 0; i + 1 < kf.size(); ++i) {
        if (tLocal < kf[i + 1].time100ns) {
            const double span = static_cast<double>(kf[i + 1].time100ns - kf[i].time100ns);
            if (span <= 0.0) return kf[i + 1].values;
            const double p = static_cast<double>(tLocal - kf[i].time100ns) / span;
            const double e = EvaluateMotionEasing(kf[i].easing, p, kf[i].easingParams);
            return Lerp3dValues(kf[i].values, kf[i + 1].values, e);
        }
    }
    return kf.back().values;   // last keyframe holds until the clip ends
}

Motion3dValues Clip3dViewAt(
    const std::vector<Motion3dClip>& clips,
    size_t idx,
    const Motion3dValues& incoming,
    int64_t t) noexcept
{
    const Motion3dClip& c = clips[idx];
    const int64_t in = ClampedTransitionIn(c);
    const int64_t out = ClampedTransitionOut(c);
    const int64_t coreStart = c.start100ns + in;
    const int64_t coreEnd = c.End100ns() - out;
    const int64_t tLocal = t - c.start100ns;

    Motion3dValues target{};
    int64_t segEnd = c.End100ns();
    if (idx + 1 < clips.size() && IsSeamlessPair(c, clips[idx + 1])) {
        const Motion3dClip& n = clips[idx + 1];
        target = KeyframeValuesAt(n, ClampedTransitionIn(n));
        segEnd = n.start100ns + ClampedTransitionIn(n);
    }
    if (t < c.start100ns) return incoming;
    if (t < coreStart) {
        const double e = EvaluateMotionEasing(
            MotionEasing::Cubic,
            static_cast<double>(t - c.start100ns) / static_cast<double>(in),
            MotionEasingParams{});
        return Lerp3dValues(incoming, KeyframeValuesAt(c, tLocal), e);
    }
    if (t < coreEnd) return KeyframeValuesAt(c, tLocal);
    if (t < segEnd && segEnd > coreEnd) {
        const double e = EvaluateMotionEasing(
            MotionEasing::Cubic,
            static_cast<double>(t - coreEnd) / static_cast<double>(segEnd - coreEnd),
            MotionEasingParams{});
        return Lerp3dValues(KeyframeValuesAt(c, tLocal), target, e);
    }
    return target;
}

Motion3dValues Evaluate3dView(const std::vector<Motion3dClip>& clips, int64_t t) noexcept {
    const Motion3dValues identity{};
    if (clips.empty() || t < clips.front().start100ns) return identity;
    const size_t j = ActiveClipIndex(clips, t);
    Motion3dValues prevIncoming{};
    Motion3dValues incoming{};
    for (size_t i = 1; i <= j; ++i) {
        if (IsSeamlessPair(clips[i - 1], clips[i])) {
            incoming = Clip3dViewAt(clips, i - 1, prevIncoming, clips[i].start100ns);
        } else {
            incoming = identity;
        }
        prevIncoming = incoming;
    }
    return Clip3dViewAt(clips, j, incoming, t);
}

// ---------------------------------------------------------------------------
// Validation helpers
// ---------------------------------------------------------------------------

bool IsFiniteIn(double v, double lo, double hi) noexcept {
    return std::isfinite(v) && v >= lo && v <= hi;
}

bool EasingParamsValid(const MotionEasingParams& p) noexcept {
    if (!IsFiniteIn(p.springDampingRatio, 0.5, 2.0)) return false;
    if (!IsFiniteIn(p.bezierX1, 0.0, 1.0) || !IsFiniteIn(p.bezierX2, 0.0, 1.0)) return false;
    if (!IsFiniteIn(p.bezierY1, -1.0, 2.0) || !IsFiniteIn(p.bezierY2, -1.0, 2.0)) return false;
    return true;
}

ErrorInfo MotionError(const std::string& what) {
    return ErrorInfo::Make(ErrorCode::InvalidArgument, "运镜数据无效：" + what);
}

std::string IdQuoted(const std::string& id) {
    return "\"" + id + "\"";
}

// Every id already used by the timeline (clips / sources / markers / motion).
void CollectUsedIds(const EditTimeline& t, std::vector<std::string>& out) {
    for (const auto& c : t.clips) out.push_back(c.id);
    for (const auto& s : t.sources) out.push_back(s.id);
    for (const auto& m : t.markers) out.push_back(m.id);
    for (const auto& z : t.motion.zooms) out.push_back(z.id);
    for (const auto& c : t.motion.clips3d) out.push_back(c.id);
}

// Smallest free "<prefix>-<n>" id (n >= 1) not used by any timeline entity.
std::string MakeUniqueMotionId(const EditTimeline& t, const char* prefix) {
    std::vector<bool> used;
    auto note = [&](const std::string& id) {
        const std::string p = std::string(prefix) + "-";
        if (id.size() <= p.size() || id.compare(0, p.size(), p) != 0) return;
        int64_t n = 0;
        bool ok = true;
        for (size_t i = p.size(); i < id.size(); ++i) {
            if (id[i] < '0' || id[i] > '9') { ok = false; break; }
            n = n * 10 + (id[i] - '0');
            if (n > 10'000'000) { ok = false; break; }
        }
        if (!ok || n < 1) return;
        if (static_cast<size_t>(n) >= used.size()) used.resize(static_cast<size_t>(n) + 1, false);
        used[static_cast<size_t>(n)] = true;
    };
    std::vector<std::string> ids;
    CollectUsedIds(t, ids);
    for (const auto& id : ids) note(id);
    for (size_t n = 1;; ++n) {
        if (n >= used.size() || !used[n]) {
            return std::string(prefix) + "-" + std::to_string(n);
        }
    }
}

bool IntervalsOverlap(int64_t aStart, int64_t aEnd, int64_t bStart, int64_t bEnd) noexcept {
    return aStart < bEnd && bStart < aEnd;
}

} // namespace

// ---------------------------------------------------------------------------
// Enums
// ---------------------------------------------------------------------------

const char* ToString(MotionEasing easing) noexcept {
    switch (easing) {
        case MotionEasing::Linear: return "linear";
        case MotionEasing::Quad: return "quad";
        case MotionEasing::Cubic: return "cubic";
        case MotionEasing::Quint: return "quint";
        case MotionEasing::Spring: return "spring";
        case MotionEasing::Bezier: return "bezier";
    }
    return "linear";
}

bool ParseMotionEasing(const std::string& text, MotionEasing& out) noexcept {
    const std::string t = LowerCopy(TrimCopy(text));
    if (t == "linear" || t == "line") { out = MotionEasing::Linear; return true; }
    if (t == "quad" || t == "quadratic") { out = MotionEasing::Quad; return true; }
    if (t == "cubic") { out = MotionEasing::Cubic; return true; }
    if (t == "quint" || t == "quintic") { out = MotionEasing::Quint; return true; }
    if (t == "spring") { out = MotionEasing::Spring; return true; }
    if (t == "bezier" || t == "cubic-bezier" || t == "cubic_bezier") { out = MotionEasing::Bezier; return true; }
    return false;
}

const char* ToString(ZoomHoldMode mode) noexcept {
    return mode == ZoomHoldMode::SlowPush ? "slowpush" : "hold";
}

bool ParseZoomHoldMode(const std::string& text, ZoomHoldMode& out) noexcept {
    if (SameToken(text, {"hold"})) { out = ZoomHoldMode::Hold; return true; }
    if (SameToken(text, {"slowpush", "slow_push", "slow-push", "push"})) { out = ZoomHoldMode::SlowPush; return true; }
    return false;
}

const char* ToString(OpeningPreset preset) noexcept {
    switch (preset) {
        case OpeningPreset::None: return "none";
        case OpeningPreset::Gather: return "gather";
        case OpeningPreset::Slide: return "slide";
        case OpeningPreset::Light3d: return "light3d";
    }
    return "none";
}

bool ParseOpeningPreset(const std::string& text, OpeningPreset& out) noexcept {
    if (SameToken(text, {"none", "off"})) { out = OpeningPreset::None; return true; }
    if (SameToken(text, {"gather"})) { out = OpeningPreset::Gather; return true; }
    if (SameToken(text, {"slide"})) { out = OpeningPreset::Slide; return true; }
    if (SameToken(text, {"light3d", "light_3d", "light-3d", "3d"})) { out = OpeningPreset::Light3d; return true; }
    return false;
}

const char* ToString(MotionClipKind kind) noexcept {
    return kind == MotionClipKind::ThreeD ? "3d" : "zoom";
}

bool ParseMotionClipKind(const std::string& text, MotionClipKind& out) noexcept {
    if (SameToken(text, {"zoom", "autozoom", "auto-zoom"})) { out = MotionClipKind::Zoom; return true; }
    if (SameToken(text, {"3d", "threed", "three_d", "motion3d", "clip3d"})) { out = MotionClipKind::ThreeD; return true; }
    return false;
}

double EvaluateMotionEasing(MotionEasing easing, double t, const MotionEasingParams& params) noexcept {
    if (std::isnan(t) || t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    double v = t;
    switch (easing) {
        case MotionEasing::Linear:
            v = t;
            break;
        case MotionEasing::Quad:
            v = (t < 0.5) ? 2.0 * t * t : 1.0 - std::pow(-2.0 * t + 2.0, 2.0) / 2.0;
            break;
        case MotionEasing::Cubic:
            v = (t < 0.5) ? 4.0 * t * t * t : 1.0 - std::pow(-2.0 * t + 2.0, 3.0) / 2.0;
            break;
        case MotionEasing::Quint:
            v = (t < 0.5) ? 16.0 * t * t * t * t * t : 1.0 - std::pow(-2.0 * t + 2.0, 5.0) / 2.0;
            break;
        case MotionEasing::Spring:
            v = EvaluateSpring(t, params.springDampingRatio);
            break;
        case MotionEasing::Bezier:
            v = EvaluateBezier(t, params);
            break;
    }
    if (std::isnan(v)) return t;
    return std::clamp(v, -0.25, 1.25);
}

// ---------------------------------------------------------------------------
// MotionTrack
// ---------------------------------------------------------------------------

const ZoomClip* MotionTrack::FindZoom(const std::string& id) const noexcept {
    for (const auto& z : zooms) {
        if (z.id == id) return &z;
    }
    return nullptr;
}

const Motion3dClip* MotionTrack::FindClip3d(const std::string& id) const noexcept {
    for (const auto& c : clips3d) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

void MotionTrack::Sort() noexcept {
    auto byStart = [](const auto& a, const auto& b) noexcept {
        if (a.start100ns != b.start100ns) return a.start100ns < b.start100ns;
        return a.id < b.id;
    };
    std::stable_sort(zooms.begin(), zooms.end(), byStart);
    std::stable_sort(clips3d.begin(), clips3d.end(), byStart);
    for (auto& c : clips3d) {
        std::stable_sort(c.keyframes.begin(), c.keyframes.end(), [](const Motion3dKeyframe& a, const Motion3dKeyframe& b) noexcept {
            return a.time100ns < b.time100ns;
        });
    }
}

bool IsMotionIdentity(const MotionTrack& track) noexcept {
    const OpeningSettings& o = track.opening;
    const bool openingActive = o.preset != OpeningPreset::None && o.duration100ns > 0;
    return track.zooms.empty()
        && track.clips3d.empty()
        && !openingActive
        && !(track.parallax.enabled && track.parallax.strengthDeg > 0.0)
        && !track.vignette.enabled
        && !track.motionBlur.enabled
        && !track.dof.enabled;
}

bool MotionViewState::IsIdentity() const noexcept {
    return zoom == 1.0 && centerX == 0.5 && centerY == 0.5
        && pitchDeg == 0.0 && yawDeg == 0.0 && rollDeg == 0.0 && perspective == 0.0
        && vignette == 0.0 && dof == 0.0
        && screenAlpha == 1.0 && screenScale == 1.0
        && screenOffsetX == 0.0 && screenOffsetY == 0.0
        && screenYawDeg == 0.0 && screenPitchDeg == 0.0 && screenRollDeg == 0.0
        && screenPerspective == 0.0;
}

bool MotionViewState::NearlyEquals(const MotionViewState& o) const noexcept {
    const auto eq = [](double a, double b) noexcept { return std::fabs(a - b) <= kViewCompareEpsilon; };
    return eq(zoom, o.zoom) && eq(centerX, o.centerX) && eq(centerY, o.centerY)
        && eq(pitchDeg, o.pitchDeg) && eq(yawDeg, o.yawDeg) && eq(rollDeg, o.rollDeg)
        && eq(perspective, o.perspective) && eq(vignette, o.vignette) && eq(dof, o.dof)
        && eq(screenAlpha, o.screenAlpha) && eq(screenScale, o.screenScale)
        && eq(screenOffsetX, o.screenOffsetX) && eq(screenOffsetY, o.screenOffsetY)
        && eq(screenYawDeg, o.screenYawDeg) && eq(screenPitchDeg, o.screenPitchDeg)
        && eq(screenRollDeg, o.screenRollDeg) && eq(screenPerspective, o.screenPerspective);
}

// ---------------------------------------------------------------------------
// Evaluation
// ---------------------------------------------------------------------------

namespace {

MotionEasing OpeningEasing(OpeningPreset preset) noexcept {
    switch (preset) {
        case OpeningPreset::Gather: return MotionEasing::Quad;
        case OpeningPreset::Slide: return MotionEasing::Cubic;
        case OpeningPreset::Light3d: return MotionEasing::Quint;
        case OpeningPreset::None: break;
    }
    return MotionEasing::Linear;
}

} // namespace

OpeningState EvaluateOpeningState(
    const OpeningSettings& opening,
    int64_t timeline100ns,
    const MotionEvalContext& ctx) noexcept
{
    OpeningState s{};
    if (opening.preset == OpeningPreset::None || opening.duration100ns <= 0 || timeline100ns < 0) {
        return s;
    }
    const int64_t stagger = std::max<int64_t>(0, opening.stagger100ns);
    const bool screenActive = timeline100ns < opening.duration100ns;
    const bool cameraActive = opening.animateCamera && timeline100ns < opening.duration100ns + stagger;
    if (!screenActive && !cameraActive) return s;
    s.active = true;

    const double dur = static_cast<double>(opening.duration100ns);
    const double pS = screenActive ? Clamp01(static_cast<double>(timeline100ns) / dur) : 1.0;
    const double pC = cameraActive ? Clamp01(static_cast<double>(timeline100ns - stagger) / dur) : 1.0;
    const MotionEasing easing = OpeningEasing(opening.preset);
    const MotionEasingParams params{};
    const double eS = EvaluateMotionEasing(easing, pS, params);
    const double eC = EvaluateMotionEasing(easing, pC, params);

    if (opening.animateScreen && screenActive) {
        s.screenAlpha = Clamp01(pS / 0.4);
        switch (opening.preset) {
            case OpeningPreset::Gather:
                s.screenScale = 0.86 + 0.14 * eS;
                s.screenOffsetY = 0.06 * (1.0 - eS);
                break;
            case OpeningPreset::Slide:
                s.screenOffsetX = 0.12 * (1.0 - eS);
                break;
            case OpeningPreset::Light3d:
                s.screenYawDeg = -16.0 * (1.0 - eS);
                s.screenPitchDeg = 7.0 * (1.0 - eS);
                s.screenPerspective = 0.55 * (1.0 - eS);
                s.screenScale = 0.92 + 0.08 * eS;
                break;
            case OpeningPreset::None:
                break;
        }
    }

    if (opening.animateCamera && cameraActive && pC < 1.0) {
        s.camera.enabled = true;
        switch (opening.preset) {
            case OpeningPreset::Gather: {
                s.camera.scale = 0.4 + 0.6 * eC;
                const double pipX = ctx.hasCameraPip ? ctx.pipCenterX : 0.5;
                const double pipY = ctx.hasCameraPip ? ctx.pipCenterY : 0.5;
                s.camera.offsetX = (pipX - 0.5) * (1.0 - eC);
                s.camera.offsetY = (pipY - 0.5) * (1.0 - eC);
                break;
            }
            case OpeningPreset::Slide:
                s.camera.offsetX = -0.15 * (1.0 - eC);
                break;
            case OpeningPreset::Light3d:
                s.camera.scale = 0.6 + 0.4 * eC;
                s.camera.offsetX = 0.08 * (1.0 - eC);
                break;
            case OpeningPreset::None:
                break;
        }
    }

    if (opening.showPoster && screenActive) {
        s.poster.enabled = true;
        if (pS < 0.3) {
            s.poster.alpha = Clamp01(pS / 0.3);
        } else if (pS < 0.6) {
            s.poster.alpha = 1.0;
        } else {
            s.poster.alpha = 1.0 - Clamp01((pS - 0.6) / 0.4);
        }
        switch (opening.preset) {
            case OpeningPreset::Gather:
                s.poster.scale = 1.10 - 0.10 * eS;
                break;
            case OpeningPreset::Slide:
                s.poster.offsetX = -0.08 * (1.0 - eS);
                break;
            case OpeningPreset::Light3d:
                s.poster.yawDeg = 12.0 * (1.0 - eS);
                s.poster.scale = 1.04 - 0.04 * eS;
                break;
            case OpeningPreset::None:
                break;
        }
    }
    return s;
}

namespace {

// Size (canvas pixels) of the zoom viewport: the canvas scaled by 1 / zoom
// (ComputeMotionViewport). The warp maps it uniformly onto the whole canvas,
// so it has the canvas aspect; the letterbox size stands in when the canvas
// is unknown.
MotionRectD ViewportSize(double zoom, const MotionEvalContext& ctx) noexcept {
    const double lbW = static_cast<double>(ctx.letterbox.right) - static_cast<double>(ctx.letterbox.left);
    const double lbH = static_cast<double>(ctx.letterbox.bottom) - static_cast<double>(ctx.letterbox.top);
    MotionRectD v{};
    v.width = ((ctx.canvasWidth > 0) ? static_cast<double>(ctx.canvasWidth) : lbW) / zoom;
    v.height = ((ctx.canvasHeight > 0) ? static_cast<double>(ctx.canvasHeight) : lbH) / zoom;
    return v;
}

} // namespace

MotionViewState EvaluateMotionState(
    const EditTimeline& timeline,
    int64_t timeline100ns,
    const MotionEvalContext& ctx) noexcept
{
    MotionViewState s{};
    const MotionTrack& track = timeline.motion;

    const ZoomView zv = EvaluateZoomView(track.zooms, timeline100ns);
    const Motion3dValues v3 = Evaluate3dView(track.clips3d, timeline100ns);
    s.pitchDeg = v3.pitchDeg;
    s.yawDeg = v3.yawDeg;
    s.rollDeg = v3.rollDeg;
    s.perspective = Clamp01(v3.perspective);

    const double totalZoom = std::max(kMotionMinZoom, zv.zoom * std::max(v3.zoom, 0.01));
    s.zoom = totalZoom;

    // Edge-safe focus: the viewport keeps `edgeSafeInset * min(w, h)` source
    // pixels away from the picture border whenever the zoom leaves room. The
    // letterbox has the source aspect, so its size stands in for the source
    // size and the normalized clamp is identical.
    double fx = zv.cx;
    double fy = zv.cy;
    const double lbW = static_cast<double>(ctx.letterbox.right) - static_cast<double>(ctx.letterbox.left);
    const double lbH = static_cast<double>(ctx.letterbox.bottom) - static_cast<double>(ctx.letterbox.top);
    MotionRectD viewport = ViewportSize(totalZoom, ctx);
    if (lbW > 0.0 && lbH > 0.0) {
        const double insetPx = std::clamp(
            std::isfinite(track.edgeSafeInset) ? track.edgeSafeInset : 0.0, 0.0, kMotionMaxEdgeSafeInset)
            * std::min(lbW, lbH);
        ClampFocusToSafeArea(
            totalZoom,
            fx,
            fy,
            static_cast<uint32_t>(lbW),
            static_cast<uint32_t>(lbH),
            insetPx,
            &viewport);
    }

    // 3D offset: +/-1 touches the picture border (per axis: the viewport's
    // reach inside the letterbox, 1 / zoom for a source-aspect viewport).
    const auto reach = [&](double viewportPx, double lbPx) noexcept {
        if (lbPx > 0.0 && viewportPx > 0.0) return std::min(1.0, viewportPx / lbPx);
        return (std::isfinite(totalZoom) && totalZoom > 0.0) ? std::min(1.0, 1.0 / totalZoom) : 1.0;
    };
    const double reachX = reach(viewport.width, lbW);
    const double reachY = reach(viewport.height, lbH);
    double cx = fx + v3.offsetX * (0.5 * (1.0 - reachX));
    double cy = fy + v3.offsetY * (0.5 * (1.0 - reachY));
    const double halfX = 0.5 * reachX;
    const double halfY = 0.5 * reachY;
    cx = std::clamp(cx, halfX, 1.0 - halfX);
    cy = std::clamp(cy, halfY, 1.0 - halfY);
    s.centerX = cx;
    s.centerY = cy;

    // Mouse-follow micro-parallax (cursor position inside the letterbox).
    if (track.parallax.enabled && track.parallax.strengthDeg > 0.0 && ctx.hasCursor) {
        double nx = 0.5;
        double ny = 0.5;
        if (CanvasToSourceNormalized(ctx.cursorX, ctx.cursorY, ctx.letterbox, nx, ny)) {
            const double strength = std::clamp(track.parallax.strengthDeg, 0.0, kMotionMaxParallaxDeg);
            s.pitchDeg += (ny - 0.5) * 2.0 * strength;
            s.yawDeg += -(nx - 0.5) * 2.0 * strength;
        }
    }

    s.vignette = track.vignette.enabled ? Clamp01(track.vignette.strength) : 0.0;
    s.dof = track.dof.enabled ? Clamp01(track.dof.strength) : 0.0;

    const OpeningState o = EvaluateOpeningState(track.opening, timeline100ns, ctx);
    s.screenAlpha = o.screenAlpha;
    s.screenScale = o.screenScale;
    s.screenOffsetX = o.screenOffsetX;
    s.screenOffsetY = o.screenOffsetY;
    s.screenYawDeg = o.screenYawDeg;
    s.screenPitchDeg = o.screenPitchDeg;
    s.screenRollDeg = o.screenRollDeg;
    s.screenPerspective = o.screenPerspective;
    return s;
}

MotionFrameState EvaluateMotionFrame(
    const EditTimeline& timeline,
    int64_t frameStart100ns,
    int64_t frameDuration100ns,
    const MotionEvalContext& ctx,
    int maxSubframes) noexcept
{
    MotionFrameState frame{};
    const MotionTrack& track = timeline.motion;
    frame.motionActive = !IsMotionIdentity(track);

    int n = 1;
    if (track.motionBlur.enabled && frameDuration100ns > 0 && maxSubframes >= 2) {
        n = std::clamp(track.motionBlur.subframes, kMotionMinMotionBlurSubframes, kMotionMaxMotionBlurSubframes);
        n = std::min(n, std::min(maxSubframes, kMotionMaxMotionBlurSubframes));
    }
    if (n <= 1) {
        frame.subframes.push_back(EvaluateMotionState(timeline, frameStart100ns, ctx));
    } else {
        const double shutter = std::clamp(track.motionBlur.shutter, 0.01, 1.0);
        const double span = static_cast<double>(frameDuration100ns) * shutter;
        for (int k = 0; k < n; ++k) {
            const int64_t offset = static_cast<int64_t>(std::llround(span * static_cast<double>(k) / static_cast<double>(n)));
            frame.subframes.push_back(EvaluateMotionState(timeline, frameStart100ns + offset, ctx));
        }
        bool same = true;
        for (size_t i = 1; i < frame.subframes.size(); ++i) {
            if (!frame.subframes[i].NearlyEquals(frame.subframes[0])) { same = false; break; }
        }
        if (same) frame.subframes.resize(1);
    }

    const OpeningState o = EvaluateOpeningState(track.opening, frameStart100ns, ctx);
    frame.camera = o.camera;
    frame.poster = o.poster;
    return frame;
}

MotionRectD ComputeMotionViewport(const MotionViewState& state, const MotionEvalContext& ctx) noexcept {
    MotionRectD r{};
    const double lbX = static_cast<double>(ctx.letterbox.left);
    const double lbY = static_cast<double>(ctx.letterbox.top);
    const double lbW = static_cast<double>(ctx.letterbox.right) - lbX;
    const double lbH = static_cast<double>(ctx.letterbox.bottom) - lbY;
    if (lbW <= 0.0 || lbH <= 0.0) return r;
    const double zoom = std::max(kMotionMinZoom, state.zoom);
    // The viewport has the canvas aspect (ViewportSize): the warp scales it
    // uniformly onto the whole canvas, so the picture is never stretched and
    // no part of a pillarbox / letterbox canvas is left uncovered on one
    // side only.
    const MotionRectD size = ViewportSize(zoom, ctx);
    const double vw = size.width;
    const double vh = size.height;
    double x = lbX + state.centerX * lbW - vw * 0.5;
    double y = lbY + state.centerY * lbH - vh * 0.5;
    // Safety net: while the viewport fits inside the letterbox it is clamped
    // there, so a zoom never exposes the black bars. A viewport larger than
    // the letterbox (zoom below the bar ratio) is clamped inside the canvas
    // instead and shows the bars on both sides alike, as the 1x picture does.
    double minX = lbX;
    double minY = lbY;
    double maxX = lbX + lbW;
    double maxY = lbY + lbH;
    if (vw > lbW || vh > lbH) {
        minX = 0.0;
        minY = 0.0;
        maxX = (ctx.canvasWidth > 0) ? static_cast<double>(ctx.canvasWidth) : lbW;
        maxY = (ctx.canvasHeight > 0) ? static_cast<double>(ctx.canvasHeight) : lbH;
    }
    x = (vw >= maxX - minX) ? minX : std::clamp(x, minX, maxX - vw);
    y = (vh >= maxY - minY) ? minY : std::clamp(y, minY, maxY - vh);
    r.x = x;
    r.y = y;
    r.width = vw;
    r.height = vh;
    return r;
}

void ClampFocusToSafeArea(
    double zoom,
    double& focusX,
    double& focusY,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    double insetPx,
    const MotionRectD* viewport) noexcept
{
    if (!(zoom > 1.0) || !std::isfinite(zoom)) {
        focusX = 0.5;
        focusY = 0.5;
        return;
    }
    // Half extents of the viewport in source-normalized units: 1 / (2 zoom)
    // for a viewport of the source aspect; a canvas-aspect viewport is
    // converted from its pixel size (never more than half the picture).
    double halfX = 0.5 / zoom;
    double halfY = 0.5 / zoom;
    if (viewport && viewport->width > 0.0 && viewport->height > 0.0 && sourceWidth > 0 && sourceHeight > 0) {
        halfX = std::min(0.5, 0.5 * viewport->width / static_cast<double>(sourceWidth));
        halfY = std::min(0.5, 0.5 * viewport->height / static_cast<double>(sourceHeight));
    }
    const double inset = std::max(0.0, std::isfinite(insetPx) ? insetPx : 0.0);
    const double insetX = sourceWidth > 0 ? inset / static_cast<double>(sourceWidth) : 0.0;
    const double insetY = sourceHeight > 0 ? inset / static_cast<double>(sourceHeight) : 0.0;
    const auto clampAxis = [](double f, double half, double inset) noexcept {
        const double lo = half + inset;
        const double hi = 1.0 - half - inset;
        if (lo > hi) return 0.5;
        if (!std::isfinite(f)) return 0.5;
        return std::clamp(f, lo, hi);
    };
    focusX = clampAxis(focusX, halfX, insetX);
    focusY = clampAxis(focusY, halfY, insetY);
}

bool CanvasToSourceNormalized(
    double canvasX,
    double canvasY,
    const FittedRect& letterbox,
    double& outNx,
    double& outNy) noexcept
{
    const double lbX = static_cast<double>(letterbox.left);
    const double lbY = static_cast<double>(letterbox.top);
    const double lbW = static_cast<double>(letterbox.right) - lbX;
    const double lbH = static_cast<double>(letterbox.bottom) - lbY;
    if (lbW <= 0.0 || lbH <= 0.0) return false;
    outNx = Clamp01((canvasX - lbX) / lbW);
    outNy = Clamp01((canvasY - lbY) / lbH);
    return true;
}

// ---------------------------------------------------------------------------
// Auto-Zoom generation
// ---------------------------------------------------------------------------

Result<EditTimeline> GenerateAutoZoomClips(
    const EditTimeline& timeline,
    const std::vector<MouseEventRecord>& outputClockEvents,
    const AutoZoomOptions& options,
    const CursorCoordinateMapper& mapper,
    const FittedRect& letterbox,
    AutoZoomStats* outStats)
{
    AutoZoomStats stats{};
    if (!IsFiniteIn(options.zoom, kMotionMinZoom, kMotionMaxZoom)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "自动缩放倍率必须在 [1, 6] 之间。");
    }
    if (!IsFiniteIn(options.pushZoom, 1.0, 1.5)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "自动缩放慢推倍率必须在 [1, 1.5] 之间。");
    }
    if (options.clusterGap100ns < 0 || options.hold100ns < 0 || !(options.deadzonePx >= 0.0)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "自动缩放参数不能为负数。");
    }
    if (options.transitionIn100ns < 0 || options.transitionOut100ns < 0) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "自动缩放过场时长不能为负数。");
    }
    if (!EasingParamsValid(options.easingParams)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "自动缩放缓动参数无效。");
    }
    const int64_t total = timeline.Duration100ns();
    if (total <= 0) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线为空，无法生成自动缩放。");
    }

    // Primary-button press events inside the timeline, in time order.
    std::vector<const MouseEventRecord*> clicks;
    for (const auto& e : outputClockEvents) {
        if (e.type != "down" || e.button != options.button) continue;
        const int64_t t = e.tMs * 10'000LL;
        if (t < 0 || t >= total) continue;
        clicks.push_back(&e);
    }
    std::stable_sort(clicks.begin(), clicks.end(), [](const MouseEventRecord* a, const MouseEventRecord* b) noexcept {
        return a->tMs < b->tMs;
    });
    stats.clicks = static_cast<int>(clicks.size());

    struct Cluster {
        int64_t first100ns = 0;
        int64_t last100ns = 0;
        double sumX = 0.0;
        double sumY = 0.0;
        int count = 0;
    };
    std::vector<Cluster> clusters;
    for (const MouseEventRecord* e : clicks) {
        const int64_t t = e->tMs * 10'000LL;
        float cx = 0.0f;
        float cy = 0.0f;
        mapper.MapToCanvas(e->x, e->y, cx, cy);
        bool newCluster = clusters.empty();
        if (!newCluster) {
            const Cluster& c = clusters.back();
            if (t - c.last100ns > options.clusterGap100ns) {
                newCluster = true;
            } else {
                const double meanX = c.sumX / static_cast<double>(c.count);
                const double meanY = c.sumY / static_cast<double>(c.count);
                const double dx = static_cast<double>(cx) - meanX;
                const double dy = static_cast<double>(cy) - meanY;
                if (std::sqrt(dx * dx + dy * dy) > options.deadzonePx) newCluster = true;
            }
        }
        if (newCluster) clusters.push_back(Cluster{t, t, 0.0, 0.0, 0});
        Cluster& c = clusters.back();
        c.last100ns = t;
        c.sumX += static_cast<double>(cx);
        c.sumY += static_cast<double>(cy);
        c.count += 1;
    }
    stats.clusters = static_cast<int>(clusters.size());

    struct Interval {
        int64_t start100ns = 0;
        int64_t end100ns = 0;
        double focusX = 0.5;
        double focusY = 0.5;
    };
    std::vector<Interval> intervals;
    for (const Cluster& c : clusters) {
        Interval iv{};
        iv.start100ns = c.first100ns;
        iv.end100ns = std::min(c.last100ns + options.hold100ns, total);
        double nx = 0.5;
        double ny = 0.5;
        if (!CanvasToSourceNormalized(c.sumX / static_cast<double>(c.count), c.sumY / static_cast<double>(c.count), letterbox, nx, ny)) {
            continue;   // degenerate letterbox: cannot anchor the focus
        }
        iv.focusX = nx;
        iv.focusY = ny;
        intervals.push_back(iv);
    }
    // Consecutive automatic clips never overlap: the earlier one ends where
    // the next cluster starts (the seamless refocus handles the hand-over).
    for (size_t i = 0; i + 1 < intervals.size(); ++i) {
        if (intervals[i].end100ns > intervals[i + 1].start100ns) {
            intervals[i].end100ns = intervals[i + 1].start100ns;
        }
    }

    EditTimeline next = timeline;
    {
        std::vector<ZoomClip> kept;
        kept.reserve(next.motion.zooms.size());
        for (auto& z : next.motion.zooms) {
            if (!z.automatic) kept.push_back(std::move(z));
        }
        next.motion.zooms = std::move(kept);
    }
    for (const Interval& iv : intervals) {
        if (iv.end100ns - iv.start100ns < kMotionMinClipDuration100ns) {
            ++stats.clipsDropped;
            continue;
        }
        bool overlap = false;
        for (const auto& z : next.motion.zooms) {
            if (IntervalsOverlap(iv.start100ns, iv.end100ns, z.start100ns, z.End100ns())) { overlap = true; break; }
        }
        if (overlap) {
            ++stats.clipsDropped;
            continue;
        }
        ZoomClip z{};
        z.id = MakeUniqueMotionId(next, "autozoom");
        z.start100ns = iv.start100ns;
        z.duration100ns = iv.end100ns - iv.start100ns;
        z.zoom = options.zoom;
        z.focusX = iv.focusX;
        z.focusY = iv.focusY;
        z.easing = options.easing;
        z.easingParams = options.easingParams;
        z.holdMode = options.holdMode;
        z.pushZoom = options.pushZoom;
        z.transitionIn100ns = options.transitionIn100ns;
        z.transitionOut100ns = options.transitionOut100ns;
        z.automatic = true;
        z.label = "自动缩放";
        next.motion.zooms.push_back(std::move(z));
        ++stats.clipsAdded;
    }
    next.motion.Sort();

    Result<EditTimeline> normalized = NormalizeEditTimeline(std::move(next));
    if (outStats) *outStats = stats;
    return normalized;
}

// ---------------------------------------------------------------------------
// Copy / paste / remove
// ---------------------------------------------------------------------------

namespace {

ErrorInfo MotionClipNotFound(MotionClipKind kind, const std::string& id) {
    return ErrorInfo::Make(
        ErrorCode::InvalidArgument,
        std::string("运镜轨道中不存在 ID 为 \"") + id + "\" 的" + (kind == MotionClipKind::ThreeD ? "3D" : "缩放") + "片段。");
}

} // namespace

Result<MotionClipboard> CopyMotionClip(
    const EditTimeline& timeline,
    MotionClipKind kind,
    const std::string& id)
{
    MotionClipboard cb{};
    cb.kind = kind;
    if (kind == MotionClipKind::Zoom) {
        const ZoomClip* z = timeline.motion.FindZoom(id);
        if (!z) return Result<MotionClipboard>::Failure(MotionClipNotFound(kind, id));
        cb.zoom = *z;
    } else {
        const Motion3dClip* c = timeline.motion.FindClip3d(id);
        if (!c) return Result<MotionClipboard>::Failure(MotionClipNotFound(kind, id));
        cb.clip3d = *c;
    }
    return Result<MotionClipboard>::Success(std::move(cb));
}

Result<EditTimeline> PasteMotionClip(
    const EditTimeline& timeline,
    const MotionClipboard& clipboard,
    int64_t at100ns)
{
    const int64_t total = timeline.Duration100ns();
    if (total <= 0) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线为空，无法粘贴运镜片段。");
    }
    EditTimeline next = timeline;
    if (clipboard.kind == MotionClipKind::Zoom) {
        const ZoomClip& src = clipboard.zoom;
        if (src.duration100ns <= 0) {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "剪贴板中的缩放片段没有时长。");
        }
        if (at100ns < 0 || at100ns + src.duration100ns > total) {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "粘贴位置超出时间线范围。");
        }
        for (const auto& z : next.motion.zooms) {
            if (IntervalsOverlap(at100ns, at100ns + src.duration100ns, z.start100ns, z.End100ns())) {
                return Result<EditTimeline>::Failure(
                    ErrorCode::InvalidArgument,
                    "粘贴的缩放片段与 \"" + z.id + "\" 重叠。");
            }
        }
        ZoomClip z = src;
        z.id = MakeUniqueMotionId(next, "zoom");
        z.start100ns = at100ns;
        z.automatic = false;
        next.motion.zooms.push_back(std::move(z));
    } else {
        const Motion3dClip& src = clipboard.clip3d;
        if (src.duration100ns <= 0) {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "剪贴板中的 3D 片段没有时长。");
        }
        if (at100ns < 0 || at100ns + src.duration100ns > total) {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "粘贴位置超出时间线范围。");
        }
        for (const auto& c : next.motion.clips3d) {
            if (IntervalsOverlap(at100ns, at100ns + src.duration100ns, c.start100ns, c.End100ns())) {
                return Result<EditTimeline>::Failure(
                    ErrorCode::InvalidArgument,
                    "粘贴的 3D 片段与 \"" + c.id + "\" 重叠。");
            }
        }
        Motion3dClip c = src;
        c.id = MakeUniqueMotionId(next, "motion3d");
        c.start100ns = at100ns;
        next.motion.clips3d.push_back(std::move(c));
    }
    next.motion.Sort();
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> PasteMotionAttributesOnly(
    const EditTimeline& timeline,
    const MotionClipboard& clipboard,
    MotionClipKind targetKind,
    const std::string& targetId)
{
    if (clipboard.kind != targetKind) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            std::string("只能把") + (clipboard.kind == MotionClipKind::ThreeD ? "3D" : "缩放")
                + "片段的属性粘贴到同类片段。");
    }
    EditTimeline next = timeline;
    if (targetKind == MotionClipKind::Zoom) {
        ZoomClip* t = nullptr;
        for (auto& z : next.motion.zooms) {
            if (z.id == targetId) { t = &z; break; }
        }
        if (!t) return Result<EditTimeline>::Failure(MotionClipNotFound(targetKind, targetId));
        const ZoomClip& s = clipboard.zoom;
        t->zoom = s.zoom;
        t->focusX = s.focusX;
        t->focusY = s.focusY;
        t->easing = s.easing;
        t->easingParams = s.easingParams;
        t->holdMode = s.holdMode;
        t->pushZoom = s.pushZoom;
        t->transitionIn100ns = s.transitionIn100ns;
        t->transitionOut100ns = s.transitionOut100ns;
    } else {
        Motion3dClip* t = nullptr;
        for (auto& c : next.motion.clips3d) {
            if (c.id == targetId) { t = &c; break; }
        }
        if (!t) return Result<EditTimeline>::Failure(MotionClipNotFound(targetKind, targetId));
        const Motion3dClip& s = clipboard.clip3d;
        if (s.duration100ns > 0 && !s.keyframes.empty()) {
            const double scale = static_cast<double>(t->duration100ns) / static_cast<double>(s.duration100ns);
            std::vector<Motion3dKeyframe> kfs;
            kfs.reserve(s.keyframes.size());
            for (const auto& k : s.keyframes) {
                Motion3dKeyframe n = k;
                n.time100ns = static_cast<int64_t>(std::llround(static_cast<double>(k.time100ns) * scale));
                if (!kfs.empty() && n.time100ns <= kfs.back().time100ns) continue;
                if (n.time100ns > t->duration100ns) break;
                kfs.push_back(n);
            }
            if (kfs.empty()) {
                Motion3dKeyframe first = s.keyframes.front();
                first.time100ns = 0;
                kfs.push_back(first);
            }
            if (kfs.front().time100ns != 0) kfs.front().time100ns = 0;
            t->keyframes = std::move(kfs);
        }
        t->transitionIn100ns = s.transitionIn100ns;
        t->transitionOut100ns = s.transitionOut100ns;
    }
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> RemoveMotionClip(
    const EditTimeline& timeline,
    const std::string& id)
{
    EditTimeline next = timeline;
    for (auto it = next.motion.zooms.begin(); it != next.motion.zooms.end(); ++it) {
        if (it->id == id) {
            next.motion.zooms.erase(it);
            return NormalizeEditTimeline(std::move(next));
        }
    }
    for (auto it = next.motion.clips3d.begin(); it != next.motion.clips3d.end(); ++it) {
        if (it->id == id) {
            next.motion.clips3d.erase(it);
            return NormalizeEditTimeline(std::move(next));
        }
    }
    return Result<EditTimeline>::Failure(
        ErrorCode::InvalidArgument,
        "运镜轨道中不存在 ID 为 \"" + id + "\" 的片段。");
}

// ---------------------------------------------------------------------------
// Ripple remap
// ---------------------------------------------------------------------------

void RemapMotionTrackIntervals(
    MotionTrack& track,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd)
{
    const auto& end = (mapEnd == nullptr) ? mapPoint : mapEnd;

    {
        std::vector<ZoomClip> out;
        out.reserve(track.zooms.size());
        for (auto& z : track.zooms) {
            const auto ns = mapPoint(z.start100ns);
            const auto ne = end(z.End100ns());
            if (!ns || !ne) continue;
            const int64_t dur = *ne - *ns;
            if (dur < kMotionMinClipDuration100ns) continue;
            z.start100ns = *ns;
            z.duration100ns = dur;
            out.push_back(std::move(z));
        }
        track.zooms = std::move(out);
    }
    {
        std::vector<Motion3dClip> out;
        out.reserve(track.clips3d.size());
        for (auto& c : track.clips3d) {
            const auto ns = mapPoint(c.start100ns);
            const auto ne = end(c.End100ns());
            if (!ns || !ne) continue;
            const int64_t newDur = *ne - *ns;
            if (newDur < kMotionMinClipDuration100ns) continue;
            const double scale = (c.duration100ns > 0)
                ? static_cast<double>(newDur) / static_cast<double>(c.duration100ns)
                : 1.0;
            c.start100ns = *ns;
            c.duration100ns = newDur;
            std::vector<Motion3dKeyframe> kfs;
            kfs.reserve(c.keyframes.size());
            for (const auto& k : c.keyframes) {
                Motion3dKeyframe n = k;
                n.time100ns = static_cast<int64_t>(std::llround(static_cast<double>(k.time100ns) * scale));
                if (n.time100ns > newDur) break;
                if (!kfs.empty() && n.time100ns <= kfs.back().time100ns) continue;
                kfs.push_back(n);
            }
            if (kfs.empty()) {
                Motion3dKeyframe first = c.keyframes.empty() ? Motion3dKeyframe{} : c.keyframes.front();
                first.time100ns = 0;
                kfs.push_back(first);
            }
            if (kfs.front().time100ns != 0) kfs.front().time100ns = 0;
            c.keyframes = std::move(kfs);
            out.push_back(std::move(c));
        }
        track.clips3d = std::move(out);
    }
    track.Sort();
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

std::vector<ErrorInfo> ValidateMotionTrack(
    const MotionTrack& track,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& reservedIds)
{
    std::vector<ErrorInfo> errors;
    std::vector<std::string> ids = reservedIds;
    const auto noteId = [&](const std::string& id, const char* what) -> bool {
        if (id.empty()) {
            errors.push_back(MotionError(std::string(what) + "缺少 ID。"));
            return false;
        }
        for (const auto& u : ids) {
            if (u == id) {
                errors.push_back(MotionError(std::string(what) + " ID " + IdQuoted(id) + " 重复。"));
                return false;
            }
        }
        ids.push_back(id);
        return true;
    };
    const auto checkEasingParams = [&](const MotionEasingParams& p, const std::string& where) {
        if (!EasingParamsValid(p)) {
            errors.push_back(MotionError(where + " 的缓动参数超出范围（弹簧阻尼 [0.5, 2]，贝塞尔 x [0, 1] / y [-1, 2]）。"));
        }
    };
    const auto checkTiming = [&](int64_t start, int64_t duration, int64_t& prevEnd, const std::string& where) {
        if (duration < kMotionMinClipDuration100ns || duration > kMotionMaxClipDuration100ns) {
            errors.push_back(MotionError(where + " 的时长无效。"));
        }
        if (start < 0 || (duration > 0 && start > timelineDuration100ns - duration)) {
            errors.push_back(MotionError(where + " 超出时间线范围。"));
        }
        if (start < prevEnd) {
            errors.push_back(MotionError(where + " 与前一个运镜片段重叠或未按开始时间排序。"));
        }
        prevEnd = start + duration;
    };

    int64_t prevEnd = 0;
    for (const auto& z : track.zooms) {
        if (!noteId(z.id, "缩放片段")) continue;
        const std::string where = std::string("缩放片段 ") + IdQuoted(z.id);
        checkTiming(z.start100ns, z.duration100ns, prevEnd, where);
        if (!IsFiniteIn(z.zoom, kMotionMinZoom, kMotionMaxZoom)) {
            errors.push_back(MotionError(where + " 的缩放倍率必须在 [1, 6] 之间。"));
        }
        if (!IsFiniteIn(z.focusX, 0.0, 1.0) || !IsFiniteIn(z.focusY, 0.0, 1.0)) {
            errors.push_back(MotionError(where + " 的焦点坐标必须在 [0, 1] 之间。"));
        }
        if (!IsFiniteIn(z.pushZoom, 1.0, 1.5)) {
            errors.push_back(MotionError(where + " 的慢推倍率必须在 [1, 1.5] 之间。"));
        }
        if (z.transitionIn100ns < 0 || z.transitionOut100ns < 0) {
            errors.push_back(MotionError(where + " 的过场时长不能为负数。"));
        }
        checkEasingParams(z.easingParams, where);
    }
    prevEnd = 0;
    for (const auto& c : track.clips3d) {
        if (!noteId(c.id, "3D 片段")) continue;
        const std::string where = std::string("3D 片段 ") + IdQuoted(c.id);
        checkTiming(c.start100ns, c.duration100ns, prevEnd, where);
        if (c.transitionIn100ns < 0 || c.transitionOut100ns < 0) {
            errors.push_back(MotionError(where + " 的过场时长不能为负数。"));
        }
        if (c.keyframes.empty() || c.keyframes.size() > static_cast<size_t>(kMotionMaxKeyframes)) {
            errors.push_back(MotionError(where + " 的关键帧数量必须在 1 到 16 之间。"));
        }
        int64_t prevTime = -1;
        for (size_t i = 0; i < c.keyframes.size(); ++i) {
            const auto& k = c.keyframes[i];
            const std::string kw = where + " 关键帧 " + std::to_string(i);
            if (i == 0 && k.time100ns != 0) {
                errors.push_back(MotionError(kw + " 必须位于片段起点。"));
            }
            if (k.time100ns <= prevTime) {
                errors.push_back(MotionError(kw + " 的时间必须严格递增。"));
            }
            if (k.time100ns > c.duration100ns) {
                errors.push_back(MotionError(kw + " 超出片段时长。"));
            }
            prevTime = k.time100ns;
            if (!IsFiniteIn(k.values.pitchDeg, -kMotionMaxAngleDeg, kMotionMaxAngleDeg)
                || !IsFiniteIn(k.values.yawDeg, -kMotionMaxAngleDeg, kMotionMaxAngleDeg)
                || !IsFiniteIn(k.values.rollDeg, -kMotionMaxAngleDeg, kMotionMaxAngleDeg)) {
                errors.push_back(MotionError(kw + " 的旋转角度必须在 [-45, 45] 度之间。"));
            }
            if (!IsFiniteIn(k.values.perspective, 0.0, 1.0)) {
                errors.push_back(MotionError(kw + " 的透视强度必须在 [0, 1] 之间。"));
            }
            if (!IsFiniteIn(k.values.zoom, kMotionMin3dZoom, kMotionMax3dZoom)) {
                errors.push_back(MotionError(kw + " 的缩放倍率必须在 [0.5, 4] 之间。"));
            }
            if (!IsFiniteIn(k.values.offsetX, -kMotionMaxOffset, kMotionMaxOffset)
                || !IsFiniteIn(k.values.offsetY, -kMotionMaxOffset, kMotionMaxOffset)) {
                errors.push_back(MotionError(kw + " 的偏移必须在 [-1, 1] 之间。"));
            }
            checkEasingParams(k.easingParams, kw);
        }
    }

    if (!IsFiniteIn(track.parallax.strengthDeg, 0.0, kMotionMaxParallaxDeg)) {
        errors.push_back(MotionError("鼠标视差强度必须在 [0, 15] 度之间。"));
    }
    if (!IsFiniteIn(track.vignette.strength, 0.0, 1.0)) {
        errors.push_back(MotionError("暗角强度必须在 [0, 1] 之间。"));
    }
    if (track.motionBlur.subframes < kMotionMinMotionBlurSubframes
        || track.motionBlur.subframes > kMotionMaxMotionBlurSubframes) {
        errors.push_back(MotionError("运动模糊子帧数必须在 2 到 8 之间。"));
    }
    if (!IsFiniteIn(track.motionBlur.shutter, 0.0, 1.0) || track.motionBlur.shutter <= 0.0) {
        errors.push_back(MotionError("运动模糊快门必须在 (0, 1] 之间。"));
    }
    if (!IsFiniteIn(track.dof.strength, 0.0, 1.0) || track.dof.strength <= 0.0) {
        errors.push_back(MotionError("景深强度必须在 (0, 1] 之间。"));
    }
    if (!IsFiniteIn(track.edgeSafeInset, 0.0, kMotionMaxEdgeSafeInset)) {
        errors.push_back(MotionError("焦点安全边距必须在 [0, 0.25] 之间。"));
    }
    const OpeningSettings& o = track.opening;
    if (o.duration100ns < 0 || o.duration100ns > kMotionMaxOpeningDuration100ns) {
        errors.push_back(MotionError("开场时长必须在 0 到 10 秒之间。"));
    }
    if (o.stagger100ns < 0 || o.stagger100ns > o.duration100ns) {
        errors.push_back(MotionError("开场交错延迟必须在 0 与开场时长之间。"));
    }
    return errors;
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

namespace {

// Strict JSON readers: a present key must have the expected type; absent keys
// keep the default (older files simply omit them).

struct JsonReader {
    std::string path;
    std::string* error;

    bool Fail(const std::string& message) {
        if (error->empty()) *error = path + " " + message + "。";
        return false;
    }
    bool ReadInt(const JsonValue& o, const char* key, bool required, int64_t& out) {
        const JsonValue* v = o.Find(key);
        if (!v) return required ? Fail(std::string("缺少 ") + key) : true;
        int64_t n = 0;
        if (v->type != JsonValue::Type::Number || !TryNumberToInt64(v->numberVal, n)) {
            return Fail(std::string(key) + " 必须是整数");
        }
        out = n;
        return true;
    }
    bool ReadDouble(const JsonValue& o, const char* key, bool required, double& out) {
        const JsonValue* v = o.Find(key);
        if (!v) return required ? Fail(std::string("缺少 ") + key) : true;
        if (v->type != JsonValue::Type::Number || !std::isfinite(v->numberVal)) {
            return Fail(std::string(key) + " 必须是数字");
        }
        out = v->numberVal;
        return true;
    }
    bool ReadBool(const JsonValue& o, const char* key, bool& out) {
        const JsonValue* v = o.Find(key);
        if (!v) return true;
        if (v->type != JsonValue::Type::Bool) return Fail(std::string(key) + " 必须是布尔值");
        out = v->boolVal;
        return true;
    }
    bool ReadString(const JsonValue& o, const char* key, bool required, std::string& out) {
        const JsonValue* v = o.Find(key);
        if (!v) return required ? Fail(std::string("缺少 ") + key) : true;
        if (v->type != JsonValue::Type::String) return Fail(std::string(key) + " 必须是字符串");
        out = v->stringVal;
        return true;
    }
    bool ReadEnum(const JsonValue& o, const char* key, bool required, auto parse, auto& out) {
        std::string text;
        if (!ReadString(o, key, required, text)) return false;
        if (o.Find(key) == nullptr) return true;
        if (!parse(text, out)) return Fail(std::string(key) + " 取值未知：\"" + text + "\"");
        return true;
    }
    bool ReadEasingParams(const JsonValue& o, MotionEasingParams& p) {
        if (!ReadDouble(o, "springDamping", false, p.springDampingRatio)) return false;
        const JsonValue* b = o.Find("bezier");
        if (b) {
            if (b->type != JsonValue::Type::Array || b->arrayVal.size() != 4) return Fail("bezier 必须是 4 个数字的数组");
            double v[4] = {0.0, 0.0, 0.0, 0.0};
            for (size_t i = 0; i < 4; ++i) {
                if (b->arrayVal[i].type != JsonValue::Type::Number || !std::isfinite(b->arrayVal[i].numberVal)) {
                    return Fail("bezier 必须是 4 个数字的数组");
                }
                v[i] = b->arrayVal[i].numberVal;
            }
            p.bezierX1 = v[0];
            p.bezierY1 = v[1];
            p.bezierX2 = v[2];
            p.bezierY2 = v[3];
        }
        return true;
    }
};

void PutDouble(JsonValue& o, const char* key, double v, bool always = false) {
    if (always || v != 0.0) o[key] = JsonValue::MakeNumber(v);
}
void PutInt(JsonValue& o, const char* key, int64_t v, bool always = false) {
    if (always || v != 0) o[key] = JsonValue::MakeNumber(static_cast<double>(v));
}
void PutString(JsonValue& o, const char* key, const std::string& v) {
    if (!v.empty()) o[key] = JsonValue::MakeString(v);
}
void PutBool(JsonValue& o, const char* key, bool v) {
    if (v) o[key] = JsonValue::MakeBool(true);
}

void PutEasingParams(JsonValue& o, MotionEasing easing, const MotionEasingParams& p) {
    const MotionEasingParams defaults{};
    if (easing == MotionEasing::Spring) {
        if (p.springDampingRatio != defaults.springDampingRatio) PutDouble(o, "springDamping", p.springDampingRatio, true);
        return;
    }
    if (easing == MotionEasing::Bezier) {
        if (p.bezierX1 != defaults.bezierX1 || p.bezierY1 != defaults.bezierY1
            || p.bezierX2 != defaults.bezierX2 || p.bezierY2 != defaults.bezierY2) {
            JsonValue b = JsonValue::MakeArray();
            b.Push(JsonValue::MakeNumber(p.bezierX1));
            b.Push(JsonValue::MakeNumber(p.bezierY1));
            b.Push(JsonValue::MakeNumber(p.bezierX2));
            b.Push(JsonValue::MakeNumber(p.bezierY2));
            o["bezier"] = std::move(b);
        }
    }
}

JsonValue ZoomClipToJson(const ZoomClip& z) {
    JsonValue o = JsonValue::MakeObject();
    o["id"] = JsonValue::MakeString(z.id);
    o["start100ns"] = JsonValue::MakeNumber(static_cast<double>(z.start100ns));
    o["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(z.duration100ns));
    o["zoom"] = JsonValue::MakeNumber(z.zoom);
    if (z.focusX != 0.5 || z.focusY != 0.5) {
        o["focusX"] = JsonValue::MakeNumber(z.focusX);
        o["focusY"] = JsonValue::MakeNumber(z.focusY);
    }
    if (z.easing != MotionEasing::Spring) o["easing"] = JsonValue::MakeString(ToString(z.easing));
    PutEasingParams(o, z.easing, z.easingParams);
    if (z.holdMode != ZoomHoldMode::Hold) o["holdMode"] = JsonValue::MakeString(ToString(z.holdMode));
    if (z.pushZoom != 1.12) o["pushZoom"] = JsonValue::MakeNumber(z.pushZoom);
    if (z.transitionIn100ns != kMotionDefaultTransitionIn100ns) PutInt(o, "transitionIn100ns", z.transitionIn100ns, true);
    if (z.transitionOut100ns != kMotionDefaultTransitionOut100ns) PutInt(o, "transitionOut100ns", z.transitionOut100ns, true);
    PutBool(o, "automatic", z.automatic);
    PutString(o, "label", z.label);
    return o;
}

JsonValue Motion3dValuesToJson(const Motion3dValues& v) {
    JsonValue o = JsonValue::MakeObject();
    PutDouble(o, "pitch", v.pitchDeg);
    PutDouble(o, "yaw", v.yawDeg);
    PutDouble(o, "roll", v.rollDeg);
    PutDouble(o, "perspective", v.perspective);
    if (v.zoom != 1.0) o["zoom"] = JsonValue::MakeNumber(v.zoom);
    PutDouble(o, "offsetX", v.offsetX);
    PutDouble(o, "offsetY", v.offsetY);
    return o;
}

JsonValue Motion3dClipToJson(const Motion3dClip& c) {
    JsonValue o = JsonValue::MakeObject();
    o["id"] = JsonValue::MakeString(c.id);
    o["start100ns"] = JsonValue::MakeNumber(static_cast<double>(c.start100ns));
    o["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(c.duration100ns));
    PutInt(o, "transitionIn100ns", c.transitionIn100ns);
    PutInt(o, "transitionOut100ns", c.transitionOut100ns);
    PutString(o, "label", c.label);
    JsonValue kfs = JsonValue::MakeArray();
    for (const auto& k : c.keyframes) {
        JsonValue ko = JsonValue::MakeObject();
        ko["time100ns"] = JsonValue::MakeNumber(static_cast<double>(k.time100ns));
        JsonValue values = Motion3dValuesToJson(k.values);
        for (const auto& [key, val] : values.objectVal) ko[key] = val;
        if (k.easing != MotionEasing::Cubic) ko["easing"] = JsonValue::MakeString(ToString(k.easing));
        PutEasingParams(ko, k.easing, k.easingParams);
        kfs.Push(std::move(ko));
    }
    o["keyframes"] = std::move(kfs);
    return o;
}

} // namespace

Result<MotionTrack> ParseMotionTrackJson(const JsonValue& value) {
    MotionTrack track{};
    if (value.IsNull()) return Result<MotionTrack>::Success(std::move(track));
    if (!value.IsObject()) {
        return Result<MotionTrack>::Failure(MotionError("motion 必须是对象"));
    }
    std::string error;
    JsonReader rd{"motion", &error};

    const JsonValue* zooms = value.Find("zooms");
    if (zooms) {
        if (!zooms->IsArray()) {
            rd.Fail("zooms 必须是数组");
        } else {
            for (size_t i = 0; i < zooms->arrayVal.size() && error.empty(); ++i) {
                const JsonValue& zo = zooms->arrayVal[i];
                rd.path = "motion.zooms[" + std::to_string(i) + "]";
                if (!zo.IsObject()) { rd.Fail("必须是对象"); break; }
                ZoomClip z{};
                if (!rd.ReadString(zo, "id", true, z.id)) break;
                if (!rd.ReadInt(zo, "start100ns", true, z.start100ns)) break;
                if (!rd.ReadInt(zo, "duration100ns", true, z.duration100ns)) break;
                if (!rd.ReadDouble(zo, "zoom", false, z.zoom)) break;
                if (!rd.ReadDouble(zo, "focusX", false, z.focusX)) break;
                if (!rd.ReadDouble(zo, "focusY", false, z.focusY)) break;
                if (!rd.ReadEnum(zo, "easing", false, ParseMotionEasing, z.easing)) break;
                if (!rd.ReadEasingParams(zo, z.easingParams)) break;
                if (!rd.ReadEnum(zo, "holdMode", false, ParseZoomHoldMode, z.holdMode)) break;
                if (!rd.ReadDouble(zo, "pushZoom", false, z.pushZoom)) break;
                if (!rd.ReadInt(zo, "transitionIn100ns", false, z.transitionIn100ns)) break;
                if (!rd.ReadInt(zo, "transitionOut100ns", false, z.transitionOut100ns)) break;
                if (!rd.ReadBool(zo, "automatic", z.automatic)) break;
                if (!rd.ReadString(zo, "label", false, z.label)) break;
                track.zooms.push_back(std::move(z));
            }
        }
    }

    const JsonValue* clips3d = value.Find("clips3d");
    if (error.empty() && clips3d) {
        if (!clips3d->IsArray()) {
            rd.path = "motion";
            rd.Fail("clips3d 必须是数组");
        } else {
            for (size_t i = 0; i < clips3d->arrayVal.size() && error.empty(); ++i) {
                const JsonValue& co = clips3d->arrayVal[i];
                rd.path = "motion.clips3d[" + std::to_string(i) + "]";
                if (!co.IsObject()) { rd.Fail("必须是对象"); break; }
                Motion3dClip c{};
                if (!rd.ReadString(co, "id", true, c.id)) break;
                if (!rd.ReadInt(co, "start100ns", true, c.start100ns)) break;
                if (!rd.ReadInt(co, "duration100ns", true, c.duration100ns)) break;
                if (!rd.ReadInt(co, "transitionIn100ns", false, c.transitionIn100ns)) break;
                if (!rd.ReadInt(co, "transitionOut100ns", false, c.transitionOut100ns)) break;
                if (!rd.ReadString(co, "label", false, c.label)) break;
                const JsonValue* kfs = co.Find("keyframes");
                if (kfs == nullptr) { rd.Fail("缺少 keyframes"); break; }
                if (!kfs->IsArray()) { rd.Fail("keyframes 必须是数组"); break; }
                for (size_t k = 0; k < kfs->arrayVal.size() && error.empty(); ++k) {
                    const JsonValue& ko = kfs->arrayVal[k];
                    rd.path = "motion.clips3d[" + std::to_string(i) + "].keyframes[" + std::to_string(k) + "]";
                    if (!ko.IsObject()) { rd.Fail("必须是对象"); break; }
                    Motion3dKeyframe kf{};
                    if (!rd.ReadInt(ko, "time100ns", true, kf.time100ns)) break;
                    if (!rd.ReadDouble(ko, "pitch", false, kf.values.pitchDeg)) break;
                    if (!rd.ReadDouble(ko, "yaw", false, kf.values.yawDeg)) break;
                    if (!rd.ReadDouble(ko, "roll", false, kf.values.rollDeg)) break;
                    if (!rd.ReadDouble(ko, "perspective", false, kf.values.perspective)) break;
                    if (!rd.ReadDouble(ko, "zoom", false, kf.values.zoom)) break;
                    if (!rd.ReadDouble(ko, "offsetX", false, kf.values.offsetX)) break;
                    if (!rd.ReadDouble(ko, "offsetY", false, kf.values.offsetY)) break;
                    if (!rd.ReadEnum(ko, "easing", false, ParseMotionEasing, kf.easing)) break;
                    if (!rd.ReadEasingParams(ko, kf.easingParams)) break;
                    c.keyframes.push_back(std::move(kf));
                }
                if (!error.empty()) break;
                track.clips3d.push_back(std::move(c));
            }
        }
    }

    const JsonValue* parallax = value.Find("parallax");
    if (error.empty() && parallax) {
        rd.path = "motion.parallax";
        if (!parallax->IsObject()) rd.Fail("必须是对象");
        else {
            rd.ReadBool(*parallax, "enabled", track.parallax.enabled);
            rd.ReadDouble(*parallax, "strength", false, track.parallax.strengthDeg);
        }
    }
    const JsonValue* vignette = value.Find("vignette");
    if (error.empty() && vignette) {
        rd.path = "motion.vignette";
        if (!vignette->IsObject()) rd.Fail("必须是对象");
        else {
            rd.ReadBool(*vignette, "enabled", track.vignette.enabled);
            rd.ReadDouble(*vignette, "strength", false, track.vignette.strength);
        }
    }
    const JsonValue* blur = value.Find("motionBlur");
    if (error.empty() && blur) {
        rd.path = "motion.motionBlur";
        if (!blur->IsObject()) rd.Fail("必须是对象");
        else {
            rd.ReadBool(*blur, "enabled", track.motionBlur.enabled);
            int64_t n = track.motionBlur.subframes;
            if (rd.ReadInt(*blur, "subframes", false, n)) track.motionBlur.subframes = static_cast<int>(std::clamp<int64_t>(n, 1, 64));
            rd.ReadDouble(*blur, "shutter", false, track.motionBlur.shutter);
        }
    }
    const JsonValue* dof = value.Find("dof");
    if (error.empty() && dof) {
        rd.path = "motion.dof";
        if (!dof->IsObject()) rd.Fail("必须是对象");
        else {
            rd.ReadBool(*dof, "enabled", track.dof.enabled);
            rd.ReadDouble(*dof, "strength", false, track.dof.strength);
        }
    }
    if (error.empty()) {
        rd.path = "motion";
        rd.ReadDouble(value, "edgeSafeInset", false, track.edgeSafeInset);
    }
    const JsonValue* opening = value.Find("opening");
    if (error.empty() && opening) {
        rd.path = "motion.opening";
        if (!opening->IsObject()) rd.Fail("必须是对象");
        else {
            OpeningSettings o{};
            o.animateScreen = true;
            o.animateCamera = true;
            rd.ReadEnum(*opening, "preset", false, ParseOpeningPreset, o.preset);
            rd.ReadInt(*opening, "duration100ns", false, o.duration100ns);
            rd.ReadInt(*opening, "stagger100ns", false, o.stagger100ns);
            rd.ReadBool(*opening, "animateScreen", o.animateScreen);
            rd.ReadBool(*opening, "animateCamera", o.animateCamera);
            rd.ReadBool(*opening, "showPoster", o.showPoster);
            track.opening = o;
        }
    }

    if (!error.empty()) {
        return Result<MotionTrack>::Failure(MotionError(error));
    }
    track.Sort();
    return Result<MotionTrack>::Success(std::move(track));
}

JsonValue MotionTrackToJson(const MotionTrack& track) {
    JsonValue o = JsonValue::MakeObject();
    JsonValue zooms = JsonValue::MakeArray();
    for (const auto& z : track.zooms) zooms.Push(ZoomClipToJson(z));
    o["zooms"] = std::move(zooms);
    JsonValue clips3d = JsonValue::MakeArray();
    for (const auto& c : track.clips3d) clips3d.Push(Motion3dClipToJson(c));
    o["clips3d"] = std::move(clips3d);
    {
        JsonValue p = JsonValue::MakeObject();
        PutBool(p, "enabled", track.parallax.enabled);
        if (track.parallax.strengthDeg != 6.0) p["strength"] = JsonValue::MakeNumber(track.parallax.strengthDeg);
        o["parallax"] = std::move(p);
    }
    {
        JsonValue v = JsonValue::MakeObject();
        PutBool(v, "enabled", track.vignette.enabled);
        if (track.vignette.strength != 0.35) v["strength"] = JsonValue::MakeNumber(track.vignette.strength);
        o["vignette"] = std::move(v);
    }
    {
        JsonValue b = JsonValue::MakeObject();
        PutBool(b, "enabled", track.motionBlur.enabled);
        if (track.motionBlur.subframes != 4) b["subframes"] = JsonValue::MakeNumber(static_cast<double>(track.motionBlur.subframes));
        if (track.motionBlur.shutter != 0.5) b["shutter"] = JsonValue::MakeNumber(track.motionBlur.shutter);
        o["motionBlur"] = std::move(b);
    }
    {
        JsonValue d = JsonValue::MakeObject();
        PutBool(d, "enabled", track.dof.enabled);
        if (track.dof.strength != 0.5) d["strength"] = JsonValue::MakeNumber(track.dof.strength);
        o["dof"] = std::move(d);
    }
    if (track.edgeSafeInset != 0.02) o["edgeSafeInset"] = JsonValue::MakeNumber(track.edgeSafeInset);
    {
        JsonValue op = JsonValue::MakeObject();
        PutString(op, "preset", ToString(track.opening.preset));
        PutInt(op, "duration100ns", track.opening.duration100ns);
        PutInt(op, "stagger100ns", track.opening.stagger100ns);
        if (!track.opening.animateScreen) op["animateScreen"] = JsonValue::MakeBool(false);
        if (!track.opening.animateCamera) op["animateCamera"] = JsonValue::MakeBool(false);
        PutBool(op, "showPoster", track.opening.showPoster);
        o["opening"] = std::move(op);
    }
    return o;
}

std::string FormatMotionSummary(const MotionTrack& track) {
    if (IsMotionIdentity(track)) return "运镜 无";
    std::vector<std::string> parts;
    if (!track.zooms.empty()) {
        int automatic = 0;
        for (const auto& z : track.zooms) {
            if (z.automatic) ++automatic;
        }
        std::string s = "缩放 " + std::to_string(track.zooms.size()) + " 个";
        if (automatic > 0) s += "（自动 " + std::to_string(automatic) + "）";
        parts.push_back(s);
    }
    if (!track.clips3d.empty()) {
        parts.push_back("3D " + std::to_string(track.clips3d.size()) + " 个");
    }
    const OpeningSettings& o = track.opening;
    if (o.preset != OpeningPreset::None && o.duration100ns > 0) {
        char buf[64];
        std::snprintf(
            buf, sizeof(buf), "%.1f", static_cast<double>(o.duration100ns) / 10'000'000.0);
        const char* name = o.preset == OpeningPreset::Gather ? "聚拢"
            : o.preset == OpeningPreset::Slide ? "侧滑" : "轻3D";
        std::string s = std::string("开场 ") + name + " " + buf + " s";
        if (o.stagger100ns > 0) {
            std::snprintf(
                buf, sizeof(buf), "%.1f", static_cast<double>(o.stagger100ns) / 10'000'000.0);
            s += std::string("（交错 ") + buf + " s）";
        }
        parts.push_back(s);
    }
    if (track.parallax.enabled && track.parallax.strengthDeg > 0.0) parts.push_back("鼠标视差");
    if (track.vignette.enabled) parts.push_back("暗角");
    if (track.motionBlur.enabled) parts.push_back("运动模糊");
    if (track.dof.enabled) parts.push_back("景深");
    std::string out = "运镜 ";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += " · ";
        out += parts[i];
    }
    return out;
}

} // namespace mortalsc
