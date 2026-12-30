#pragma once

// ---------------------------------------------------------------------------
// v0.9 运镜 (camera motion) editor helpers, UI-agnostic.
//
// Everything here is a pure function of an immutable EditTimeline (the v0.8
// value model) so the editor routes every motion edit through the same
// ApplyTimeline / EditHistory funnel as the v0.8 clip edits and undo / redo
// comes for free:
//   * edit primitives for zoom clips, 3D clips + keyframes, the track-wide
//     settings and the opening sequence (all sanitized, then validated by the
//     core NormalizeEditTimeline before the window applies them),
//   * the Auto-Zoom input composition (project manifest + mouse event track ->
//     output-clock clicks -> GenerateAutoZoomClips with the exporter letterbox
//     geometry, exactly like the CLI --timeline-auto-zoom command),
//   * the paste slot rule shared by Ctrl+V and the inspector button,
//   * the focus-board geometry shared by the monitor overlay and the inspector
//     thumbnail (source-normalized focus <-> board DIPs through the motion
//     viewport, so the anchor, the edge-safe reach and the real composition
//     agree with the canvas),
//   * labels and the quality-tier hint for the hardware / software rules.
//
// Header-only like the rest of the editor: compiled into MainWindow.xaml.cpp
// through TimelineEditorWindow.h. No XAML objects live here except wf::Rect.
// ---------------------------------------------------------------------------

#include "TimelineEditorCommon.h"

#include <optional>
#include <string>
#include <vector>

namespace mortalsc::ui::te_motion
{
    using te::kTeSec;
    using te::TeClamp;
    using te::wf::Rect;

    inline constexpr int64_t kMs = 10'000LL;

    inline double ToSec(int64_t t100ns) noexcept
    {
        return static_cast<double>(t100ns) / static_cast<double>(kTeSec);
    }

    inline int64_t SecTo100(double sec) noexcept
    {
        return static_cast<int64_t>(std::llround(sec * static_cast<double>(kTeSec)));
    }

    inline int64_t MsTo100(double ms) noexcept
    {
        return static_cast<int64_t>(std::llround(ms * static_cast<double>(kMs)));
    }

    inline constexpr double kDefaultZoom = 2.0;
    inline constexpr double kDefaultZoomDurationSec = 2.0;
    inline constexpr double kDefault3dDurationSec = 2.0;
    inline constexpr double kDefaultAutoZoom = 2.5;
    inline constexpr double kDefaultAutoZoomHoldSec = 1.2;
    inline constexpr double kDefaultAutoZoomGapSec = 0.8;
    // Recommended mouse-follow parallax range shown in the UI (the core
    // accepts up to kMotionMaxParallaxDeg).
    inline constexpr double kParallaxRecommendedMinDeg = 6.0;
    inline constexpr double kParallaxRecommendedMaxDeg = 8.0;
    inline constexpr double kMinShutterOrDof = 0.01;   // core: (0, 1]

    // -----------------------------------------------------------------------
    // Selection (one motion clip at a time; the main track stays multi-select)
    // -----------------------------------------------------------------------

    struct Selection
    {
        MotionClipKind kind = MotionClipKind::Zoom;
        std::string id;

        bool Empty() const noexcept { return id.empty(); }
        void Clear() noexcept { id.clear(); }
        void Set(MotionClipKind k, std::string clipId)
        {
            kind = k;
            id = std::move(clipId);
        }
        bool Is(MotionClipKind k, const std::string& clipId) const noexcept
        {
            return kind == k && id == clipId;
        }
    };

    // -----------------------------------------------------------------------
    // Lookup
    // -----------------------------------------------------------------------

    inline const ZoomClip* FindZoom(const EditTimeline& tl, const std::string& id) noexcept
    {
        if (id.empty()) return nullptr;
        for (const auto& z : tl.motion.zooms)
        {
            if (z.id == id) return &z;
        }
        return nullptr;
    }

    inline const Motion3dClip* Find3d(const EditTimeline& tl, const std::string& id) noexcept
    {
        if (id.empty()) return nullptr;
        for (const auto& c : tl.motion.clips3d)
        {
            if (c.id == id) return &c;
        }
        return nullptr;
    }

    inline bool ClipExists(const EditTimeline& tl, MotionClipKind kind, const std::string& id) noexcept
    {
        return kind == MotionClipKind::Zoom ? FindZoom(tl, id) != nullptr : Find3d(tl, id) != nullptr;
    }

    // Clip of the kind covering `t` (start inclusive, end exclusive).
    inline const ZoomClip* ZoomAt(const EditTimeline& tl, int64_t t) noexcept
    {
        for (const auto& z : tl.motion.zooms)
        {
            if (t >= z.start100ns && t < z.End100ns()) return &z;
        }
        return nullptr;
    }

    inline const Motion3dClip* Clip3dAt(const EditTimeline& tl, int64_t t) noexcept
    {
        for (const auto& c : tl.motion.clips3d)
        {
            if (t >= c.start100ns && t < c.End100ns()) return &c;
        }
        return nullptr;
    }

    inline bool HasMotion(const EditTimeline& tl) noexcept
    {
        return !IsMotionIdentity(tl.motion);
    }

    // -----------------------------------------------------------------------
    // Validation funnel
    // -----------------------------------------------------------------------

    inline std::string JoinProblems(const std::vector<ErrorInfo>& problems)
    {
        std::string msg;
        for (size_t i = 0; i < problems.size(); ++i)
        {
            if (i) msg += TrS("\uFF1B");
            msg += problems[i].message;
        }
        return msg;
    }

    // Normalizes (sort, relayout, schema version) and validates. Every edit
    // primitive returns through this so an invalid intermediate state can
    // never reach the window / the history / the autosave.
    inline Result<EditTimeline> Finalize(EditTimeline tl)
    {
        Result<EditTimeline> r = NormalizeEditTimeline(std::move(tl));
        if (!r.Ok()) return r;
        const std::vector<ErrorInfo> problems = ValidateEditTimeline(r.value);
        if (!problems.empty())
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, JoinProblems(problems));
        }
        return r;
    }

    // -----------------------------------------------------------------------
    // Sanitizers (keep live-slider edits inside the core ranges)
    // -----------------------------------------------------------------------

    inline double Fix(double v, double lo, double hi, double fallback) noexcept
    {
        return std::isfinite(v) ? TeClamp(v, lo, hi) : fallback;
    }

    inline void SanitizeEasingParams(MotionEasingParams& p) noexcept
    {
        p.springDampingRatio = Fix(p.springDampingRatio, 0.5, 2.0, 0.75);
        p.bezierX1 = Fix(p.bezierX1, 0.0, 1.0, 0.25);
        p.bezierY1 = Fix(p.bezierY1, -1.0, 2.0, 0.10);
        p.bezierX2 = Fix(p.bezierX2, 0.0, 1.0, 0.25);
        p.bezierY2 = Fix(p.bezierY2, -1.0, 2.0, 1.0);
    }

    inline void SanitizeZoom(ZoomClip& z) noexcept
    {
        z.zoom = Fix(z.zoom, kMotionMinZoom, kMotionMaxZoom, kDefaultZoom);
        z.focusX = Fix(z.focusX, 0.0, 1.0, 0.5);
        z.focusY = Fix(z.focusY, 0.0, 1.0, 0.5);
        z.pushZoom = Fix(z.pushZoom, 1.0, 1.5, 1.12);
        SanitizeEasingParams(z.easingParams);
        if (z.duration100ns <= 0)
        {
            z.duration100ns = kMotionMinClipDuration100ns;
        }
        const int64_t half = z.duration100ns / 2;
        z.transitionIn100ns = std::max<int64_t>(0, std::min<int64_t>(z.transitionIn100ns, half));
        z.transitionOut100ns = std::max<int64_t>(0, std::min<int64_t>(z.transitionOut100ns, half));
    }

    inline void Sanitize3dValues(Motion3dValues& v) noexcept
    {
        v.pitchDeg = Fix(v.pitchDeg, -kMotionMaxAngleDeg, kMotionMaxAngleDeg, 0.0);
        v.yawDeg = Fix(v.yawDeg, -kMotionMaxAngleDeg, kMotionMaxAngleDeg, 0.0);
        v.rollDeg = Fix(v.rollDeg, -kMotionMaxAngleDeg, kMotionMaxAngleDeg, 0.0);
        v.perspective = Fix(v.perspective, 0.0, 1.0, 0.0);
        v.zoom = Fix(v.zoom, kMotionMin3dZoom, kMotionMax3dZoom, 1.0);
        v.offsetX = Fix(v.offsetX, -kMotionMaxOffset, kMotionMaxOffset, 0.0);
        v.offsetY = Fix(v.offsetY, -kMotionMaxOffset, kMotionMaxOffset, 0.0);
    }

    inline void Sanitize3dClip(Motion3dClip& c) noexcept
    {
        if (c.duration100ns <= 0)
        {
            c.duration100ns = kMotionMinClipDuration100ns;
        }
        if (c.keyframes.empty())
        {
            Motion3dKeyframe k{};
            k.time100ns = 0;
            c.keyframes.push_back(k);
        }
        if (c.keyframes.size() > static_cast<size_t>(kMotionMaxKeyframes))
        {
            c.keyframes.resize(static_cast<size_t>(kMotionMaxKeyframes));
        }
        c.keyframes.front().time100ns = 0;
        for (auto& k : c.keyframes)
        {
            k.time100ns = std::max<int64_t>(0, std::min<int64_t>(k.time100ns, c.duration100ns));
            Sanitize3dValues(k.values);
            SanitizeEasingParams(k.easingParams);
        }
        c.transitionIn100ns = std::max<int64_t>(0, c.transitionIn100ns);
        c.transitionOut100ns = std::max<int64_t>(0, c.transitionOut100ns);
    }

    inline bool Overlaps(int64_t aStart, int64_t aEnd, int64_t bStart, int64_t bEnd) noexcept
    {
        return aStart < bEnd && bStart < aEnd;
    }

    // -----------------------------------------------------------------------
    // Clip factories (new clip = clipboard + PasteMotionClip, like the CLI)
    // -----------------------------------------------------------------------

    inline MotionClipboard MakeZoomClipboard(
        int64_t start100ns,
        int64_t duration100ns,
        double zoom = kDefaultZoom,
        double focusX = 0.5,
        double focusY = 0.5,
        MotionEasing easing = MotionEasing::Spring,
        ZoomHoldMode holdMode = ZoomHoldMode::Hold)
    {
        MotionClipboard cb{};
        cb.kind = MotionClipKind::Zoom;
        cb.zoom.id = "zoom";
        cb.zoom.start100ns = std::max<int64_t>(0, start100ns);
        cb.zoom.duration100ns = std::max<int64_t>(kMotionMinClipDuration100ns, duration100ns);
        cb.zoom.zoom = Fix(zoom, kMotionMinZoom, kMotionMaxZoom, kDefaultZoom);
        cb.zoom.focusX = Fix(focusX, 0.0, 1.0, 0.5);
        cb.zoom.focusY = Fix(focusY, 0.0, 1.0, 0.5);
        cb.zoom.easing = easing;
        cb.zoom.holdMode = holdMode;
        cb.zoom.automatic = false;
        cb.zoom.label = TrS("\u7F29\u653E");
        return cb;
    }

    inline MotionClipboard Make3dClipboard(
        int64_t start100ns,
        int64_t duration100ns,
        const Motion3dValues& values = {},
        MotionEasing easing = MotionEasing::Cubic)
    {
        MotionClipboard cb{};
        cb.kind = MotionClipKind::ThreeD;
        cb.clip3d.id = "motion3d";
        cb.clip3d.start100ns = std::max<int64_t>(0, start100ns);
        cb.clip3d.duration100ns = std::max<int64_t>(kMotionMinClipDuration100ns, duration100ns);
        Motion3dKeyframe k{};
        k.time100ns = 0;
        k.values = values;
        k.easing = easing;
        Sanitize3dValues(k.values);
        cb.clip3d.keyframes.push_back(k);
        cb.clip3d.label = "3D";
        return cb;
    }

    // Exact-position insert (fails on overlap / out of range). Ids are minted
    // by the core (zoom-<n> / motion3d-<n>).
    inline Result<EditTimeline> AddZoomClip(const EditTimeline& tl, const ZoomClip& clip)
    {
        MotionClipboard cb{};
        cb.kind = MotionClipKind::Zoom;
        cb.zoom = clip;
        cb.zoom.automatic = false;
        return PasteMotionClip(tl, cb, clip.start100ns);
    }

    inline Result<EditTimeline> Add3dClip(const EditTimeline& tl, const Motion3dClip& clip)
    {
        MotionClipboard cb{};
        cb.kind = MotionClipKind::ThreeD;
        cb.clip3d = clip;
        return PasteMotionClip(tl, cb, clip.start100ns);
    }

    // -----------------------------------------------------------------------
    // Generic mutation (lookup -> fn -> sanitize -> finalize)
    // -----------------------------------------------------------------------

    template <typename Fn>
    inline Result<EditTimeline> MutateZoom(const EditTimeline& tl, const std::string& id, Fn&& fn)
    {
        EditTimeline next = tl;
        ZoomClip* target = nullptr;
        for (auto& z : next.motion.zooms)
        {
            if (z.id == id)
            {
                target = &z;
                break;
            }
        }
        if (!target)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u7F29\u653E\u7247\u6BB5\u4E0D\u5B58\u5728\u3002"));
        }
        fn(*target);
        SanitizeZoom(*target);
        return Finalize(std::move(next));
    }

    template <typename Fn>
    inline Result<EditTimeline> Mutate3d(const EditTimeline& tl, const std::string& id, Fn&& fn)
    {
        EditTimeline next = tl;
        Motion3dClip* target = nullptr;
        for (auto& c : next.motion.clips3d)
        {
            if (c.id == id)
            {
                target = &c;
                break;
            }
        }
        if (!target)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("3D \u7247\u6BB5\u4E0D\u5B58\u5728\u3002"));
        }
        fn(*target);
        Sanitize3dClip(*target);
        return Finalize(std::move(next));
    }

    inline Result<EditTimeline> RemoveMotion(const EditTimeline& tl, MotionClipKind kind, const std::string& id)
    {
        if (!ClipExists(tl, kind, id))
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u8FD0\u955C\u7247\u6BB5\u4E0D\u5B58\u5728\u3002"));
        }
        return RemoveMotionClip(tl, id);
    }

    inline Result<EditTimeline> SetZoomAutomaticFlag(const EditTimeline& tl, const std::string& id, bool automatic)
    {
        return MutateZoom(tl, id, [automatic](ZoomClip& z)
        {
            z.automatic = automatic;
        });
    }

    // -----------------------------------------------------------------------
    // Timing (trim / move on the motion lane). Overlap with another clip of
    // the same kind is rejected; 3D keyframe times are rescaled with the clip.
    // -----------------------------------------------------------------------

    inline Result<EditTimeline> SetZoomTiming(
        const EditTimeline& tl,
        const std::string& id,
        int64_t start100ns,
        int64_t duration100ns)
    {
        const int64_t total = tl.Duration100ns();
        if (total <= 0)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u65F6\u95F4\u7EBF\u4E3A\u7A7A\u3002"));
        }
        int64_t dur = std::max<int64_t>(kMotionMinClipDuration100ns, std::min<int64_t>(duration100ns, total));
        int64_t start = std::max<int64_t>(0, start100ns);
        if (start + dur > total) start = total - dur;
        if (start < 0) start = 0;
        for (const auto& z : tl.motion.zooms)
        {
            if (z.id == id) continue;
            if (Overlaps(start, start + dur, z.start100ns, z.End100ns()))
            {
                return Result<EditTimeline>::Failure(
                    ErrorCode::InvalidArgument,
                    TrS("\u4E0E\u7F29\u653E\u7247\u6BB5 ") + z.id + TrS(" \u91CD\u53E0\u3002"));
            }
        }
        return MutateZoom(tl, id, [&](ZoomClip& z)
        {
            z.start100ns = start;
            z.duration100ns = dur;
        });
    }

    inline Result<EditTimeline> Set3dTiming(
        const EditTimeline& tl,
        const std::string& id,
        int64_t start100ns,
        int64_t duration100ns)
    {
        const int64_t total = tl.Duration100ns();
        if (total <= 0)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u65F6\u95F4\u7EBF\u4E3A\u7A7A\u3002"));
        }
        int64_t dur = std::max<int64_t>(kMotionMinClipDuration100ns, std::min<int64_t>(duration100ns, total));
        int64_t start = std::max<int64_t>(0, start100ns);
        if (start + dur > total) start = total - dur;
        if (start < 0) start = 0;
        for (const auto& c : tl.motion.clips3d)
        {
            if (c.id == id) continue;
            if (Overlaps(start, start + dur, c.start100ns, c.End100ns()))
            {
                return Result<EditTimeline>::Failure(
                    ErrorCode::InvalidArgument,
                    TrS("\u4E0E 3D \u7247\u6BB5 ") + c.id + TrS(" \u91CD\u53E0\u3002"));
            }
        }
        return Mutate3d(tl, id, [&](Motion3dClip& c)
        {
            const int64_t oldDur = c.duration100ns;
            c.start100ns = start;
            c.duration100ns = dur;
            if (oldDur > 0 && oldDur != dur && !c.keyframes.empty())
            {
                const double scale = static_cast<double>(dur) / static_cast<double>(oldDur);
                std::vector<Motion3dKeyframe> kfs;
                kfs.reserve(c.keyframes.size());
                for (const auto& k : c.keyframes)
                {
                    Motion3dKeyframe n = k;
                    n.time100ns = static_cast<int64_t>(std::llround(static_cast<double>(k.time100ns) * scale));
                    n.time100ns = std::max<int64_t>(0, std::min<int64_t>(n.time100ns, dur));
                    if (!kfs.empty() && n.time100ns <= kfs.back().time100ns) continue;
                    kfs.push_back(n);
                }
                if (kfs.empty())
                {
                    Motion3dKeyframe first = c.keyframes.front();
                    first.time100ns = 0;
                    kfs.push_back(first);
                }
                kfs.front().time100ns = 0;
                c.keyframes = std::move(kfs);
            }
        });
    }

    // -----------------------------------------------------------------------
    // 3D keyframes
    // -----------------------------------------------------------------------

    // Interpolated pose at a clip-relative time, with the same per-segment
    // easing the core evaluator uses.
    inline Motion3dValues Evaluate3dValuesAt(const Motion3dClip& c, int64_t rel100ns, MotionEasing* outEasing = nullptr) noexcept
    {
        if (c.keyframes.empty()) return {};
        if (rel100ns <= c.keyframes.front().time100ns)
        {
            if (outEasing) *outEasing = c.keyframes.front().easing;
            return c.keyframes.front().values;
        }
        for (size_t i = 1; i < c.keyframes.size(); ++i)
        {
            const Motion3dKeyframe& b = c.keyframes[i];
            if (rel100ns < b.time100ns)
            {
                const Motion3dKeyframe& a = c.keyframes[i - 1];
                const double span = static_cast<double>(b.time100ns - a.time100ns);
                const double t = span > 0.0 ? static_cast<double>(rel100ns - a.time100ns) / span : 1.0;
                const double p = EvaluateMotionEasing(a.easing, t, a.easingParams);
                const auto lerp = [p](double x, double y) noexcept { return x + (y - x) * p; };
                Motion3dValues v{};
                v.pitchDeg = lerp(a.values.pitchDeg, b.values.pitchDeg);
                v.yawDeg = lerp(a.values.yawDeg, b.values.yawDeg);
                v.rollDeg = lerp(a.values.rollDeg, b.values.rollDeg);
                v.perspective = lerp(a.values.perspective, b.values.perspective);
                v.zoom = lerp(a.values.zoom, b.values.zoom);
                v.offsetX = lerp(a.values.offsetX, b.values.offsetX);
                v.offsetY = lerp(a.values.offsetY, b.values.offsetY);
                if (outEasing) *outEasing = a.easing;
                return v;
            }
        }
        if (outEasing) *outEasing = c.keyframes.back().easing;
        return c.keyframes.back().values;
    }

    inline Result<EditTimeline> Add3dKeyframeAt(const EditTimeline& tl, const std::string& id, int64_t rel100ns)
    {
        const Motion3dClip* c = Find3d(tl, id);
        if (!c)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("3D \u7247\u6BB5\u4E0D\u5B58\u5728\u3002"));
        }
        if (c->keyframes.size() >= static_cast<size_t>(kMotionMaxKeyframes))
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u5173\u952E\u5E27\u6700\u591A 16 \u4E2A\u3002"));
        }
        int64_t t = std::max<int64_t>(0, std::min<int64_t>(rel100ns, c->duration100ns));
        for (const auto& k : c->keyframes)
        {
            if (k.time100ns == t)
            {
                return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u8BE5\u4F4D\u7F6E\u5DF2\u6709\u5173\u952E\u5E27\u3002"));
            }
        }
        if (c->keyframes.empty())
        {
            return Mutate3d(tl, id, [&](Motion3dClip& m)
            {
                Motion3dKeyframe k{};
                k.time100ns = 0;
                m.keyframes.assign(1, k);
            });
        }
        MotionEasing easing = MotionEasing::Cubic;
        const Motion3dValues values = Evaluate3dValuesAt(*c, t, &easing);
        return Mutate3d(tl, id, [&](Motion3dClip& m)
        {
            Motion3dKeyframe k{};
            k.time100ns = t;
            k.values = values;
            k.easing = easing;
            bool inserted = false;
            for (auto it = m.keyframes.begin(); it != m.keyframes.end(); ++it)
            {
                if (it->time100ns > t)
                {
                    m.keyframes.insert(it, k);
                    inserted = true;
                    break;
                }
            }
            if (!inserted) m.keyframes.push_back(k);
        });
    }

    inline Result<EditTimeline> Remove3dKeyframeAt(const EditTimeline& tl, const std::string& id, size_t index)
    {
        const Motion3dClip* c = Find3d(tl, id);
        if (!c || index >= c->keyframes.size())
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u5173\u952E\u5E27\u4E0D\u5B58\u5728\u3002"));
        }
        if (c->keyframes.size() <= 1)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u81F3\u5C11\u4FDD\u7559\u4E00\u4E2A\u5173\u952E\u5E27\u3002"));
        }
        return Mutate3d(tl, id, [&](Motion3dClip& m)
        {
            m.keyframes.erase(m.keyframes.begin() + static_cast<std::ptrdiff_t>(index));
            m.keyframes.front().time100ns = 0;
        });
    }

    struct KeyframeEdit
    {
        std::optional<Motion3dValues> values;
        std::optional<MotionEasing> easing;
        std::optional<MotionEasingParams> easingParams;
        std::optional<int64_t> time100ns;
    };

    inline Result<EditTimeline> Update3dKeyframe(const EditTimeline& tl, const std::string& id, size_t index, const KeyframeEdit& edit)
    {
        const Motion3dClip* c = Find3d(tl, id);
        if (!c || index >= c->keyframes.size())
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u5173\u952E\u5E27\u4E0D\u5B58\u5728\u3002"));
        }
        if (edit.time100ns)
        {
            if (index == 0)
            {
                return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u9996\u5173\u952E\u5E27\u5FC5\u987B\u4F4D\u4E8E\u7247\u6BB5\u8D77\u70B9\u3002"));
            }
            const int64_t prev = c->keyframes[index - 1].time100ns;
            const int64_t next = index + 1 < c->keyframes.size() ? c->keyframes[index + 1].time100ns : c->duration100ns;
            const int64_t t = *edit.time100ns;
            if (t <= prev || (index + 1 < c->keyframes.size() && t >= next) || t > c->duration100ns)
            {
                return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u5173\u952E\u5E27\u65F6\u95F4\u5FC5\u987B\u4F4D\u4E8E\u524D\u540E\u5173\u952E\u5E27\u4E4B\u95F4\u3002"));
            }
        }
        return Mutate3d(tl, id, [&](Motion3dClip& m)
        {
            Motion3dKeyframe& k = m.keyframes[index];
            if (edit.values) k.values = *edit.values;
            if (edit.easing) k.easing = *edit.easing;
            if (edit.easingParams) k.easingParams = *edit.easingParams;
            if (edit.time100ns && index > 0) k.time100ns = *edit.time100ns;
        });
    }

    // -----------------------------------------------------------------------
    // Track-wide settings and the opening sequence
    // -----------------------------------------------------------------------

    struct SettingsEdit
    {
        std::optional<bool> parallaxEnabled;
        std::optional<double> parallaxStrength;
        std::optional<bool> vignetteEnabled;
        std::optional<double> vignetteStrength;
        std::optional<bool> blurEnabled;
        std::optional<int> blurSubframes;
        std::optional<double> blurShutter;
        std::optional<bool> dofEnabled;
        std::optional<double> dofStrength;
        std::optional<double> edgeInset;
    };

    inline Result<EditTimeline> ApplySettings(const EditTimeline& tl, const SettingsEdit& e)
    {
        EditTimeline next = tl;
        MotionTrack& m = next.motion;
        if (e.parallaxEnabled) m.parallax.enabled = *e.parallaxEnabled;
        if (e.parallaxStrength) m.parallax.strengthDeg = *e.parallaxStrength;
        if (e.vignetteEnabled) m.vignette.enabled = *e.vignetteEnabled;
        if (e.vignetteStrength) m.vignette.strength = *e.vignetteStrength;
        if (e.blurEnabled) m.motionBlur.enabled = *e.blurEnabled;
        if (e.blurSubframes) m.motionBlur.subframes = *e.blurSubframes;
        if (e.blurShutter) m.motionBlur.shutter = *e.blurShutter;
        if (e.dofEnabled) m.dof.enabled = *e.dofEnabled;
        if (e.dofStrength) m.dof.strength = *e.dofStrength;
        if (e.edgeInset) m.edgeSafeInset = *e.edgeInset;
        m.parallax.strengthDeg = Fix(m.parallax.strengthDeg, 0.0, kMotionMaxParallaxDeg, 6.0);
        m.vignette.strength = Fix(m.vignette.strength, 0.0, 1.0, 0.35);
        m.motionBlur.subframes = std::clamp<int>(m.motionBlur.subframes, kMotionMinMotionBlurSubframes, kMotionMaxMotionBlurSubframes);
        m.motionBlur.shutter = Fix(m.motionBlur.shutter, kMinShutterOrDof, 1.0, 0.5);
        m.dof.strength = Fix(m.dof.strength, kMinShutterOrDof, 1.0, 0.5);
        m.edgeSafeInset = Fix(m.edgeSafeInset, 0.0, kMotionMaxEdgeSafeInset, 0.02);
        return Finalize(std::move(next));
    }

    struct OpeningEdit
    {
        std::optional<OpeningPreset> preset;
        std::optional<int64_t> duration100ns;
        std::optional<int64_t> stagger100ns;
        std::optional<bool> animateScreen;
        std::optional<bool> animateCamera;
        std::optional<bool> showPoster;
    };

    inline Result<EditTimeline> ApplyOpening(const EditTimeline& tl, const OpeningEdit& e)
    {
        EditTimeline next = tl;
        OpeningSettings& o = next.motion.opening;
        if (e.preset) o.preset = *e.preset;
        if (e.duration100ns) o.duration100ns = *e.duration100ns;
        if (e.stagger100ns) o.stagger100ns = *e.stagger100ns;
        if (e.animateScreen) o.animateScreen = *e.animateScreen;
        if (e.animateCamera) o.animateCamera = *e.animateCamera;
        if (e.showPoster) o.showPoster = *e.showPoster;
        const int64_t total = std::max<int64_t>(0, tl.Duration100ns());
        const int64_t maxDur = std::min<int64_t>(kMotionMaxOpeningDuration100ns, total);
        o.duration100ns = std::clamp<int64_t>(o.duration100ns, 0, maxDur);
        o.stagger100ns = std::clamp<int64_t>(o.stagger100ns, 0, o.duration100ns);
        if (o.preset == OpeningPreset::None || o.duration100ns <= 0)
        {
            o.duration100ns = 0;
            o.stagger100ns = 0;
        }
        return Finalize(std::move(next));
    }

    // -----------------------------------------------------------------------
    // Auto-Zoom generation (same inputs as the CLI command)
    // -----------------------------------------------------------------------

    struct AutoZoomRequest
    {
        double zoom = kDefaultAutoZoom;          // [1, 6]
        double gapSec = kDefaultAutoZoomGapSec;  // a later click starts a new cluster
        double deadzonePx = 48.0;
        double holdSec = kDefaultAutoZoomHoldSec;
        MotionEasing easing = MotionEasing::Spring;
        ZoomHoldMode holdMode = ZoomHoldMode::Hold;
    };

    struct AutoZoomOutcome
    {
        EditTimeline timeline;
        AutoZoomStats stats{};
        size_t outputClockEvents = 0;
    };

    inline Result<AutoZoomOutcome> GenerateAutoZoom(
        const EditTimeline& tl,
        const std::string& packageDirUtf8,
        const AutoZoomRequest& req,
        const std::atomic<bool>* cancelFlag = nullptr)
    {
        const EditMediaSource* primary = tl.PrimaryScreenSource();
        if (!primary || primary->width < 2 || primary->height < 2)
        {
            return Result<AutoZoomOutcome>::Failure(ErrorCode::InvalidArgument, TrS("\u65F6\u95F4\u7EBF\u6CA1\u6709\u53EF\u805A\u7126\u7684\u5C4F\u5E55\u6E90\u3002"));
        }
        // Focus anchors are canvas -> source-normalized through the geometry
        // of the default export (original resolution, exporter letterbox rule).
        const Dimensions dims = ResolveTimelineExportDimensions(
            primary->width, primary->height, TimelineExportResolution::Original);
        const FittedRect letterbox = TimelineExportLetterboxRect(
            primary->width, primary->height, dims.width, dims.height);
        CursorCoordinateMapper mapper{};
        Result<ProjectManifest> manifest = ReadProjectManifest(packageDirUtf8);
        if (!manifest.Ok())
        {
            return Result<AutoZoomOutcome>::Failure(
                manifest.error.code, TrS("\u5DE5\u7A0B\u6E05\u5355\u8BFB\u53D6\u5931\u8D25\uFF1A") + manifest.error.message);
        }
        const ProjectTrack* screenTrack = FindProjectTrack(manifest.value, ProjectTrackType::Screen);
        if (screenTrack && screenTrack->hasCaptureMetadata)
        {
            mapper.captureOriginX = screenTrack->captureOriginX;
            mapper.captureOriginY = screenTrack->captureOriginY;
            mapper.captureWidth = screenTrack->captureWidth;
            mapper.captureHeight = screenTrack->captureHeight;
        }
        else if (screenTrack && screenTrack->width > 0 && screenTrack->height > 0)
        {
            mapper.captureWidth = screenTrack->width;
            mapper.captureHeight = screenTrack->height;
        }
        else
        {
            mapper.captureWidth = primary->width;
            mapper.captureHeight = primary->height;
        }
        mapper.outputWidth = dims.width;
        mapper.outputHeight = dims.height;

        // The mouse event track remapped onto the output clock (the same
        // events the exporter's click overlay uses). A missing track yields
        // no events; only an unreadable file is an error.
        std::vector<MouseEventRecord> events;
        const ProjectTrack* mouseTrack = FindProjectTrack(manifest.value, ProjectTrackType::MouseEvents);
        if (!(mouseTrack && !mouseTrack->enabled))
        {
            const std::filesystem::path mousePath = PathFromUtf8(packageDirUtf8) / PathFromUtf8(
                (mouseTrack && !mouseTrack->path.empty()) ? mouseTrack->path : std::string("events/mouse.jsonl"));
            std::error_code ec;
            if (std::filesystem::is_regular_file(mousePath, ec))
            {
                Result<std::vector<MouseEventRecord>> ev = LoadMouseEventsJsonl(PathToUtf8(mousePath), cancelFlag);
                if (!ev.Ok())
                {
                    return Result<AutoZoomOutcome>::Failure(ev.error.code, TrS("\u9F20\u6807\u4E8B\u4EF6\u8BFB\u53D6\u5931\u8D25\uFF1A") + ev.error.message);
                }
                events = RemapMouseEventsToOutputClock(tl, ev.value);
            }
        }

        AutoZoomOptions options{};
        options.zoom = req.zoom;
        options.clusterGap100ns = std::max<int64_t>(0, SecTo100(req.gapSec));
        options.deadzonePx = std::max(0.0, req.deadzonePx);
        options.hold100ns = std::max<int64_t>(0, SecTo100(req.holdSec));
        options.easing = req.easing;
        options.holdMode = req.holdMode;
        AutoZoomStats stats{};
        Result<EditTimeline> gen = GenerateAutoZoomClips(tl, events, options, mapper, letterbox, &stats);
        if (!gen.Ok()) return Result<AutoZoomOutcome>::Failure(gen.error);
        AutoZoomOutcome outcome{};
        outcome.timeline = std::move(gen.value);
        outcome.stats = stats;
        outcome.outputClockEvents = events.size();
        return Result<AutoZoomOutcome>::Success(std::move(outcome));
    }

    inline Result<EditTimeline> ClearAutoZoom(const EditTimeline& tl)
    {
        EditTimeline next = tl;
        std::vector<ZoomClip> kept;
        kept.reserve(next.motion.zooms.size());
        for (const ZoomClip& z : next.motion.zooms)
        {
            if (!z.automatic) kept.push_back(z);
        }
        next.motion.zooms = std::move(kept);
        return Finalize(std::move(next));
    }

    inline int CountAutoZoomClips(const EditTimeline& tl) noexcept
    {
        int n = 0;
        for (const ZoomClip& z : tl.motion.zooms)
        {
            if (z.automatic) ++n;
        }
        return n;
    }

    // -----------------------------------------------------------------------
    // Paste slot rule (shared by Ctrl+V and the inspector button):
    //   at the playhead (or the given anchor) when it fits and nothing of the
    //   same kind overlaps; otherwise directly after the overlapping clip;
    //   when that would run past the end, flush against the timeline end.
    //   Returns -1 when no slot exists.
    // -----------------------------------------------------------------------

    inline int64_t NextFreeSlot(const EditTimeline& tl, MotionClipKind kind, int64_t at100ns, int64_t duration100ns) noexcept
    {
        const int64_t total = tl.Duration100ns();
        if (total <= 0 || duration100ns <= 0 || duration100ns > total) return -1;
        int64_t start = std::max<int64_t>(0, at100ns);
        bool shiftedLeft = false;
        for (int guard = 0; guard < 4096; ++guard)
        {
            int64_t hitEnd = -1;
            if (kind == MotionClipKind::Zoom)
            {
                for (const auto& z : tl.motion.zooms)
                {
                    if (Overlaps(start, start + duration100ns, z.start100ns, z.End100ns())) hitEnd = std::max<int64_t>(hitEnd, z.End100ns());
                }
            }
            else
            {
                for (const auto& c : tl.motion.clips3d)
                {
                    if (Overlaps(start, start + duration100ns, c.start100ns, c.End100ns())) hitEnd = std::max<int64_t>(hitEnd, c.End100ns());
                }
            }
            if (hitEnd < 0)
            {
                if (start + duration100ns <= total) return start;
                if (shiftedLeft) return -1;
                shiftedLeft = true;
                start = total - duration100ns;
                continue;
            }
            start = hitEnd;
            if (start + duration100ns > total) return -1;
        }
        return -1;
    }

    inline Result<EditTimeline> PasteAtNextFreeSlot(
        const EditTimeline& tl,
        const MotionClipboard& cb,
        int64_t at100ns,
        int64_t* outAt100ns = nullptr)
    {
        const int64_t dur = cb.kind == MotionClipKind::Zoom ? cb.zoom.duration100ns : cb.clip3d.duration100ns;
        if (dur <= 0)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u526A\u8D34\u677F\u4E2D\u6CA1\u6709\u8FD0\u955C\u7247\u6BB5\u3002"));
        }
        const int64_t slot = NextFreeSlot(tl, cb.kind, at100ns, dur);
        if (slot < 0)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("\u6CA1\u6709\u8DB3\u591F\u7684\u7A7A\u4F4D\u7C98\u8D34\u3002"));
        }
        Result<EditTimeline> r = PasteMotionClip(tl, cb, slot);
        if (r.Ok() && outAt100ns) *outAt100ns = slot;
        return r;
    }

    // -----------------------------------------------------------------------
    // Focus-board geometry (monitor overlay + inspector thumbnail)
    //
    // The board shows the latest composited frame (what the canvas shows), so
    // every overlay element is expressed in *output* space: a canvas point P
    // appears at (P - viewport.xy) * canvasSize / viewport.size. The anchor is
    // the focus point, the reach rect is where the focus centre may go under
    // ClampFocusToSafeArea (edge-safe inset included), and the picture rect
    // is the letterboxed source as it sits in the output.
    // -----------------------------------------------------------------------

    struct Pt
    {
        double x = 0.0;
        double y = 0.0;
    };

    struct BoardGeometry
    {
        bool valid = false;
        Rect board{};          // control rect (DIPs)
        Rect canvas{};         // canvas fitted into the board, aspect preserved (DIPs)
        Rect picture{};        // source picture in the output (DIPs)
        Rect reach{};          // focus-centre range (DIPs); degenerate when zoom is 1x
        Pt anchor{};           // focus point in the output (DIPs)
        bool threeDActive = false;
        bool motionActive = false;
        double zoom = 1.0;
        double focusX = 0.5;
        double focusY = 0.5;
        // canvas-pixel space used by the inverse mapping
        double canvasW = 0.0;
        double canvasH = 0.0;
        MotionRectD viewport{};
        FittedRect letterbox{};
        // The picture the focus is clamped in, in canvas pixels: the letterbox
        // (source aspect), exactly the size the core evaluator passes to
        // ClampFocusToSafeArea. Never the source pixel size, so the normalized
        // reach does not depend on the preview resolution.
        double picW = 0.0;
        double picH = 0.0;
        double insetPx = 0.0;  // edge-safe inset, canvas px
        double fit = 1.0;      // canvas px -> board DIPs
        // Focus-centre range in source-normalized units: exactly the bounds
        // ClampFocusToSafeArea applies (independent of the canvas resolution).
        double reachMinX = 0.5;
        double reachMaxX = 0.5;
        double reachMinY = 0.5;
        double reachMaxY = 0.5;

        double Warp() const noexcept
        {
            return viewport.width > 0.0 ? canvasW / viewport.width : 1.0;
        }

        Pt CanvasToBoard(double cx, double cy) const noexcept
        {
            const double w = Warp();
            return Pt{ canvas.X + (cx - viewport.x) * w * fit, canvas.Y + (cy - viewport.y) * w * fit };
        }

        Pt SourceToBoard(double fx, double fy) const noexcept
        {
            const double lbX = static_cast<double>(letterbox.left);
            const double lbY = static_cast<double>(letterbox.top);
            const double lbW = static_cast<double>(letterbox.right) - lbX;
            const double lbH = static_cast<double>(letterbox.bottom) - lbY;
            return CanvasToBoard(lbX + TeClamp(fx, 0.0, 1.0) * lbW, lbY + TeClamp(fy, 0.0, 1.0) * lbH);
        }

        // Board point -> source-normalized focus (what is under the cursor).
        bool BoardToSource(double bx, double by, double& fx, double& fy) const noexcept
        {
            if (!valid || fit <= 0.0) return false;
            const double w = Warp();
            if (!(w > 0.0)) return false;
            const double cx = (bx - canvas.X) / fit;
            const double cy = (by - canvas.Y) / fit;
            const double px = viewport.x + cx / w;
            const double py = viewport.y + cy / w;
            const double lbX = static_cast<double>(letterbox.left);
            const double lbY = static_cast<double>(letterbox.top);
            const double lbW = static_cast<double>(letterbox.right) - lbX;
            const double lbH = static_cast<double>(letterbox.bottom) - lbY;
            if (lbW <= 0.0 || lbH <= 0.0) return false;
            fx = (px - lbX) / lbW;
            fy = (py - lbY) / lbH;
            return std::isfinite(fx) && std::isfinite(fy);
        }

        // Applies the core edge-safe clamp for this geometry.
        void ClampFocus(double& fx, double& fy) const noexcept
        {
            if (!(picW > 0.0) || !(picH > 0.0)) return;
            ClampFocusToSafeArea(zoom, fx, fy, static_cast<uint32_t>(picW), static_cast<uint32_t>(picH), insetPx, &viewport);
        }

        // Source-normalized focus of the view that a drag produced (clamped).
        bool ClampFocusFromBoard(double bx, double by, double& fx, double& fy) const noexcept
        {
            if (!BoardToSource(bx, by, fx, fy)) return false;
            ClampFocus(fx, fy);
            return true;
        }
    };

    // Dims of the picture the motion focuses on (the primary screen source).
    inline bool PrimaryPictureSize(const EditTimeline& tl, uint32_t& w, uint32_t& h) noexcept
    {
        const EditMediaSource* primary = tl.PrimaryScreenSource();
        if (!primary)
        {
            for (const auto& s : tl.sources)
            {
                if (s.width >= 2 && s.height >= 2)
                {
                    w = s.width;
                    h = s.height;
                    return true;
                }
            }
            return false;
        }
        w = primary->width >= 2 ? primary->width : 2u;
        h = primary->height >= 2 ? primary->height : 2u;
        return true;
    }

    inline MotionEvalContext MakeEvalContext(const EditTimeline& tl, uint32_t canvasW, uint32_t canvasH) noexcept
    {
        MotionEvalContext ctx{};
        ctx.canvasWidth = canvasW;
        ctx.canvasHeight = canvasH;
        uint32_t pw = 0, ph = 0;
        if (!PrimaryPictureSize(tl, pw, ph))
        {
            pw = canvasW > 0 ? canvasW : 2u;
            ph = canvasH > 0 ? canvasH : 2u;
        }
        ctx.letterbox = TimelineExportLetterboxRect(pw, ph, canvasW, canvasH);
        return ctx;
    }

    inline MotionRectD ViewportOf(const MotionViewState& view, const MotionEvalContext& ctx, uint32_t canvasW, uint32_t canvasH) noexcept
    {
        MotionRectD vp = ComputeMotionViewport(view, ctx);
        if (!(vp.width > 0.0) || !(vp.height > 0.0))
        {
            vp = MotionRectD{ 0.0, 0.0, static_cast<double>(canvasW), static_cast<double>(canvasH) };
        }
        return vp;
    }

    inline bool ViewHas3d(const MotionViewState& v) noexcept
    {
        return v.pitchDeg != 0.0 || v.yawDeg != 0.0 || v.rollDeg != 0.0 || v.perspective != 0.0
            || v.screenScale != 1.0 || v.screenOffsetX != 0.0 || v.screenOffsetY != 0.0
            || v.screenYawDeg != 0.0 || v.screenPitchDeg != 0.0 || v.screenRollDeg != 0.0
            || v.screenPerspective != 0.0 || v.screenAlpha != 1.0;
    }

    // `viewOverride` lets a live drag evaluate a modified view (centre moved)
    // against the same canvas before the edit is committed.
    inline BoardGeometry ComputeBoardGeometry(
        const Rect& board,
        uint32_t canvasW,
        uint32_t canvasH,
        const EditTimeline& tl,
        int64_t t100ns,
        const MotionViewState* viewOverride = nullptr)
    {
        BoardGeometry g{};
        g.board = board;
        if (canvasW == 0 || canvasH == 0 || !(board.Width > 0.0) || !(board.Height > 0.0)) return g;
        const Rect fitted = te::TeFitRect(static_cast<double>(canvasW), static_cast<double>(canvasH), board.Width, board.Height);
        g.canvas = Rect{ board.X + fitted.X, board.Y + fitted.Y, fitted.Width, fitted.Height };
        g.canvasW = static_cast<double>(canvasW);
        g.canvasH = static_cast<double>(canvasH);
        g.fit = fitted.Width / static_cast<double>(canvasW);
        const MotionEvalContext ctx = MakeEvalContext(tl, canvasW, canvasH);
        MotionViewState view = viewOverride ? *viewOverride : EvaluateMotionState(tl, t100ns, ctx);
        g.viewport = ViewportOf(view, ctx, canvasW, canvasH);
        g.letterbox = ctx.letterbox;
        const double lbX = static_cast<double>(ctx.letterbox.left);
        const double lbY = static_cast<double>(ctx.letterbox.top);
        const double lbW = static_cast<double>(ctx.letterbox.right) - lbX;
        const double lbH = static_cast<double>(ctx.letterbox.bottom) - lbY;
        // Same picture and inset as EvaluateMotionState: the letterbox in canvas
        // pixels, so the fluent low-resolution preview shows the reach the
        // full-resolution export really has.
        g.picW = lbW;
        g.picH = lbH;
        g.insetPx = TeClamp(std::isfinite(tl.motion.edgeSafeInset) ? tl.motion.edgeSafeInset : 0.0, 0.0, kMotionMaxEdgeSafeInset) *
            std::min(lbW, lbH);
        g.zoom = view.zoom;
        g.focusX = view.centerX;
        g.focusY = view.centerY;
        g.threeDActive = ViewHas3d(view);
        g.motionActive = view.zoom > 1.0001 || g.threeDActive;

        const Pt tlPt = g.CanvasToBoard(lbX, lbY);
        const Pt brPt = g.CanvasToBoard(lbX + lbW, lbY + lbH);
        g.picture = Rect{ static_cast<float>(std::min(tlPt.x, brPt.x)), static_cast<float>(std::min(tlPt.y, brPt.y)),
            static_cast<float>(std::abs(brPt.x - tlPt.x)), static_cast<float>(std::abs(brPt.y - tlPt.y)) };

        g.anchor = g.SourceToBoard(view.centerX, view.centerY);

        // Reach: per-axis centre range of ClampFocusToSafeArea (half the
        // viewport in units of the letterbox, plus the normalized inset).
        double halfX = 0.5 / std::max(1.0, view.zoom);
        double halfY = halfX;
        if (lbW > 0.0 && lbH > 0.0 && g.viewport.width > 0.0 && g.viewport.height > 0.0)
        {
            halfX = std::min(0.5, 0.5 * g.viewport.width / lbW);
            halfY = std::min(0.5, 0.5 * g.viewport.height / lbH);
        }
        const double insetX = lbW > 0.0 ? g.insetPx / lbW : 0.0;
        const double insetY = lbH > 0.0 ? g.insetPx / lbH : 0.0;
        double loX = halfX + insetX, hiX = 1.0 - halfX - insetX;
        double loY = halfY + insetY, hiY = 1.0 - halfY - insetY;
        if (loX > hiX) loX = hiX = 0.5;
        if (loY > hiY) loY = hiY = 0.5;
        g.reachMinX = loX;
        g.reachMaxX = hiX;
        g.reachMinY = loY;
        g.reachMaxY = hiY;
        const Pt lo = g.SourceToBoard(loX, loY);
        const Pt hi = g.SourceToBoard(hiX, hiY);
        g.reach = Rect{ static_cast<float>(std::min(lo.x, hi.x)), static_cast<float>(std::min(lo.y, hi.y)),
            static_cast<float>(std::abs(hi.x - lo.x)), static_cast<float>(std::abs(hi.y - lo.y)) };
        g.valid = true;
        return g;
    }

    // -----------------------------------------------------------------------
    // Labels / hints
    // -----------------------------------------------------------------------

    inline std::wstring FormatZoom(double zoom)
    {
        wchar_t buf[32]{};
        swprintf_s(buf, L"%.1f\u00D7", zoom);
        return buf;
    }

    inline std::wstring ZoomClipLabel(const ZoomClip& z)
    {
        if (z.automatic) return std::wstring(TrSource(L"\u81EA\u52A8 ")) + FormatZoom(z.zoom);
        return FormatZoom(z.zoom);
    }

    inline std::wstring FormatDeg(double deg)
    {
        wchar_t buf[32]{};
        swprintf_s(buf, L"%.0f\u00B0", deg);
        return buf;
    }

    // First non-zero pose component, e.g. "3D \u4FEF\u4EF0 12\u00B0" / "3D \u7F29\u653E 1.2\u00D7".
    inline std::wstring Clip3dLabel(const Motion3dClip& c)
    {
        Motion3dValues v{};
        if (!c.keyframes.empty()) v = c.keyframes.front().values;
        std::wstring s = L"3D ";
        if (v.pitchDeg != 0.0) s += std::wstring(TrSource(L"\u4FEF\u4EF0 ")) + FormatDeg(v.pitchDeg);
        else if (v.yawDeg != 0.0) s += std::wstring(TrSource(L"\u504F\u822A ")) + FormatDeg(v.yawDeg);
        else if (v.rollDeg != 0.0) s += std::wstring(TrSource(L"\u6EDA\u8F6C ")) + FormatDeg(v.rollDeg);
        else if (v.zoom != 1.0) s += std::wstring(TrSource(L"\u7F29\u653E ")) + FormatZoom(v.zoom);
        else if (v.perspective != 0.0) s += TrSource(L"\u900F\u89C6");
        else if (v.offsetX != 0.0 || v.offsetY != 0.0) s += TrSource(L"\u504F\u79FB");
        else s += TrSource(L"\u5173\u952E\u5E27");
        if (c.keyframes.size() > 1)
        {
            wchar_t buf[32]{};
            swprintf_s(buf, TrSource(L" \u00B7 %u \u5E27").c_str(), static_cast<unsigned>(c.keyframes.size()));
            s += buf;
        }
        return s;
    }

    inline std::wstring EasingLabel(MotionEasing e)
    {
        switch (e)
        {
        case MotionEasing::Linear: return TrSource(L"\u7EBF\u6027");
        case MotionEasing::Quad: return TrSource(L"\u4E8C\u6B21");
        case MotionEasing::Cubic: return TrSource(L"\u4E09\u6B21");
        case MotionEasing::Quint: return TrSource(L"\u4E94\u6B21");
        case MotionEasing::Spring: return TrSource(L"\u5F39\u7C27");
        default: return TrSource(L"\u8D1D\u585E\u5C14");
        }
    }

    inline int EasingIndex(MotionEasing e) noexcept
    {
        return static_cast<int>(e);
    }

    inline MotionEasing EasingFromIndex(int i) noexcept
    {
        switch (i)
        {
        case 0: return MotionEasing::Linear;
        case 1: return MotionEasing::Quad;
        case 2: return MotionEasing::Cubic;
        case 3: return MotionEasing::Quint;
        case 4: return MotionEasing::Spring;
        default: return MotionEasing::Bezier;
        }
    }

    inline std::wstring HoldModeLabel(ZoomHoldMode m)
    {
        return m == ZoomHoldMode::SlowPush ? TrSource(L"\u6162\u63A8") : TrSource(L"\u4FDD\u6301");
    }

    inline std::wstring PresetLabel(OpeningPreset p)
    {
        switch (p)
        {
        case OpeningPreset::Gather: return TrSource(L"\u805A\u62E2");
        case OpeningPreset::Slide: return TrSource(L"\u4FA7\u6ED1");
        case OpeningPreset::Light3d: return TrSource(L"\u8F7B 3D");
        default: return TrSource(L"\u5173\u95ED");
        }
    }

    inline OpeningPreset PresetFromIndex(int i) noexcept
    {
        switch (i)
        {
        case 1: return OpeningPreset::Gather;
        case 2: return OpeningPreset::Slide;
        case 3: return OpeningPreset::Light3d;
        default: return OpeningPreset::None;
        }
    }

    inline int PresetIndex(OpeningPreset p) noexcept
    {
        return static_cast<int>(p);
    }

    // Quality tier for the motion track (hardware GPU vs. WARP).
    inline MotionQuality QualityFor(bool hardwareGpu, const MotionTrack& track) noexcept
    {
        return ResolveMotionQuality(hardwareGpu, track);
    }

    inline std::wstring QualityHint(bool hardwareGpu, const MotionTrack& track)
    {
        const MotionQuality q = ResolveMotionQuality(hardwareGpu, track);
        wchar_t buf[256]{};
        if (hardwareGpu)
        {
            swprintf_s(buf, TrSource(L"\u786C\u4EF6 GPU \u00B7 \u8D85\u91C7\u6837 %d\u00D7 \u00B7 \u5B50\u5E27\u4E0A\u9650 %d%s").c_str(),
                q.supersample, q.maxSubframes, q.allowDof ? TrSource(L" \u00B7 \u5141\u8BB8\u666F\u6DF1") : L"");
        }
        else
        {
            swprintf_s(buf, TrSource(L"\u8F6F\u4EF6\u6E32\u67D3 (WARP) \u00B7 \u65E0\u8D85\u91C7\u6837 \u00B7 \u5B50\u5E27\u4E0A\u9650 %d \u00B7 \u65E0\u666F\u6DF1").c_str(), q.maxSubframes);
        }
        return buf;
    }

    // Motion clip boundaries for timeline snapping.
    inline std::vector<int64_t> MotionSnapTimes(const EditTimeline& tl)
    {
        std::vector<int64_t> times;
        times.reserve(tl.motion.zooms.size() * 2 + tl.motion.clips3d.size() * 2);
        for (const auto& z : tl.motion.zooms)
        {
            times.push_back(z.start100ns);
            times.push_back(z.End100ns());
        }
        for (const auto& c : tl.motion.clips3d)
        {
            times.push_back(c.start100ns);
            times.push_back(c.End100ns());
        }
        return times;
    }
} // namespace mortalsc::ui::te_motion
