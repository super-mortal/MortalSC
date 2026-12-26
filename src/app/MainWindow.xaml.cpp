#include "pch.h"
#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include "AppIcon.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/config.h"
#include "mortalsc/logger.h"

#include <commctrl.h>
#include <dwmapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <thread>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;
using namespace winrt::Windows::Foundation;

namespace winrt::MortalSC::implementation
{
    namespace
    {
        constexpr UINT_PTR kMinMaxSubclassId = 0x4D5301;

        LRESULT CALLBACK MinMaxSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR)
        {
            if (msg == WM_GETMINMAXINFO)
            {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
                UINT dpi = GetDpiForWindow(hwnd);
                if (dpi == 0) dpi = 96;
                const float scale = static_cast<float>(dpi) / 96.0f;
                mmi->ptMinTrackSize.x = static_cast<LONG>(std::lround(740.0f * scale));
                mmi->ptMinTrackSize.y = static_cast<LONG>(std::lround(540.0f * scale));
                return 0;
            }
            return DefSubclassProc(hwnd, msg, wp, lp);
        }

        std::wstring FormatDurationMmSs(double seconds)
        {
            int total = std::max(0, static_cast<int>(std::floor(seconds + 0.05)));
            int hrs = total / 3600;
            int mins = (total % 3600) / 60;
            int secs = total % 60;
            wchar_t buf[32];
            if (hrs > 0)
                swprintf_s(buf, L"%02d:%02d:%02d", hrs, mins, secs);
            else
                swprintf_s(buf, L"%02d:%02d", mins, secs);
            return buf;
        }

        std::wstring FormatFileSize(uint64_t bytes)
        {
            wchar_t buf[64];
            if (bytes >= 1024ULL * 1024ULL * 1024ULL)
            {
                swprintf_s(buf, L"%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
            }
            else if (bytes >= 1024ULL * 1024ULL)
            {
                swprintf_s(buf, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
            }
            else if (bytes >= 1024ULL)
            {
                swprintf_s(buf, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
            }
            else
            {
                swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
            }
            return buf;
        }

        bool IsSystemDarkTheme()
        {
            DWORD value = 1;
            DWORD size = sizeof(value);
            if (RegGetValueW(
                    HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                    L"AppsUseLightTheme",
                    RRF_RT_REG_DWORD,
                    nullptr,
                    &value,
                    &size) == ERROR_SUCCESS)
            {
                return value == 0;
            }
            return true;
        }

        Style LookupStyle(const wchar_t* key)
        {
            auto res = Application::Current().Resources();
            if (res.HasKey(box_value(key)))
            {
                return res.Lookup(box_value(key)).try_as<Style>();
            }
            return nullptr;
        }

        Brush LookupThemeBrush(FrameworkElement const& root, const wchar_t* key)
        {
            // Lookup from Application resources first (resolves with current theme via FrameworkElement if present)
            auto appRes = Application::Current().Resources();
            if (appRes.HasKey(box_value(key)))
            {
                return appRes.Lookup(box_value(key)).try_as<Brush>();
            }
            (void)root;
            return nullptr;
        }

        std::wstring BuildFileUriFromPath(const std::wstring& winPath)
        {
            // Convert "C:\dir\file name.mp4" to "file:///C:/dir/file%20name.mp4" via Windows Uri helper
            std::wstring normalized = winPath;
            std::replace(normalized.begin(), normalized.end(), L'\\', L'/');
            return L"file:///" + normalized;
        }
    } // namespace

    MainWindow::MainWindow()
    {
        InitializeComponent();

        auto windowNative = this->try_as<::IWindowNative>();
        if (windowNative)
        {
            windowNative->get_WindowHandle(&m_hwnd);
        }

        const std::wstring cmdLine = GetCommandLineW();
        m_smokeMode =
            (cmdLine.find(L"--smoke-test") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-exit") != std::wstring::npos);
        m_smokeRecordMode = (cmdLine.find(L"--smoke-record") != std::wstring::npos);

        // Load persistent config & ensure default folders exist
        auto cfgRes = mortalsc::LoadAppConfig();
        m_config = cfgRes.value;
        mortalsc::EnsureDirectoryExists(mortalsc::GetConfigDirUtf8());
        mortalsc::EnsureDirectoryExists(mortalsc::GetLogsDirUtf8());
        mortalsc::EnsureDirectoryExists(m_config.recordingDir);
        mortalsc::EnsureDirectoryExists(m_config.exportDir);
        if (!std::filesystem::exists(mortalsc::PathFromUtf8(mortalsc::GetConfigFilePathUtf8())))
        {
            mortalsc::SaveAppConfig(m_config);
        }

        ConfigureWindowChrome();
        ApplyTheme(m_config.theme);

        // Wire recorder callbacks (safely dispatch back to UI thread)
        mortalsc::RecorderCallbacks recCbs{};
        recCbs.onStateChanged = [this](mortalsc::RecorderState st)
        {
            auto dq = DispatcherQueue();
            if (dq)
            {
                dq.TryEnqueue([this, st]()
                {
                    UpdateHeaderStatus(st);
                    m_tray.UpdateRecorderState(st, FormatDurationMmSs(m_recorder.GetCurrentDurationSeconds()));
                });
            }
        };
        recCbs.onWarning = [this](const std::string& warn)
        {
            mortalsc::LogWarn("Recorder warning: " + warn);
            auto dq = DispatcherQueue();
            if (dq)
            {
                dq.TryEnqueue([this, warn]()
                {
                    ShowWarningBanner(mortalsc::Utf8ToWide(warn));
                });
            }
        };
        recCbs.onError = [this](const mortalsc::ErrorInfo& err)
        {
            mortalsc::LogError("Recorder error: " + err.message);
            auto dq = DispatcherQueue();
            if (dq)
            {
                dq.TryEnqueue([this, msg = err.message]()
                {
                    ShowWarningBanner(L"录制发生错误：" + mortalsc::Utf8ToWide(msg));
                });
            }
        };
        recCbs.onSourceClosed = [this](const std::string& reason)
        {
            mortalsc::LogWarn("Capture source closed: " + reason);
            auto dq = DispatcherQueue();
            if (dq)
            {
                dq.TryEnqueue([this]()
                {
                    if (!m_stoppingInProgress && m_recorder.GetState() != mortalsc::RecorderState::Idle)
                    {
                        ShowWarningBanner(L"目标录制窗口已关闭，已自动结束并保存当前视频。");
                        StopRecordingWorkflow(false);
                    }
                });
            }
        };
        m_recorder.SetCallbacks(std::move(recCbs));

        // Probe hardware & populate lists
        RefreshDisplays();
        RefreshWindows();
        RefreshAudioDevices();
        RefreshCameraDevices();
        RefreshEncoderCapabilities();
        SyncUiFromConfig();

        // Initialize system tray icon (skipped during --smoke-test automation runs).
        if (!m_smokeMode)
        {
            mortalsc::ui::TrayCallbacks trayCbs{};
            trayCbs.onShowMainWindow = [this]()
            {
                DispatcherQueue().TryEnqueue([this]() { ShowAndActivateMainWindow(); });
            };
            trayCbs.onStartRecording = [this]()
            {
                DispatcherQueue().TryEnqueue([this]()
                {
                    if (m_recorder.GetState() == mortalsc::RecorderState::Idle && !m_countdownOverlay.IsActive())
                    {
                        BeginRecordingWorkflow();
                    }
                });
            };
            trayCbs.onTogglePause = [this]()
            {
                DispatcherQueue().TryEnqueue([this]() { TogglePauseResume(); });
            };
            trayCbs.onStopRecording = [this]()
            {
                DispatcherQueue().TryEnqueue([this]() { StopRecordingWorkflow(false); });
            };
            trayCbs.onOpenRecordingsFolder = [this]()
            {
                mortalsc::EnsureDirectoryExists(m_config.recordingDir);
                mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(m_config.recordingDir));
            };
            trayCbs.onOpenSettings = [this]()
            {
                DispatcherQueue().TryEnqueue([this]()
                {
                    ShowAndActivateMainWindow();
                    SwitchView(ActiveView::Settings);
                });
            };
            trayCbs.onExitRequested = [this]()
            {
                DispatcherQueue().TryEnqueue([this]() { RequestApplicationExit(); });
            };
            m_tray.Initialize(std::move(trayCbs));
        }

        // Telemetry timer for floating bar & tray updates during active recording
        m_telemetryTimer = DispatcherQueue().CreateTimer();
        m_telemetryTimer.Interval(std::chrono::milliseconds(100));
        m_telemetryTimer.IsRepeating(true);
        m_telemetryTimer.Tick([this](auto&&, auto&&)
        {
            const auto st = m_recorder.GetState();
            if (st == mortalsc::RecorderState::Recording || st == mortalsc::RecorderState::Paused)
            {
                const double dur = m_recorder.GetCurrentDurationSeconds();
                const auto levels = m_recorder.GetAudioLevels();
                m_floatingBar.UpdateTelemetry(st, dur, levels, m_markers.Count());
                m_tray.UpdateRecorderState(st, FormatDurationMmSs(dur));
            }
        });

        // Preview playhead timer for the CompleteView lightweight clip editor
        m_previewPosTimer = DispatcherQueue().CreateTimer();
        m_previewPosTimer.Interval(std::chrono::milliseconds(120));
        m_previewPosTimer.IsRepeating(true);
        m_previewPosTimer.Tick([this](auto&&, auto&&)
        {
            if (m_activeView == ActiveView::Complete && m_clipSourceDurationSec > 0.0)
            {
                const double pos = GetCurrentPreviewPositionSeconds();
                const std::wstring text = L"预览位置 " +
                    mortalsc::Utf8ToWide(mortalsc::FormatClipTimestampDisplay(pos, true)) + L" / " +
                    mortalsc::Utf8ToWide(mortalsc::FormatClipTimestampDisplay(m_clipSourceDurationSec, true));
                ClipPlayheadText().Text(text);
            }
        });

        // Handle close button -> hide to tray (unless true exit / smoke test)
        if (auto appWin = AppWindow())
        {
            appWin.Closing([this](auto&&, winrt::Microsoft::UI::Windowing::AppWindowClosingEventArgs const& args)
            {
                if (!m_allowTrueClose && !m_smokeMode && !m_smokeRecordMode)
                {
                    args.Cancel(true);
                    HideMainWindowToTray();
                    return;
                }
                m_windowClosing.store(true);
                if (m_previewPosTimer) m_previewPosTimer.Stop();
                CancelAndJoinClipExport();
                ReleasePreviewMedia();
                m_countdownOverlay.Cancel();
                m_regionOverlay.Cancel();
                m_floatingBar.Hide();
                if (m_telemetryTimer) m_telemetryTimer.Stop();
                if (m_recorder.GetState() != mortalsc::RecorderState::Idle)
                {
                    m_recorder.Stop();
                }
                m_tray.Shutdown();
            });
        }

        if (m_smokeMode)
        {
            StartSmokeTestMode(cmdLine);
        }
        else if (m_smokeRecordMode)
        {
            StartSmokeRecordMode(cmdLine);
        }
    }

    MainWindow::~MainWindow()
    {
        m_windowClosing.store(true);
        CancelAndJoinClipExport();
        if (m_hwnd && IsWindow(m_hwnd))
        {
            RemoveWindowSubclass(m_hwnd, &MinMaxSubclassProc, kMinMaxSubclassId);
        }
        m_countdownOverlay.Cancel();
        m_regionOverlay.Cancel();
        m_floatingBar.Hide();
        m_tray.Shutdown();
        if (m_windowIconBig) { DestroyIcon(m_windowIconBig); m_windowIconBig = nullptr; }
        if (m_windowIconSmall) { DestroyIcon(m_windowIconSmall); m_windowIconSmall = nullptr; }
    }

    void MainWindow::ConfigureWindowChrome()
    {
        ExtendsContentIntoTitleBar(true);
        SetTitleBar(AppTitleBar());

        if (m_hwnd)
        {
            SetWindowSubclass(m_hwnd, &MinMaxSubclassProc, kMinMaxSubclassId, 0);

            m_windowIconBig = mortalsc::ui::CreateMortalSCIcon(64, mortalsc::ui::IconVisualState::Idle);
            m_windowIconSmall = mortalsc::ui::CreateMortalSCIcon(32, mortalsc::ui::IconVisualState::Idle);
            if (m_windowIconBig) SendMessageW(m_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(m_windowIconBig));
            if (m_windowIconSmall) SendMessageW(m_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(m_windowIconSmall));

            // DPI-aware initial window size (860x680 DIPs, clamped to 92% of monitor work area)
            UINT dpi = GetDpiForWindow(m_hwnd);
            if (dpi == 0) dpi = 96;
            const float scale = static_cast<float>(dpi) / 96.0f;

            HMONITOR hMon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            GetMonitorInfoW(hMon, &mi);
            const int workW = mi.rcWork.right - mi.rcWork.left;
            const int workH = mi.rcWork.bottom - mi.rcWork.top;

            const int targetW = std::min(static_cast<int>(std::lround(860.0f * scale)), static_cast<int>(workW * 0.92));
            const int targetH = std::min(static_cast<int>(std::lround(680.0f * scale)), static_cast<int>(workH * 0.92));
            const int posX = mi.rcWork.left + (workW - targetW) / 2;
            const int posY = mi.rcWork.top + (workH - targetH) / 2;

            SetWindowPos(m_hwnd, nullptr, posX, posY, targetW, targetH, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    void MainWindow::ApplyTheme(const std::string& themeKey)
    {
        bool dark = true;
        if (themeKey == "light")
        {
            RootGrid().RequestedTheme(ElementTheme::Light);
            dark = false;
        }
        else if (themeKey == "system")
        {
            RootGrid().RequestedTheme(ElementTheme::Default);
            dark = IsSystemDarkTheme();
        }
        else
        {
            RootGrid().RequestedTheme(ElementTheme::Dark);
            dark = true;
        }

        ThemeToggleIcon().Glyph(dark ? L"\uE708" : L"\uE706");
        ThemeToggleLabel().Text(dark ? L"深色" : L"浅色");
        SyncTitleBarCaptionColors(dark);

        // Update theme segment buttons in Settings
        auto activeStyle = LookupStyle(L"SegmentOptionActiveStyle");
        auto normalStyle = LookupStyle(L"SegmentOptionStyle");
        if (activeStyle && normalStyle)
        {
            ThemeDarkBtn().Style(themeKey == "dark" ? activeStyle : normalStyle);
            ThemeLightBtn().Style(themeKey == "light" ? activeStyle : normalStyle);
            ThemeSystemBtn().Style(themeKey == "system" ? activeStyle : normalStyle);
        }

        if (m_activeView == ActiveView::Complete && !m_completedMarkers.empty())
        {
            RebuildClipMarkersListUi();
        }
    }

    void MainWindow::SyncTitleBarCaptionColors(bool darkTheme)
    {
        if (m_hwnd)
        {
            BOOL darkAttr = darkTheme ? TRUE : FALSE;
            DwmSetWindowAttribute(m_hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &darkAttr, sizeof(darkAttr));
        }

        if (auto appWin = AppWindow())
        {
            auto tb = appWin.TitleBar();
            if (tb)
            {
                using winrt::Windows::UI::ColorHelper;
                const auto transparent = ColorHelper::FromArgb(0, 0, 0, 0);
                tb.ButtonBackgroundColor(transparent);
                tb.ButtonInactiveBackgroundColor(transparent);

                if (darkTheme)
                {
                    tb.ButtonForegroundColor(ColorHelper::FromArgb(255, 224, 228, 236));
                    tb.ButtonHoverForegroundColor(ColorHelper::FromArgb(255, 255, 255, 255));
                    tb.ButtonHoverBackgroundColor(ColorHelper::FromArgb(255, 42, 49, 62));
                    tb.ButtonPressedBackgroundColor(ColorHelper::FromArgb(255, 56, 65, 82));
                    tb.ButtonInactiveForegroundColor(ColorHelper::FromArgb(255, 130, 138, 152));
                }
                else
                {
                    tb.ButtonForegroundColor(ColorHelper::FromArgb(255, 30, 36, 48));
                    tb.ButtonHoverForegroundColor(ColorHelper::FromArgb(255, 15, 20, 30));
                    tb.ButtonHoverBackgroundColor(ColorHelper::FromArgb(255, 224, 229, 238));
                    tb.ButtonPressedBackgroundColor(ColorHelper::FromArgb(255, 206, 213, 226));
                    tb.ButtonInactiveForegroundColor(ColorHelper::FromArgb(255, 135, 145, 160));
                }
            }
        }
    }

    void MainWindow::SwitchView(ActiveView view)
    {
        if (m_activeView == ActiveView::Complete && view != ActiveView::Complete)
        {
            if (m_clipExportInProgress)
            {
                CancelAndJoinClipExport();
            }
            if (m_previewPosTimer) m_previewPosTimer.Stop();
            ReleasePreviewMedia();
        }
        m_activeView = view;

        StudioView().Visibility(view == ActiveView::Studio ? Visibility::Visible : Visibility::Collapsed);
        StudioFooterBar().Visibility(view == ActiveView::Studio ? Visibility::Visible : Visibility::Collapsed);
        SettingsView().Visibility(view == ActiveView::Settings ? Visibility::Visible : Visibility::Collapsed);
        CompleteView().Visibility(view == ActiveView::Complete ? Visibility::Visible : Visibility::Collapsed);

        if (view == ActiveView::Complete && !m_smokeRecordMode && m_previewPosTimer)
        {
            m_previewPosTimer.Start();
        }

        if (view == ActiveView::Settings)
        {
            NavSettingsIcon().Glyph(L"\uE72B");
            NavSettingsLabel().Text(L"返回");
        }
        else
        {
            NavSettingsIcon().Glyph(L"\uE713");
            NavSettingsLabel().Text(L"设置");
        }
    }

    void MainWindow::RefreshDisplays()
    {
        m_suppressUiEvents = true;
        m_displays = mortalsc::EnumerateDisplays();
        DisplayCombo().Items().Clear();

        int primaryIdx = 0;
        for (size_t i = 0; i < m_displays.size(); ++i)
        {
            const auto& d = m_displays[i];
            if (d.isPrimary) primaryIdx = static_cast<int>(i);

            std::ostringstream oss;
            oss << (d.isPrimary ? "主显示器 " : "显示器 ") << (i + 1)
                << " · " << d.width << "×" << d.height << " @ " << d.refreshRateHz << "Hz";
            if (!d.dxgiAdapterName.empty())
            {
                oss << " (" << d.dxgiAdapterName << ")";
            }
            DisplayCombo().Items().Append(box_value(mortalsc::Utf8ToWide(oss.str())));
        }

        if (!m_displays.empty())
        {
            DisplayCombo().SelectedIndex(primaryIdx);
            const auto& d = m_displays[primaryIdx];
            std::ostringstream sub;
            sub << d.width << "×" << d.height << " @ " << d.refreshRateHz << "Hz";
            ModeScreenSubtext().Text(mortalsc::Utf8ToWide(sub.str()));

            std::ostringstream gpu;
            gpu << "GPU: " << (d.dxgiAdapterName.empty() ? "自动" : d.dxgiAdapterName);
            GpuBadgeText().Text(mortalsc::Utf8ToWide(gpu.str()));
        }
        else
        {
            ModeScreenSubtext().Text(L"未检测到显示器");
        }
        m_suppressUiEvents = false;
    }

    void MainWindow::RefreshWindows()
    {
        m_suppressUiEvents = true;
        const uint32_t myPid = GetCurrentProcessId();
        auto rawWindows = mortalsc::EnumerateWindows();
        m_windows.clear();
        WindowCombo().Items().Clear();

        for (auto& w : rawWindows)
        {
            if (w.processId == myPid) continue;
            if (w.title.empty()) continue;
            // Exclude Windows Shell desktop / taskbar chrome
            if (w.className == "Progman" || w.className == "WorkerW" || w.className == "Shell_TrayWnd") continue;

            std::ostringstream label;
            label << w.title;
            if (w.isMinimized)
            {
                label << " [已最小化]";
            }
            else if (w.width > 0 && w.height > 0)
            {
                label << " (" << w.width << "×" << w.height << ")";
            }
            WindowCombo().Items().Append(box_value(mortalsc::Utf8ToWide(label.str())));
            m_windows.push_back(std::move(w));
        }

        if (!m_windows.empty())
        {
            WindowCombo().SelectedIndex(0);
            ModeWindowSubtext().Text(mortalsc::Utf8ToWide(m_windows[0].title));
        }
        else
        {
            ModeWindowSubtext().Text(L"暂无可选窗口");
        }
        m_suppressUiEvents = false;
    }

    void MainWindow::RefreshAudioDevices()
    {
        m_suppressUiEvents = true;
        m_micDevices = mortalsc::EnumerateAudioDevices(mortalsc::AudioDeviceRole::CaptureMic);
        MicDeviceCombo().Items().Clear();
        SettingsMicCombo().Items().Clear();

        if (m_micDevices.empty())
        {
            MicDeviceCombo().Items().Append(box_value(L"未检测到可用麦克风"));
            MicDeviceCombo().SelectedIndex(0);
            MicDeviceCombo().IsEnabled(false);
            SettingsMicCombo().Items().Append(box_value(L"未检测到可用麦克风"));
            SettingsMicCombo().SelectedIndex(0);
            SettingsMicCombo().IsEnabled(false);
            MicStatusCaption().Text(L"未检测到麦克风硬件（开启时将自动降级）");
        }
        else
        {
            MicDeviceCombo().IsEnabled(true);
            SettingsMicCombo().IsEnabled(true);
            MicDeviceCombo().Items().Append(box_value(L"系统默认麦克风"));
            SettingsMicCombo().Items().Append(box_value(L"系统默认麦克风"));
            int selectedIdx = 0;
            for (size_t i = 0; i < m_micDevices.size(); ++i)
            {
                std::string label = m_micDevices[i].name;
                if (m_micDevices[i].isDefault) label += " (默认)";
                const std::wstring wLabel = mortalsc::Utf8ToWide(label);
                MicDeviceCombo().Items().Append(box_value(wLabel));
                SettingsMicCombo().Items().Append(box_value(wLabel));
                if (!m_config.microphoneDeviceId.empty() && m_micDevices[i].id == m_config.microphoneDeviceId)
                {
                    selectedIdx = static_cast<int>(i + 1);
                }
            }
            MicDeviceCombo().SelectedIndex(selectedIdx);
            SettingsMicCombo().SelectedIndex(selectedIdx);
            MicStatusCaption().Text(L"录制人声旁白并与系统声自动混音");
        }
        m_suppressUiEvents = false;
    }

    void MainWindow::RefreshCameraDevices()
    {
        m_suppressUiEvents = true;
        m_cameras = mortalsc::EnumerateCameras();
        CameraDeviceCombo().Items().Clear();

        if (m_cameras.empty())
        {
            CameraDeviceCombo().Items().Append(box_value(L"未检测到摄像头"));
            CameraDeviceCombo().SelectedIndex(0);
            CameraStatusCaption().Text(L"未检测到摄像头");
            if (m_config.enableCamera)
            {
                m_config.enableCamera = false;
                PersistConfig();
            }
        }
        else
        {
            CameraDeviceCombo().Items().Append(box_value(L"默认摄像头（" + mortalsc::Utf8ToWide(m_cameras[0].name) + L"）"));
            int selectedIdx = 0;
            for (size_t i = 0; i < m_cameras.size(); ++i)
            {
                const std::wstring wName = mortalsc::Utf8ToWide(m_cameras[i].name);
                CameraDeviceCombo().Items().Append(box_value(wName));
                if (!m_config.cameraDeviceId.empty() && m_cameras[i].id == m_config.cameraDeviceId)
                {
                    selectedIdx = static_cast<int>(i + 1);
                }
            }
            CameraDeviceCombo().SelectedIndex(selectedIdx);
            CameraStatusCaption().Text(L"在录制画面角落叠加圆形人像小窗（整屏 / 窗口 / 区域均生效）");
        }

        m_suppressUiEvents = false;
        UpdateCameraControlsVisuals();
    }

    void MainWindow::RefreshEncoderCapabilities()
    {
        int32_t adapterIdx = -1;
        const int selDisp = DisplayCombo().SelectedIndex();
        if (selDisp >= 0 && static_cast<size_t>(selDisp) < m_displays.size())
        {
            adapterIdx = m_displays[selDisp].dxgiAdapterIndex;
        }
        m_encoderCaps = mortalsc::QueryEncoderCapabilities(adapterIdx);

        const bool hevcSupported = m_encoderCaps.hevcD3d11AwareOnAdapter;
        CodecHevcBtn().IsEnabled(hevcSupported);
        SetCodecHevcBtn().IsEnabled(hevcSupported);
        if (!hevcSupported)
        {
            if (m_config.codec == mortalsc::VideoCodec::Hevc)
            {
                m_config.codec = mortalsc::VideoCodec::H264;
                PersistConfig();
            }
            CodecHintText().Text(L"当前显卡不支持 D3D11 硬件 HEVC，已禁用 HEVC 并默认 H.264");
            CodecHintText().Visibility(Visibility::Visible);
            ToolTipService::SetToolTip(CodecHevcBtn(), box_value(L"当前 GPU 未检测到支持 D3D11 硬件加速的 HEVC 编码器"));
        }
        else
        {
            CodecHintText().Visibility(Visibility::Collapsed);
            ToolTipService::SetToolTip(CodecHevcBtn(), box_value(L"硬件 HEVC (H.265) 编码，同等画质体积更小"));
        }
        UpdateOptionButtonsVisuals();
    }

    void MainWindow::SyncUiFromConfig()
    {
        m_suppressUiEvents = true;

        SystemAudioToggle().IsOn(m_config.enableSystemAudio);
        MicAudioToggle().IsOn(m_config.enableMicrophone);
        CameraToggle().IsOn(m_config.enableCamera && !m_cameras.empty());
        CameraMirrorToggle().IsOn(m_config.cameraMirror);
        SettingsCursorToggle().IsOn(m_config.captureCursor);

        const std::wstring recDirW = mortalsc::Utf8ToWide(m_config.recordingDir);
        const std::wstring expDirW = mortalsc::Utf8ToWide(m_config.exportDir);
        FooterSaveDirText().Text(recDirW);
        ToolTipService::SetToolTip(FooterSaveDirText(), box_value(recDirW));
        SettingsRecDirText().Text(recDirW);
        ToolTipService::SetToolTip(SettingsRecDirText(), box_value(recDirW));
        SettingsExportDirText().Text(expDirW);
        ToolTipService::SetToolTip(SettingsExportDirText(), box_value(expDirW));
        SettingsConfigPathCaption().Text(L"配置文件位置：" + mortalsc::Utf8ToWide(mortalsc::GetConfigFilePathUtf8()));

        UpdateSourceModeVisuals();
        UpdateRegionSummaryUi();
        UpdateOptionButtonsVisuals();
        UpdateCameraControlsVisuals();

        m_suppressUiEvents = false;
    }

    void MainWindow::PersistConfig()
    {
        auto err = mortalsc::SaveAppConfig(m_config);
        if (!err.Ok())
        {
            mortalsc::LogError("Failed to save config.json: " + err.message);
        }
    }

    void MainWindow::UpdateSourceModeVisuals()
    {
        auto selectedCard = LookupStyle(L"SourceCardSelectedStyle");
        auto normalCard = LookupStyle(L"SourceCardStyle");
        if (selectedCard && normalCard)
        {
            ModeScreenCard().Style(m_captureMode == mortalsc::CaptureMode::Screen ? selectedCard : normalCard);
            ModeWindowCard().Style(m_captureMode == mortalsc::CaptureMode::Window ? selectedCard : normalCard);
            ModeRegionCard().Style(m_captureMode == mortalsc::CaptureMode::Region ? selectedCard : normalCard);
        }

        auto accentBrush = SolidColorBrush(winrt::Windows::UI::ColorHelper::FromArgb(255, 249, 115, 22));
        auto mutedBrush = SolidColorBrush(winrt::Windows::UI::ColorHelper::FromArgb(255, 156, 163, 178));
        ModeScreenIcon().Foreground(m_captureMode == mortalsc::CaptureMode::Screen ? accentBrush : mutedBrush);
        ModeWindowIcon().Foreground(m_captureMode == mortalsc::CaptureMode::Window ? accentBrush : mutedBrush);
        ModeRegionIcon().Foreground(m_captureMode == mortalsc::CaptureMode::Region ? accentBrush : mutedBrush);

        ScreenSourcePanel().Visibility(m_captureMode == mortalsc::CaptureMode::Screen ? Visibility::Visible : Visibility::Collapsed);
        WindowSourcePanel().Visibility(m_captureMode == mortalsc::CaptureMode::Window ? Visibility::Visible : Visibility::Collapsed);
        RegionSourcePanel().Visibility(m_captureMode == mortalsc::CaptureMode::Region ? Visibility::Visible : Visibility::Collapsed);
    }

    void MainWindow::UpdateRegionSummaryUi()
    {
        if (m_hasSelectedRegion && m_selectedRegion.IsValid())
        {
            std::wostringstream title;
            title << L"已选区域：" << m_selectedRegion.width << L" × " << m_selectedRegion.height << L" px";
            RegionSummaryTitle().Text(title.str());

            std::wostringstream detail;
            detail << L"物理坐标起点 (" << m_selectedRegion.x << L", " << m_selectedRegion.y << L") · 原始清晰度无拉伸录制";
            RegionSummaryDetail().Text(detail.str());

            std::wostringstream sub;
            sub << m_selectedRegion.width << L" × " << m_selectedRegion.height << L" px";
            ModeRegionSubtext().Text(sub.str());
            SelectRegionButtonLabel().Text(L"重新选择");
        }
        else
        {
            RegionSummaryTitle().Text(L"尚未框选录制区域");
            RegionSummaryDetail().Text(L"点击右侧按钮在屏幕上拖拽选择任意物理像素区域（支持多显示器）。");
            ModeRegionSubtext().Text(L"自由拖拽框选区域");
            SelectRegionButtonLabel().Text(L"框选区域");
        }
    }

    void MainWindow::UpdateOptionButtonsVisuals()
    {
        auto activeStyle = LookupStyle(L"SegmentOptionActiveStyle");
        auto normalStyle = LookupStyle(L"SegmentOptionStyle");
        if (!activeStyle || !normalStyle) return;

        Fps30Btn().Style(m_config.fps == 30 ? activeStyle : normalStyle);
        Fps60Btn().Style(m_config.fps == 60 ? activeStyle : normalStyle);
        SetFps30Btn().Style(m_config.fps == 30 ? activeStyle : normalStyle);
        SetFps60Btn().Style(m_config.fps == 60 ? activeStyle : normalStyle);

        QualLowBtn().Style(m_config.quality == mortalsc::QualityPreset::Low ? activeStyle : normalStyle);
        QualMedBtn().Style(m_config.quality == mortalsc::QualityPreset::Medium ? activeStyle : normalStyle);
        QualHighBtn().Style(m_config.quality == mortalsc::QualityPreset::High ? activeStyle : normalStyle);
        SetQualLowBtn().Style(m_config.quality == mortalsc::QualityPreset::Low ? activeStyle : normalStyle);
        SetQualMedBtn().Style(m_config.quality == mortalsc::QualityPreset::Medium ? activeStyle : normalStyle);
        SetQualHighBtn().Style(m_config.quality == mortalsc::QualityPreset::High ? activeStyle : normalStyle);

        CodecH264Btn().Style(m_config.codec == mortalsc::VideoCodec::H264 ? activeStyle : normalStyle);
        CodecHevcBtn().Style(m_config.codec == mortalsc::VideoCodec::Hevc ? activeStyle : normalStyle);
        SetCodecH264Btn().Style(m_config.codec == mortalsc::VideoCodec::H264 ? activeStyle : normalStyle);
        SetCodecHevcBtn().Style(m_config.codec == mortalsc::VideoCodec::Hevc ? activeStyle : normalStyle);

        CountdownOffBtn().Style(m_config.countdownSeconds == 0 ? activeStyle : normalStyle);
        Countdown3Btn().Style(m_config.countdownSeconds == 3 ? activeStyle : normalStyle);
        SetCountdownOffBtn().Style(m_config.countdownSeconds == 0 ? activeStyle : normalStyle);
        SetCountdown3Btn().Style(m_config.countdownSeconds == 3 ? activeStyle : normalStyle);

        ResOrigBtn().Style(m_config.resolutionPreset == mortalsc::ResolutionPreset::Original ? activeStyle : normalStyle);
        Res1080Btn().Style(m_config.resolutionPreset == mortalsc::ResolutionPreset::P1080 ? activeStyle : normalStyle);
        Res1440Btn().Style(m_config.resolutionPreset == mortalsc::ResolutionPreset::P1440 ? activeStyle : normalStyle);
        Res4kBtn().Style(m_config.resolutionPreset == mortalsc::ResolutionPreset::P2160 ? activeStyle : normalStyle);

        UpdateCameraControlsVisuals();
    }

    void MainWindow::UpdateCameraControlsVisuals()
    {
        auto activeStyle = LookupStyle(L"SegmentOptionActiveStyle");
        auto normalStyle = LookupStyle(L"SegmentOptionStyle");
        if (activeStyle && normalStyle)
        {
            CamPosBrBtn().Style(m_config.cameraPosition == mortalsc::CameraPosition::BottomRight ? activeStyle : normalStyle);
            CamPosBlBtn().Style(m_config.cameraPosition == mortalsc::CameraPosition::BottomLeft ? activeStyle : normalStyle);
            CamPosTrBtn().Style(m_config.cameraPosition == mortalsc::CameraPosition::TopRight ? activeStyle : normalStyle);
            CamPosTlBtn().Style(m_config.cameraPosition == mortalsc::CameraPosition::TopLeft ? activeStyle : normalStyle);

            CamSizeSmallBtn().Style(m_config.cameraSize == mortalsc::CameraSizePreset::Small ? activeStyle : normalStyle);
            CamSizeMedBtn().Style(m_config.cameraSize == mortalsc::CameraSizePreset::Medium ? activeStyle : normalStyle);
            CamSizeLargeBtn().Style(m_config.cameraSize == mortalsc::CameraSizePreset::Large ? activeStyle : normalStyle);
        }

        const bool isIdle = (m_recorder.GetState() == mortalsc::RecorderState::Idle);
        const bool hasCam = !m_cameras.empty();
        const bool subEnabled = isIdle && hasCam && m_config.enableCamera;

        CameraToggle().IsEnabled(isIdle && hasCam);
        RefreshCamerasButton().IsEnabled(isIdle);
        CameraDeviceCombo().IsEnabled(isIdle && hasCam);
        CameraMirrorToggle().IsEnabled(subEnabled);
        CamPosBrBtn().IsEnabled(subEnabled);
        CamPosBlBtn().IsEnabled(subEnabled);
        CamPosTrBtn().IsEnabled(subEnabled);
        CamPosTlBtn().IsEnabled(subEnabled);
        CamSizeSmallBtn().IsEnabled(subEnabled);
        CamSizeMedBtn().IsEnabled(subEnabled);
        CamSizeLargeBtn().IsEnabled(subEnabled);
    }

    void MainWindow::UpdateHeaderStatus(mortalsc::RecorderState state, const std::wstring& customText)
    {
        using winrt::Windows::UI::ColorHelper;
        switch (state)
        {
            case mortalsc::RecorderState::Recording:
                HeaderStatusDot().Fill(SolidColorBrush(ColorHelper::FromArgb(255, 239, 68, 68)));
                HeaderStatusText().Text(customText.empty() ? L"正在录制" : customText);
                StartRecordButton().IsEnabled(false);
                StartRecordButtonText().Text(L"录制中...");
                break;
            case mortalsc::RecorderState::Paused:
                HeaderStatusDot().Fill(SolidColorBrush(ColorHelper::FromArgb(255, 245, 158, 11)));
                HeaderStatusText().Text(customText.empty() ? L"已暂停" : customText);
                StartRecordButton().IsEnabled(false);
                break;
            case mortalsc::RecorderState::Starting:
                HeaderStatusDot().Fill(SolidColorBrush(ColorHelper::FromArgb(255, 249, 115, 22)));
                HeaderStatusText().Text(customText.empty() ? L"准备中" : customText);
                StartRecordButton().IsEnabled(false);
                StartRecordButtonText().Text(L"正在启动...");
                break;
            case mortalsc::RecorderState::Stopping:
                HeaderStatusDot().Fill(SolidColorBrush(ColorHelper::FromArgb(255, 56, 189, 248)));
                HeaderStatusText().Text(customText.empty() ? L"正在保存" : customText);
                StartRecordButton().IsEnabled(false);
                StartRecordButtonText().Text(L"正在封口...");
                break;
            default:
                HeaderStatusDot().Fill(SolidColorBrush(ColorHelper::FromArgb(255, 16, 185, 129)));
                HeaderStatusText().Text(customText.empty() ? L"就绪" : customText);
                StartRecordButton().IsEnabled(true);
                StartRecordButtonText().Text(L"开始录制");
                break;
        }
        UpdateCameraControlsVisuals();
    }

    void MainWindow::ShowWarningBanner(const std::wstring& message)
    {
        WarningBannerText().Text(message);
        WarningBanner().Visibility(Visibility::Visible);
    }

    IAsyncAction MainWindow::ShowMessageDialogAsync(std::wstring title, std::wstring message)
    {
        if (m_smokeMode || m_smokeRecordMode)
        {
            mortalsc::LogWarn("Dialog suppressed in smoke mode: " + mortalsc::WideToUtf8(title) + " - " + mortalsc::WideToUtf8(message));
            co_return;
        }
        ContentDialog dlg;
        dlg.XamlRoot(RootGrid().XamlRoot());
        dlg.RequestedTheme(RootGrid().RequestedTheme());
        dlg.Title(box_value(title));
        dlg.Content(box_value(message));
        dlg.CloseButtonText(L"知道了");
        dlg.DefaultButton(ContentDialogButton::Close);
        co_await dlg.ShowAsync();
    }

    // ==================== Event Handlers ====================

    void MainWindow::ThemeToggleButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.theme = (m_config.theme == "light") ? "dark" : "light";
        ApplyTheme(m_config.theme);
        PersistConfig();
    }

    void MainWindow::NavSettingsButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        SwitchView(m_activeView == ActiveView::Settings ? ActiveView::Studio : ActiveView::Settings);
    }

    void MainWindow::BackToStudioButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        SwitchView(ActiveView::Studio);
    }

    void MainWindow::DismissWarningButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        WarningBanner().Visibility(Visibility::Collapsed);
    }

    void MainWindow::ModeScreenCard_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_captureMode = mortalsc::CaptureMode::Screen;
        UpdateSourceModeVisuals();
    }

    void MainWindow::ModeWindowCard_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_captureMode = mortalsc::CaptureMode::Window;
        RefreshWindows();
        UpdateSourceModeVisuals();
    }

    void MainWindow::ModeRegionCard_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_captureMode = mortalsc::CaptureMode::Region;
        UpdateSourceModeVisuals();
        if (!m_hasSelectedRegion)
        {
            SelectRegionButton_Click(nullptr, nullptr);
        }
    }

    void MainWindow::DisplayCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        const int idx = DisplayCombo().SelectedIndex();
        if (idx >= 0 && static_cast<size_t>(idx) < m_displays.size())
        {
            const auto& d = m_displays[idx];
            std::ostringstream sub;
            sub << d.width << "×" << d.height << " @ " << d.refreshRateHz << "Hz";
            ModeScreenSubtext().Text(mortalsc::Utf8ToWide(sub.str()));

            std::ostringstream gpu;
            gpu << "GPU: " << (d.dxgiAdapterName.empty() ? "自动" : d.dxgiAdapterName);
            GpuBadgeText().Text(mortalsc::Utf8ToWide(gpu.str()));
            RefreshEncoderCapabilities();
        }
    }

    void MainWindow::WindowCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        const int idx = WindowCombo().SelectedIndex();
        if (idx >= 0 && static_cast<size_t>(idx) < m_windows.size())
        {
            ModeWindowSubtext().Text(mortalsc::Utf8ToWide(m_windows[idx].title));
        }
    }

    void MainWindow::RefreshDisplaysButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshDisplays();
        RefreshEncoderCapabilities();
    }

    void MainWindow::RefreshWindowsButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshWindows();
    }

    void MainWindow::SelectRegionButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_recorder.GetState() != mortalsc::RecorderState::Idle) return;

        // Hide main window temporarily so user can select anywhere on screen cleanly
        if (auto appWin = AppWindow()) appWin.Hide();

        const mortalsc::RegionRect* initial = m_hasSelectedRegion ? &m_selectedRegion : nullptr;
        bool ok = m_regionOverlay.Show(
            [this](bool accepted, mortalsc::RegionRect rect)
            {
                DispatcherQueue().TryEnqueue([this, accepted, rect]()
                {
                    if (accepted && rect.IsValid())
                    {
                        m_selectedRegion = rect;
                        m_hasSelectedRegion = true;
                        UpdateRegionSummaryUi();
                    }
                    ShowAndActivateMainWindow();
                });
            },
            initial);

        if (!ok)
        {
            ShowAndActivateMainWindow();
            ShowWarningBanner(L"无法打开区域框选浮层，请重试。");
        }
    }

    void MainWindow::ResOrigBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.resolutionPreset = mortalsc::ResolutionPreset::Original;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::Res1080Btn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.resolutionPreset = mortalsc::ResolutionPreset::P1080;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::Res1440Btn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.resolutionPreset = mortalsc::ResolutionPreset::P1440;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::Res4kBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.resolutionPreset = mortalsc::ResolutionPreset::P2160;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::SystemAudioToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.enableSystemAudio = SystemAudioToggle().IsOn();
        PersistConfig();
    }

    void MainWindow::MicAudioToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.enableMicrophone = MicAudioToggle().IsOn();
        PersistConfig();
    }

    void MainWindow::MicDeviceCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        const int idx = MicDeviceCombo().SelectedIndex();
        if (idx <= 0 || m_micDevices.empty())
        {
            m_config.microphoneDeviceId.clear();
        }
        else if (static_cast<size_t>(idx - 1) < m_micDevices.size())
        {
            m_config.microphoneDeviceId = m_micDevices[idx - 1].id;
        }
        m_suppressUiEvents = true;
        if (idx >= 0 && static_cast<uint32_t>(idx) < SettingsMicCombo().Items().Size())
        {
            SettingsMicCombo().SelectedIndex(idx);
        }
        m_suppressUiEvents = false;
        PersistConfig();
    }

    void MainWindow::SettingsMicCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        const int idx = SettingsMicCombo().SelectedIndex();
        if (idx <= 0 || m_micDevices.empty())
        {
            m_config.microphoneDeviceId.clear();
        }
        else if (static_cast<size_t>(idx - 1) < m_micDevices.size())
        {
            m_config.microphoneDeviceId = m_micDevices[idx - 1].id;
        }
        m_suppressUiEvents = true;
        if (idx >= 0 && static_cast<uint32_t>(idx) < MicDeviceCombo().Items().Size())
        {
            MicDeviceCombo().SelectedIndex(idx);
        }
        m_suppressUiEvents = false;
        PersistConfig();
    }

    void MainWindow::RefreshAudioButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshAudioDevices();
    }

    void MainWindow::CameraToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        if (m_cameras.empty())
        {
            m_suppressUiEvents = true;
            CameraToggle().IsOn(false);
            m_suppressUiEvents = false;
            m_config.enableCamera = false;
            UpdateCameraControlsVisuals();
            return;
        }
        m_config.enableCamera = CameraToggle().IsOn();
        UpdateCameraControlsVisuals();
        PersistConfig();
    }

    void MainWindow::CameraDeviceCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        const int idx = CameraDeviceCombo().SelectedIndex();
        if (idx <= 0 || m_cameras.empty())
        {
            m_config.cameraDeviceId.clear();
        }
        else if (static_cast<size_t>(idx - 1) < m_cameras.size())
        {
            m_config.cameraDeviceId = m_cameras[idx - 1].id;
        }
        PersistConfig();
    }

    void MainWindow::RefreshCamerasButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshCameraDevices();
        m_suppressUiEvents = true;
        CameraToggle().IsOn(m_config.enableCamera && !m_cameras.empty());
        m_suppressUiEvents = false;
    }

    void MainWindow::CameraMirrorToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.cameraMirror = CameraMirrorToggle().IsOn();
        PersistConfig();
    }

    void MainWindow::CamPosBrBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.cameraPosition = mortalsc::CameraPosition::BottomRight;
        UpdateCameraControlsVisuals();
        PersistConfig();
    }

    void MainWindow::CamPosBlBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.cameraPosition = mortalsc::CameraPosition::BottomLeft;
        UpdateCameraControlsVisuals();
        PersistConfig();
    }

    void MainWindow::CamPosTrBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.cameraPosition = mortalsc::CameraPosition::TopRight;
        UpdateCameraControlsVisuals();
        PersistConfig();
    }

    void MainWindow::CamPosTlBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.cameraPosition = mortalsc::CameraPosition::TopLeft;
        UpdateCameraControlsVisuals();
        PersistConfig();
    }

    void MainWindow::CamSizeSmallBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.cameraSize = mortalsc::CameraSizePreset::Small;
        UpdateCameraControlsVisuals();
        PersistConfig();
    }

    void MainWindow::CamSizeMedBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.cameraSize = mortalsc::CameraSizePreset::Medium;
        UpdateCameraControlsVisuals();
        PersistConfig();
    }

    void MainWindow::CamSizeLargeBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.cameraSize = mortalsc::CameraSizePreset::Large;
        UpdateCameraControlsVisuals();
        PersistConfig();
    }

    void MainWindow::Fps30Btn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.fps = 30;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::Fps60Btn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.fps = 60;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::QualLowBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.quality = mortalsc::QualityPreset::Low;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::QualMedBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.quality = mortalsc::QualityPreset::Medium;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::QualHighBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.quality = mortalsc::QualityPreset::High;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::CodecH264Btn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.codec = mortalsc::VideoCodec::H264;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::CodecHevcBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_encoderCaps.hevcD3d11AwareOnAdapter) return;
        m_config.codec = mortalsc::VideoCodec::Hevc;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::CountdownOffBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.countdownSeconds = 0;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::Countdown3Btn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.countdownSeconds = 3;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::SettingsCursorToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.captureCursor = SettingsCursorToggle().IsOn();
        PersistConfig();
    }

    void MainWindow::ThemeDarkBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.theme = "dark";
        ApplyTheme(m_config.theme);
        PersistConfig();
    }

    void MainWindow::ThemeLightBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.theme = "light";
        ApplyTheme(m_config.theme);
        PersistConfig();
    }

    void MainWindow::ThemeSystemBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.theme = "system";
        ApplyTheme(m_config.theme);
        PersistConfig();
    }

    void MainWindow::ChangeRecordingDirButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::wstring picked;
        if (mortalsc::ui::PickFolderDialog(m_hwnd, L"选择录制视频保存目录", mortalsc::Utf8ToWide(m_config.recordingDir), picked))
        {
            const std::string pickedUtf8 = mortalsc::WideToUtf8(picked);
            auto check = mortalsc::CheckDirectoryWritable(pickedUtf8);
            if (!check.Ok())
            {
                ShowMessageDialogAsync(L"目录不可写", L"所选目录无法写入文件，请更换具有写权限的文件夹：\n" + picked);
                return;
            }
            m_config.recordingDir = pickedUtf8;
            PersistConfig();
            SyncUiFromConfig();
        }
    }

    void MainWindow::OpenRecordingDirButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        mortalsc::EnsureDirectoryExists(m_config.recordingDir);
        mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(m_config.recordingDir));
    }

    void MainWindow::ChangeExportDirButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::wstring picked;
        if (mortalsc::ui::PickFolderDialog(m_hwnd, L"选择默认导出目录", mortalsc::Utf8ToWide(m_config.exportDir), picked))
        {
            const std::string pickedUtf8 = mortalsc::WideToUtf8(picked);
            auto check = mortalsc::CheckDirectoryWritable(pickedUtf8);
            if (!check.Ok())
            {
                ShowMessageDialogAsync(L"目录不可写", L"所选导出目录无法写入文件，请更换其他文件夹：\n" + picked);
                return;
            }
            m_config.exportDir = pickedUtf8;
            PersistConfig();
            SyncUiFromConfig();
        }
    }

    void MainWindow::OpenExportDirButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        mortalsc::EnsureDirectoryExists(m_config.exportDir);
        mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(m_config.exportDir));
    }

    void MainWindow::OpenConfigFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const std::string dir = mortalsc::GetConfigDirUtf8();
        mortalsc::EnsureDirectoryExists(dir);
        mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(dir));
    }

    void MainWindow::OpenLogsFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const std::string dir = mortalsc::GetLogsDirUtf8();
        mortalsc::EnsureDirectoryExists(dir);
        mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(dir));
    }

    void MainWindow::StartRecordButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        BeginRecordingWorkflow();
    }

    // ==================== Recording Workflow ====================

    void MainWindow::BeginRecordingWorkflow()
    {
        if (m_recorder.GetState() != mortalsc::RecorderState::Idle || m_countdownOverlay.IsActive())
        {
            return;
        }

        WarningBanner().Visibility(Visibility::Collapsed);

        // 1. Validate output directory writability
        auto dirCheck = mortalsc::CheckDirectoryWritable(m_config.recordingDir);
        if (!dirCheck.Ok())
        {
            ShowMessageDialogAsync(
                L"保存目录不可用",
                L"无法写入当前录制保存目录：\n" + mortalsc::Utf8ToWide(m_config.recordingDir) +
                L"\n\n请检查权限或点击底部「更改」重新选择目录。");
            return;
        }

        // 2. Validate capture source availability
        HMONITOR targetMonitor = nullptr;
        if (m_captureMode == mortalsc::CaptureMode::Screen)
        {
            if (m_displays.empty())
            {
                RefreshDisplays();
            }
            if (m_displays.empty())
            {
                ShowMessageDialogAsync(L"未找到显示器", L"当前未检测到可录制的活动显示器。");
                return;
            }
            const int idx = std::clamp(DisplayCombo().SelectedIndex(), 0, static_cast<int>(m_displays.size()) - 1);
            targetMonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(m_displays[idx].monitorHandle));
        }
        else if (m_captureMode == mortalsc::CaptureMode::Window)
        {
            const int idx = WindowCombo().SelectedIndex();
            if (idx < 0 || static_cast<size_t>(idx) >= m_windows.size())
            {
                ShowMessageDialogAsync(L"请选择窗口", L"请先在下拉列表中选择需要录制的目标窗口，或点击「刷新窗口」。");
                return;
            }
            HWND targetHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(m_windows[idx].hwnd));
            if (!IsWindow(targetHwnd) || !IsWindowVisible(targetHwnd))
            {
                RefreshWindows();
                ShowMessageDialogAsync(L"目标窗口已失效", L"所选窗口已关闭或不可见，窗口列表已自动刷新，请重新选择。");
                return;
            }
            if (IsIconic(targetHwnd))
            {
                ShowMessageDialogAsync(L"目标窗口已最小化", L"Windows 图形捕获无法录制最小化状态的窗口，请先将该窗口还原显示后再开始录制。");
                return;
            }
            targetMonitor = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST);
        }
        else if (m_captureMode == mortalsc::CaptureMode::Region)
        {
            if (!m_hasSelectedRegion || !m_selectedRegion.IsValid())
            {
                ShowMessageDialogAsync(L"请先框选区域", L"您选择了区域录制模式，请先点击「框选区域」在屏幕上划定录制范围。");
                return;
            }
            POINT center{
                m_selectedRegion.x + m_selectedRegion.width / 2,
                m_selectedRegion.y + m_selectedRegion.height / 2
            };
            targetMonitor = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
        }

        // 3. Validate camera availability when enabled
        if (m_config.enableCamera && !m_smokeRecordMode)
        {
            if (m_cameras.empty())
            {
                RefreshCameraDevices();
            }
            if (m_cameras.empty())
            {
                ShowMessageDialogAsync(
                    L"未检测到摄像头",
                    L"您开启了摄像头画中画，但当前未检测到可用的摄像头设备。\n请连接摄像头后点击刷新，或关闭摄像头开关再开始录制。");
                return;
            }
        }

        // 4. Validate codec capability
        if (m_config.codec == mortalsc::VideoCodec::Hevc && !m_encoderCaps.hevcD3d11AwareOnAdapter)
        {
            m_config.codec = mortalsc::VideoCodec::H264;
            UpdateOptionButtonsVisuals();
            PersistConfig();
            ShowMessageDialogAsync(L"编码器已回退", L"当前 GPU 不支持硬件加速 HEVC 编码，已自动切换为 H.264。请再次点击「开始录制」。");
            return;
        }

        // Hide main window so it never leaks into screen/region capture
        if (!m_smokeRecordMode)
        {
            if (auto appWin = AppWindow()) appWin.Hide();
        }

        const int countdownSec = m_smokeRecordMode ? 0 : m_config.countdownSeconds;
        if (countdownSec > 0)
        {
            UpdateHeaderStatus(mortalsc::RecorderState::Starting, L"倒计时中");
            bool started = m_countdownOverlay.Start(
                countdownSec,
                [this](bool completed)
                {
                    DispatcherQueue().TryEnqueue([this, completed]()
                    {
                        if (completed)
                        {
                            LaunchActualRecording();
                        }
                        else
                        {
                            UpdateHeaderStatus(mortalsc::RecorderState::Idle);
                            ShowAndActivateMainWindow();
                        }
                    });
                },
                targetMonitor);
            if (!started)
            {
                LaunchActualRecording();
            }
        }
        else
        {
            LaunchActualRecording();
        }
    }

    void MainWindow::LaunchActualRecording()
    {
        UpdateHeaderStatus(mortalsc::RecorderState::Starting, L"正在启动");

        m_currentOutputPath = mortalsc::BuildUniqueRecordingFilePath(m_config.recordingDir);
        m_markers.Reset(m_currentOutputPath);

        mortalsc::RecordingConfig recCfg{};
        recCfg.mode = m_captureMode;
        recCfg.fps = m_config.fps;
        recCfg.quality = m_config.quality;
        recCfg.codec = m_config.codec;
        recCfg.allowHevcFallbackToH264 = true;
        recCfg.captureCursor = m_config.captureCursor;
        recCfg.disableCaptureBorder = true;
        recCfg.enableSystemAudio = m_config.enableSystemAudio;
        recCfg.enableMicrophone = m_config.enableMicrophone;
        recCfg.microphoneDeviceId = m_config.microphoneDeviceId;
        recCfg.enableCamera = m_smokeRecordMode ? false : m_config.enableCamera;
        recCfg.cameraDeviceId = m_config.cameraDeviceId;
        recCfg.cameraPosition = m_config.cameraPosition;
        recCfg.cameraSize = m_config.cameraSize;
        recCfg.cameraMirror = m_config.cameraMirror;
        recCfg.outputPath = m_currentOutputPath;

        if (m_captureMode == mortalsc::CaptureMode::Screen)
        {
            const int idx = std::clamp(DisplayCombo().SelectedIndex(), 0, std::max(0, static_cast<int>(m_displays.size()) - 1));
            recCfg.displayIndex = idx;
            recCfg.resolutionPreset = m_config.resolutionPreset;
        }
        else if (m_captureMode == mortalsc::CaptureMode::Window)
        {
            const int idx = WindowCombo().SelectedIndex();
            recCfg.windowHandle = m_windows[idx].hwnd;
            recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
        }
        else if (m_captureMode == mortalsc::CaptureMode::Region)
        {
            recCfg.region = m_selectedRegion;
            recCfg.regionInLogicalDips = false;
            recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
        }

        mortalsc::LogInfo("Starting recording -> " + m_currentOutputPath);
        auto err = m_recorder.Start(recCfg);
        if (!err.Ok())
        {
            mortalsc::LogError("ScreenRecorder::Start failed: " + err.message);
            UpdateHeaderStatus(mortalsc::RecorderState::Idle);
            ShowAndActivateMainWindow();
            if (err.code == mortalsc::ErrorCode::CameraUnavailable)
            {
                ShowMessageDialogAsync(
                    L"摄像头启动失败",
                    mortalsc::Utf8ToWide(err.message) + L"\n\n录制未启动，您可以关闭摄像头开关或更换设备后重试。");
            }
            else
            {
                ShowMessageDialogAsync(
                    L"无法开始录制",
                    L"录制引擎启动失败：\n" + mortalsc::Utf8ToWide(err.message));
            }
            return;
        }

        // Show floating recording control bar (with WDA_EXCLUDEFROMCAPTURE + Ctrl+Alt+M global hotkey)
        mortalsc::ui::FloatingBarCallbacks barCbs{};
        barCbs.onTogglePause = [this]()
        {
            DispatcherQueue().TryEnqueue([this]() { TogglePauseResume(); });
        };
        barCbs.onAddMarker = [this]()
        {
            DispatcherQueue().TryEnqueue([this]() { AddTimelineMarker(); });
        };
        barCbs.onStop = [this]()
        {
            DispatcherQueue().TryEnqueue([this]() { StopRecordingWorkflow(false); });
        };
        barCbs.onPositionChanged = [this](int32_t x, int32_t y)
        {
            DispatcherQueue().TryEnqueue([this, x, y]()
            {
                m_config.floatingBarX = x;
                m_config.floatingBarY = y;
                PersistConfig();
            });
        };
        m_floatingBar.Show(m_config.floatingBarX, m_config.floatingBarY, std::move(barCbs));

        if (!m_floatingBar.IsHotkeyRegistered())
        {
            ShowWarningBanner(L"全局标记快捷键 Ctrl+Alt+M 已被其他程序占用，您仍可点击悬浮录制条上的标记按钮打点。");
        }

        if (m_telemetryTimer) m_telemetryTimer.Start();
    }

    void MainWindow::TogglePauseResume()
    {
        const auto st = m_recorder.GetState();
        if (st == mortalsc::RecorderState::Recording)
        {
            auto err = m_recorder.Pause();
            if (err.Ok())
            {
                mortalsc::LogInfo("Recording paused.");
                m_floatingBar.UpdateTelemetry(
                    mortalsc::RecorderState::Paused,
                    m_recorder.GetCurrentDurationSeconds(),
                    m_recorder.GetAudioLevels(),
                    m_markers.Count());
            }
        }
        else if (st == mortalsc::RecorderState::Paused)
        {
            auto err = m_recorder.Resume();
            if (err.Ok())
            {
                mortalsc::LogInfo("Recording resumed.");
                m_floatingBar.UpdateTelemetry(
                    mortalsc::RecorderState::Recording,
                    m_recorder.GetCurrentDurationSeconds(),
                    m_recorder.GetAudioLevels(),
                    m_markers.Count());
            }
        }
    }

    void MainWindow::AddTimelineMarker()
    {
        const auto st = m_recorder.GetState();
        if (st != mortalsc::RecorderState::Recording && st != mortalsc::RecorderState::Paused)
        {
            return;
        }
        const double activeSec = m_recorder.GetCurrentDurationSeconds();
        const auto marker = m_markers.AddMarker(activeSec);
        mortalsc::LogInfo("Timeline marker #" + std::to_string(marker.index) +
                          " added at " + std::to_string(marker.timestampMs) + "ms");
        m_floatingBar.TriggerMarkerFeedback();
        m_floatingBar.UpdateTelemetry(st, activeSec, m_recorder.GetAudioLevels(), m_markers.Count());
    }

    void MainWindow::StopRecordingWorkflow(bool exitAfterStop)
    {
        if (m_stoppingInProgress) return;
        const auto st = m_recorder.GetState();
        if (st == mortalsc::RecorderState::Idle)
        {
            if (exitAfterStop)
            {
                m_allowTrueClose = true;
                Close();
            }
            return;
        }

        m_stoppingInProgress = true;
        if (m_telemetryTimer) m_telemetryTimer.Stop();
        m_floatingBar.Hide();
        UpdateHeaderStatus(mortalsc::RecorderState::Stopping, L"正在封口");
        m_tray.UpdateRecorderState(mortalsc::RecorderState::Stopping);

        auto dq = DispatcherQueue();
        std::thread([this, dq, exitAfterStop]()
        {
            mortalsc::RecordingResult result = m_recorder.Stop();
            const size_t markerCount = m_markers.Count();
            std::string markersPath;
            if (result.success && markerCount > 0)
            {
                auto mErr = m_markers.SaveSidecar(result.outputPath, false);
                if (mErr.Ok())
                {
                    markersPath = mortalsc::BuildMarkersSidecarPath(result.outputPath);
                    mortalsc::LogInfo("Saved markers sidecar: " + markersPath);
                }
                else
                {
                    mortalsc::LogWarn("Failed to save markers sidecar: " + mErr.message);
                }
            }

            mortalsc::LogInfo("Recording stopped. success=" + std::string(result.success ? "true" : "false") +
                              " path=" + result.outputPath + " bytes=" + std::to_string(result.fileSizeBytes));

            dq.TryEnqueue([this, result = std::move(result), markerCount, markersPath = std::move(markersPath), exitAfterStop]()
            {
                m_stoppingInProgress = false;
                UpdateHeaderStatus(mortalsc::RecorderState::Idle);
                m_tray.UpdateRecorderState(mortalsc::RecorderState::Idle);

                if (exitAfterStop)
                {
                    m_allowTrueClose = true;
                    Close();
                    return;
                }

                ShowAndActivateMainWindow();

                if (result.success)
                {
                    PopulateCompleteView(result, markerCount, markersPath);
                    SwitchView(ActiveView::Complete);
                }
                else
                {
                    SwitchView(ActiveView::Studio);
                    ShowMessageDialogAsync(
                        L"录制保存异常",
                        L"结束录制时发生错误：\n" + mortalsc::Utf8ToWide(result.error.message));
                }
            });
        }).detach();
    }

    void MainWindow::PopulateCompleteView(
        const mortalsc::RecordingResult& result,
        size_t markerCount,
        const std::string& markersPath)
    {
        CancelAndJoinClipExport();
        m_lastCompletedMp4Path = result.outputPath;
        m_lastCompletedMarkersPath = markersPath;
        m_lastExportedMp4Path.clear();
        m_lastClipExportedMp4Path.clear();
        CompleteExportBanner().Visibility(Visibility::Collapsed);
        ClipExportProgressPanel().Visibility(Visibility::Collapsed);
        ClipExportResultBanner().Visibility(Visibility::Collapsed);

        const auto fsPath = mortalsc::PathFromUtf8(result.outputPath);
        CompleteFileNameText().Text(fsPath.filename().wstring());
        CompleteDurationText().Text(FormatDurationMmSs(result.stats.activeDurationSec));
        CompleteSizeText().Text(FormatFileSize(result.fileSizeBytes));

        std::wostringstream spec;
        spec << result.stats.outputWidth << L"×" << result.stats.outputHeight
             << L" · " << result.stats.fps << L" FPS · "
             << (result.stats.activeCodec == mortalsc::VideoCodec::Hevc ? L"HEVC" : L"H.264");
        CompleteSpecText().Text(spec.str());

        if (markerCount > 0)
        {
            CompleteMarkersText().Text(std::to_wstring(markerCount) + L" 个标记 (.markers.json)");
        }
        else
        {
            CompleteMarkersText().Text(L"无标记");
        }

        const std::wstring fullPathW = mortalsc::Utf8ToWide(result.outputPath);
        CompletePathText().Text(fullPathW);
        ToolTipService::SetToolTip(CompletePathText(), box_value(fullPathW));

        // Load local MP4 into MediaPlayerElement (graceful fallback if playback unavailable)
        ReleasePreviewMedia();
        if (!m_smokeRecordMode)
        {
            try
            {
                PreviewFallbackPanel().Visibility(Visibility::Collapsed);
                PreviewPlayer().Visibility(Visibility::Visible);
                Uri uri(BuildFileUriFromPath(fullPathW));
                auto source = winrt::Windows::Media::Core::MediaSource::CreateFromUri(uri);
                PreviewPlayer().Source(source);
            }
            catch (...)
            {
                PreviewPlayer().Visibility(Visibility::Collapsed);
                PreviewFallbackPanel().Visibility(Visibility::Visible);
            }
        }
        else
        {
            PreviewPlayer().Visibility(Visibility::Collapsed);
            PreviewFallbackPanel().Visibility(Visibility::Visible);
        }

        InitializeClipEditorState(result.outputPath, result.stats.activeDurationSec);
    }

    void MainWindow::InitializeClipEditorState(const std::string& mp4Path, double fallbackDurationSec)
    {
        double durationSec = fallbackDurationSec;
        const auto probe = mortalsc::ProbeMp4MediaInfo(mp4Path);
        if (probe.valid && probe.durationSeconds > 0.0)
        {
            durationSec = probe.durationSeconds;
            CompleteDurationText().Text(FormatDurationMmSs(durationSec));
        }

        m_clipSourceDurationSec = std::max(0.0, durationSec);
        m_clipStartSec = 0.0;
        m_clipEndSec = m_clipSourceDurationSec;

        m_suppressClipEvents = true;
        const double sliderMax = std::max(0.1, m_clipSourceDurationSec);
        ClipStartSlider().Minimum(0.0);
        ClipStartSlider().Maximum(sliderMax);
        ClipStartSlider().Value(0.0);
        ClipEndSlider().Minimum(0.0);
        ClipEndSlider().Maximum(sliderMax);
        ClipEndSlider().Value(m_clipEndSec);
        m_suppressClipEvents = false;

        const std::wstring playheadInit = L"预览位置 00:00.0 / " +
            mortalsc::Utf8ToWide(mortalsc::FormatClipTimestampDisplay(m_clipSourceDurationSec, true));
        ClipPlayheadText().Text(playheadInit);

        m_completedMarkers.clear();
        auto mkRes = mortalsc::LoadSortedMarkersForVideo(mp4Path);
        if (mkRes.Ok())
        {
            m_completedMarkers = std::move(mkRes.value);
        }

        RebuildClipMarkersListUi();
        SetClipControlsEnabled(true);
        UpdateClipRangeUi();
    }

    void MainWindow::RebuildClipMarkersListUi()
    {
        ClipMarkersListPanel().Children().Clear();

        if (m_completedMarkers.empty())
        {
            ClipMarkersEmptyText().Visibility(Visibility::Visible);
            ClipMarkersListPanel().Visibility(Visibility::Collapsed);
            return;
        }

        ClipMarkersEmptyText().Visibility(Visibility::Collapsed);
        ClipMarkersListPanel().Visibility(Visibility::Visible);

        const bool isDark = (m_config.theme == "dark") || (m_config.theme == "system" && IsSystemDarkTheme());
        using winrt::Windows::UI::ColorHelper;
        auto rowBg = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 21, 24, 32) : ColorHelper::FromArgb(255, 236, 239, 244));
        auto rowBorder = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 42, 48, 62) : ColorHelper::FromArgb(255, 220, 225, 235));
        auto cyanBrush = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 56, 189, 248) : ColorHelper::FromArgb(255, 2, 132, 199));
        auto primaryTextBrush = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 243, 245, 248) : ColorHelper::FromArgb(255, 17, 24, 39));
        auto secondaryStyle = LookupStyle(L"SecondaryButtonStyle");
        auto ghostStyle = LookupStyle(L"GhostButtonStyle");
        auto monoFont = FontFamily(L"Cascadia Mono, Consolas, Segoe UI Variable");
        auto appFont = FontFamily(L"Segoe UI Variable, Segoe UI, Microsoft YaHei UI");

        for (const auto& marker : m_completedMarkers)
        {
            const double markerSec = std::clamp(marker.timestampSec, 0.0, std::max(0.0, m_clipSourceDurationSec));

            Border rowBorderCtrl;
            rowBorderCtrl.Background(rowBg);
            rowBorderCtrl.BorderBrush(rowBorder);
            rowBorderCtrl.BorderThickness(Thickness{ 1, 1, 1, 1 });
            rowBorderCtrl.CornerRadius(CornerRadius{ 8, 8, 8, 8 });
            rowBorderCtrl.Padding(Thickness{ 8, 4, 8, 4 });

            Grid rowGrid;
            ColumnDefinition c0;
            c0.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition c1;
            c1.Width(GridLength{ 0.0, GridUnitType::Auto });
            rowGrid.ColumnDefinitions().Append(c0);
            rowGrid.ColumnDefinitions().Append(c1);
            rowGrid.ColumnSpacing(8);

            // Clickable jump button (timestamp + label)
            Button jumpBtn;
            if (ghostStyle) jumpBtn.Style(ghostStyle);
            jumpBtn.HorizontalAlignment(HorizontalAlignment::Left);
            jumpBtn.Padding(Thickness{ 6, 4, 8, 4 });
            ToolTipService::SetToolTip(jumpBtn, box_value(L"点击跳转预览播放器至此标记时间"));

            StackPanel jumpContent;
            jumpContent.Orientation(Orientation::Horizontal);
            jumpContent.Spacing(8);

            Shapes::Ellipse dot;
            dot.Width(6.5);
            dot.Height(6.5);
            dot.Fill(cyanBrush);
            dot.VerticalAlignment(VerticalAlignment::Center);

            TextBlock timeTb;
            timeTb.Text(mortalsc::Utf8ToWide(mortalsc::FormatClipTimestampDisplay(markerSec, true)));
            timeTb.FontFamily(monoFont);
            timeTb.FontSize(12);
            timeTb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            timeTb.Foreground(cyanBrush);
            timeTb.VerticalAlignment(VerticalAlignment::Center);

            TextBlock labelTb;
            labelTb.Text(mortalsc::Utf8ToWide(marker.label.empty() ? ("标记 #" + std::to_string(marker.index)) : marker.label));
            labelTb.FontFamily(appFont);
            labelTb.FontSize(12.5);
            labelTb.Foreground(primaryTextBrush);
            labelTb.TextTrimming(TextTrimming::CharacterEllipsis);
            labelTb.VerticalAlignment(VerticalAlignment::Center);

            jumpContent.Children().Append(dot);
            jumpContent.Children().Append(timeTb);
            jumpContent.Children().Append(labelTb);
            jumpBtn.Content(jumpContent);
            jumpBtn.Click([this, markerSec](IInspectable const&, RoutedEventArgs const&)
            {
                SeekPreviewToSeconds(markerSec);
            });
            Grid::SetColumn(jumpBtn, 0);

            // Quick set-start / set-end buttons
            StackPanel actionsPanel;
            actionsPanel.Orientation(Orientation::Horizontal);
            actionsPanel.Spacing(6);
            actionsPanel.VerticalAlignment(VerticalAlignment::Center);

            Button setStartBtn;
            if (secondaryStyle) setStartBtn.Style(secondaryStyle);
            setStartBtn.Content(box_value(L"设为入点"));
            setStartBtn.Padding(Thickness{ 9, 4, 9, 4 });
            setStartBtn.FontSize(11.5);
            setStartBtn.Click([this, markerSec](IInspectable const&, RoutedEventArgs const&)
            {
                if (m_clipExportInProgress) return;
                m_clipStartSec = std::round(markerSec * 10.0) / 10.0;
                m_suppressClipEvents = true;
                ClipStartSlider().Value(m_clipStartSec);
                m_suppressClipEvents = false;
                SeekPreviewToSeconds(markerSec);
                UpdateClipRangeUi();
            });

            Button setEndBtn;
            if (secondaryStyle) setEndBtn.Style(secondaryStyle);
            setEndBtn.Content(box_value(L"设为出点"));
            setEndBtn.Padding(Thickness{ 9, 4, 9, 4 });
            setEndBtn.FontSize(11.5);
            setEndBtn.Click([this, markerSec](IInspectable const&, RoutedEventArgs const&)
            {
                if (m_clipExportInProgress) return;
                m_clipEndSec = std::round(markerSec * 10.0) / 10.0;
                m_suppressClipEvents = true;
                ClipEndSlider().Value(m_clipEndSec);
                m_suppressClipEvents = false;
                SeekPreviewToSeconds(markerSec);
                UpdateClipRangeUi();
            });

            actionsPanel.Children().Append(setStartBtn);
            actionsPanel.Children().Append(setEndBtn);
            Grid::SetColumn(actionsPanel, 1);

            rowGrid.Children().Append(jumpBtn);
            rowGrid.Children().Append(actionsPanel);
            rowBorderCtrl.Child(rowGrid);
            ClipMarkersListPanel().Children().Append(rowBorderCtrl);
        }
    }

    void MainWindow::UpdateClipRangeUi()
    {
        const std::wstring startStr = mortalsc::Utf8ToWide(mortalsc::FormatClipTimestampDisplay(m_clipStartSec, true));
        const std::wstring endStr = mortalsc::Utf8ToWide(mortalsc::FormatClipTimestampDisplay(m_clipEndSec, true));
        const std::wstring totalStr = mortalsc::Utf8ToWide(mortalsc::FormatClipTimestampDisplay(m_clipSourceDurationSec, true));

        ClipStartTimeText().Text(startStr);
        ClipEndTimeText().Text(endStr);

        const auto validation = mortalsc::ValidateAndNormalizeClipRange(
            m_clipStartSec, m_clipEndSec, m_clipSourceDurationSec);

        if (validation.valid)
        {
            const std::wstring durStr = mortalsc::Utf8ToWide(mortalsc::FormatClipTimestampDisplay(validation.durationSeconds, true));
            ClipSummaryBadgeText().Text(L"片段时长 " + durStr + L" / 总时长 " + totalStr);
            ClipRangeSummaryText().Text(L"入点 " + startStr + L" / 出点 " + endStr + L" / 片段时长 " + durStr);
            ClipValidationErrorText().Visibility(Visibility::Collapsed);
            ExportClipButton().IsEnabled(!m_clipExportInProgress && !m_lastCompletedMp4Path.empty());

            if (!m_lastCompletedMp4Path.empty())
            {
                const std::string clipName = mortalsc::BuildClipOutputFilename(
                    m_lastCompletedMp4Path, validation.startSeconds, validation.endSeconds);
                ClipExportPreviewNameText().Text(L"预计输出文件：" + mortalsc::Utf8ToWide(clipName));
            }
        }
        else
        {
            ClipSummaryBadgeText().Text(L"区间无效 / 总时长 " + totalStr);
            ClipRangeSummaryText().Text(L"入点 " + startStr + L" / 出点 " + endStr + L" / 片段时长 00:00.0");
            ClipValidationErrorText().Text(mortalsc::Utf8ToWide(validation.error.message));
            ClipValidationErrorText().Visibility(Visibility::Visible);
            ExportClipButton().IsEnabled(false);
            ClipExportPreviewNameText().Text(L"");
        }
    }

    void MainWindow::SetClipControlsEnabled(bool enabled)
    {
        const bool canEdit = enabled && (m_clipSourceDurationSec > 0.0);
        SetClipStartFromPlayerButton().IsEnabled(canEdit);
        SetClipEndFromPlayerButton().IsEnabled(canEdit);
        ResetClipRangeButton().IsEnabled(canEdit);
        ClipStartMinusBtn().IsEnabled(canEdit);
        ClipStartPlusBtn().IsEnabled(canEdit);
        ClipStartSlider().IsEnabled(canEdit);
        ClipEndMinusBtn().IsEnabled(canEdit);
        ClipEndPlusBtn().IsEnabled(canEdit);
        ClipEndSlider().IsEnabled(canEdit);
        ClipMarkersListPanel().IsHitTestVisible(canEdit);
        ClipMarkersListPanel().Opacity(canEdit ? 1.0 : 0.48);

        // Lock conflicting CompleteView & navigation controls while clip export runs
        CompleteBackToStudioButton().IsEnabled(enabled);
        ExportCompletedVideoButton().IsEnabled(enabled);
        StartNewRecordingButton().IsEnabled(enabled);
        DeleteCompletedVideoButton().IsEnabled(enabled);
        NavSettingsButton().IsEnabled(enabled);
    }

    double MainWindow::GetCurrentPreviewPositionSeconds()
    {
        try
        {
            if (auto player = PreviewPlayer().MediaPlayer())
            {
                if (auto session = player.PlaybackSession())
                {
                    const auto pos = session.Position();
                    const double sec = static_cast<double>(pos.count()) / 1e7;
                    return std::clamp(sec, 0.0, std::max(0.0, m_clipSourceDurationSec));
                }
            }
        }
        catch (...) {}
        return 0.0;
    }

    void MainWindow::SeekPreviewToSeconds(double seconds)
    {
        try
        {
            if (auto player = PreviewPlayer().MediaPlayer())
            {
                if (auto session = player.PlaybackSession())
                {
                    const double clamped = std::clamp(seconds, 0.0, std::max(0.0, m_clipSourceDurationSec));
                    const int64_t ticks = static_cast<int64_t>(std::llround(clamped * 1e7));
                    session.Position(winrt::Windows::Foundation::TimeSpan{ ticks });
                    const std::wstring text = L"预览位置 " +
                        mortalsc::Utf8ToWide(mortalsc::FormatClipTimestampDisplay(clamped, true)) + L" / " +
                        mortalsc::Utf8ToWide(mortalsc::FormatClipTimestampDisplay(m_clipSourceDurationSec, true));
                    ClipPlayheadText().Text(text);
                }
            }
        }
        catch (...) {}
    }

    void MainWindow::CancelAndJoinClipExport()
    {
        m_clipExportCancel.store(true);
        if (m_clipExportThread.joinable())
        {
            m_clipExportThread.join();
        }
        m_clipExportInProgress = false;
    }

    void MainWindow::ReleasePreviewMedia()
    {
        try
        {
            if (auto player = PreviewPlayer().MediaPlayer())
            {
                player.Pause();
            }
            PreviewPlayer().Source(nullptr);
        }
        catch (...) {}
    }

    // ==================== Complete View Actions ====================

    void MainWindow::OpenCompletedVideoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_lastCompletedMp4Path.empty())
        {
            mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(m_lastCompletedMp4Path));
        }
    }

    void MainWindow::ExportCompletedVideoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_lastCompletedMp4Path.empty()) return;

        auto res = mortalsc::ExportRecordingToDirectory(
            m_lastCompletedMp4Path,
            m_config.exportDir,
            m_lastCompletedMarkersPath);
        if (!res.Ok())
        {
            mortalsc::LogError("Export recording failed: " + res.error.message);
            ShowMessageDialogAsync(
                L"导出失败",
                L"无法将视频导出至目标目录：\n" + mortalsc::Utf8ToWide(res.error.message));
            return;
        }

        m_lastExportedMp4Path = res.value.exportedPath;
        const std::wstring expPathW = mortalsc::Utf8ToWide(res.value.exportedPath);
        if (res.value.alreadyInExportDir)
        {
            CompleteExportTitle().Text(L"完整视频已位于配置的导出目录中（无需重复复制）");
        }
        else
        {
            CompleteExportTitle().Text(L"已复制完整视频到导出目录");
            mortalsc::LogInfo("Exported full recording to: " + res.value.exportedPath);
        }
        CompleteExportPathText().Text(expPathW);
        ToolTipService::SetToolTip(CompleteExportPathText(), box_value(expPathW));
        CompleteExportBanner().Visibility(Visibility::Visible);
    }

    void MainWindow::OpenExportedFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_lastExportedMp4Path.empty() &&
            std::filesystem::exists(mortalsc::PathFromUtf8(m_lastExportedMp4Path)))
        {
            mortalsc::ui::RevealFileInExplorer(mortalsc::Utf8ToWide(m_lastExportedMp4Path));
            return;
        }
        mortalsc::EnsureDirectoryExists(m_config.exportDir);
        mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(m_config.exportDir));
    }

    void MainWindow::RevealCompletedVideoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_lastCompletedMp4Path.empty())
        {
            mortalsc::ui::RevealFileInExplorer(mortalsc::Utf8ToWide(m_lastCompletedMp4Path));
        }
    }

    void MainWindow::StartNewRecordingButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        SwitchView(ActiveView::Studio);
    }

    void MainWindow::DeleteCompletedVideoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress || m_lastCompletedMp4Path.empty()) return;

        auto doConfirm = [this]() -> fire_and_forget
        {
            ContentDialog dlg;
            dlg.XamlRoot(RootGrid().XamlRoot());
            dlg.RequestedTheme(RootGrid().RequestedTheme());
            dlg.Title(box_value(L"移至回收站？"));
            dlg.Content(box_value(L"确定将此录制视频移至系统回收站吗？若包含关联的 .markers.json 标记文件也将一并移入回收站。"));
            dlg.PrimaryButtonText(L"移至回收站");
            dlg.CloseButtonText(L"取消");
            dlg.DefaultButton(ContentDialogButton::Close);

            auto res = co_await dlg.ShowAsync();
            if (res == ContentDialogResult::Primary)
            {
                CancelAndJoinClipExport();
                // Release media player lock before deleting file
                ReleasePreviewMedia();
                const std::wstring mp4W = mortalsc::Utf8ToWide(m_lastCompletedMp4Path);
                bool ok = mortalsc::ui::MoveFileToRecycleBin(m_hwnd, mp4W);
                if (!m_lastCompletedMarkersPath.empty() &&
                    std::filesystem::exists(mortalsc::PathFromUtf8(m_lastCompletedMarkersPath)))
                {
                    mortalsc::ui::MoveFileToRecycleBin(m_hwnd, mortalsc::Utf8ToWide(m_lastCompletedMarkersPath));
                }
                if (ok)
                {
                    m_lastCompletedMp4Path.clear();
                    m_lastCompletedMarkersPath.clear();
                    SwitchView(ActiveView::Studio);
                }
                else
                {
                    ShowWarningBanner(L"删除文件失败，文件可能正被其他程序占用。");
                }
            }
        };
        doConfirm();
    }

    // ==================== Lightweight Clip Trimming Actions ====================

    void MainWindow::SetClipStartFromPlayerButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        const double pos = std::round(GetCurrentPreviewPositionSeconds() * 10.0) / 10.0;
        m_clipStartSec = std::clamp(pos, 0.0, m_clipSourceDurationSec);
        m_suppressClipEvents = true;
        ClipStartSlider().Value(m_clipStartSec);
        m_suppressClipEvents = false;
        UpdateClipRangeUi();
    }

    void MainWindow::SetClipEndFromPlayerButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        const double pos = std::round(GetCurrentPreviewPositionSeconds() * 10.0) / 10.0;
        m_clipEndSec = std::clamp(pos, 0.0, m_clipSourceDurationSec);
        m_suppressClipEvents = true;
        ClipEndSlider().Value(m_clipEndSec);
        m_suppressClipEvents = false;
        UpdateClipRangeUi();
    }

    void MainWindow::ResetClipRangeButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        m_clipStartSec = 0.0;
        m_clipEndSec = m_clipSourceDurationSec;
        m_suppressClipEvents = true;
        ClipStartSlider().Value(m_clipStartSec);
        ClipEndSlider().Value(m_clipEndSec);
        m_suppressClipEvents = false;
        UpdateClipRangeUi();
    }

    void MainWindow::ClipStartMinusBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        m_clipStartSec = std::clamp(std::round((m_clipStartSec - 0.1) * 10.0) / 10.0, 0.0, m_clipSourceDurationSec);
        m_suppressClipEvents = true;
        ClipStartSlider().Value(m_clipStartSec);
        m_suppressClipEvents = false;
        UpdateClipRangeUi();
    }

    void MainWindow::ClipStartPlusBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        m_clipStartSec = std::clamp(std::round((m_clipStartSec + 0.1) * 10.0) / 10.0, 0.0, m_clipSourceDurationSec);
        m_suppressClipEvents = true;
        ClipStartSlider().Value(m_clipStartSec);
        m_suppressClipEvents = false;
        UpdateClipRangeUi();
    }

    void MainWindow::ClipEndMinusBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        m_clipEndSec = std::clamp(std::round((m_clipEndSec - 0.1) * 10.0) / 10.0, 0.0, m_clipSourceDurationSec);
        m_suppressClipEvents = true;
        ClipEndSlider().Value(m_clipEndSec);
        m_suppressClipEvents = false;
        UpdateClipRangeUi();
    }

    void MainWindow::ClipEndPlusBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        m_clipEndSec = std::clamp(std::round((m_clipEndSec + 0.1) * 10.0) / 10.0, 0.0, m_clipSourceDurationSec);
        m_suppressClipEvents = true;
        ClipEndSlider().Value(m_clipEndSec);
        m_suppressClipEvents = false;
        UpdateClipRangeUi();
    }

    void MainWindow::ClipStartSlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& args)
    {
        if (m_suppressClipEvents) return;
        m_clipStartSec = std::clamp(std::round(args.NewValue() * 10.0) / 10.0, 0.0, m_clipSourceDurationSec);
        UpdateClipRangeUi();
    }

    void MainWindow::ClipEndSlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& args)
    {
        if (m_suppressClipEvents) return;
        m_clipEndSec = std::clamp(std::round(args.NewValue() * 10.0) / 10.0, 0.0, m_clipSourceDurationSec);
        UpdateClipRangeUi();
    }

    void MainWindow::ExportClipButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress || m_lastCompletedMp4Path.empty()) return;

        const auto validation = mortalsc::ValidateAndNormalizeClipRange(
            m_clipStartSec, m_clipEndSec, m_clipSourceDurationSec);
        if (!validation.valid)
        {
            UpdateClipRangeUi();
            return;
        }

        const auto dirErr = mortalsc::CheckDirectoryWritable(m_config.exportDir);
        if (!dirErr.Ok())
        {
            ShowMessageDialogAsync(
                L"导出目录不可用",
                L"无法写入当前配置的导出目录：\n" + mortalsc::Utf8ToWide(m_config.exportDir) +
                L"\n\n请在「设置 -> 导出目录」中重新选择有写权限的文件夹。");
            return;
        }

        // Ensure any previously finished background export thread handle is cleanly joined
        if (m_clipExportThread.joinable())
        {
            m_clipExportThread.join();
        }

        const std::string outPath = mortalsc::BuildUniqueClipOutputPath(
            m_lastCompletedMp4Path, m_config.exportDir, validation.startSeconds, validation.endSeconds);

        mortalsc::ClipExportRequest req{};
        req.sourcePath = m_lastCompletedMp4Path;
        req.outputPath = outPath;
        req.startSeconds = validation.startSeconds;
        req.endSeconds = validation.endSeconds;

        m_clipExportInProgress = true;
        m_clipExportCancel.store(false);
        SetClipControlsEnabled(false);
        ExportClipButton().IsEnabled(false);
        ClipExportResultBanner().Visibility(Visibility::Collapsed);
        ClipExportProgressPanel().Visibility(Visibility::Visible);
        ClipExportProgressBar().Value(0.0);
        ClipExportPercentText().Text(L"0%");
        ClipExportStatusText().Text(L"正在导出片段...");
        CancelClipExportButton().IsEnabled(true);

        mortalsc::LogInfo("Starting clip export -> " + outPath +
                          " [" + std::to_string(req.startSeconds) + "s, " + std::to_string(req.endSeconds) + "s]");

        auto dq = DispatcherQueue();
        m_clipExportThread = std::thread([this, dq, req = std::move(req)]()
        {
            auto result = mortalsc::ExportClip(
                req,
                [this, dq](double p01)
                {
                    if (m_windowClosing.load()) return;
                    const double pct = std::clamp(p01 * 100.0, 0.0, 100.0);
                    dq.TryEnqueue([this, pct]()
                    {
                        if (m_windowClosing.load() || !m_clipExportInProgress) return;
                        ClipExportProgressBar().Value(pct);
                        ClipExportPercentText().Text(std::to_wstring(static_cast<int>(std::lround(pct))) + L"%");
                    });
                },
                &m_clipExportCancel);

            if (m_windowClosing.load())
            {
                return;
            }

            dq.TryEnqueue([this, result = std::move(result)]()
            {
                if (m_windowClosing.load()) return;

                m_clipExportInProgress = false;
                ClipExportProgressPanel().Visibility(Visibility::Collapsed);
                SetClipControlsEnabled(true);
                UpdateClipRangeUi();

                using winrt::Windows::UI::ColorHelper;
                const bool isDark = (m_config.theme == "dark") || (m_config.theme == "system" && IsSystemDarkTheme());

                if (result.success)
                {
                    m_lastClipExportedMp4Path = result.outputPath;
                    const std::wstring pathW = mortalsc::Utf8ToWide(result.outputPath);
                    const std::wstring durW = mortalsc::Utf8ToWide(
                        mortalsc::FormatClipTimestampDisplay(result.exportedDurationSeconds, true));

                    ClipExportResultBanner().Background(SolidColorBrush(
                        isDark ? ColorHelper::FromArgb(34, 16, 185, 129) : ColorHelper::FromArgb(29, 5, 150, 105)));
                    ClipExportResultBanner().BorderBrush(SolidColorBrush(
                        isDark ? ColorHelper::FromArgb(255, 16, 185, 129) : ColorHelper::FromArgb(255, 5, 150, 105)));
                    ClipExportResultIcon().Glyph(L"\uE73E");
                    ClipExportResultIcon().Foreground(SolidColorBrush(
                        isDark ? ColorHelper::FromArgb(255, 16, 185, 129) : ColorHelper::FromArgb(255, 5, 150, 105)));
                    ClipExportResultTitle().Text(L"片段导出成功（时长 " + durW + L" · " + FormatFileSize(result.fileSizeBytes) + L"）");
                    ClipExportResultPathText().Text(pathW);
                    ToolTipService::SetToolTip(ClipExportResultPathText(), box_value(pathW));
                    OpenClipExportedFolderButton().Visibility(Visibility::Visible);
                    ClipExportResultBanner().Visibility(Visibility::Visible);

                    mortalsc::LogInfo("Clip export succeeded: " + result.outputPath +
                                      " bytes=" + std::to_string(result.fileSizeBytes) +
                                      " encoder=" + result.encoderName);
                }
                else if (result.cancelled)
                {
                    ClipExportResultBanner().Background(SolidColorBrush(
                        isDark ? ColorHelper::FromArgb(36, 245, 158, 11) : ColorHelper::FromArgb(32, 245, 158, 11)));
                    ClipExportResultBanner().BorderBrush(SolidColorBrush(
                        isDark ? ColorHelper::FromArgb(102, 245, 158, 11) : ColorHelper::FromArgb(102, 217, 119, 6)));
                    ClipExportResultIcon().Glyph(L"\uE7BA");
                    ClipExportResultIcon().Foreground(SolidColorBrush(
                        isDark ? ColorHelper::FromArgb(255, 245, 158, 11) : ColorHelper::FromArgb(255, 217, 119, 6)));
                    ClipExportResultTitle().Text(L"已取消片段导出");
                    ClipExportResultPathText().Text(L"已自动清理未完成的临时文件，不会留下损坏视频。");
                    OpenClipExportedFolderButton().Visibility(Visibility::Collapsed);
                    ClipExportResultBanner().Visibility(Visibility::Visible);

                    mortalsc::LogInfo("Clip export cancelled by user.");
                }
                else
                {
                    mortalsc::LogError("Clip export failed: " + result.error.message);
                    ShowMessageDialogAsync(
                        L"片段导出失败",
                        L"无法完成片段裁剪导出：\n" + mortalsc::Utf8ToWide(result.error.message));
                }
            });
        });
    }

    void MainWindow::CancelClipExportButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_clipExportInProgress) return;
        m_clipExportCancel.store(true);
        CancelClipExportButton().IsEnabled(false);
        ClipExportStatusText().Text(L"正在取消并清理临时文件...");
    }

    void MainWindow::OpenClipExportedFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_lastClipExportedMp4Path.empty() &&
            std::filesystem::exists(mortalsc::PathFromUtf8(m_lastClipExportedMp4Path)))
        {
            mortalsc::ui::RevealFileInExplorer(mortalsc::Utf8ToWide(m_lastClipExportedMp4Path));
            return;
        }
        mortalsc::EnsureDirectoryExists(m_config.exportDir);
        mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(m_config.exportDir));
    }

    // ==================== Window / Tray Lifecycle ====================

    void MainWindow::ShowAndActivateMainWindow()
    {
        if (auto appWin = AppWindow())
        {
            appWin.Show();
        }
        if (m_hwnd)
        {
            if (IsIconic(m_hwnd))
            {
                ShowWindow(m_hwnd, SW_RESTORE);
            }
            SetForegroundWindow(m_hwnd);
        }
        Activate();
    }

    void MainWindow::HideMainWindowToTray()
    {
        if (auto appWin = AppWindow())
        {
            appWin.Hide();
        }
        if (!m_config.minimizeToTrayHintShown)
        {
            m_tray.ShowBalloonHint(L"MortalSC 已在后台运行", L"点击系统托盘图标可随时恢复窗口或右键退出程序。");
            m_config.minimizeToTrayHintShown = true;
            PersistConfig();
        }
    }

    void MainWindow::RequestApplicationExit()
    {
        if (m_countdownOverlay.IsActive())
        {
            m_countdownOverlay.Cancel();
        }
        if (m_regionOverlay.IsVisible())
        {
            m_regionOverlay.Cancel();
        }

        const auto st = m_recorder.GetState();
        if (st == mortalsc::RecorderState::Recording || st == mortalsc::RecorderState::Paused)
        {
            ShowAndActivateMainWindow();
            ConfirmExitWhileRecordingAsync();
            return;
        }

        m_allowTrueClose = true;
        Close();
    }

    IAsyncAction MainWindow::ConfirmExitWhileRecordingAsync()
    {
        ContentDialog dlg;
        dlg.XamlRoot(RootGrid().XamlRoot());
        dlg.RequestedTheme(RootGrid().RequestedTheme());
        dlg.Title(box_value(L"正在录制中"));
        dlg.Content(box_value(L"当前仍有录制任务在进行。退出将自动停止录制并安全封口保存已录制的 MP4 文件，确定退出吗？"));
        dlg.PrimaryButtonText(L"停止并退出");
        dlg.CloseButtonText(L"继续录制");
        dlg.DefaultButton(ContentDialogButton::Close);

        auto res = co_await dlg.ShowAsync();
        if (res == ContentDialogResult::Primary)
        {
            StopRecordingWorkflow(true);
        }
    }

    // ==================== Automation Smoke Modes ====================

    void MainWindow::StartSmokeTestMode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke.log";

        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "MORTALSC_WINDOW_CREATED hwnd=0x" << std::hex << reinterpret_cast<uintptr_t>(m_hwnd) << std::dec
                << " displays=" << m_displays.size()
                << " config_exists=" << (std::filesystem::exists(mortalsc::PathFromUtf8(mortalsc::GetConfigFilePathUtf8())) ? "true" : "false")
                << " smoke_mode=true\n";
        }

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(1400));
        m_smokeTimer.IsRepeating(false);
        m_smokeTimer.Tick([this, logPath](auto&&, auto&&)
        {
            std::ofstream log(logPath, std::ios::app);
            log << "MORTALSC_DISPATCHER_TICK_OK\n";
            log << "MORTALSC_CLOSING_CLEANLY\n";
            m_allowTrueClose = true;
            Close();
        });
        m_smokeTimer.Start();
    }

    void MainWindow::StartSmokeRecordMode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_record.log";

        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_RECORD_START displays=" << m_displays.size()
                << " config=" << mortalsc::GetConfigFilePathUtf8()
                << " recording_dir=" << m_config.recordingDir << "\n";
        }

        // Wait 600ms for UI layout, then start a 3s full-screen recording + marker at 1.5s + stop & verify
        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(600));
        m_smokeTimer.IsRepeating(false);
        m_smokeTimer.Tick([this, logPath](auto&&, auto&&)
        {
            m_captureMode = mortalsc::CaptureMode::Screen;
            BeginRecordingWorkflow();

            m_smokeMarkTimer = DispatcherQueue().CreateTimer();
            m_smokeMarkTimer.Interval(std::chrono::milliseconds(1500));
            m_smokeMarkTimer.IsRepeating(false);
            m_smokeMarkTimer.Tick([this, logPath](auto&&, auto&&)
            {
                AddTimelineMarker();
                std::ofstream log(logPath, std::ios::app);
                log << "SMOKE_MARKER_ADDED count=" << m_markers.Count()
                    << " floating_bar_visible=" << (m_floatingBar.IsVisible() ? "true" : "false") << "\n";
            });
            m_smokeMarkTimer.Start();

            m_smokeStopTimer = DispatcherQueue().CreateTimer();
            m_smokeStopTimer.Interval(std::chrono::milliseconds(3200));
            m_smokeStopTimer.IsRepeating(false);
            m_smokeStopTimer.Tick([this, logPath](auto&&, auto&&)
            {
                StopRecordingWorkflow(false);

                m_smokeExitTimer = DispatcherQueue().CreateTimer();
                m_smokeExitTimer.Interval(std::chrono::milliseconds(1800));
                m_smokeExitTimer.IsRepeating(false);
                m_smokeExitTimer.Tick([this, logPath](auto&&, auto&&)
                {
                    std::ofstream log(logPath, std::ios::app);
                    log << "SMOKE_RECORD_OUTPUT=" << m_lastCompletedMp4Path << "\n";
                    log << "SMOKE_RECORD_MARKERS=" << m_lastCompletedMarkersPath << "\n";
                    log << "SMOKE_COMPLETE_MARKERS=" << m_completedMarkers.size() << "\n";
                    log << "SMOKE_RECORD_DONE\n";
                    m_allowTrueClose = true;
                    Close();
                });
                m_smokeExitTimer.Start();
            });
            m_smokeStopTimer.Start();
        });
        m_smokeTimer.Start();
    }
}
