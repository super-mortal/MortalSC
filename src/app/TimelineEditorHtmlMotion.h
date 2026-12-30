#pragma once

// ---------------------------------------------------------------------------
// v0.14 HTML motion: pure helpers shared by the editor window, the right
// inspector (TimelineEditorHtmlMotionUi.h) and the monitor overlay. Everything
// here is stateless so the window keeps owning the selection, the edits and
// the history (the helpers only compute). Template files are never touched:
// every user change is an immutable timeline operation from
// mortalsc/html_motion_timeline.h (MotionElementEdit on the clip).
// ---------------------------------------------------------------------------

#include "TimelineEditorVisual.h"

namespace mortalsc::ui
{
    namespace te_html_ui
    {
        // Does the timeline hold an HTML motion clip `id` (overlay or
        // main-track transition)?
        inline bool ClipExists(const EditTimeline& tl, const std::string& id) noexcept
        {
            return tl.htmlMotion.Find(id) != nullptr || FindHtmlMotionClipData(tl, id) != nullptr;
        }

        inline bool IsTransition(const EditTimeline& tl, const std::string& id) noexcept
        {
            bool isTransition = false;
            return FindHtmlMotionClipData(tl, id, &isTransition) != nullptr && isTransition;
        }

        inline const HtmlMotionClip* FindOverlay(const EditTimeline& tl, const std::string& id) noexcept
        {
            return tl.htmlMotion.Find(id);
        }

        inline const EditClip* FindTransition(const EditTimeline& tl, const std::string& id) noexcept
        {
            for (const EditClip& c : tl.clips)
            {
                if (c.id == id) return IsHtmlMotionTransitionClip(c) ? &c : nullptr;
            }
            return nullptr;
        }

        // Main-track transition starting exactly at `at100ns` (nullptr when
        // none); used to locate the clip InsertHtmlMotionTransition appended.
        inline const EditClip* FindTransitionAt(const EditTimeline& tl, int64_t at100ns) noexcept
        {
            for (const EditClip& c : tl.clips)
            {
                if (IsHtmlMotionTransitionClip(c) && c.timelineStart100ns == at100ns) return &c;
            }
            return nullptr;
        }

        inline int64_t StartOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            if (const HtmlMotionClip* o = tl.htmlMotion.Find(id)) return o->start100ns;
            if (const EditClip* c = FindTransition(tl, id)) return c->timelineStart100ns;
            return 0;
        }

        inline int64_t DurationOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            if (const HtmlMotionClip* o = tl.htmlMotion.Find(id)) return o->duration100ns;
            if (const EditClip* c = FindTransition(tl, id)) return c->duration100ns;
            return 0;
        }

        inline int TrackOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            if (const HtmlMotionClip* o = tl.htmlMotion.Find(id)) return o->track;
            return 0;
        }

        inline const HtmlMotionClipData* DataOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            return FindHtmlMotionClipData(tl, id, nullptr);
        }

        inline const HtmlMotionTemplateInfo* TemplateInfoOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            const HtmlMotionClipData* data = DataOf(tl, id);
            return data ? FindHtmlMotionTemplate(data->templateId) : nullptr;
        }

        inline std::string TemplateNameOf(const EditTimeline& tl, const std::string& id)
        {
            const HtmlMotionClipData* data = DataOf(tl, id);
            return data ? HtmlMotionTemplateDisplayName(data->templateId) : std::string();
        }

        // Index of a template id in the catalogue (0 when unknown).
        inline int TemplateIndex(const std::string& templateId) noexcept
        {
            const auto& list = HtmlMotionTemplates();
            for (size_t i = 0; i < list.size(); ++i)
            {
                if (ToString(list[i].id) == templateId) return static_cast<int>(i);
            }
            return 0;
        }

        inline std::vector<std::wstring> TemplateNames()
        {
            std::vector<std::wstring> out;
            for (const HtmlMotionTemplateInfo& t : HtmlMotionTemplates())
            {
                // Display name is localized at render time; the stored clip label keeps the zh source.
                out.push_back(TrSource(mortalsc::Utf8ToWide(t.name)) + L" \u00B7 " + mortalsc::Utf8ToWide(ToString(t.id)));
            }
            return out;
        }

        inline std::wstring ElementLabel(const HtmlMotionTemplateInfo& tpl, const std::string& elementId)
        {
            if (const MotionElementDecl* decl = FindMotionElementDecl(tpl, elementId))
            {
                return TrSource(mortalsc::Utf8ToWide(decl->label)) + L" (" + mortalsc::Utf8ToWide(decl->id) + L")";
            }
            return mortalsc::Utf8ToWide(elementId);
        }

        inline std::wstring ElementTypeLabel(MotionElementType type)
        {
            switch (type)
            {
            case MotionElementType::Shape: return TrSource(L"\u5F62\u72B6");            // 形状
            case MotionElementType::Image: return TrSource(L"\u56FE\u7247\u4F4D");     // 图片位
            case MotionElementType::CameraSlot: return TrSource(L"\u6444\u50CF\u5934\u753B\u9762\u4F4D"); // 摄像头画面位
            default: return TrSource(L"\u6587\u5B57");                                 // 文字
            }
        }

        inline std::wstring ParamTypeLabel(MotionParamType type)
        {
            switch (type)
            {
            case MotionParamType::Color: return TrSource(L"\u989C\u8272");            // 颜色
            case MotionParamType::Lines: return TrSource(L"\u591A\u884C\u5217\u8868"); // 多行列表
            case MotionParamType::Code: return TrSource(L"\u4EE3\u7801/\u5FEB\u6377\u952E"); // 代码/快捷键
            default: return TrSource(L"\u6587\u5B57");                                 // 文字
            }
        }

        // -------------------------------------------------------------------
        // Immutable edits on the selected clip (overlay or transition).
        // -------------------------------------------------------------------

        // Applies `edit` to the overlay `id` and normalizes the result.
        template <typename EditT>
        inline Result<EditTimeline> EditOverlay(const EditTimeline& tl, const std::string& id, EditT&& edit)
        {
            const HtmlMotionClip* clip = tl.htmlMotion.Find(id);
            if (!clip)
            {
                return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("HTML \u52A8\u6548\u8F68\u9053\u4E2D\u4E0D\u5B58\u5728 ID \u4E3A \"") + id + TrS("\" \u7684\u53E0\u52A0\u7247\u6BB5\u3002"));
            }
            HtmlMotionClip next = *clip;
            edit(next);
            return UpdateHtmlMotionOverlay(tl, next);
        }

        inline Result<EditTimeline> WithTiming(const EditTimeline& tl, const std::string& id, int64_t start100ns, int64_t duration100ns)
        {
            return EditOverlay(tl, id, [start100ns, duration100ns](HtmlMotionClip& c)
            {
                c.start100ns = start100ns;
                c.duration100ns = duration100ns;
            });
        }

        inline Result<EditTimeline> WithTrack(const EditTimeline& tl, const std::string& id, int track)
        {
            const int t = static_cast<int>(te::TeClamp(static_cast<double>(track), 0.0, static_cast<double>(kHtmlMotionMaxOverlayTracks - 1)));
            return EditOverlay(tl, id, [t](HtmlMotionClip& c) { c.track = t; });
        }

        inline Result<EditTimeline> WithOpacity(const EditTimeline& tl, const std::string& id, double opacity)
        {
            const double v = te::TeClamp(opacity, 0.0, 1.0);
            return EditOverlay(tl, id, [v](HtmlMotionClip& c) { c.opacity = v; });
        }

        // -1 keeps the current fade.
        inline Result<EditTimeline> WithFade(const EditTimeline& tl, const std::string& id, int64_t fadeIn100ns, int64_t fadeOut100ns)
        {
            return EditOverlay(tl, id, [fadeIn100ns, fadeOut100ns](HtmlMotionClip& c)
            {
                if (fadeIn100ns >= 0) c.fadeIn100ns = fadeIn100ns;
                if (fadeOut100ns >= 0) c.fadeOut100ns = fadeOut100ns;
            });
        }

        inline Result<EditTimeline> WithLabel(const EditTimeline& tl, const std::string& id, const std::string& label)
        {
            std::string trimmed = label;
            while (!trimmed.empty() && (trimmed.back() == '\r' || trimmed.back() == '\n' || trimmed.back() == ' ')) trimmed.pop_back();
            if (trimmed.size() > 60) trimmed.resize(60);
            if (const HtmlMotionClip* clip = tl.htmlMotion.Find(id))
            {
                return EditOverlay(tl, id, [trimmed](HtmlMotionClip& c) { c.label = trimmed; });
            }
            if (FindTransition(tl, id))
            {
                // Main-track transitions carry their label on the clip.
                return SetClipLabel(tl, id, trimmed);
            }
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("HTML \u52A8\u6548\u8F68\u9053\u4E2D\u4E0D\u5B58\u5728 ID \u4E3A \"") + id + TrS("\" \u7684\u7247\u6BB5\u3002"));
        }

        // Switches the template of a clip: parameters and element edits of the
        // old template no longer apply, camera slot / audio settings are kept.
        inline Result<EditTimeline> WithTemplate(const EditTimeline& tl, const std::string& id, HtmlMotionTemplateId tpl)
        {
            const HtmlMotionClipData* cur = DataOf(tl, id);
            if (!cur) return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("HTML \u52A8\u6548\u8F68\u9053\u4E2D\u4E0D\u5B58\u5728 ID \u4E3A \"") + id + TrS("\" \u7684\u7247\u6BB5\u3002"));
            HtmlMotionClipData data = MakeHtmlMotionClipData(tpl);
            data.showCameraSlot = cur->showCameraSlot;
            data.cameraSlotRect = cur->cameraSlotRect;
            data.slotCornerRadius = cur->slotCornerRadius;
            data.audioMuted = cur->audioMuted;
            data.audioGain = cur->audioGain;
            return SetHtmlMotionClipData(tl, id, std::move(data));
        }

        // An empty `value` removes the override (template default).
        inline Result<EditTimeline> WithParam(const EditTimeline& tl, const std::string& id, const std::string& name, const std::string& value)
        {
            return SetHtmlMotionParam(tl, id, name, value);
        }

        // Upserts the edit of one element (identity removes the edit).
        inline Result<EditTimeline> WithElementEdit(const EditTimeline& tl, const std::string& id, const std::string& elementId, const MotionElementEdit& edit)
        {
            MotionElementEdit e = edit;
            e.elementId = elementId;
            return SetHtmlMotionElementEdit(tl, id, e);
        }

        inline Result<EditTimeline> WithElementHidden(const EditTimeline& tl, const std::string& id, const std::string& elementId, bool hidden)
        {
            const HtmlMotionClipData* data = DataOf(tl, id);
            if (!data) return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("HTML \u52A8\u6548\u8F68\u9053\u4E2D\u4E0D\u5B58\u5728 ID \u4E3A \"") + id + TrS("\" \u7684\u7247\u6BB5\u3002"));
            MotionElementEdit e = data->FindEdit(elementId) ? *data->FindEdit(elementId) : MotionElementEdit{};
            e.elementId = elementId;
            e.hidden = hidden;
            return SetHtmlMotionElementEdit(tl, id, e);
        }

        inline Result<EditTimeline> WithCameraSlot(const EditTimeline& tl, const std::string& id, bool show, const NormalizedRect2D& rect)
        {
            return SetHtmlMotionCameraSlot(tl, id, show, rect);
        }

        inline Result<EditTimeline> WithAudio(const EditTimeline& tl, const std::string& id, bool muted, double gain)
        {
            return SetHtmlMotionAudio(tl, id, muted, gain);
        }

        inline Result<EditTimeline> WithSlotRadius(const EditTimeline& tl, const std::string& id, double radius)
        {
            const HtmlMotionClipData* cur = DataOf(tl, id);
            if (!cur) return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("HTML \u52A8\u6548\u8F68\u9053\u4E2D\u4E0D\u5B58\u5728 ID \u4E3A \"") + id + TrS("\" \u7684\u7247\u6BB5\u3002"));
            HtmlMotionClipData data = *cur;
            data.slotCornerRadius = te::TeClamp(radius, 0.0, 1.0);
            return SetHtmlMotionClipData(tl, id, std::move(data));
        }

        // Removes every element edit of the clip (template look restored).
        inline Result<EditTimeline> WithResetEdits(const EditTimeline& tl, const std::string& id)
        {
            const HtmlMotionClipData* cur = DataOf(tl, id);
            if (!cur) return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("HTML \u52A8\u6548\u8F68\u9053\u4E2D\u4E0D\u5B58\u5728 ID \u4E3A \"") + id + TrS("\" \u7684\u7247\u6BB5\u3002"));
            HtmlMotionClipData data = *cur;
            data.edits.clear();
            return SetHtmlMotionClipData(tl, id, std::move(data));
        }

        // Current edit of an element (identity when none).
        inline MotionElementEdit EditOf(const HtmlMotionClipData& data, const std::string& elementId)
        {
            MotionElementEdit e{};
            if (const MotionElementEdit* p = data.FindEdit(elementId)) e = *p;
            e.elementId = elementId;
            return e;
        }

        // -------------------------------------------------------------------
        // Interactive element editing (monitor overlay). `dxCanvas` / `dyCanvas`
        // are canvas fractions (monitor px / board size); the template applies
        // offsets as translate(offsetX * 100vw, offsetY * 100vh), so they map
        // 1:1. Rotation / scale keep the offset; every field is clamped to the
        // ranges the validator accepts.
        // -------------------------------------------------------------------

        inline MotionElementEdit MoveElement(const MotionElementEdit& start, double dxCanvas, double dyCanvas) noexcept
        {
            MotionElementEdit e = start;
            e.offsetX = te::TeClamp(start.offsetX + dxCanvas, -kHtmlMotionEditMaxOffset, kHtmlMotionEditMaxOffset);
            e.offsetY = te::TeClamp(start.offsetY + dyCanvas, -kHtmlMotionEditMaxOffset, kHtmlMotionEditMaxOffset);
            return e;
        }

        // Corner / edge drag: `ratio` is the new size over the start size of
        // the dragged axis (corners: distance to the box centre).
        inline MotionElementEdit ScaleElement(const MotionElementEdit& start, double ratio) noexcept
        {
            MotionElementEdit e = start;
            if (!(ratio > 1e-6) || !std::isfinite(ratio)) return e;
            e.scale = te::TeClamp(start.scale * ratio, kHtmlMotionEditMinScale, kHtmlMotionEditMaxScale);
            return e;
        }

        inline MotionElementEdit RotateElement(const MotionElementEdit& start, double deltaDeg) noexcept
        {
            MotionElementEdit e = start;
            if (!std::isfinite(deltaDeg)) return e;
            e.rotationDeg = te::TeClamp(start.rotationDeg + deltaDeg, -kHtmlMotionEditMaxRotation, kHtmlMotionEditMaxRotation);
            return e;
        }

        // Angle (degrees) of the pointer around a centre; used for the rotate stem.
        inline double PointAngleDeg(double cx, double cy, double px, double py) noexcept
        {
            return std::atan2(py - cy, px - cx) * 180.0 / 3.14159265358979323846;
        }

        // Delta in (-180, 180].
        inline double AngleDeltaDeg(double from, double to) noexcept
        {
            double d = std::fmod(to - from, 360.0);
            if (d > 180.0) d -= 360.0;
            if (d <= -180.0) d += 360.0;
            return d;
        }

        // -------------------------------------------------------------------
        // Text helpers
        // -------------------------------------------------------------------

        inline std::wstring SecondsText(double sec)
        {
            wchar_t buf[32]{};
            swprintf_s(buf, L"%.2f s", sec);
            return buf;
        }

        inline std::wstring PercentText(double v)
        {
            wchar_t buf[32]{};
            swprintf_s(buf, L"%.1f%%", v * 100.0);
            return buf;
        }

        inline std::wstring RectText(const NormalizedRect2D& r)
        {
            return L"X " + PercentText(r.left) + L" \u00B7 Y " + PercentText(r.top) +
                L" \u00B7 W " + PercentText(r.width) + L" \u00B7 H " + PercentText(r.height);
        }

        // Default timing for a new clip at `playhead`: to the end of the
        // timeline or the template default, whichever is shorter (min 0.5 s).
        inline double DefaultDurationSec(int64_t duration100ns, int64_t start100ns, double templateSec) noexcept
        {
            const double remain = te::Te100ToSec(std::max<int64_t>(0, duration100ns - start100ns));
            const double want = templateSec > 0.0 ? templateSec : kHtmlMotionDefaultDurationSec;
            return std::max(0.5, std::min(want, remain > 0.0 ? remain : want));
        }

        // Font weight combo: index 0 = template default, then 100..900.
        inline std::vector<std::wstring> FontWeightNames()
        {
            std::vector<std::wstring> out{ std::wstring(TrSource(L"\u9ED8\u8BA4")) };   // 默认
            for (int w = kHtmlMotionEditMinFontWeight; w <= kHtmlMotionEditMaxFontWeight; w += 100) out.push_back(std::to_wstring(w));
            return out;
        }

        inline int FontWeightIndex(int weight) noexcept
        {
            if (weight < kHtmlMotionEditMinFontWeight) return 0;
            int idx = (weight - kHtmlMotionEditMinFontWeight) / 100 + 1;
            const int last = (kHtmlMotionEditMaxFontWeight - kHtmlMotionEditMinFontWeight) / 100 + 1;
            return std::clamp(idx, 0, last);
        }

        inline int FontWeightFromIndex(int index) noexcept
        {
            if (index <= 0) return 0;
            return kHtmlMotionEditMinFontWeight + (index - 1) * 100;
        }

        // Minimal sanity check for the colour text box (full validation stays in core).
        inline bool LooksLikeHexColor(const std::string& text) noexcept
        {
            return IsValidHtmlMotionColor(text);
        }
    } // namespace te_html_ui
} // namespace mortalsc::ui
