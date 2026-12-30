#pragma once

// ---------------------------------------------------------------------------
// v0.8 剪辑台 (timeline editor) shared pieces: theme brushes resolved for the
// current light/dark theme, time formatting, geometry helpers, small element
// factories, the media-bin drag payload and the per-source visual cache
// (waveform envelope + thumbnail strip with loading / failed / cancelled
// states).
//
// Header-only on purpose: the WinUI project file lists its translation units
// explicitly, so the whole editor (TimelineEditorCommon.h,
// TimelineEditorTimeline.h, TimelineEditorWindow.h) is compiled as part of
// MainWindow.xaml.cpp. Everything lives in mortalsc::ui::te and uses fully
// qualified WinRT names.
// ---------------------------------------------------------------------------

#include "mortalsc/acoustic_pause.h"
#include "mortalsc/app_config.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/edit_history.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/logger.h"
#include "mortalsc/media_cache.h"
#include "mortalsc/mp4_verifier.h"
#include "mortalsc/recording_library.h"
#include "mortalsc/scene_timeline.h"
#include "mortalsc/speech_transcriber.h"
#include "mortalsc/subtitle_track.h"
#include "mortalsc/timeline_export.h"
#include "mortalsc/timeline_preview.h"
#include "mortalsc/types.h"

#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Input.h>

#include <shobjidl.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace mortalsc::ui::te
{
    namespace xaml = ::winrt::Microsoft::UI::Xaml;
    namespace ctl = ::winrt::Microsoft::UI::Xaml::Controls;
    namespace prim = ::winrt::Microsoft::UI::Xaml::Controls::Primitives;
    namespace med = ::winrt::Microsoft::UI::Xaml::Media;
    namespace img = ::winrt::Microsoft::UI::Xaml::Media::Imaging;
    namespace shp = ::winrt::Microsoft::UI::Xaml::Shapes;
    namespace inp = ::winrt::Microsoft::UI::Xaml::Input;
    namespace mi = ::winrt::Microsoft::UI::Input;
    namespace dqns = ::winrt::Microsoft::UI::Dispatching;
    namespace wing = ::winrt::Microsoft::UI::Windowing;
    namespace wf = ::winrt::Windows::Foundation;
    namespace ws = ::winrt::Windows::System;
    namespace wu = ::winrt::Windows::UI;
    namespace wui = ::winrt::Windows::UI;
    namespace wadt = ::winrt::Windows::ApplicationModel::DataTransfer;
    namespace wg = ::winrt::Windows::Graphics;

    using winrt::Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap;

    namespace mwing = ::winrt::Microsoft::UI::Windowing;
    namespace mxi = ::winrt::Microsoft::UI::Xaml::Input;

    using TeSourceVisualList = std::vector<std::shared_ptr<struct TeSourceVisual>>;
    struct TeSourceVisual;

    constexpr int64_t kTeSec = 10'000'000LL;
    constexpr double kTeMinZoom = 4.0;      // DIPs per second
    constexpr double kTeMaxZoom = 2000.0;
    constexpr double kTeDefaultZoom = 80.0;
    constexpr double kTeRulerHeight = 26.0;
    constexpr double kTeMarkerLaneHeight = 18.0;
    constexpr double kTeTrackTop = kTeRulerHeight + kTeMarkerLaneHeight;
    constexpr double kTeSnapPx = 8.0;       // snap radius in DIPs
    constexpr double kTeMergePx = 6.0;      // merge affordance hit radius
    // v0.9 + v0.10 + v0.13 lanes below the main track (zoom + 3D + camera motion + subtitle)
    constexpr double kTeMotionLaneHeight = 22.0;  // one lane, DIPs
    constexpr double kTeMotionLaneGap = 2.0;      // between lanes
    constexpr double kTeMotionLanesBlock = 1.0 + 4.0 * kTeMotionLaneHeight + 3.0 * kTeMotionLaneGap;   // zoom + 3D + camera + subtitle
    // v0.11 audio lanes under the motion+subtitle lanes: row 1 = music / sfx clips,
    // row 2 = voice-over clips (+ the sound-synth indicator chip)
    constexpr double kTeAudioLaneHeight = 20.0;
    constexpr double kTeAudioLaneGap = 2.0;
    constexpr double kTeAudioLanesBlock = 1.0 + 2.0 * kTeAudioLaneHeight + kTeAudioLaneGap;
    constexpr double kTeMotionTrimPx = 7.0;       // edge handle width of a motion clip
    constexpr double kTeMotionCreateDragPx = 4.0; // lane press becomes a range drag past this distance
    constexpr double kTeDefaultFreezeSec = 1.0;
    constexpr double kTeDefaultBlackSec = 1.0;
    // v0.12 visual lanes below the camera lane. Rows appear on demand (one per
    // layer track in use, at least one per family that has clips or is pinned).
    enum class VisualLaneFamily { Privacy = 0, Visual = 1 };   // blur+spotlight / overlay+sticker
    constexpr double kTeVisualMinClipSec = 0.1;                // shortest visual clip (s)

    inline double TeClamp(double v, double lo, double hi) noexcept
    {
        return v < lo ? lo : (v > hi ? hi : v);
    }

    inline double Te100ToSec(int64_t t100ns) noexcept
    {
        return static_cast<double>(t100ns) / static_cast<double>(kTeSec);
    }

    inline int64_t TeSecTo100(double sec) noexcept
    {
        if (!(sec > 0.0)) return 0;
        return static_cast<int64_t>(sec * static_cast<double>(kTeSec) + 0.5);
    }

    // -----------------------------------------------------------------------
    // Time formatting
    // -----------------------------------------------------------------------

    // "MM:SS.mmm" (or "H:MM:SS.mmm" beyond one hour); negative values clamp to 0.
    inline std::wstring TeFormatTimecode(int64_t t100ns)
    {
        if (t100ns < 0) t100ns = 0;
        const int64_t totalMs = t100ns / 10'000LL;
        const int64_t hrs = totalMs / 3'600'000LL;
        const int64_t mins = (totalMs % 3'600'000LL) / 60'000LL;
        const int64_t secs = (totalMs % 60'000LL) / 1'000LL;
        const int64_t ms = totalMs % 1'000LL;
        wchar_t buf[40]{};
        if (hrs > 0)
        {
            swprintf_s(buf, L"%lld:%02lld:%02lld.%03lld", static_cast<long long>(hrs), static_cast<long long>(mins),
                static_cast<long long>(secs), static_cast<long long>(ms));
        }
        else
        {
            swprintf_s(buf, L"%02lld:%02lld.%03lld", static_cast<long long>(mins), static_cast<long long>(secs),
                static_cast<long long>(ms));
        }
        return buf;
    }

    // "MM:SS" (or "H:MM:SS") without milliseconds (ruler labels, summaries).
    inline std::wstring TeFormatTimeShort(int64_t t100ns)
    {
        if (t100ns < 0) t100ns = 0;
        const int64_t totalSec = t100ns / kTeSec;
        const int64_t hrs = totalSec / 3600;
        const int64_t mins = (totalSec % 3600) / 60;
        const int64_t secs = totalSec % 60;
        wchar_t buf[32]{};
        if (hrs > 0)
        {
            swprintf_s(buf, L"%lld:%02lld:%02lld", static_cast<long long>(hrs), static_cast<long long>(mins),
                static_cast<long long>(secs));
        }
        else
        {
            swprintf_s(buf, L"%02lld:%02lld", static_cast<long long>(mins), static_cast<long long>(secs));
        }
        return buf;
    }

    // Short duration "M:SS.s" for clip labels and the media bin.
    inline std::wstring TeFormatShort(double seconds)
    {
        seconds = std::max(0.0, seconds);
        const int64_t total10 = static_cast<int64_t>(std::llround(seconds * 10.0));
        const int64_t mins = total10 / 600;
        const int64_t secs = (total10 % 600) / 10;
        const int64_t tenth = total10 % 10;
        wchar_t buf[32]{};
        swprintf_s(buf, L"%lld:%02lld.%lld", static_cast<long long>(mins), static_cast<long long>(secs),
            static_cast<long long>(tenth));
        return buf;
    }

    // "12.34 秒" / "1 分 05 秒" / "1 小时 02 分".
    inline std::wstring TeFormatDurationHuman(int64_t t100ns)
    {
        if (t100ns < 0) t100ns = 0;
        const double sec = Te100ToSec(t100ns);
        wchar_t buf[48]{};
        if (sec >= 3600.0)
        {
            swprintf_s(buf, TrSource(L"%lld 小时 %02lld 分").c_str(), static_cast<long long>(sec) / 3600,
                (static_cast<long long>(sec) % 3600) / 60);
        }
        else if (sec >= 60.0)
        {
            const long long total = static_cast<long long>(sec + 0.5);
            swprintf_s(buf, TrSource(L"%lld 分 %02lld 秒").c_str(), total / 60, total % 60);
        }
        else
        {
            swprintf_s(buf, TrSource(L"%.2f 秒").c_str(), sec);
        }
        return buf;
    }

    // Ruler tick label: whole seconds "M:SS", sub-second ticks "SS.s".
    inline std::wstring TeFormatTick(double seconds, bool subSecond)
    {
        seconds = std::max(0.0, seconds);
        wchar_t buf[32]{};
        if (!subSecond)
        {
            const int64_t total = static_cast<int64_t>(std::llround(seconds));
            swprintf_s(buf, L"%lld:%02lld", static_cast<long long>(total / 60), static_cast<long long>(total % 60));
            return buf;
        }
        const int whole = static_cast<int>(std::floor(seconds));
        const int tenth = static_cast<int>(std::lround((seconds - std::floor(seconds)) * 10.0)) % 10;
        swprintf_s(buf, L"%02d.%d", whole % 60, tenth);
        return buf;
    }

    // Nearest "nice" ruler step (seconds) so that labels stay >= 70 DIPs apart.
    inline double TeRulerStep(double zoom)
    {
        static const double kSteps[] = { 0.1, 0.2, 0.5, 1.0, 2.0, 5.0, 10.0, 15.0, 30.0, 60.0,
            120.0, 300.0, 600.0, 1200.0, 1800.0, 3600.0 };
        const double minStep = 70.0 / std::max(kTeMinZoom, zoom);
        for (double s : kSteps)
        {
            if (s >= minStep) return s;
        }
        return 3600.0;
    }

    // Snaps t100ns to the nearest candidate within thresholdPx (converted to
    // time through pxPerSec). Returns t unchanged when nothing is close enough.
    inline int64_t TeSnapTime(int64_t t100ns, const std::vector<int64_t>& candidates, double pxPerSec, double thresholdPx)
    {
        if (pxPerSec <= 0.0 || candidates.empty()) return t100ns;
        const int64_t threshold = static_cast<int64_t>(thresholdPx / pxPerSec * static_cast<double>(kTeSec));
        int64_t best = t100ns;
        int64_t bestDist = 0;
        bool found = false;
        for (int64_t c : candidates)
        {
            const int64_t dist = c > t100ns ? c - t100ns : t100ns - c;
            if (!found || dist < bestDist)
            {
                found = true;
                bestDist = dist;
                best = c;
            }
        }
        return (found && bestDist <= threshold) ? best : t100ns;
    }

    // Letterboxed destination rectangle for `srcW x srcH` inside `boxW x boxH`.
    inline wf::Rect TeFitRect(double srcW, double srcH, double boxW, double boxH) noexcept
    {
        if (srcW <= 0.0 || srcH <= 0.0 || boxW <= 0.0 || boxH <= 0.0) return {};
        const double scale = std::min(boxW / srcW, boxH / srcH);
        const double w = srcW * scale;
        const double h = srcH * scale;
        return { static_cast<float>((boxW - w) * 0.5), static_cast<float>((boxH - h) * 0.5),
            static_cast<float>(w), static_cast<float>(h) };
    }

    // Even-aligned size of `srcW x srcH` fitted inside `boxW x boxH` (>= 16 px).
    // Unknown source sizes (0) yield the box itself.
    inline void TeFitEven(uint32_t srcW, uint32_t srcH, uint32_t boxW, uint32_t boxH, uint32_t& outW, uint32_t& outH) noexcept
    {
        if (srcW == 0 || srcH == 0 || boxW == 0 || boxH == 0)
        {
            outW = boxW & ~1u;
            outH = boxH & ~1u;
            return;
        }
        const double scale = std::min(static_cast<double>(boxW) / srcW, static_cast<double>(boxH) / srcH);
        uint32_t w = static_cast<uint32_t>(std::lround(srcW * scale)) & ~1u;
        uint32_t h = static_cast<uint32_t>(std::lround(srcH * scale)) & ~1u;
        outW = std::max(16u, w);
        outH = std::max(16u, h);
    }

    // -----------------------------------------------------------------------
    // Theme
    // -----------------------------------------------------------------------

    struct TeTheme
    {
        bool dark = true;
        med::Brush canvas{ nullptr };
        med::Brush card{ nullptr };
        med::Brush cardAlt{ nullptr };
        med::Brush border{ nullptr };
        med::Brush textPrimary{ nullptr };
        med::Brush textSecondary{ nullptr };
        med::Brush textMuted{ nullptr };
        med::Brush accent{ nullptr };
        med::Brush accentSubtle{ nullptr };
        med::Brush cyan{ nullptr };
        med::Brush cyanSubtle{ nullptr };
        med::Brush emerald{ nullptr };
        med::Brush emeraldSubtle{ nullptr };
        med::Brush red{ nullptr };
        med::Brush redSubtle{ nullptr };
        med::Brush amber{ nullptr };
        med::Brush amberSubtle{ nullptr };
        med::Brush transparent{ nullptr };
        med::Brush stage{ nullptr };          // monitor background (always near-black)
        med::Brush labelScrim{ nullptr };
        med::Brush splitter{ nullptr };
        med::Brush splitterHover{ nullptr };
        med::Brush overlayScrim{ nullptr };
        med::Brush badgeBg{ nullptr };
        med::Brush trackBackdropBrush{ nullptr };
        xaml::Style primaryStyle;
        xaml::Style secondaryStyle;
        xaml::Style ghostStyle;
        xaml::Style dangerStyle;
        med::FontFamily appFont{ nullptr };
        med::FontFamily monoFont{ nullptr };
        med::FontFamily iconFont{ nullptr };
        wui::Color clipMediaFill;
        wui::Color clipMediaBorder;
        wui::Color clipFreezeFill;
        wui::Color clipFreezeBorder;
        wui::Color clipBlackBorder;
        wui::Color clipMotionFill;      // v0.14 HTML motion transition (main-track Motion clip)
        wui::Color clipMotionBorder;
        wui::Color playhead;
        wui::Color playheadHover;
        wui::Color rulerLine;
        wui::Color wave;
        wui::Color thumbBackdrop;
        wui::Color trackBackdrop;
        wui::Color cyanColor;
        wui::Color emeraldColor;
        wui::Color redColor;
        wui::Color amberColor;
        wui::Color accentColor;
    };

    inline wui::Color TeArgb(uint8_t a, uint8_t r, uint8_t g, uint8_t b) noexcept
    {
        return wu::ColorHelper::FromArgb(a, r, g, b);
    }

    inline wui::Color TeWithAlpha(wui::Color c, uint8_t a) noexcept
    {
        return wu::ColorHelper::FromArgb(a, c.R, c.G, c.B);
    }

    inline med::SolidColorBrush TeBrush(wui::Color c)
    {
        return med::SolidColorBrush(c);
    }

    inline xaml::Style TeLookupStyle(const wchar_t* key)
    {
        try
        {
            auto res = xaml::Application::Current().Resources();
            if (res.HasKey(winrt::box_value(winrt::hstring(key))))
            {
                return res.Lookup(winrt::box_value(winrt::hstring(key))).try_as<xaml::Style>();
            }
        }
        catch (...) {}
        return nullptr;
    }

    inline TeTheme ResolveTeTheme(bool dark)
    {
        TeTheme t;
        t.dark = dark;
        if (dark)
        {
            t.canvas = TeBrush(TeArgb(255, 15, 17, 21));        // #0F1115
            t.card = TeBrush(TeArgb(255, 27, 31, 40));          // #1B1F28
            t.cardAlt = TeBrush(TeArgb(255, 33, 38, 49));
            t.border = TeBrush(TeArgb(255, 42, 48, 62));        // #2A303E
            t.textPrimary = TeBrush(TeArgb(255, 243, 245, 248));
            t.textSecondary = TeBrush(TeArgb(255, 156, 163, 178));
            t.textMuted = TeBrush(TeArgb(255, 107, 114, 128));
            t.cyan = TeBrush(TeArgb(255, 56, 189, 248));
            t.cyanSubtle = TeBrush(TeArgb(40, 56, 189, 248));
            t.cyanColor = TeArgb(255, 56, 189, 248);
            t.emerald = TeBrush(TeArgb(255, 16, 185, 129));
            t.emeraldSubtle = TeBrush(TeArgb(44, 16, 185, 129));
            t.emeraldColor = TeArgb(255, 16, 185, 129);
            t.red = TeBrush(TeArgb(255, 239, 68, 68));
            t.redSubtle = TeBrush(TeArgb(44, 239, 68, 68));
            t.redColor = TeArgb(255, 239, 68, 68);
            t.amber = TeBrush(TeArgb(255, 245, 158, 11));
            t.amberSubtle = TeBrush(TeArgb(44, 245, 158, 11));
            t.amberColor = TeArgb(255, 245, 158, 11);
            t.labelScrim = TeBrush(TeArgb(170, 10, 12, 16));
            t.splitter = TeBrush(TeArgb(255, 42, 48, 62));
            t.splitterHover = TeBrush(TeArgb(255, 249, 115, 22));
            t.badgeBg = TeBrush(TeArgb(255, 30, 36, 46));
            t.clipMediaFill = TeArgb(255, 30, 58, 95);          // blue-ish media clip
            t.clipMediaBorder = TeArgb(255, 59, 130, 246);
            t.clipFreezeFill = TeArgb(255, 62, 48, 24);
            t.clipFreezeBorder = TeArgb(255, 245, 158, 11);
            t.clipBlackBorder = TeArgb(255, 107, 114, 128);
            t.clipMotionFill = TeArgb(255, 20, 70, 80);        // teal HTML motion transition
            t.clipMotionBorder = TeArgb(255, 45, 212, 191);
            t.playhead = TeArgb(255, 249, 115, 22);
            t.playheadHover = TeArgb(200, 243, 245, 248);
            t.rulerLine = TeArgb(255, 42, 48, 62);
            t.wave = TeArgb(200, 96, 165, 250);
            t.thumbBackdrop = TeArgb(255, 15, 23, 42);
            t.trackBackdrop = TeArgb(255, 17, 20, 27);
        }
        else
        {
            t.canvas = TeBrush(TeArgb(255, 244, 245, 248));
            t.card = TeBrush(TeArgb(255, 255, 255, 255));
            t.cardAlt = TeBrush(TeArgb(255, 248, 249, 252));
            t.border = TeBrush(TeArgb(255, 220, 225, 235));
            t.textPrimary = TeBrush(TeArgb(255, 17, 24, 39));
            t.textSecondary = TeBrush(TeArgb(255, 75, 85, 99));
            t.textMuted = TeBrush(TeArgb(255, 124, 135, 152));
            t.cyan = TeBrush(TeArgb(255, 2, 132, 199));
            t.cyanSubtle = TeBrush(TeArgb(30, 2, 132, 199));
            t.cyanColor = TeArgb(255, 2, 132, 199);
            t.emerald = TeBrush(TeArgb(255, 5, 150, 105));
            t.emeraldSubtle = TeBrush(TeArgb(30, 5, 150, 105));
            t.emeraldColor = TeArgb(255, 5, 150, 105);
            t.red = TeBrush(TeArgb(255, 220, 38, 38));
            t.redSubtle = TeBrush(TeArgb(30, 220, 38, 38));
            t.redColor = TeArgb(255, 220, 38, 38);
            t.amber = TeBrush(TeArgb(255, 217, 119, 6));
            t.amberSubtle = TeBrush(TeArgb(36, 245, 158, 11));
            t.amberColor = TeArgb(255, 217, 119, 6);
            t.labelScrim = TeBrush(TeArgb(140, 60, 50, 40));
            t.splitter = TeBrush(TeArgb(255, 215, 220, 230));
            t.splitterHover = TeBrush(TeArgb(255, 249, 115, 22));
            t.badgeBg = TeBrush(TeArgb(255, 255, 255, 255));
            t.clipMediaFill = TeArgb(255, 219, 234, 254);
            t.clipMediaBorder = TeArgb(255, 59, 130, 246);
            t.clipFreezeFill = TeArgb(255, 254, 243, 199);
            t.clipFreezeBorder = TeArgb(255, 217, 119, 6);
            t.clipBlackBorder = TeArgb(255, 75, 85, 99);
            t.clipMotionFill = TeArgb(255, 204, 251, 241);
            t.clipMotionBorder = TeArgb(255, 20, 184, 166);
            t.playhead = TeArgb(255, 249, 115, 22);
            t.playheadHover = TeArgb(180, 17, 24, 39);
            t.rulerLine = TeArgb(255, 203, 213, 225);
            t.wave = TeArgb(220, 37, 99, 235);
            t.thumbBackdrop = TeArgb(255, 226, 232, 240);
            t.trackBackdrop = TeArgb(255, 241, 243, 247);
        }
        t.accent = TeBrush(TeArgb(255, 249, 115, 22));
        t.accentSubtle = TeBrush(dark ? TeArgb(52, 249, 115, 22) : TeArgb(38, 249, 115, 22));
        t.accentColor = TeArgb(255, 249, 115, 22);
        t.stage = TeBrush(TeArgb(255, 9, 11, 14));
        t.transparent = TeBrush(TeArgb(0, 0, 0, 0));
        t.overlayScrim = TeBrush(TeArgb(140, 0, 0, 0));
        t.trackBackdropBrush = TeBrush(t.trackBackdrop);
        t.primaryStyle = TeLookupStyle(L"PrimaryAccentButtonStyle");
        t.secondaryStyle = TeLookupStyle(L"SecondaryButtonStyle");
        t.ghostStyle = TeLookupStyle(L"GhostButtonStyle");
        t.dangerStyle = TeLookupStyle(L"DangerButtonStyle");
        t.appFont = med::FontFamily(L"Segoe UI Variable, Segoe UI, Microsoft YaHei UI");
        t.monoFont = med::FontFamily(L"Cascadia Mono, Consolas, Segoe UI Variable");
        t.iconFont = med::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets");
        return t;
    }

    // -----------------------------------------------------------------------
    // Small element factories shared by the panes
    // -----------------------------------------------------------------------

    // The text factories translate their zh source through the dictionary at
    // creation time and record the source in Tag so a language switch can
    // re-localize code-built elements exactly like XAML-declared ones.
    inline ctl::TextBlock TeText(const TeTheme& th, const std::wstring& text, double size, bool muted = false, bool mono = false)
    {
        ctl::TextBlock tb;
        tb.Text(winrt::hstring(mortalsc::ui::LocalizeAtCreation(text, tb)));
        tb.FontFamily(mono ? th.monoFont : th.appFont);
        tb.FontSize(size);
        tb.Foreground(muted ? th.textMuted : th.textPrimary);
        tb.VerticalAlignment(xaml::VerticalAlignment::Center);
        tb.TextTrimming(xaml::TextTrimming::CharacterEllipsis);
        return tb;
    }

    inline ctl::TextBlock TeTextBrush(const TeTheme& th, const std::wstring& text, double size, const med::Brush& brush, bool mono = false)
    {
        ctl::TextBlock tb = TeText(th, text, size, false, mono);
        tb.Foreground(brush);
        return tb;
    }

    inline ctl::Button TeButton(const TeTheme& th, const std::wstring& text, xaml::Style style, double fontSize = 12.0)
    {
        ctl::Button b;
        if (style) b.Style(style);
        b.Padding(xaml::Thickness{ 10, 5, 10, 5 });
        b.FontSize(fontSize);
        b.FontFamily(th.appFont);
        b.Content(winrt::box_value(winrt::hstring(mortalsc::ui::LocalizeAtCreation(text, b))));
        b.VerticalAlignment(xaml::VerticalAlignment::Center);
        return b;
    }

    inline ctl::FontIcon TeIcon(const TeTheme& th, const wchar_t* glyph, double size, const med::Brush& brush)
    {
        ctl::FontIcon fi;
        fi.FontFamily(th.iconFont);
        fi.Glyph(winrt::hstring(glyph));
        fi.FontSize(size);
        fi.Foreground(brush);
        fi.VerticalAlignment(xaml::VerticalAlignment::Center);
        fi.HorizontalAlignment(xaml::HorizontalAlignment::Center);
        return fi;
    }

    inline ctl::Button TeIconButton(const wchar_t* glyph, const std::wstring& tooltip, const TeTheme& th, double size = 30.0)
    {
        ctl::Button btn;
        if (th.ghostStyle) btn.Style(th.ghostStyle);
        btn.Width(size);
        btn.Height(size);
        btn.Padding(xaml::Thickness{ 0, 0, 0, 0 });
        btn.Content(TeIcon(th, glyph, 14.0, th.textPrimary));
        ctl::ToolTipService::SetToolTip(btn, winrt::box_value(winrt::hstring(mortalsc::ui::LocalizeAtCreation(tooltip, btn))));
        btn.VerticalAlignment(xaml::VerticalAlignment::Center);
        return btn;
    }

    // Button with a leading glyph and a text label.
    inline ctl::Button TeGlyphButton(const TeTheme& th, const wchar_t* glyph, const std::wstring& text, xaml::Style style)
    {
        ctl::Button b = TeButton(th, text, style);
        ctl::StackPanel sp;
        sp.Orientation(ctl::Orientation::Horizontal);
        sp.Spacing(6);
        sp.Children().Append(TeIcon(th, glyph, 12.0, th.textPrimary));
        sp.Children().Append(TeText(th, text, 12.0));
        b.Content(sp);
        return b;
    }

    inline ctl::Border TeCard(const TeTheme& th, double radius = 8.0, xaml::Thickness pad = { 10, 8, 10, 8 })
    {
        ctl::Border b;
        b.Background(th.card);
        b.BorderBrush(th.border);
        b.BorderThickness(xaml::Thickness{ 1, 1, 1, 1 });
        b.CornerRadius(xaml::CornerRadius{ radius, radius, radius, radius });
        b.Padding(pad);
        return b;
    }

    // Small rounded caption badge ("屏幕轨", "2.0x", "加载中"...).
    inline ctl::Border TeBadge(const std::wstring& text, const med::Brush& background, const med::Brush& foreground, double fontSize = 10.5)
    {
        ctl::Border badge;
        badge.Background(background);
        badge.CornerRadius(xaml::CornerRadius{ 999, 999, 999, 999 });
        badge.Padding(xaml::Thickness{ 7, 1, 7, 2 });
        badge.VerticalAlignment(xaml::VerticalAlignment::Center);
        badge.Margin(xaml::Thickness{ 0, 0, 0, 0 });
        ctl::TextBlock tb;
        tb.Text(winrt::hstring(mortalsc::ui::LocalizeAtCreation(text, tb)));
        tb.FontSize(fontSize);
        tb.Foreground(foreground);
        tb.FontFamily(med::FontFamily(L"Segoe UI Variable, Segoe UI, Microsoft YaHei UI"));
        tb.VerticalAlignment(xaml::VerticalAlignment::Center);
        tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        badge.Child(tb);
        return badge;
    }

    inline ctl::ColumnDefinition TeColumn(double px)
    {
        ctl::ColumnDefinition cd;
        cd.Width(xaml::GridLength{ px, xaml::GridUnitType::Pixel });
        return cd;
    }

    inline ctl::ColumnDefinition TeColumnStar(double star = 1.0)
    {
        ctl::ColumnDefinition cd;
        cd.Width(xaml::GridLength{ star, xaml::GridUnitType::Star });
        return cd;
    }

    inline ctl::ColumnDefinition TeColumnAuto()
    {
        ctl::ColumnDefinition cd;
        cd.Width(xaml::GridLength{ 0, xaml::GridUnitType::Auto });
        return cd;
    }

    inline ctl::RowDefinition TeRow(double px)
    {
        ctl::RowDefinition rd;
        rd.Height(xaml::GridLength{ px, xaml::GridUnitType::Pixel });
        return rd;
    }

    inline ctl::RowDefinition TeRowStar(double star = 1.0)
    {
        ctl::RowDefinition rd;
        rd.Height(xaml::GridLength{ star, xaml::GridUnitType::Star });
        return rd;
    }

    inline ctl::RowDefinition TeRowAuto()
    {
        ctl::RowDefinition rd;
        rd.Height(xaml::GridLength{ 0, xaml::GridUnitType::Auto });
        return rd;
    }

    inline ctl::StackPanel TeStack(ctl::Orientation orientation, double spacing = 6.0)
    {
        ctl::StackPanel sp;
        sp.Orientation(orientation);
        sp.Spacing(spacing);
        return sp;
    }

    // Copies tightly packed BGRA into a WriteableBitmap (UI thread only). An
    // existing bitmap of the same size is reused.
    inline WriteableBitmap TeBitmapFromBgra(const uint8_t* bgra, uint32_t w, uint32_t h, WriteableBitmap reuse = nullptr)
    {
        if (!bgra || w < 1 || h < 1) return nullptr;
        WriteableBitmap bmp = reuse;
        if (!bmp || static_cast<uint32_t>(bmp.PixelWidth()) != w || static_cast<uint32_t>(bmp.PixelHeight()) != h)
        {
            bmp = WriteableBitmap(static_cast<int32_t>(w), static_cast<int32_t>(h));
        }
        try
        {
            auto pixelBuf = bmp.PixelBuffer();
            auto byteAccess = pixelBuf.as<::Windows::Storage::Streams::IBufferByteAccess>();
            uint8_t* dst = nullptr;
            if (SUCCEEDED(byteAccess->Buffer(&dst)) && dst)
            {
                std::memcpy(dst, bgra, static_cast<size_t>(w) * h * 4u);
            }
            bmp.Invalidate();
        }
        catch (...) {}
        return bmp;
    }

    // -----------------------------------------------------------------------
    // Per-source visual cache entry (waveform + thumbnails). All members are
    // touched on the UI thread only; the MediaCache callbacks marshal their
    // result back through the window's DispatcherQueue.
    // -----------------------------------------------------------------------

    enum class TeCacheState { Idle = 0, Loading, Ready, Failed, Cancelled, Unsupported };

    inline std::wstring TeCacheStateLabel(TeCacheState s)
    {
        switch (s)
        {
        case TeCacheState::Loading: return TrSource(L"加载中…");
        case TeCacheState::Ready: return TrSource(L"已就绪");
        case TeCacheState::Failed: return TrSource(L"不可用");
        case TeCacheState::Cancelled: return TrSource(L"已取消");
        case TeCacheState::Unsupported: return TrSource(L"不适用");
        default: return L"";
        }
    }

    inline const char* TeCacheStateKey(TeCacheState s) noexcept
    {
        switch (s)
        {
        case TeCacheState::Idle: return "idle";
        case TeCacheState::Loading: return "loading";
        case TeCacheState::Ready: return "ready";
        case TeCacheState::Failed: return "failed";
        case TeCacheState::Cancelled: return "cancelled";
        case TeCacheState::Unsupported: return "unsupported";
        }
        return "idle";
    }

    struct TeSourceVisual
    {
        std::string sourceId;
        std::string pathUtf8;                        // as stored in edit_timeline.json
        std::string resolvedPathUtf8;                // absolute path (UI thread only)
        bool fileExists = true;
        TeCacheState waveState = TeCacheState::Idle;
        TeCacheState thumbState = TeCacheState::Idle;
        std::shared_ptr<const WaveformEnvelope> wave;
        std::shared_ptr<const ThumbnailStrip> thumbs;
        std::vector<WriteableBitmap> thumbBitmaps;   // 1:1 with thumbs->thumbs (UI thread only)
        std::shared_ptr<MediaCacheRequest> waveRequest;
        std::shared_ptr<MediaCacheRequest> thumbRequest;
        std::string waveError;
        std::string thumbError;
    };

    // Waveform samples for [start, end) of a source range, binned to at most
    // `maxBins` bins (min / max / rms per bin). Returns an empty view when the
    // envelope does not cover the range.
    inline WaveformView TeBinWaveform(const WaveformEnvelope& env, int64_t start100ns, int64_t end100ns, uint32_t maxBins)
    {
        WaveformView v;
        if (!env.BinDuration100ns() || env.BinCount() == 0 || end100ns <= start100ns || maxBins == 0) return v;
        const int64_t binDur = env.BinDuration100ns();
        const int64_t firstBin = std::max<int64_t>(0, start100ns / binDur);
        const int64_t lastBin = std::min<int64_t>(static_cast<int64_t>(env.BinCount()) - 1, (end100ns - 1) / binDur);
        if (lastBin < firstBin) return v;
        const int64_t spanBins = lastBin - firstBin + 1;
        const int64_t group = std::max<int64_t>(1, (spanBins + static_cast<int64_t>(maxBins) - 1) / static_cast<int64_t>(maxBins));
        v.start100ns = start100ns;
        v.end100ns = end100ns;
        v.binDuration100ns = binDur * group;
        for (int64_t b = firstBin; b <= lastBin; b += group)
        {
            const int64_t e = std::min(lastBin, b + group - 1);
            float mn = 1.0f, mx = -1.0f, rms = 0.0f;
            int n = 0;
            for (int64_t i = b; i <= e; ++i)
            {
                mn = std::min(mn, env.minValues[static_cast<size_t>(i)]);
                mx = std::max(mx, env.maxValues[static_cast<size_t>(i)]);
                rms += env.rmsValues[static_cast<size_t>(i)];
                ++n;
            }
            v.minValues.push_back(mn);
            v.maxValues.push_back(std::max(mx, mn));
            v.rmsValues.push_back(n ? rms / static_cast<float>(n) : 0.0f);
        }
        v.binCount = static_cast<uint32_t>(v.minValues.size());
        return v;
    }

    // -----------------------------------------------------------------------
    // Media-bin drag payload ("mortalsc-editor-source:<id>|<in100ns>|<out100ns>")
    // -----------------------------------------------------------------------

    inline constexpr const wchar_t* kTeDragScheme = L"mortalsc-editor-source:";

    inline std::wstring TeEncodeDragPayload(const std::string& sourceId, int64_t in100ns, int64_t out100ns)
    {
        return std::wstring(kTeDragScheme) + mortalsc::Utf8ToWide(sourceId) +
            L"|" + std::to_wstring(static_cast<long long>(in100ns)) +
            L"|" + std::to_wstring(static_cast<long long>(out100ns));
    }

    inline bool TeParseDragPayload(const std::wstring& text, std::string& sourceId, int64_t& in100ns, int64_t& out100ns)
    {
        const std::wstring scheme(kTeDragScheme);
        if (text.size() <= scheme.size() || text.compare(0, scheme.size(), scheme) != 0) return false;
        const std::wstring rest = text.substr(scheme.size());
        const size_t p1 = rest.find(L'|');
        if (p1 == std::wstring::npos) return false;
        const size_t p2 = rest.find(L'|', p1 + 1);
        if (p2 == std::wstring::npos) return false;
        sourceId = mortalsc::WideToUtf8(rest.substr(0, p1));
        if (sourceId.empty()) return false;
        try
        {
            in100ns = std::stoll(rest.substr(p1 + 1, p2 - p1 - 1));
            out100ns = std::stoll(rest.substr(p2 + 1));
        }
        catch (...)
        {
            return false;
        }
        return true;
    }

    // -----------------------------------------------------------------------
    // Native file picker (IFileOpenDialog; no WinRT picker / window init dance)
    // -----------------------------------------------------------------------

    inline bool TePickMediaFileDialog(HWND ownerHwnd, const std::wstring& title, const std::wstring& initialDir, std::wstring& outPath)
    {
        IFileOpenDialog* dialog = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
        if (FAILED(hr) || !dialog) return false;
        DWORD options = 0;
        if (SUCCEEDED(dialog->GetOptions(&options)))
        {
            dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_FILEMUSTEXIST);
        }
        const std::wstring specsLabel0 = TrSource(L"视频文件 (MP4 / M4V / MOV)");
        const std::wstring specsLabel1 = TrSource(L"所有文件");
        const COMDLG_FILTERSPEC specs[] = {
            { specsLabel0.c_str(), L"*.mp4;*.m4v;*.mov" },
            { specsLabel1.c_str(), L"*.*" },
        };
        dialog->SetFileTypes(static_cast<UINT>(ARRAYSIZE(specs)), specs);
        if (!title.empty()) dialog->SetTitle(title.c_str());
        if (!initialDir.empty())
        {
            IShellItem* initItem = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(initialDir.c_str(), nullptr, IID_PPV_ARGS(&initItem))) && initItem)
            {
                dialog->SetFolder(initItem);
                initItem->Release();
            }
        }
        hr = dialog->Show(ownerHwnd);
        bool ok = false;
        if (SUCCEEDED(hr))
        {
            IShellItem* resultItem = nullptr;
            if (SUCCEEDED(dialog->GetResult(&resultItem)) && resultItem)
            {
                PWSTR pszPath = nullptr;
                if (SUCCEEDED(resultItem->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath)
                {
                    outPath = pszPath;
                    CoTaskMemFree(pszPath);
                    ok = true;
                }
                resultItem->Release();
            }
        }
        dialog->Release();
        return ok;
    }
} // namespace mortalsc::ui::te
