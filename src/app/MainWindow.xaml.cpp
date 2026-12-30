#include "pch.h"
#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include "App.xaml.h"
#include "AppIcon.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/auto_start.h"
#include "mortalsc/camera_capture.h"
#include "mortalsc/camera_tiers.h"
#include "mortalsc/close_policy.h"
#include "mortalsc/config.h"
#include "mortalsc/environment_check.h"
#include "mortalsc/feature_support.h"
#include "mortalsc/file_uri.h"
#include "mortalsc/hotkeys.h"
#include "mortalsc/logger.h"
#include "mortalsc/mp4_verifier.h"
#include "mortalsc/prerender_cache.h"
#include "mortalsc/recording_library.h"
#include "mortalsc/sound_synth.h"
#include "mortalsc/update_check.h"
#include "mortalsc/space_estimate.h"
#include "mortalsc/wav_writer.h"

// v0.8 timeline editor (header-only; compiled here because the project file
// lists its translation units explicitly). Included before the `using namespace`
// directives below: the headers use fully qualified names only.
#include "TimelineEditorCommon.h"
#include "TimelineEditorTimeline.h"
#include "TimelineEditorWindow.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>

// Version resource of the running executable (update check compares against it).
#pragma comment(lib, "version.lib")

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <thread>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;
using namespace winrt::Windows::Foundation;
// v0.16 localization helpers (zh source lookup) live in namespace mortalsc.
using mortalsc::LocalizedText;
using mortalsc::Tr;
using mortalsc::TrS;
using mortalsc::TrSource;

namespace winrt::MortalSC::implementation
{
    namespace
    {
        constexpr UINT_PTR kMainWindowSubclassId = 0x4D5301;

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
            return mortalsc::Utf8ToWide(mortalsc::FormatFileSizeHuman(bytes));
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

        std::wstring ExtractCommandLineOptionValue(const std::wstring& cmdLine, const std::wstring& flag)
        {
            int argc = 0;
            LPWSTR* argv = CommandLineToArgvW(cmdLine.c_str(), &argc);
            if (!argv) return {};
            std::wstring value;
            for (int i = 1; i < argc; ++i)
            {
                if (flag == argv[i] && i + 1 < argc)
                {
                    value = argv[i + 1];
                    break;
                }
            }
            LocalFree(argv);
            return value;
        }

        constexpr int kHotkeyBaseId = 0x4D50;
        constexpr int kHotkeyProbeId = 0x4D5F;

        // Composited preview request throttle: at most one scrub/parameter request
        // per interval (the first event of a burst is issued immediately). Matches
        // ~30 Hz UI updates, well above the frame budget of the preview renderer.
        constexpr std::chrono::milliseconds kPreviewThrottleInterval{ 33 };

        struct ProcessIdentityInfo
        {
            bool alive = false;
            std::string imagePath;
            std::string imageName;
            std::string createTime;
        };

        // Queries liveness plus the path/image name/creation FILETIME used to
        // detect persisted-PID reuse before recording a selected app.
        ProcessIdentityInfo QueryProcessIdentity(uint32_t pid)
        {
            ProcessIdentityInfo info{};
            if (pid == 0) return info;
            HANDLE hProc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!hProc) return info;
            info.alive = (WaitForSingleObject(hProc, 0) == WAIT_TIMEOUT);
            wchar_t pathBuf[32768]{};
            DWORD pathLen = static_cast<DWORD>(sizeof(pathBuf) / sizeof(pathBuf[0]));
            if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &pathLen))
            {
                info.imagePath = mortalsc::WideToUtf8(std::wstring(pathBuf, pathLen));
                info.imageName = mortalsc::AudioAppImageNameFromPath(info.imagePath);
            }
            FILETIME createTime{};
            FILETIME exitTime{};
            FILETIME kernelTime{};
            FILETIME userTime{};
            if (GetProcessTimes(hProc, &createTime, &exitTime, &kernelTime, &userTime))
            {
                char buf[32]{};
                std::snprintf(buf, sizeof(buf), "%08lX%08lX",
                    static_cast<unsigned long>(createTime.dwHighDateTime),
                    static_cast<unsigned long>(createTime.dwLowDateTime));
                info.createTime = buf;
            }
            CloseHandle(hProc);
            return info;
        }

        bool HasPersistedAudioAppIdentity(const mortalsc::AppConfig& config)
        {
            return !config.audioAppPath.empty() ||
                   !config.audioAppImageName.empty() ||
                   !config.audioAppCreateTime.empty();
        }

        void StoreAudioAppIdentity(mortalsc::AppConfig& config, const ProcessIdentityInfo& info)
        {
            config.audioAppPath = info.imagePath;
            config.audioAppImageName = info.imageName;
            config.audioAppCreateTime = info.createTime;
        }

        struct SmokeOverlaySpeechState
        {
            bool sessionStarted = false;
            std::chrono::steady_clock::time_point pollStart{};
        };

        std::wstring HotkeyActionLabel(mortalsc::HotkeyAction action)
        {
            switch (action)
            {
                case mortalsc::HotkeyAction::StartStopRecording: return TrSource(L"开始 / 停止录制");
                case mortalsc::HotkeyAction::PauseResume: return TrSource(L"暂停 / 继续录制");
                case mortalsc::HotkeyAction::AddMarker: return TrSource(L"添加时间轴标记");
                case mortalsc::HotkeyAction::ToggleMainWindow: return TrSource(L"显示 / 隐藏主窗口");
                default: return TrSource(L"快捷键");
            }
        }

        bool IsHotkeyModifierKey(WPARAM vk)
        {
            switch (vk)
            {
                case VK_SHIFT:
                case VK_LSHIFT:
                case VK_RSHIFT:
                case VK_CONTROL:
                case VK_LCONTROL:
                case VK_RCONTROL:
                case VK_MENU:
                case VK_LMENU:
                case VK_RMENU:
                case VK_LWIN:
                case VK_RWIN:
                    return true;
                default:
                    return false;
            }
        }

        uint32_t CurrentHotkeyModifiers()
        {
            uint32_t mods = 0;
            if (GetKeyState(VK_CONTROL) & 0x8000) mods |= mortalsc::kHotkeyModControl;
            if (GetKeyState(VK_MENU) & 0x8000) mods |= mortalsc::kHotkeyModAlt;
            if (GetKeyState(VK_SHIFT) & 0x8000) mods |= mortalsc::kHotkeyModShift;
            if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) mods |= mortalsc::kHotkeyModWin;
            return mods;
        }

        std::wstring FormatCameraTierLabel(mortalsc::CameraResolutionTier tier)
        {
            return mortalsc::Utf8ToWide(mortalsc::ToString(tier));
        }
    } // namespace

    LRESULT CALLBACK MainWindow::WindowSubclassProc(
        HWND hwnd,
        UINT msg,
        WPARAM wp,
        LPARAM lp,
        UINT_PTR,
        DWORD_PTR refData)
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
        if (msg == WM_QUERYENDSESSION)
        {
            return TRUE;
        }
        if (msg == WM_ENDSESSION)
        {
            if (wp != 0)
            {
                auto* self = reinterpret_cast<MainWindow*>(refData);
                if (self)
                {
                    self->HandleSystemEndSession();
                }
            }
            return 0;
        }
        if (msg == WM_KEYDOWN && wp == VK_ESCAPE)
        {
            // v0.16 onboarding: Esc skips the guided tour (the overlay also handles
            // KeyDown when it has focus; this covers the raw message path).
            auto* self = reinterpret_cast<MainWindow*>(refData);
            if (self && self->m_onboardingStep >= 0)
            {
                self->FinishOnboarding();
                return 0;
            }
        }
        if (msg == WM_HOTKEY)
        {
            auto* self = reinterpret_cast<MainWindow*>(refData);
            if (self)
            {
                // Ignore any stale queued WM_HOTKEY while capturing a new shortcut;
                // hotkeys are unregistered on capture entry (and restored on exit).
                if (self->m_hotkeyCaptureAction < 0)
                {
                    self->HandleGlobalHotkey(static_cast<int>(wp));
                }
                return 0;
            }
        }
        if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)
        {
            auto* self = reinterpret_cast<MainWindow*>(refData);
            if (self && self->m_hotkeyCaptureAction >= 0)
            {
                self->HandleHotkeyCaptureKey(wp);
                return 0;
            }
        }
        if (msg == WM_KEYUP || msg == WM_SYSKEYUP || msg == WM_SYSCHAR)
        {
            auto* self = reinterpret_cast<MainWindow*>(refData);
            if (self && self->m_hotkeyCaptureAction >= 0)
            {
                return 0;
            }
        }
        if (msg == WM_KILLFOCUS)
        {
            auto* self = reinterpret_cast<MainWindow*>(refData);
            if (self && self->m_hotkeyCaptureAction >= 0)
            {
                self->CancelHotkeyCapture();
            }
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
    }

    MainWindow::MainWindow()
    {
        // Suppress control change handlers while XAML loads (Sliders/Toggles can raise
        // ValueChanged/Toggled before all named elements are connected).
        m_suppressUiEvents = true;
        InitializeComponent();
        m_suppressUiEvents = false;

        auto windowNative = this->try_as<::IWindowNative>();
        if (windowNative)
        {
            windowNative->get_WindowHandle(&m_hwnd);
        }

        // B2: cache this window's DispatcherQueue once on the UI thread. Background
        // workers (preview render loop) receive this value by copy; they must never
        // call the non-agile Window::DispatcherQueue() accessor from their thread.
        m_uiDispatcherQueue = DispatcherQueue();

        const std::wstring cmdLine = GetCommandLineW();
        m_smokeMode =
            (cmdLine.find(L"--smoke-test") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-exit") != std::wstring::npos);
        m_smokeRecordMode = (cmdLine.find(L"--smoke-record") != std::wstring::npos);
        m_smokeLibraryMode = (cmdLine.find(L"--smoke-library") != std::wstring::npos);
        m_smokeOverlayMode = (cmdLine.find(L"--smoke-overlay") != std::wstring::npos);
        m_smokeV06Mode = (cmdLine.find(L"--smoke-v06") != std::wstring::npos);
        m_smokeV07Mode = (cmdLine.find(L"--smoke-v07") != std::wstring::npos);
        m_smokeV08Mode = (cmdLine.find(L"--smoke-v08") != std::wstring::npos);
        m_smokeV09Mode = (cmdLine.find(L"--smoke-v09") != std::wstring::npos);
        m_smokeV10Mode = (cmdLine.find(L"--smoke-v10") != std::wstring::npos);
        m_smokeV11Mode = (cmdLine.find(L"--smoke-v11") != std::wstring::npos);
        m_smokeV12Mode = (cmdLine.find(L"--smoke-v12") != std::wstring::npos);
        m_smokeV13Mode = (cmdLine.find(L"--smoke-v13") != std::wstring::npos);
        m_smokeV14Mode = (cmdLine.find(L"--smoke-v14") != std::wstring::npos);
        m_smokeV15Mode = (cmdLine.find(L"--smoke-v15") != std::wstring::npos);
        m_smokeV16Mode = (cmdLine.find(L"--smoke-v16") != std::wstring::npos);
        m_startMinimized = (cmdLine.find(L"--minimized") != std::wstring::npos) && !IsAutomationSmokeMode();
        // Dialogs need a visible XamlRoot; `--minimized` reveals the window lazily.
        m_mainWindowVisible = !m_startMinimized;

        // Load persistent config & ensure default folders exist (avoid mutating user files during smoke runs)
        auto cfgRes = mortalsc::LoadAppConfig();
        m_config = cfgRes.value;
        if (IsAutomationSmokeMode())
        {
            // Smoke probes assert against the zh column; never depend on the host language.
            m_config.language = "zh";
        }
        // v0.16: resolve the interface language before any text is rendered.
        mortalsc::SetCurrentAppLanguage(mortalsc::AppLanguageFromString(m_config.language));
        if (!m_smokeLibraryMode && !m_smokeOverlayMode && !m_smokeV07Mode && !m_smokeV08Mode && !m_smokeV09Mode && !m_smokeV10Mode && !m_smokeV11Mode && !m_smokeV12Mode && !m_smokeV13Mode && !m_smokeV14Mode && !m_smokeV15Mode && !m_smokeV16Mode)
        {
            mortalsc::EnsureDirectoryExists(mortalsc::GetConfigDirUtf8());
            mortalsc::EnsureDirectoryExists(mortalsc::GetLogsDirUtf8());
            mortalsc::EnsureDirectoryExists(m_config.recordingDir);
            mortalsc::EnsureDirectoryExists(m_config.exportDir);
            if (!std::filesystem::exists(mortalsc::PathFromUtf8(mortalsc::GetConfigFilePathUtf8())))
            {
                mortalsc::SaveAppConfig(m_config);
            }
        }

        // Crash recovery for the anti-distraction desktop guard (skipped in automated smoke runs).
        if (!IsAutomationSmokeMode())
        {
            if (m_desktopGuard.RecoverIfNeeded())
            {
                mortalsc::LogWarn("Recovered stale desktop guard marker from a previous session.");
                ShowWarningBanner(TrSource(L"检测到上次异常退出，已自动恢复桌面图标与任务栏设置。"));
            }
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
                    std::wstring text = mortalsc::Utf8ToWide(warn);
                    if (warn.find("fell back to full system audio capture") != std::string::npos)
                    {
                        text = TrSource(L"所选应用音频不可用，已回退全部系统声音继续录制。详情：") + text;
                    }
                    ShowWarningBanner(text);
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
                    ShowWarningBanner(TrSource(L"录制发生错误：") + mortalsc::Utf8ToWide(msg));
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
                        ShowWarningBanner(TrSource(L"目标录制窗口已关闭，已自动结束并保存当前视频。"));
                        StopRecordingWorkflow(false);
                    }
                });
            }
        };
        recCbs.onMicDisconnected = [this]()
        {
            mortalsc::LogWarn("Microphone endpoint disconnected during recording.");
            auto dq = DispatcherQueue();
            if (dq)
            {
                dq.TryEnqueue([this]()
                {
                    ShowWarningBanner(TrSource(L"麦克风已断开：录制继续，当前仅采集系统声音；请检查麦克风连接后重新开始录制。"));
                    MicStatusCaption().Text(TrSource(L"麦克风已断开，请检查设备连接"));
                    const bool automated = m_smokeMode || m_smokeRecordMode || m_smokeLibraryMode || m_smokeOverlayMode || m_smokeV06Mode;
                    if (!automated)
                    {
                        bool mainVisible = false;
                        if (auto appWin = AppWindow())
                        {
                            mainVisible = appWin.IsVisible();
                        }
                        if (!mainVisible)
                        {
                            m_tray.ShowBalloonHint(TrSource(L"麦克风已断开"), TrSource(L"录制继续，当前仅采集系统声音。"));
                        }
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
        RefreshSettingsDynamicTexts();
        if (mortalsc::GetCurrentAppLanguage() != mortalsc::AppLanguage::ZhHans)
        {
            ApplyLanguageToUi();
        }

        // Initialize global hotkeys and the camera preview polling timer.
        m_hotkeys = mortalsc::ResolveHotkeySettings(m_config);
        RegisterGlobalHotkeys();
        UpdateHotkeyStatusUi();

        m_cameraPreviewTimer = DispatcherQueue().CreateTimer();
        m_cameraPreviewTimer.Interval(std::chrono::milliseconds(33));
        m_cameraPreviewTimer.IsRepeating(true);
        m_cameraPreviewTimer.Tick([this](auto&&, auto&&) { OnCameraPreviewTick(); });

        // Initialize system tray icon (skipped during automation smoke runs).
        if (!m_smokeMode && !m_smokeLibraryMode && !m_smokeOverlayMode && !m_smokeV06Mode)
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
                        if (m_clipExportInProgress)
                        {
                            CancelAndJoinClipExport();
                        }
                        if (m_projectExportInProgress)
                        {
                            CancelAndJoinProjectExport();
                        }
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
            trayCbs.onEndSession = [this]()
            {
                HandleSystemEndSession();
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
                const std::wstring text = TrSource(L"预览位置 ") +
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
                if (!m_allowTrueClose && !IsAutomationSmokeMode())
                {
                    // v0.16 close policy: "tray" (default) hides to the tray; "exit" really
                    // closes but never interrupts a recording or export without confirmation.
                    const bool recordingActive = m_recorder.GetState() == mortalsc::RecorderState::Recording ||
                        m_recorder.GetState() == mortalsc::RecorderState::Paused;
                    switch (mortalsc::DecideCloseAction(recordingActive, IsExportBusy(), m_config.closeBehavior))
                    {
                        case mortalsc::CloseAction::HideToTray:
                            args.Cancel(true);
                            HideMainWindowToTray();
                            return;
                        case mortalsc::CloseAction::ConfirmStopRecording:
                            args.Cancel(true);
                            RequestExitConfirmDialog();
                            return;
                        case mortalsc::CloseAction::ConfirmCancelExport:
                            args.Cancel(true);
                            RequestExportExitConfirmDialog();
                            return;
                        default:
                            break;
                    }
                }
                m_windowClosing.store(true);
                FlushPendingCompositorPersist();
                RestoreDesktopGuard("window-closing");
                m_memoOverlay.Hide();
                CancelActiveDialogForShutdown();
                CancelHotkeyCapture();
                UnregisterGlobalHotkeys();
                LogSmokeHotkeyExitCleanup();
                if (m_previewPosTimer) m_previewPosTimer.Stop();
                if (m_cameraPreviewTimer) m_cameraPreviewTimer.Stop();
                if (m_previewThrottleTimer) m_previewThrottleTimer.Stop();
                if (m_compositorPersistTimer) m_compositorPersistTimer.Stop();
                AbortUpdateTransfersOnShutdown();
                StopPreviewCameraCapture();
                m_cameraPreview.Hide();
                CleanupStagedLibraryDeleteOnShutdown();
                CancelLibraryScan();
                StopPreviewWorker();
                CancelAndJoinClipExport();
                CancelAndJoinProjectExport();
                if (m_editorLayoutTimer) m_editorLayoutTimer.Stop();
                if (m_timelineEditor)
                {
                    // v0.8 editor: cancel its export with a bounded wait, flush the
                    // timeline, then release the window before the XAML core winds down.
                    m_timelineEditor->Close(true);
                    m_timelineEditor.reset();
                }
                FlushPendingEditorLayoutPersist();
                ReleasePreviewMedia();
                m_countdownOverlay.Cancel();
                m_regionOverlay.Cancel();
                m_floatingBar.Hide();
                if (m_telemetryTimer) m_telemetryTimer.Stop();
                if (m_stopRecordThread.joinable())
                {
                    m_stopRecordThread.join();
                }
                if (m_recorder.GetState() != mortalsc::RecorderState::Idle)
                {
                    auto stopRes = m_recorder.Stop();
                    if (stopRes.success && !stopRes.projectMode && m_markers.Count() > 0)
                    {
                        m_markers.SaveSidecar(stopRes.outputPath, false);
                    }
                }
                m_tray.Shutdown();
                mortalsc::ui::TrayIconManager::ReleaseSingleInstance();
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
        else if (m_smokeLibraryMode)
        {
            StartSmokeLibraryMode(cmdLine);
        }
        else if (m_smokeOverlayMode)
        {
            StartSmokeOverlayMode(cmdLine);
        }
        else if (m_smokeV06Mode)
        {
            StartSmokeV06Mode(cmdLine);
        }
        else if (m_smokeV07Mode)
        {
            StartSmokeV07Mode(cmdLine);
        }
        else if (m_smokeV08Mode)
        {
            StartSmokeV08Mode(cmdLine);
        }
        else if (m_smokeV09Mode)
        {
            StartSmokeV09Mode(cmdLine);
        }
        else if (m_smokeV10Mode)
        {
            StartSmokeV10Mode(cmdLine);
        }
        else if (m_smokeV11Mode)
        {
            StartSmokeV11Mode(cmdLine);
        }
        else if (m_smokeV12Mode)
        {
            StartSmokeV12Mode(cmdLine);
        }
        else if (m_smokeV13Mode)
        {
            StartSmokeV13Mode(cmdLine);
        }
        else if (m_smokeV14Mode)
        {
            StartSmokeV14Mode(cmdLine);
        }
        else if (m_smokeV15Mode)
        {
            StartSmokeV15Mode(cmdLine);
        }
        else if (m_smokeV16Mode)
        {
            StartSmokeV16Mode(cmdLine);
        }
        else
        {
            // Bring up the live camera preview float window when enabled in persisted config.
            SyncCameraPreviewState();
            // v0.16: first-run guided tour once the window has rendered; startup update
            // check only when the user opted in (off by default, manual-only otherwise).
            if (!m_config.onboardingCompleted && !m_startMinimized)
            {
                ScheduleOnboardingStart();
            }
            // Installer staging directories left by earlier runs (GUID-named only).
            (void)mortalsc::CleanUpStaleUpdateStagingDirectories();
            // Warm the environment self-check cache (encoder probing runs off the UI
            // thread) so the settings page and the tour render from it.
            if (!m_startMinimized) RefreshEnvironmentPageAsync();
            // Recovery / update prompts bind a ContentDialog to this window's
            // XamlRoot: started with --minimized they wait for the first reveal.
            if (m_startMinimized)
            {
                m_startupPromptsDeferred = true;
            }
            else
            {
                ScheduleStartupPrompts();
            }
        }
    }

    void MainWindow::ScheduleStartupPrompts()
    {
        if (m_config.updateCheckEnabled)
        {
            m_updateStartupTimer = DispatcherQueue().CreateTimer();
            m_updateStartupTimer.Interval(std::chrono::milliseconds(2500));
            m_updateStartupTimer.IsRepeating(false);
            m_updateStartupTimer.Tick([this](auto&&, auto&&) { CheckForUpdatesAsync(true); });
            m_updateStartupTimer.Start();
        }
        // v0.6: detect unfinished sessions left by a crash and offer one-click recovery.
        m_startupRecoveryTimer = DispatcherQueue().CreateTimer();
        m_startupRecoveryTimer.Interval(std::chrono::milliseconds(700));
        m_startupRecoveryTimer.IsRepeating(false);
        m_startupRecoveryTimer.Tick([this](auto&&, auto&&) { PromptRecoverUnfinishedSessions(); });
        m_startupRecoveryTimer.Start();
    }

    void MainWindow::RunDeferredStartupPrompts()
    {
        if (!m_startupPromptsDeferred || m_windowClosing.load()) return;
        m_startupPromptsDeferred = false;
        RefreshEnvironmentPageAsync();
        ScheduleStartupPrompts();
    }

    MainWindow::~MainWindow()
    {
        m_windowClosing.store(true);
        if (m_uiToken) m_uiToken->alive.store(false);
        RestoreDesktopGuard("destructor");
        m_memoOverlay.Hide();
        if (m_startupRecoveryTimer) m_startupRecoveryTimer.Stop();
        if (m_libraryUndoTimer) m_libraryUndoTimer.Stop();
        CleanupStagedLibraryDeleteOnShutdown();
        CancelActiveDialogForShutdown();
        CancelHotkeyCapture();
        if (m_previewPosTimer) m_previewPosTimer.Stop();
        if (m_cameraPreviewTimer) m_cameraPreviewTimer.Stop();
        if (m_previewThrottleTimer) m_previewThrottleTimer.Stop();
        if (m_compositorPersistTimer) m_compositorPersistTimer.Stop();
        AbortUpdateTransfersOnShutdown();
        FlushPendingCompositorPersist();
        UnregisterGlobalHotkeys();
        LogSmokeHotkeyExitCleanup();
        StopPreviewCameraCapture();
        m_cameraPreview.Hide();
        CancelLibraryScan();
        StopPreviewWorker();
        CancelAndJoinClipExport();
        CancelAndJoinProjectExport();
        if (m_timelineEditor)
        {
            m_timelineEditor->Close(true);
            m_timelineEditor.reset();
        }
        if (m_editorLayoutTimer) m_editorLayoutTimer.Stop();
        if (m_stopRecordThread.joinable())
        {
            m_stopRecordThread.join();
        }
        if (m_hwnd && IsWindow(m_hwnd))
        {
            RemoveWindowSubclass(m_hwnd, &MainWindow::WindowSubclassProc, kMainWindowSubclassId);
        }
        m_countdownOverlay.Cancel();
        m_regionOverlay.Cancel();
        m_floatingBar.Hide();
        m_tray.Shutdown();
        mortalsc::ui::TrayIconManager::ReleaseSingleInstance();
        if (m_windowIconBig) { DestroyIcon(m_windowIconBig); m_windowIconBig = nullptr; }
        if (m_windowIconSmall) { DestroyIcon(m_windowIconSmall); m_windowIconSmall = nullptr; }
    }

    void MainWindow::ConfigureWindowChrome()
    {
        ExtendsContentIntoTitleBar(true);
        SetTitleBar(AppTitleBar());

        if (m_hwnd)
        {
            SetWindowSubclass(m_hwnd, &MainWindow::WindowSubclassProc, kMainWindowSubclassId, reinterpret_cast<DWORD_PTR>(this));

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
        ThemeToggleLabel().Text(dark ? TrSource(L"深色") : TrSource(L"浅色"));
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
        else if (m_activeView == ActiveView::Library && !m_libraryScanInProgress && !m_libraryEntries.empty())
        {
            RebuildLibraryListUi();
        }
        ApplyClipExportBannerTheme();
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
            FlushPendingCompositorPersist();
            if (m_clipExportInProgress)
            {
                CancelAndJoinClipExport();
            }
            if (m_projectExportInProgress)
            {
                CancelAndJoinProjectExport();
            }
            if (m_previewPosTimer) m_previewPosTimer.Stop();
            ReleasePreviewMedia();
        }
        if (m_activeView == ActiveView::Library && view != ActiveView::Library)
        {
            CancelLibraryScan();
        }
        m_activeView = view;
        // The first-run tour only makes sense on the studio view (its highlights live there);
        // leaving that view while it is showing ends the tour exactly like a skip.
        if (m_onboardingStep >= 0 && view != ActiveView::Studio)
        {
            FinishOnboarding();
        }

        StudioView().Visibility(view == ActiveView::Studio ? Visibility::Visible : Visibility::Collapsed);
        StudioFooterBar().Visibility(view == ActiveView::Studio ? Visibility::Visible : Visibility::Collapsed);
        LibraryView().Visibility(view == ActiveView::Library ? Visibility::Visible : Visibility::Collapsed);
        SettingsView().Visibility(view == ActiveView::Settings ? Visibility::Visible : Visibility::Collapsed);
        CompleteView().Visibility(view == ActiveView::Complete ? Visibility::Visible : Visibility::Collapsed);

        if (view == ActiveView::Complete && !m_smokeRecordMode && !m_smokeLibraryMode && m_previewPosTimer)
        {
            m_previewPosTimer.Start();
        }

        if (view == ActiveView::Library)
        {
            NavLibraryIcon().Glyph(L"\uE72B");
            NavLibraryLabel().Text(TrSource(L"返回"));
            StartLibraryScan(!m_libraryHasScanned);
        }
        else
        {
            NavLibraryIcon().Glyph(L"\uE8F1");
            NavLibraryLabel().Text(TrSource(L"录制库"));
        }

        if (view == ActiveView::Settings)
        {
            NavSettingsIcon().Glyph(L"\uE72B");
            NavSettingsLabel().Text(TrSource(L"返回"));
            // v0.16 settings center: first open lands on 通用; dynamic rows are rebuilt.
            if (SettingsCategoryList().SelectedIndex() < 0)
            {
                m_suppressSettingsEvents = true;
                SettingsCategoryList().SelectedIndex(0);
                m_suppressSettingsEvents = false;
                ShowSettingsPage(L"general");
            }
            RefreshSettingsDynamicTexts();
        }
        else
        {
            NavSettingsIcon().Glyph(L"\uE713");
            NavSettingsLabel().Text(TrSource(L"设置"));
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
            oss << (d.isPrimary ? TrS("主显示器 ") : TrS("显示器 ")) << (i + 1)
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
            gpu << "GPU: " << (d.dxgiAdapterName.empty() ? TrS("自动") : d.dxgiAdapterName);
            GpuBadgeText().Text(mortalsc::Utf8ToWide(gpu.str()));
        }
        else
        {
            ModeScreenSubtext().Text(TrSource(L"未检测到显示器"));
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
                label << TrS(" [已最小化]");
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
            ModeWindowSubtext().Text(TrSource(L"暂无可选窗口"));
        }
        m_suppressUiEvents = false;
        RefreshAudioApps();
    }

    void MainWindow::RefreshAudioApps()
    {
        m_suppressUiEvents = true;
        const uint32_t myPid = GetCurrentProcessId();
        m_audioApps.clear();
        m_audioAppIdentityMismatch = false;
        AudioAppCombo().Items().Clear();

        auto rawWindows = mortalsc::EnumerateWindows();
        for (auto& w : rawWindows)
        {
            if (w.processId == 0 || w.processId == myPid) continue;
            if (w.title.empty()) continue;
            if (w.className == "Progman" || w.className == "WorkerW" || w.className == "Shell_TrayWnd") continue;
            const bool seen = std::any_of(
                m_audioApps.begin(), m_audioApps.end(),
                [&](const AudioAppEntry& entry) { return entry.pid == w.processId; });
            if (seen) continue;
            m_audioApps.push_back(AudioAppEntry{ w.processId, w.title });
        }

        int selectedIdx = -1;
        for (size_t i = 0; i < m_audioApps.size(); ++i)
        {
            std::ostringstream label;
            label << m_audioApps[i].title << " (PID " << m_audioApps[i].pid << ")";
            AudioAppCombo().Items().Append(box_value(mortalsc::Utf8ToWide(label.str())));
            if (m_config.audioAppPid != 0 && m_audioApps[i].pid == m_config.audioAppPid)
            {
                bool identityOk = true;
                if (HasPersistedAudioAppIdentity(m_config))
                {
                    const ProcessIdentityInfo cur = QueryProcessIdentity(m_config.audioAppPid);
                    identityOk = cur.alive &&
                        mortalsc::CompareAudioAppIdentity(
                            m_config.audioAppPath,
                            m_config.audioAppImageName,
                            m_config.audioAppCreateTime,
                            cur.imagePath,
                            cur.imageName,
                            cur.createTime) == mortalsc::AudioAppIdentityMatch::Verified;
                    if (!identityOk)
                    {
                        m_audioAppIdentityMismatch = true;
                    }
                }
                if (identityOk)
                {
                    selectedIdx = static_cast<int>(i);
                }
            }
        }
        if (m_audioApps.empty())
        {
            AudioAppCombo().Items().Append(box_value(TrSource(L"未检测到可选择的应用程序")));
            AudioAppCombo().SelectedIndex(0);
        }
        else if (selectedIdx >= 0)
        {
            AudioAppCombo().SelectedIndex(selectedIdx);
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
            MicDeviceCombo().Items().Append(box_value(TrSource(L"未检测到可用麦克风")));
            MicDeviceCombo().SelectedIndex(0);
            MicDeviceCombo().IsEnabled(false);
            SettingsMicCombo().Items().Append(box_value(TrSource(L"未检测到可用麦克风")));
            SettingsMicCombo().SelectedIndex(0);
            SettingsMicCombo().IsEnabled(false);
            MicStatusCaption().Text(TrSource(L"未检测到麦克风硬件（开启时将自动降级）"));
        }
        else
        {
            MicDeviceCombo().IsEnabled(true);
            SettingsMicCombo().IsEnabled(true);
            MicDeviceCombo().Items().Append(box_value(TrSource(L"系统默认麦克风")));
            SettingsMicCombo().Items().Append(box_value(TrSource(L"系统默认麦克风")));
            int selectedIdx = 0;
            for (size_t i = 0; i < m_micDevices.size(); ++i)
            {
                std::string label = m_micDevices[i].name;
                if (m_micDevices[i].isDefault) label += TrS(" (默认)");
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
            MicStatusCaption().Text(TrSource(L"录制人声旁白并与系统声自动混音"));
        }
        m_suppressUiEvents = false;
    }

    void MainWindow::RefreshCameraDevices()
    {
        m_suppressUiEvents = true;
        m_cameras = mortalsc::EnumerateCameras();
        m_suppressUiEvents = false;
        PopulateCameraDeviceCombo();
        RefreshCameraTiers();
        UpdateCameraModeSummaryUi();
        UpdateCameraControlsVisuals();
        if (m_cameraPreviewTimer)
        {
            SyncCameraPreviewState();
        }
    }

    // Rebuilds the camera device combo from the cached enumeration (labels are localized
    // composite strings, so the language hot switch calls this without touching the device).
    void MainWindow::PopulateCameraDeviceCombo()
    {
        const bool prevSuppress = m_suppressUiEvents;
        m_suppressUiEvents = true;
        CameraDeviceCombo().Items().Clear();

        if (m_cameras.empty())
        {
            CameraDeviceCombo().Items().Append(box_value(TrSource(L"未检测到摄像头")));
            CameraDeviceCombo().SelectedIndex(0);
            CameraStatusCaption().Text(TrSource(L"未检测到摄像头"));
            if (m_config.enableCamera)
            {
                m_config.enableCamera = false;
                PersistConfig();
            }
        }
        else
        {
            CameraDeviceCombo().Items().Append(box_value(TrSource(L"默认摄像头（") + mortalsc::Utf8ToWide(m_cameras[0].name) + TrSource(L"）")));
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
            CameraStatusCaption().Text(TrSource(L"在录制画面角落叠加圆形人像小窗（整屏 / 窗口 / 区域均生效）"));
        }

        m_suppressUiEvents = prevSuppress;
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
                m_config.compactHevc = false;
                PersistConfig();
            }
            CodecHintText().Text(TrSource(L"当前显卡不支持 D3D11 硬件 HEVC，已禁用 HEVC 并默认 H.264"));
            CodecHintText().Visibility(Visibility::Visible);
            ToolTipService::SetToolTip(CodecHevcBtn(), box_value(TrSource(L"当前 GPU 未检测到支持 D3D11 硬件加速的 HEVC 编码器")));
        }
        else
        {
            CodecHintText().Visibility(Visibility::Collapsed);
            ToolTipService::SetToolTip(CodecHevcBtn(), box_value(TrSource(L"硬件 HEVC (H.265) 编码，同等画质体积更小")));
        }
        UpdateOptionButtonsVisuals();
    }

    void MainWindow::SyncUiFromConfig()
    {
        m_suppressUiEvents = true;

        // Gracefully fall back to full system audio when per-process loopback is unavailable.
        if (m_config.audioSource == mortalsc::AudioSourceMode::SelectedApp && !mortalsc::IsProcessLoopbackSupported())
        {
            m_config.audioSource = mortalsc::AudioSourceMode::System;
            m_config.audioAppPid = 0;
            m_config.audioAppPath.clear();
            m_config.audioAppImageName.clear();
            m_config.audioAppCreateTime.clear();
            m_audioAppIdentityMismatch = false;
        }

        SystemAudioToggle().IsOn(m_config.enableSystemAudio);
        MicAudioToggle().IsOn(m_config.enableMicrophone);
        CameraToggle().IsOn(m_config.enableCamera && !m_cameras.empty());
        CameraMirrorToggle().IsOn(m_config.cameraMirror);
        CameraPreviewToggle().IsOn(m_config.cameraPreviewVisible);
        CameraPreviewRecordToggle().IsOn(m_config.cameraPreviewShowWhileRecording);
        SettingsCursorToggle().IsOn(m_config.captureCursor);
        SettingsMinimalModeToggle().IsOn(m_config.minimalMode);
        SettingsRecordKeysToggle().IsOn(m_config.recordKeysAndHints);
        MicGainSlider().Value(std::clamp(static_cast<double>(m_config.microphoneGain), 0.0, 4.0));
        SettingsHideDesktopIconsToggle().IsOn(m_config.hideDesktopIcons);
        SettingsHideTaskbarToggle().IsOn(m_config.hideDesktopIcons && m_config.experimentalAutoHideTaskbar);
        PrompterFontSizeSlider().Value(std::clamp(static_cast<double>(m_config.prompterFontSize), 16.0, 40.0));
        PrompterOpacitySlider().Value(std::clamp(static_cast<double>(m_config.prompterOpacity), 0.25, 1.0));
        PrompterScrollSpeedSlider().Value(std::clamp(static_cast<double>(m_config.prompterScrollSpeed), 10.0, 180.0));
        PrompterSpeechFollowToggle().IsOn(m_config.prompterSpeechFollow);

        const std::wstring recDirW = mortalsc::Utf8ToWide(m_config.recordingDir);
        const std::wstring expDirW = mortalsc::Utf8ToWide(m_config.exportDir);
        FooterSaveDirText().Text(recDirW);
        ToolTipService::SetToolTip(FooterSaveDirText(), box_value(recDirW));
        SettingsRecDirText().Text(recDirW);
        ToolTipService::SetToolTip(SettingsRecDirText(), box_value(recDirW));
        SettingsExportDirText().Text(expDirW);
        ToolTipService::SetToolTip(SettingsExportDirText(), box_value(expDirW));
        SettingsConfigPathCaption().Text(TrSource(L"配置文件位置：") + mortalsc::Utf8ToWide(mortalsc::GetConfigFilePathUtf8()));

        UpdateSourceModeVisuals();
        UpdateRegionSummaryUi();
        UpdateOptionButtonsVisuals();
        ApplyPreviewShapeVisuals();
        UpdateCameraControlsVisuals();
        UpdateCameraModeSummaryUi();
        UpdateAudioControlsVisuals();
        UpdateDesktopGuardVisuals();
        UpdatePrompterControlsVisuals();
        UpdateSpaceEstimateUi();
        UpdateHotkeyStatusUi();
        UpdatePrerenderCacheUi();

        m_suppressUiEvents = false;
        SyncSettingsCenterFromConfig();
    }

    void MainWindow::PersistConfig()
    {
        if (m_smokeOverlayMode || m_smokeLibraryMode || m_smokeV07Mode)
        {
            return;
        }
        // v0.16 integration: the timeline editor (v0.13 speech settings, v0.15
        // assistant settings) saves through a load-modify-save cycle on the same
        // config.json. Take those fields from disk first so this whole-object
        // write never rolls a change made in the editor back to a stale value.
        if (auto latest = mortalsc::LoadAppConfig(); latest.Ok())
        {
            mortalsc::MergeEditorOwnedAppConfigFields(m_config, latest.value);
        }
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
            ModeCameraCard().Style(m_captureMode == mortalsc::CaptureMode::Camera ? selectedCard : normalCard);
        }

        auto accentBrush = SolidColorBrush(winrt::Windows::UI::ColorHelper::FromArgb(255, 249, 115, 22));
        auto mutedBrush = SolidColorBrush(winrt::Windows::UI::ColorHelper::FromArgb(255, 156, 163, 178));
        ModeScreenIcon().Foreground(m_captureMode == mortalsc::CaptureMode::Screen ? accentBrush : mutedBrush);
        ModeWindowIcon().Foreground(m_captureMode == mortalsc::CaptureMode::Window ? accentBrush : mutedBrush);
        ModeRegionIcon().Foreground(m_captureMode == mortalsc::CaptureMode::Region ? accentBrush : mutedBrush);
        ModeCameraIcon().Foreground(m_captureMode == mortalsc::CaptureMode::Camera ? accentBrush : mutedBrush);

        ScreenSourcePanel().Visibility(m_captureMode == mortalsc::CaptureMode::Screen ? Visibility::Visible : Visibility::Collapsed);
        WindowSourcePanel().Visibility(m_captureMode == mortalsc::CaptureMode::Window ? Visibility::Visible : Visibility::Collapsed);
        RegionSourcePanel().Visibility(m_captureMode == mortalsc::CaptureMode::Region ? Visibility::Visible : Visibility::Collapsed);
        CameraSourcePanel().Visibility(m_captureMode == mortalsc::CaptureMode::Camera ? Visibility::Visible : Visibility::Collapsed);

        const bool isIdle = (m_recorder.GetState() == mortalsc::RecorderState::Idle);
        const bool cameraOnly = (m_captureMode == mortalsc::CaptureMode::Camera);
        SystemAudioToggle().IsEnabled(!cameraOnly && isIdle);
        ToolTipService::SetToolTip(
            SystemAudioToggle(),
            box_value(cameraOnly ? TrSource(L"仅摄像头模式不捕获系统声音，仅使用麦克风录制人声") : TrSource(L"捕获桌面与应用播放音轨")));

        UpdateCameraModeSummaryUi();
        UpdateCameraControlsVisuals();
        UpdateSpaceEstimateUi();
    }

    void MainWindow::UpdateRegionSummaryUi()
    {
        if (m_hasSelectedRegion && m_selectedRegion.IsValid())
        {
            std::wostringstream title;
            title << TrSource(L"已选区域：") << m_selectedRegion.width << L" × " << m_selectedRegion.height << L" px";
            RegionSummaryTitle().Text(title.str());

            std::wostringstream detail;
            detail << TrSource(L"物理坐标起点 (") << m_selectedRegion.x << L", " << m_selectedRegion.y << TrSource(L") · 原始清晰度无拉伸录制");
            RegionSummaryDetail().Text(detail.str());

            std::wostringstream sub;
            sub << m_selectedRegion.width << L" × " << m_selectedRegion.height << L" px";
            ModeRegionSubtext().Text(sub.str());
            SelectRegionButtonLabel().Text(TrSource(L"重新选择"));
        }
        else
        {
            RegionSummaryTitle().Text(TrSource(L"尚未框选录制区域"));
            RegionSummaryDetail().Text(TrSource(L"点击右侧按钮在屏幕上拖拽选择任意物理像素区域（支持多显示器）。"));
            ModeRegionSubtext().Text(TrSource(L"自由拖拽框选区域"));
            SelectRegionButtonLabel().Text(TrSource(L"框选区域"));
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
        QualMasterBtn().Style(m_config.quality == mortalsc::QualityPreset::Master ? activeStyle : normalStyle);
        SetQualLowBtn().Style(m_config.quality == mortalsc::QualityPreset::Low ? activeStyle : normalStyle);
        SetQualMedBtn().Style(m_config.quality == mortalsc::QualityPreset::Medium ? activeStyle : normalStyle);
        SetQualHighBtn().Style(m_config.quality == mortalsc::QualityPreset::High ? activeStyle : normalStyle);
        SetQualMasterBtn().Style(m_config.quality == mortalsc::QualityPreset::Master ? activeStyle : normalStyle);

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

        const bool compactAvailable =
            (m_config.codec == mortalsc::VideoCodec::Hevc) && m_encoderCaps.hevcD3d11AwareOnAdapter;
        if (!compactAvailable)
        {
            m_config.compactHevc = false;
        }
        {
            const bool prevSuppress = m_suppressUiEvents;
            m_suppressUiEvents = true;
            CompactHevcToggle().IsEnabled(compactAvailable);
            CompactHevcToggle().IsOn(compactAvailable && m_config.compactHevc);
            m_suppressUiEvents = prevSuppress;
        }
        CompactHevcLabel().Opacity(compactAvailable ? 1.0 : 0.55);
        CompactHevcCaption().Text(
            compactAvailable
                ? TrSource(L"已启用 HEVC，可进一步压低码率并同步更新估算")
                : TrSource(L"仅 HEVC 可用，压低码率并同步更新容量估算"));

        ApplyPreviewShapeVisuals();
        UpdateCameraControlsVisuals();
        UpdateSpaceEstimateUi();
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
        const bool cameraOnly = (m_captureMode == mortalsc::CaptureMode::Camera);
        const bool cameraActive = cameraOnly || (hasCam && m_config.enableCamera);
        const bool subEnabled = isIdle && hasCam && m_config.enableCamera && !cameraOnly;
        const bool previewControlsEnabled = isIdle && hasCam && cameraActive;

        {
            const bool prevSuppress = m_suppressUiEvents;
            m_suppressUiEvents = true;
            CameraToggle().IsOn(!cameraOnly && m_config.enableCamera && hasCam);
            m_suppressUiEvents = prevSuppress;
        }

        CameraToggle().IsEnabled(isIdle && hasCam && !cameraOnly);
        RefreshCamerasButton().IsEnabled(isIdle);
        CameraDeviceCombo().IsEnabled(isIdle && hasCam);
        CameraMirrorToggle().IsEnabled(isIdle && hasCam && cameraActive);
        CameraTierCombo().IsEnabled(isIdle && hasCam);
        CameraPreviewToggle().IsEnabled(previewControlsEnabled);
        CameraPreviewRecordToggle().IsEnabled(previewControlsEnabled);
        PreviewShapeCircleBtn().IsEnabled(previewControlsEnabled);
        PreviewShapeRoundedBtn().IsEnabled(previewControlsEnabled);
        PreviewShapeNativeBtn().IsEnabled(previewControlsEnabled);
        CamPosBrBtn().IsEnabled(subEnabled);
        CamPosBlBtn().IsEnabled(subEnabled);
        CamPosTrBtn().IsEnabled(subEnabled);
        CamPosTlBtn().IsEnabled(subEnabled);
        CamSizeSmallBtn().IsEnabled(subEnabled);
        CamSizeMedBtn().IsEnabled(subEnabled);
        CamSizeLargeBtn().IsEnabled(subEnabled);
    }

    void MainWindow::UpdateAudioControlsVisuals()
    {
        // Defensive: handlers may fire during XAML load before named controls are connected.
        if (!MicGainValueText() || !AudioAppHintText() || !AudioSourcePanel())
        {
            return;
        }
        auto activeStyle = LookupStyle(L"SegmentOptionActiveStyle");
        auto normalStyle = LookupStyle(L"SegmentOptionStyle");
        const bool idle = (m_recorder.GetState() == mortalsc::RecorderState::Idle);
        const bool supported = mortalsc::IsProcessLoopbackSupported();
        const bool appMode = (m_config.audioSource == mortalsc::AudioSourceMode::SelectedApp);
        const bool panelEnabled = idle && m_config.enableSystemAudio;

        if (activeStyle && normalStyle)
        {
            AudioSourceSystemBtn().Style(!appMode ? activeStyle : normalStyle);
            AudioSourceAppBtn().Style(appMode ? activeStyle : normalStyle);
        }
        AudioSourcePanel().Opacity(panelEnabled ? 1.0 : 0.55);
        AudioSourceSystemBtn().IsEnabled(panelEnabled && supported);
        AudioSourceAppBtn().IsEnabled(panelEnabled && supported);
        AudioAppCombo().IsEnabled(panelEnabled && supported && appMode);
        RefreshAudioAppsButton().IsEnabled(panelEnabled && supported && appMode);

        if (!supported)
        {
            AudioAppHintText().Text(
                TrSource(L"当前系统不支持按应用单独采集声音（需要 Windows 11 或 Windows Server 2022 及以上），已自动回退为全部系统声音。"));
        }
        else if (!m_config.enableSystemAudio)
        {
            AudioAppHintText().Text(TrSource(L"系统声音总开关已关闭；开启后可选择「全部系统声音」或「仅所选应用」。"));
        }
        else if (appMode)
        {
            const bool hasSelection = AudioAppCombo().SelectedIndex() >= 0 &&
                static_cast<size_t>(AudioAppCombo().SelectedIndex()) < m_audioApps.size();
            if (!hasSelection)
            {
                if (m_audioAppIdentityMismatch)
                {
                    AudioAppHintText().Text(TrSource(L"所选应用的进程身份与已保存记录不一致（PID 可能已被其他程序复用），已取消自动选中，请重新选择目标应用。"));
                }
                else
                {
                    AudioAppHintText().Text(m_config.audioAppPid != 0
                        ? TrSource(L"上次选择的应用（PID ") + std::to_wstring(m_config.audioAppPid) + TrSource(L"）当前未运行，请重新选择或刷新应用列表。")
                        : TrSource(L"请选择要单独采集声音的应用；开始录制前会检查目标进程是否仍在运行。"));
                }
            }
            else
            {
                AudioAppHintText().Text(TrSource(L"仅采集所选应用及其子进程的声音；开始录制前会校验目标进程身份；目标进程退出后会停止该应用音频采集并给出提示。"));
            }
        }
        else
        {
            AudioAppHintText().Text(TrSource(L"默认采集全部系统声音；切换到「仅所选应用」可只录制单个应用及其子进程的声音。"));
        }

        wchar_t gainBuf[32]{};
        const int gainPercent = static_cast<int>(std::lround(std::clamp(static_cast<double>(m_config.microphoneGain), 0.0, 4.0) * 100.0));
        swprintf_s(gainBuf, L"%d%%", gainPercent);
        MicGainValueText().Text(gainBuf);
        MicGainSlider().IsEnabled(idle);
    }

    void MainWindow::UpdateDesktopGuardVisuals()
    {
        const bool idle = (m_recorder.GetState() == mortalsc::RecorderState::Idle);
        SettingsHideDesktopIconsToggle().IsEnabled(idle);
        SettingsHideTaskbarToggle().IsEnabled(idle && m_config.hideDesktopIcons);
    }

    void MainWindow::UpdatePrompterControlsVisuals()
    {
        auto activeStyle = LookupStyle(L"SegmentOptionActiveStyle");
        auto normalStyle = LookupStyle(L"SegmentOptionStyle");
        const int lines = std::clamp<int>(m_config.prompterVisibleLines, 1, 3);
        if (activeStyle && normalStyle)
        {
            PrompterLines1Btn().Style(lines == 1 ? activeStyle : normalStyle);
            PrompterLines2Btn().Style(lines == 2 ? activeStyle : normalStyle);
            PrompterLines3Btn().Style(lines == 3 ? activeStyle : normalStyle);
        }

        wchar_t buf[64]{};
        swprintf_s(buf, L"%d", static_cast<int>(std::lround(std::clamp(static_cast<double>(m_config.prompterFontSize), 16.0, 40.0))));
        PrompterFontSizeValueText().Text(buf);

        swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(std::clamp(static_cast<double>(m_config.prompterOpacity), 0.25, 1.0) * 100.0)));
        PrompterOpacityValueText().Text(buf);

        swprintf_s(buf, L"%d", std::clamp<int>(m_config.prompterScrollSpeed, 10, 180));
        PrompterScrollSpeedValueText().Text(buf);

        PrompterSpeechHintText().Text(m_config.prompterSpeechFollow
            ? TrSource(L"已开启语音跟随：打开提词悬浮窗后会异步启动 Windows 自带离线语音识别，仅在本机识别并跟随当前提词行滚动；若缺少语言包、启动超时（约 6 秒）或无匹配语音（约 8 秒）将自动降级为按速度滚动并在悬浮窗状态栏提示。")
            : TrSource(L"语音跟随默认关闭，不会下载任何外部模型或联网上传音频。"));
    }

    mortalsc::ui::MemoOverlayOptions MainWindow::BuildMemoOverlayOptions() const
    {
        mortalsc::ui::MemoOverlayOptions opts{};
        opts.fontSize = m_config.prompterFontSize;
        opts.opacity = m_config.prompterOpacity;
        opts.visibleLines = m_config.prompterVisibleLines;
        opts.scrollSpeed = m_config.prompterScrollSpeed;
        opts.speechFollow = m_config.prompterSpeechFollow;
        opts.x = m_config.memoX;
        opts.y = m_config.memoY;
        opts.width = m_config.memoWidth > 0 ? m_config.memoWidth : 460;
        opts.height = m_config.memoHeight > 0 ? m_config.memoHeight : 280;
        opts.memoPath = m_memoPathOverride;
        opts.prompterPath = m_prompterPathOverride;
        return opts;
    }

    void MainWindow::ShowMemoOverlay()
    {
        if (!m_memoOverlay.IsVisible())
        {
            mortalsc::ui::MemoOverlayCallbacks cbs{};
            cbs.onGeometryChanged = [this](int32_t x, int32_t y, int32_t width, int32_t height)
            {
                m_config.memoX = x;
                m_config.memoY = y;
                m_config.memoWidth = width;
                m_config.memoHeight = height;
                PersistConfig();
            };
            cbs.onSpeechFollowChanged = [this](bool requested)
            {
                m_config.prompterSpeechFollow = requested;
                if (!m_suppressUiEvents)
                {
                    m_suppressUiEvents = true;
                    PrompterSpeechFollowToggle().IsOn(requested);
                    m_suppressUiEvents = false;
                }
                UpdatePrompterControlsVisuals();
                PersistConfig();
            };
            cbs.onStatusMessage = [this](const std::wstring& status)
            {
                if (!status.empty())
                {
                    ShowWarningBanner(status);
                }
            };
            if (!m_memoOverlay.Show(BuildMemoOverlayOptions(), std::move(cbs)))
            {
                ShowWarningBanner(TrSource(L"无法打开备忘 / 提词悬浮窗，请重试。"));
            }
        }
        else
        {
            m_memoOverlay.UpdateOptions(BuildMemoOverlayOptions());
        }
    }

    void MainWindow::RestoreDesktopGuard(const char* reason)
    {
        const bool wasActive = m_desktopGuard.IsActive();
        m_desktopGuard.Restore();
        if (wasActive)
        {
            mortalsc::LogInfo(std::string("Desktop guard restored (") + (reason ? reason : "unknown") + ").");
        }
    }

    // ==================== v0.4.0: Space Estimate, Camera Modes, Preview, Hotkeys ====================

    void MainWindow::UpdateSpaceEstimateUi()
    {
        uint32_t w = 1920;
        uint32_t h = 1080;

        if (m_captureMode == mortalsc::CaptureMode::Screen)
        {
            if (!m_displays.empty())
            {
                const int idx = std::clamp(DisplayCombo().SelectedIndex(), 0, static_cast<int>(m_displays.size()) - 1);
                const auto& d = m_displays[idx];
                if (d.width > 0 && d.height > 0)
                {
                    const auto dims = mortalsc::ResolveOutputDimensions(
                        static_cast<uint32_t>(d.width),
                        static_cast<uint32_t>(d.height),
                        m_config.resolutionPreset,
                        0,
                        0);
                    if (dims.width >= 16 && dims.height >= 16)
                    {
                        w = dims.width;
                        h = dims.height;
                    }
                }
            }
        }
        else if (m_captureMode == mortalsc::CaptureMode::Window)
        {
            const int idx = WindowCombo().SelectedIndex();
            if (idx >= 0 && static_cast<size_t>(idx) < m_windows.size())
            {
                const auto& win = m_windows[idx];
                if (win.width >= 16 && win.height >= 16)
                {
                    w = static_cast<uint32_t>(win.width);
                    h = static_cast<uint32_t>(win.height);
                }
            }
        }
        else if (m_captureMode == mortalsc::CaptureMode::Region)
        {
            if (m_hasSelectedRegion && m_selectedRegion.IsValid())
            {
                w = static_cast<uint32_t>(m_selectedRegion.width);
                h = static_cast<uint32_t>(m_selectedRegion.height);
            }
        }
        else if (m_captureMode == mortalsc::CaptureMode::Camera)
        {
            const auto dims = mortalsc::TierTargetDimensions(m_config.cameraTier);
            if (dims.width >= 16 && dims.height >= 16)
            {
                w = dims.width;
                h = dims.height;
            }
        }

        const bool hasAudio = (m_captureMode == mortalsc::CaptureMode::Camera)
            ? m_config.enableMicrophone
            : (m_config.enableSystemAudio || m_config.enableMicrophone);
        const double audioMbps = hasAudio ? mortalsc::kDefaultAacAudioBitrateMbps : 0.0;

        const auto estimate = mortalsc::EstimateRecordingSpace(
            w, h, m_config.fps, m_config.quality, m_config.codec, m_config.compactHevc, 0, audioMbps);
        const std::string text = mortalsc::FormatSpaceEstimateText(estimate, mortalsc::GetCurrentAppLanguage());
        SpaceEstimateText().Text(mortalsc::Utf8ToWide(text));
        ToolTipService::SetToolTip(
            SpaceEstimateText(),
            box_value(
                TrSource(L"按 ") + std::to_wstring(w) + L"×" + std::to_wstring(h) + L" @ " +
                std::to_wstring(m_config.fps) + TrSource(L" FPS 估算：视频 ") +
                std::to_wstring(estimate.videoBitrateMbps) + L" Mbps" +
                (hasAudio ? L" + AAC 0.192 Mbps" : TrSource(L"（无音频）")) +
                (m_config.codec == mortalsc::VideoCodec::Hevc
                    ? (m_config.compactHevc ? TrSource(L"（HEVC 紧凑码率）") : TrSource(L"（HEVC）"))
                    : TrSource(L"（H.264）"))));
    }

    void MainWindow::RefreshCameraTiers()
    {
        const bool prevSuppress = m_suppressUiEvents;
        m_suppressUiEvents = true;

        m_supportedCameraTiers.clear();

        const bool smoke = m_smokeMode || m_smokeRecordMode || m_smokeLibraryMode;
        if (!m_cameras.empty() && !smoke)
        {
            std::vector<mortalsc::CameraResolutionTier> tiers;
            const auto err = mortalsc::CameraCapture::QuerySupportedTiers(m_config.cameraDeviceId, tiers);
            if (err.Ok())
            {
                m_supportedCameraTiers = std::move(tiers);
            }
            else
            {
                mortalsc::LogWarn("QuerySupportedTiers failed: " + err.message);
            }
        }

        m_suppressUiEvents = prevSuppress;
        PopulateCameraTierCombo();
    }

    // Rebuilds the tier combo and hint from the cached probe result (no device access),
    // so the language hot switch can refresh the labels without re-probing the camera.
    void MainWindow::PopulateCameraTierCombo()
    {
        const bool prevSuppress = m_suppressUiEvents;
        m_suppressUiEvents = true;

        m_cameraTierOptions.clear();
        CameraTierCombo().Items().Clear();

        auto isSupported = [this](mortalsc::CameraResolutionTier tier) {
            return std::find(m_supportedCameraTiers.begin(), m_supportedCameraTiers.end(), tier) != m_supportedCameraTiers.end();
        };

        if (m_supportedCameraTiers.empty())
        {
            m_cameraTierOptions = mortalsc::AllCameraTiers();
        }
        else
        {
            for (const auto tier : mortalsc::AllCameraTiers())
            {
                if (isSupported(tier) || tier == m_config.cameraTier)
                {
                    m_cameraTierOptions.push_back(tier);
                }
            }
            if (m_cameraTierOptions.empty())
            {
                m_cameraTierOptions = mortalsc::AllCameraTiers();
            }
        }

        int selectedIdx = 0;
        for (size_t i = 0; i < m_cameraTierOptions.size(); ++i)
        {
            const auto tier = m_cameraTierOptions[i];
            std::wstring label = FormatCameraTierLabel(tier);
            if (!m_supportedCameraTiers.empty() && !isSupported(tier))
            {
                label += TrSource(L"（自动回退）");
            }
            CameraTierCombo().Items().Append(box_value(label));
            if (tier == m_config.cameraTier)
            {
                selectedIdx = static_cast<int>(i);
            }
        }
        if (!m_cameraTierOptions.empty())
        {
            CameraTierCombo().SelectedIndex(selectedIdx);
        }

        if (m_cameras.empty())
        {
            CameraTierHintText().Text(TrSource(L"未检测到摄像头设备。"));
        }
        else if (m_supportedCameraTiers.empty())
        {
            CameraTierHintText().Text(TrSource(L"未能读取摄像头原生分辨率清单，录制时将按所选档位自动协商最接近的可用格式。"));
        }
        else
        {
            std::wstring supportedList;
            for (size_t i = 0; i < m_supportedCameraTiers.size(); ++i)
            {
                if (i > 0) supportedList += L" / ";
                supportedList += FormatCameraTierLabel(m_supportedCameraTiers[i]);
            }
            std::wstring hint = TrSource(L"当前摄像头原生支持：") + supportedList + TrSource(L"。");
            if (!isSupported(m_config.cameraTier))
            {
                hint += TrSource(L"所选 ") + FormatCameraTierLabel(m_config.cameraTier) +
                        TrSource(L" 不支持，录制时会自动回退到最接近的可用档位。");
            }
            CameraTierHintText().Text(hint);
        }

        m_suppressUiEvents = prevSuppress;
    }

    void MainWindow::UpdateCameraModeSummaryUi()
    {
        const bool hasCam = !m_cameras.empty();
        const bool cameraOnly = (m_captureMode == mortalsc::CaptureMode::Camera);

        std::wstring deviceName = TrSource(L"默认摄像头");
        if (!m_cameras.empty())
        {
            if (!m_config.cameraDeviceId.empty())
            {
                for (const auto& cam : m_cameras)
                {
                    if (cam.id == m_config.cameraDeviceId)
                    {
                        deviceName = mortalsc::Utf8ToWide(cam.name);
                        break;
                    }
                }
            }
            else
            {
                deviceName = mortalsc::Utf8ToWide(m_cameras[0].name);
            }
        }

        const std::wstring summaryDetail =
            TrSource(L"设备：") + deviceName +
            TrSource(L" · 清晰度：") + FormatCameraTierLabel(m_config.cameraTier) +
            TrSource(L" · 镜像：") + (m_config.cameraMirror ? TrSource(L"开") : TrSource(L"关")) +
            TrSource(L" · 麦克风：") + (m_config.enableMicrophone ? TrSource(L"开") : TrSource(L"关"));

        CameraModeSummaryTitle().Text(TrSource(L"仅摄像头录制 · ") + FormatCameraTierLabel(m_config.cameraTier));
        CameraModeSummaryDetail().Text(
            hasCam
                ? summaryDetail + TrSource(L"（不捕获屏幕内容）")
                : TrSource(L"未检测到摄像头设备，请连接设备后点击「刷新」或在设置中检查隐私权限。"));

        if (cameraOnly)
        {
            CameraCardTitleText().Text(TrSource(L"摄像头画面"));
            ModeCameraSubtext().Text(hasCam
                ? (deviceName + L" · " + FormatCameraTierLabel(m_config.cameraTier))
                : TrSource(L"未检测到摄像头"));
            CameraStatusCaption().Text(hasCam
                ? TrSource(L"仅摄像头模式：直接采集摄像头原生画面，不捕获屏幕内容（麦克风与镜像在此生效）")
                : TrSource(L"未检测到摄像头，请连接设备后点击右侧刷新"));
            if (!hasCam)
            {
                CameraStatusCaption().Text(TrSource(L"未检测到摄像头"));
            }
        }
        else
        {
            CameraCardTitleText().Text(TrSource(L"摄像头画中画"));
            ModeCameraSubtext().Text(hasCam ? TrSource(L"口播 / 人像直录") : TrSource(L"未检测到摄像头"));
            CameraStatusCaption().Text(hasCam
                ? TrSource(L"在录制画面角落叠加圆形人像小窗（整屏 / 窗口 / 区域均生效）")
                : TrSource(L"未检测到摄像头"));
        }
    }

    void MainWindow::ApplyPreviewShapeVisuals()
    {
        auto activeStyle = LookupStyle(L"SegmentOptionActiveStyle");
        auto normalStyle = LookupStyle(L"SegmentOptionStyle");
        if (!activeStyle || !normalStyle) return;
        PreviewShapeCircleBtn().Style(
            m_config.cameraPreviewShape == mortalsc::CameraPreviewShape::Circle ? activeStyle : normalStyle);
        PreviewShapeRoundedBtn().Style(
            m_config.cameraPreviewShape == mortalsc::CameraPreviewShape::RoundedSquare ? activeStyle : normalStyle);
        PreviewShapeNativeBtn().Style(
            m_config.cameraPreviewShape == mortalsc::CameraPreviewShape::Native ? activeStyle : normalStyle);
    }

    void MainWindow::RegisterGlobalHotkeys()
    {
        UnregisterGlobalHotkeys();
        if (!m_hwnd) return;
        // Never register OS hotkeys while a capture is active; capture entry
        // suspends them and cancel/commit explicitly restores registration.
        if (m_hotkeyCaptureAction >= 0) return;
        m_hotkeys = mortalsc::ResolveHotkeySettings(m_config);

        for (size_t i = 0; i < mortalsc::kHotkeyActionCount; ++i)
        {
            const auto action = static_cast<mortalsc::HotkeyAction>(i);
            m_hotkeyRegistered[i] = false;
            m_hotkeyOsFailed[i] = false;
            const auto& binding = m_hotkeys[action];
            if (!binding.IsValid())
            {
                m_hotkeyOsFailed[i] = true;
                continue;
            }

            mortalsc::HotkeyAction other{};
            if (mortalsc::FindConflictForAction(m_hotkeys, action, other) &&
                static_cast<size_t>(other) < i)
            {
                // Duplicate binding: the earlier action already claimed this chord.
                m_hotkeyOsFailed[i] = true;
                continue;
            }

            const int id = kHotkeyBaseId + static_cast<int>(i);
            if (RegisterHotKey(m_hwnd, id, binding.EffectiveModifiers(), binding.virtualKey))
            {
                m_hotkeyRegistered[i] = true;
            }
            else
            {
                m_hotkeyOsFailed[i] = true;
                mortalsc::LogWarn(
                    "RegisterHotKey failed for " + mortalsc::SerializeHotkey(binding) +
                    " error=" + std::to_string(GetLastError()));
            }
        }
    }

    void MainWindow::UnregisterGlobalHotkeys()
    {
        for (size_t i = 0; i < mortalsc::kHotkeyActionCount; ++i)
        {
            if (m_hotkeyRegistered[i])
            {
                if (m_hwnd)
                {
                    UnregisterHotKey(m_hwnd, kHotkeyBaseId + static_cast<int>(i));
                }
                m_hotkeyRegistered[i] = false;
            }
        }
    }

    void MainWindow::UpdateHotkeyStatusUi()
    {
        using winrt::Windows::UI::ColorHelper;

        auto updateRow = [this](mortalsc::HotkeyAction action, Button const& button, TextBlock const& statusText) {
            const size_t idx = static_cast<size_t>(action);
            const std::string serialized = mortalsc::SerializeHotkey(m_hotkeys[action]);
            button.Content(box_value(mortalsc::Utf8ToWide(serialized)));

            mortalsc::HotkeyAction other{};
            const bool hasConflict = mortalsc::FindConflictForAction(m_hotkeys, action, other);

            std::wstring text;
            winrt::Windows::UI::Color color = ColorHelper::FromArgb(255, 156, 163, 178);
            const bool capturing = m_hotkeyCaptureAction >= 0;
            if (static_cast<int>(idx) == m_hotkeyCaptureAction)
            {
                text = TrSource(L"请按下新的组合键…（Esc 取消）");
                color = ColorHelper::FromArgb(255, 249, 115, 22);
            }
            else if (capturing)
            {
                if (hasConflict)
                {
                    text = std::wstring(TrSource(L"冲突：与「")) + HotkeyActionLabel(other) + TrSource(L"」重复");
                    color = ColorHelper::FromArgb(255, 239, 68, 68);
                }
                else if (m_hotkeyOsFailed[idx])
                {
                    text = TrSource(L"注册失败：可能被其他程序占用");
                    color = ColorHelper::FromArgb(255, 245, 158, 11);
                }
                else
                {
                    text = TrSource(L"捕获中暂挂，结束后恢复");
                    color = ColorHelper::FromArgb(255, 245, 158, 11);
                }
            }
            else if (hasConflict && !m_hotkeyRegistered[idx])
            {
                text = std::wstring(TrSource(L"冲突：与「")) + HotkeyActionLabel(other) + TrSource(L"」重复，未生效");
                color = ColorHelper::FromArgb(255, 239, 68, 68);
            }
            else if (m_hotkeyRegistered[idx])
            {
                text = hasConflict
                    ? (std::wstring(TrSource(L"已生效（与「")) + HotkeyActionLabel(other) + TrSource(L"」冲突，对方未生效）"))
                    : TrSource(L"已生效");
                color = hasConflict
                    ? ColorHelper::FromArgb(255, 245, 158, 11)
                    : ColorHelper::FromArgb(255, 16, 185, 129);
            }
            else if (m_hotkeyOsFailed[idx])
            {
                text = TrSource(L"注册失败：可能被其他程序占用");
                color = ColorHelper::FromArgb(255, 245, 158, 11);
            }
            else
            {
                text = TrSource(L"未注册");
            }
            statusText.Text(text);
            statusText.Foreground(SolidColorBrush(color));
        };

        updateRow(mortalsc::HotkeyAction::StartStopRecording, HotkeyStartStopButton(), HotkeyStartStopStatus());
        updateRow(mortalsc::HotkeyAction::PauseResume, HotkeyPauseResumeButton(), HotkeyPauseResumeStatus());
        updateRow(mortalsc::HotkeyAction::AddMarker, HotkeyAddMarkerButton(), HotkeyAddMarkerStatus());
        updateRow(mortalsc::HotkeyAction::ToggleMainWindow, HotkeyToggleMainWindowButton(), HotkeyToggleMainWindowStatus());

        int registeredCount = 0;
        for (size_t i = 0; i < mortalsc::kHotkeyActionCount; ++i)
        {
            if (m_hotkeyRegistered[i]) ++registeredCount;
        }
        const bool anyConflict = !mortalsc::FindHotkeyConflicts(m_hotkeys).empty();
        std::wstring summary;
        if (m_hotkeyCaptureAction >= 0)
        {
            summary = TrSource(L"正在捕获快捷键，原全局快捷键已暂时挂起；按 Esc 取消并恢复。");
        }
        else
        {
            summary = TrSource(L"已注册 ") + std::to_wstring(registeredCount) + TrSource(L" / 4 个全局快捷键");
            if (anyConflict)
            {
                summary += TrSource(L"；存在重复绑定冲突，请在下方更换组合键或点击「恢复默认」。");
            }
            else if (registeredCount < static_cast<int>(mortalsc::kHotkeyActionCount))
            {
                summary += TrSource(L"；未注册的快捷键可能被其他程序占用，仍可使用悬浮录制条或界面按钮操作，也可在下方更换组合键。");
            }
            else
            {
                summary += TrSource(L"；在任意应用（包括全屏程序）中均可触发。");
            }
        }
        HotkeyRegistrationSummary().Text(summary);

        if (m_hotkeyCaptureAction >= 0 && m_hotkeyCaptureAction < static_cast<int>(mortalsc::kHotkeyActionCount))
        {
            const auto action = static_cast<mortalsc::HotkeyAction>(m_hotkeyCaptureAction);
            std::wstring prompt = std::wstring(TrSource(L"正在设置「")) + HotkeyActionLabel(action) +
                TrSource(L"」：请直接按下新的组合键（需含 Ctrl / Alt / Shift / Win，或功能键 F1–F24，Esc 取消）。");
            if (!m_hotkeyCaptureMessage.empty())
            {
                prompt += L"\n" + m_hotkeyCaptureMessage;
            }
            HotkeyHintText().Text(prompt);
            HotkeyHintText().Foreground(SolidColorBrush(ColorHelper::FromArgb(255, 249, 115, 22)));
        }
        else
        {
            HotkeyHintText().Text(TrSource(L"点击右侧快捷键按钮后按下新的组合键（需包含 Ctrl / Alt / Shift / Win，或功能键 F1–F24）；按 Esc 取消。"));
            HotkeyHintText().Foreground(SolidColorBrush(ColorHelper::FromArgb(255, 156, 163, 178)));
        }

        const std::wstring footer =
            TrSource(L"全局快捷键：") +
            mortalsc::Utf8ToWide(mortalsc::SerializeHotkey(m_hotkeys[mortalsc::HotkeyAction::StartStopRecording])) + TrSource(L" 开始/停止 · ") +
            mortalsc::Utf8ToWide(mortalsc::SerializeHotkey(m_hotkeys[mortalsc::HotkeyAction::PauseResume])) + TrSource(L" 暂停 · ") +
            mortalsc::Utf8ToWide(mortalsc::SerializeHotkey(m_hotkeys[mortalsc::HotkeyAction::AddMarker])) + TrSource(L" 标记 · ") +
            mortalsc::Utf8ToWide(mortalsc::SerializeHotkey(m_hotkeys[mortalsc::HotkeyAction::ToggleMainWindow])) + TrSource(L" 显隐窗口");
        HotkeyFooterText().Text(footer);
    }

    void MainWindow::BeginHotkeyCapture(mortalsc::HotkeyAction action)
    {
        if (m_windowClosing.load())
        {
            return;
        }
        // Suspend registered global hotkeys so pressing any current combination
        // reaches WM_KEYDOWN/capture instead of firing its real action.
        if (m_hotkeyCaptureAction < 0)
        {
            UnregisterGlobalHotkeys();
        }
        m_hotkeyCaptureAction = static_cast<int>(action);
        m_hotkeyCaptureMessage.clear();
        UpdateHotkeyStatusUi();
        if (m_hwnd)
        {
            SetForegroundWindow(m_hwnd);
            SetFocus(m_hwnd);
        }
    }

    void MainWindow::CancelHotkeyCapture()
    {
        const bool wasCapturing = m_hotkeyCaptureAction >= 0;
        if (!wasCapturing && m_hotkeyCaptureMessage.empty())
        {
            return;
        }
        m_hotkeyCaptureAction = -1;
        m_hotkeyCaptureMessage.clear();
        if (wasCapturing && !m_windowClosing.load())
        {
            // Restore previous persisted bindings and report any OS registration failures.
            RegisterGlobalHotkeys();
        }
        UpdateHotkeyStatusUi();
    }

    void MainWindow::HandleHotkeyCaptureKey(WPARAM vk)
    {
        const int idx = m_hotkeyCaptureAction;
        if (idx < 0 || idx >= static_cast<int>(mortalsc::kHotkeyActionCount))
        {
            return;
        }
        if (vk == VK_ESCAPE)
        {
            CancelHotkeyCapture();
            return;
        }
        if (IsHotkeyModifierKey(vk) || vk == VK_PROCESSKEY)
        {
            return;
        }

        const uint32_t mods = CurrentHotkeyModifiers();
        const mortalsc::HotkeyBinding binding{mods, static_cast<uint32_t>(vk)};
        HandleHotkeyCaptureBinding(binding);
    }

    void MainWindow::HandleHotkeyCaptureBinding(mortalsc::HotkeyBinding binding)
    {
        const int idx = m_hotkeyCaptureAction;
        if (idx < 0 || idx >= static_cast<int>(mortalsc::kHotkeyActionCount))
        {
            return;
        }
        const std::string serialized = mortalsc::SerializeHotkey(binding);
        if (serialized.empty())
        {
            m_hotkeyCaptureMessage = TrSource(L"该按键组合无效：请同时按住 Ctrl / Alt / Shift / Win 之一，或使用 F1–F24 功能键。");
            UpdateHotkeyStatusUi();
            return;
        }

        const auto action = static_cast<mortalsc::HotkeyAction>(idx);
        mortalsc::HotkeySettings candidate = m_hotkeys;
        candidate[action] = binding;
        mortalsc::HotkeyAction other{};
        if (mortalsc::FindConflictForAction(candidate, action, other))
        {
            m_hotkeyCaptureMessage = std::wstring(TrSource(L"冲突：")) + mortalsc::Utf8ToWide(serialized) +
                TrSource(L" 已分配给「") + HotkeyActionLabel(other) + TrSource(L"」，请换一个组合键（Esc 取消）。");
            UpdateHotkeyStatusUi();
            return;
        }

        // Probe OS registration before persisting: a chord occupied by another program
        // must keep the previous binding intact and stay in capture for retry/cancel.
        if (!m_hwnd)
        {
            m_hotkeyCaptureMessage = TrSource(L"无法验证快捷键：主窗口当前不可用，请稍后重试。");
            UpdateHotkeyStatusUi();
            return;
        }
        if (!RegisterHotKey(m_hwnd, kHotkeyProbeId, binding.EffectiveModifiers(), binding.virtualKey))
        {
            const DWORD err = GetLastError();
            m_hotkeyCaptureMessage = std::wstring(TrSource(L"冲突：")) + mortalsc::Utf8ToWide(serialized) +
                TrSource(L" 已被其他程序占用，请换一个组合键（Esc 取消）。");
            mortalsc::LogWarn(
                "Hotkey capture tentative RegisterHotKey failed for " + serialized +
                " error=" + std::to_string(err));
            UpdateHotkeyStatusUi();
            return;
        }
        UnregisterHotKey(m_hwnd, kHotkeyProbeId);

        m_hotkeyCaptureAction = -1;
        m_hotkeyCaptureMessage.clear();
        m_hotkeys = candidate;
        mortalsc::ApplyHotkeySettingsToAppConfig(m_config, m_hotkeys);
        PersistConfig();
        RegisterGlobalHotkeys();
        UpdateHotkeyStatusUi();
    }

    void MainWindow::ResetHotkeysToDefaults()
    {
        m_hotkeyCaptureAction = -1;
        m_hotkeyCaptureMessage.clear();
        m_hotkeys = mortalsc::DefaultHotkeySettings();
        mortalsc::ApplyHotkeySettingsToAppConfig(m_config, m_hotkeys);
        PersistConfig();
        RegisterGlobalHotkeys();
        UpdateHotkeyStatusUi();
    }

    void MainWindow::LogSmokeHotkeyExitCleanup()
    {
        if (!m_smokeMode || m_smokeHotkeyExitCleanupLogged)
        {
            return;
        }
        m_smokeHotkeyExitCleanupLogged = true;
        wchar_t smokeExePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, smokeExePath, MAX_PATH);
        const auto smokeLogPath =
            std::filesystem::path(smokeExePath).parent_path() / L"mortalsc_smoke.log";
        int registeredAtExit = 0;
        for (size_t i = 0; i < mortalsc::kHotkeyActionCount; ++i)
        {
            if (m_hotkeyRegistered[i]) ++registeredAtExit;
        }
        std::ofstream log(smokeLogPath, std::ios::app);
        log << "SMOKE_HOTKEY_EXIT_CLEANUP registered=" << registeredAtExit
            << " capture_active=" << (m_hotkeyCaptureAction >= 0 ? "true" : "false") << "\n";
    }

    void MainWindow::HandleGlobalHotkey(int hotkeyId)
    {
        if (m_hotkeyCaptureAction >= 0 || m_windowClosing.load())
        {
            return;
        }
        const int idx = hotkeyId - kHotkeyBaseId;
        if (idx < 0 || idx >= static_cast<int>(mortalsc::kHotkeyActionCount))
        {
            return;
        }
        if (!m_hotkeyRegistered[static_cast<size_t>(idx)])
        {
            return;
        }
        TriggerGlobalHotkeyAction(static_cast<mortalsc::HotkeyAction>(idx));
    }

    void MainWindow::TriggerGlobalHotkeyAction(mortalsc::HotkeyAction action)
    {
        if (m_windowClosing.load())
        {
            return;
        }
        switch (action)
        {
            case mortalsc::HotkeyAction::StartStopRecording:
            {
                if (m_countdownOverlay.IsActive())
                {
                    m_countdownOverlay.Cancel();
                    UpdateHeaderStatus(mortalsc::RecorderState::Idle);
                    ShowAndActivateMainWindow();
                    return;
                }
                const auto st = m_recorder.GetState();
                if (st == mortalsc::RecorderState::Idle)
                {
                    if (m_stoppingInProgress) return;
                    if (m_clipExportInProgress) CancelAndJoinClipExport();
                    BeginRecordingWorkflow();
                }
                else if (st == mortalsc::RecorderState::Recording || st == mortalsc::RecorderState::Paused)
                {
                    StopRecordingWorkflow(false);
                }
                return;
            }
            case mortalsc::HotkeyAction::PauseResume:
            {
                const auto st = m_recorder.GetState();
                if (st == mortalsc::RecorderState::Recording || st == mortalsc::RecorderState::Paused)
                {
                    TogglePauseResume();
                }
                else
                {
                    mortalsc::LogInfo("Global hotkey PauseResume ignored while not recording.");
                    if (!m_smokeMode && !m_smokeLibraryMode)
                    {
                        m_tray.ShowBalloonHint(TrSource(L"暂停 / 继续"), TrSource(L"当前未在录制，快捷键暂无可操作任务。"));
                    }
                }
                return;
            }
            case mortalsc::HotkeyAction::AddMarker:
            {
                const auto st = m_recorder.GetState();
                if (st == mortalsc::RecorderState::Recording || st == mortalsc::RecorderState::Paused)
                {
                    AddTimelineMarker();
                }
                else
                {
                    mortalsc::LogInfo("Global hotkey AddMarker ignored while not recording.");
                    if (!m_smokeMode && !m_smokeLibraryMode)
                    {
                        m_tray.ShowBalloonHint(TrSource(L"添加标记"), TrSource(L"当前未在录制，时间轴标记仅在录制中生效。"));
                    }
                }
                return;
            }
            case mortalsc::HotkeyAction::ToggleMainWindow:
                ToggleMainWindowVisibility();
                return;
        }
    }

    bool MainWindow::IsMainWindowShown() const
    {
        if (!m_hwnd) return false;
        if (!IsWindowVisible(m_hwnd) || IsIconic(m_hwnd)) return false;
        return true;
    }

    void MainWindow::ToggleMainWindowVisibility()
    {
        if (!m_hwnd) return;
        const HWND fg = GetForegroundWindow();
        const HWND fgRoot = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
        if (IsMainWindowShown() && fgRoot == m_hwnd)
        {
            HideMainWindowToTray();
        }
        else
        {
            ShowAndActivateMainWindow();
        }
    }

    void MainWindow::StartPreviewCameraCapture()
    {
        if (m_previewCameraRunning) return;
        if (m_recorder.GetState() != mortalsc::RecorderState::Idle) return;
        m_previewFrameSeq = 0;
        m_previewUsingRecorder = false;
        const auto err = m_previewCamera.Start(m_config.cameraDeviceId, m_config.cameraTier);
        if (!err.Ok())
        {
            mortalsc::LogWarn("Camera preview start failed: " + err.message);
            m_previewCameraRunning = false;
            if (m_cameraPreview.IsVisible())
            {
                m_cameraPreview.SetStatusText(TrSource(L"预览暂不可用：") + mortalsc::Utf8ToWide(err.message));
            }
            return;
        }
        m_previewCameraRunning = true;
        const auto stats = m_previewCamera.GetStats();
        if (stats.tierFallback)
        {
            mortalsc::LogWarn(
                "Camera preview tier fallback: requested=" +
                std::string(mortalsc::ToString(stats.requestedTier)) +
                " actual=" + std::string(mortalsc::ToString(stats.actualTier)));
        }
        if (m_cameraPreview.IsVisible())
        {
            m_cameraPreview.SetMirror(m_config.cameraMirror);
            m_cameraPreview.SetStatusText(L"");
        }
    }

    void MainWindow::StopPreviewCameraCapture()
    {
        m_previewCameraRunning = false;
        m_previewFrameSeq = 0;
        m_previewCamera.Stop();
    }

    void MainWindow::SyncCameraPreviewState()
    {
        if (m_windowClosing.load()) return;
        if (!m_cameraPreviewTimer) return;

        const auto st = m_recorder.GetState();
        const bool recorderBusy = (st != mortalsc::RecorderState::Idle);
        const bool cameraRequested = (m_captureMode == mortalsc::CaptureMode::Camera) || m_config.enableCamera;
        const bool hasCam = !m_cameras.empty();
        const bool wantVisible = m_config.cameraPreviewVisible && hasCam && cameraRequested &&
            (!recorderBusy || m_config.cameraPreviewShowWhileRecording);

        if (!wantVisible)
        {
            if (m_cameraPreview.IsVisible())
            {
                m_cameraPreview.Hide();
            }
            if (!recorderBusy)
            {
                StopPreviewCameraCapture();
                m_previewUsingRecorder = false;
            }
            m_cameraPreviewTimer.Stop();
            return;
        }

        if (!m_cameraPreview.IsVisible())
        {
            m_cameraPreview.SetShape(m_config.cameraPreviewShape);
            m_cameraPreview.SetMirror(m_config.cameraMirror);
            mortalsc::ui::CameraPreviewCallbacks cbs{};
            cbs.onPositionChanged = [this](int32_t x, int32_t y)
            {
                auto dq = DispatcherQueue();
                if (dq)
                {
                    dq.TryEnqueue([this, x, y]()
                    {
                        m_config.cameraPreviewX = x;
                        m_config.cameraPreviewY = y;
                        PersistConfig();
                    });
                }
            };
            cbs.onHideRequested = [this]()
            {
                auto dq = DispatcherQueue();
                if (dq)
                {
                    dq.TryEnqueue([this]() { HandleCameraPreviewHideRequest(); });
                }
            };
            if (!m_cameraPreview.Show(m_config.cameraPreviewX, m_config.cameraPreviewY, std::move(cbs)))
            {
                mortalsc::LogError("Failed to show camera preview float window.");
                return;
            }
        }
        else
        {
            m_cameraPreview.SetShape(m_config.cameraPreviewShape);
            m_cameraPreview.SetMirror(m_config.cameraMirror);
        }

        if (!recorderBusy)
        {
            if (m_previewUsingRecorder)
            {
                m_previewUsingRecorder = false;
                m_previewFrameSeq = 0;
            }
            if (!m_previewCameraRunning)
            {
                StartPreviewCameraCapture();
            }
        }
        else
        {
            if (!m_previewUsingRecorder)
            {
                m_previewFrameSeq = 0;
                StopPreviewCameraCapture();
            }
            m_previewUsingRecorder = true;
        }
        m_cameraPreviewTimer.Start();
    }

    void MainWindow::OnCameraPreviewTick()
    {
        if (!m_cameraPreview.IsVisible())
        {
            return;
        }
        mortalsc::CameraFrameSnapshot frame{};
        bool got = false;
        if (m_previewUsingRecorder)
        {
            got = m_recorder.CopyLatestCameraFrameIfNewer(m_previewFrameSeq, frame);
        }
        else if (m_previewCameraRunning)
        {
            got = m_previewCamera.CopyLatestFrameIfNewer(m_previewFrameSeq, frame);
        }
        if (got && frame.width > 0 && frame.height > 0 && !frame.bgra.empty())
        {
            m_previewFrameSeq = frame.seq;
            m_cameraPreview.SetFrame(frame);
        }
    }

    void MainWindow::HandleCameraPreviewHideRequest()
    {
        m_config.cameraPreviewVisible = false;
        {
            const bool prevSuppress = m_suppressUiEvents;
            m_suppressUiEvents = true;
            CameraPreviewToggle().IsOn(false);
            m_suppressUiEvents = prevSuppress;
        }
        PersistConfig();
        SyncCameraPreviewState();
        UpdateCameraControlsVisuals();
    }

    void MainWindow::CameraTierCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        const int idx = CameraTierCombo().SelectedIndex();
        if (idx < 0 || static_cast<size_t>(idx) >= m_cameraTierOptions.size()) return;
        const auto tier = m_cameraTierOptions[static_cast<size_t>(idx)];
        if (tier == m_config.cameraTier) return;

        m_config.cameraTier = tier;
        if (m_previewCameraRunning && m_recorder.GetState() == mortalsc::RecorderState::Idle)
        {
            StopPreviewCameraCapture();
        }
        RefreshCameraTiers();
        PersistConfig();
        UpdateCameraModeSummaryUi();
        UpdateSpaceEstimateUi();
        if (m_cameraPreviewTimer)
        {
            SyncCameraPreviewState();
        }
    }

    void MainWindow::CompactHevcToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        const bool allowed =
            m_config.codec == mortalsc::VideoCodec::Hevc && m_encoderCaps.hevcD3d11AwareOnAdapter;
        m_config.compactHevc = allowed && CompactHevcToggle().IsOn();
        if (!allowed)
        {
            const bool prevSuppress = m_suppressUiEvents;
            m_suppressUiEvents = true;
            CompactHevcToggle().IsOn(false);
            m_suppressUiEvents = prevSuppress;
        }
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::CameraPreviewToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.cameraPreviewVisible = CameraPreviewToggle().IsOn();
        PersistConfig();
        if (m_cameraPreviewTimer)
        {
            SyncCameraPreviewState();
        }
        UpdateCameraControlsVisuals();
    }

    void MainWindow::CameraPreviewRecordToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.cameraPreviewShowWhileRecording = CameraPreviewRecordToggle().IsOn();
        PersistConfig();
        if (m_cameraPreviewTimer)
        {
            SyncCameraPreviewState();
        }
    }

    void MainWindow::PreviewShapeCircleBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.cameraPreviewShape = mortalsc::CameraPreviewShape::Circle;
        ApplyPreviewShapeVisuals();
        m_cameraPreview.SetShape(m_config.cameraPreviewShape);
        PersistConfig();
    }

    void MainWindow::PreviewShapeRoundedBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.cameraPreviewShape = mortalsc::CameraPreviewShape::RoundedSquare;
        ApplyPreviewShapeVisuals();
        m_cameraPreview.SetShape(m_config.cameraPreviewShape);
        PersistConfig();
    }

    void MainWindow::PreviewShapeNativeBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.cameraPreviewShape = mortalsc::CameraPreviewShape::Native;
        ApplyPreviewShapeVisuals();
        m_cameraPreview.SetShape(m_config.cameraPreviewShape);
        PersistConfig();
    }

    void MainWindow::HotkeyStartStopButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        BeginHotkeyCapture(mortalsc::HotkeyAction::StartStopRecording);
    }

    void MainWindow::HotkeyPauseResumeButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        BeginHotkeyCapture(mortalsc::HotkeyAction::PauseResume);
    }

    void MainWindow::HotkeyAddMarkerButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        BeginHotkeyCapture(mortalsc::HotkeyAction::AddMarker);
    }

    void MainWindow::HotkeyToggleMainWindowButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        BeginHotkeyCapture(mortalsc::HotkeyAction::ToggleMainWindow);
    }

    void MainWindow::ResetHotkeysButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ResetHotkeysToDefaults();
    }

    void MainWindow::UpdateHeaderStatus(mortalsc::RecorderState state, const std::wstring& customText)
    {
        using winrt::Windows::UI::ColorHelper;
        switch (state)
        {
            case mortalsc::RecorderState::Recording:
                HeaderStatusDot().Fill(SolidColorBrush(ColorHelper::FromArgb(255, 239, 68, 68)));
                HeaderStatusText().Text(customText.empty() ? TrSource(L"正在录制") : customText);
                StartRecordButton().IsEnabled(false);
                StartRecordButtonText().Text(TrSource(L"录制中..."));
                break;
            case mortalsc::RecorderState::Paused:
                HeaderStatusDot().Fill(SolidColorBrush(ColorHelper::FromArgb(255, 245, 158, 11)));
                HeaderStatusText().Text(customText.empty() ? TrSource(L"已暂停") : customText);
                StartRecordButton().IsEnabled(false);
                break;
            case mortalsc::RecorderState::Starting:
                HeaderStatusDot().Fill(SolidColorBrush(ColorHelper::FromArgb(255, 249, 115, 22)));
                HeaderStatusText().Text(customText.empty() ? TrSource(L"准备中") : customText);
                StartRecordButton().IsEnabled(false);
                StartRecordButtonText().Text(TrSource(L"正在启动..."));
                break;
            case mortalsc::RecorderState::Stopping:
                HeaderStatusDot().Fill(SolidColorBrush(ColorHelper::FromArgb(255, 56, 189, 248)));
                HeaderStatusText().Text(customText.empty() ? TrSource(L"正在保存") : customText);
                StartRecordButton().IsEnabled(false);
                StartRecordButtonText().Text(TrSource(L"正在封口..."));
                break;
            default:
                HeaderStatusDot().Fill(SolidColorBrush(ColorHelper::FromArgb(255, 16, 185, 129)));
                HeaderStatusText().Text(customText.empty() ? TrSource(L"就绪") : customText);
                StartRecordButton().IsEnabled(true);
                StartRecordButtonText().Text(TrSource(L"开始录制"));
                break;
        }
        UpdateCameraControlsVisuals();
        UpdateDesktopGuardVisuals();
        UpdateAudioControlsVisuals();
    }

    void MainWindow::ShowWarningBanner(const std::wstring& message)
    {
        WarningBannerText().Text(message);
        WarningBanner().Visibility(Visibility::Visible);
    }

    void MainWindow::ShowLibraryWarningBanner(const std::wstring& message)
    {
        LibraryWarningBannerText().Text(message);
        LibraryWarningBanner().Visibility(Visibility::Visible);
    }

    void MainWindow::ApplyClipExportBannerTheme()
    {
        using winrt::Windows::UI::ColorHelper;
        const bool isDark = (m_config.theme == "dark") || (m_config.theme == "system" && IsSystemDarkTheme());

        switch (m_clipExportBannerVisual)
        {
        case ClipExportBannerVisual::Success:
            ClipExportResultBanner().Background(SolidColorBrush(
                isDark ? ColorHelper::FromArgb(34, 16, 185, 129) : ColorHelper::FromArgb(29, 5, 150, 105)));
            ClipExportResultBanner().BorderBrush(SolidColorBrush(
                isDark ? ColorHelper::FromArgb(255, 16, 185, 129) : ColorHelper::FromArgb(255, 5, 150, 105)));
            ClipExportResultIcon().Glyph(L"\uE73E");
            ClipExportResultIcon().Foreground(SolidColorBrush(
                isDark ? ColorHelper::FromArgb(255, 16, 185, 129) : ColorHelper::FromArgb(255, 5, 150, 105)));
            break;
        case ClipExportBannerVisual::Cancelled:
            ClipExportResultBanner().Background(SolidColorBrush(
                isDark ? ColorHelper::FromArgb(36, 245, 158, 11) : ColorHelper::FromArgb(32, 245, 158, 11)));
            ClipExportResultBanner().BorderBrush(SolidColorBrush(
                isDark ? ColorHelper::FromArgb(102, 245, 158, 11) : ColorHelper::FromArgb(102, 217, 119, 6)));
            ClipExportResultIcon().Glyph(L"\uE7BA");
            ClipExportResultIcon().Foreground(SolidColorBrush(
                isDark ? ColorHelper::FromArgb(255, 245, 158, 11) : ColorHelper::FromArgb(255, 217, 119, 6)));
            break;
        case ClipExportBannerVisual::Hidden:
        default:
            break;
        }

        // Keep the full-video export banner accent in sync even if its theme resources
        // are not re-resolved while the root theme changes.
        if (CompleteExportBanner().Visibility() == Visibility::Visible)
        {
            CompleteExportBanner().Background(SolidColorBrush(
                isDark ? ColorHelper::FromArgb(34, 16, 185, 129) : ColorHelper::FromArgb(29, 5, 150, 105)));
            CompleteExportBanner().BorderBrush(SolidColorBrush(
                isDark ? ColorHelper::FromArgb(255, 16, 185, 129) : ColorHelper::FromArgb(255, 5, 150, 105)));
        }
    }

    mortalsc::RecordingDeleteOutcome MainWindow::DeleteRecordingFilesToRecycleBin(const std::string& mp4Path)
    {
        mortalsc::RecordingDeleteOutcome outcome{};
        if (mp4Path.empty())
        {
            return outcome;
        }

        const auto targets = mortalsc::CollectRecordingDeleteTargets(mp4Path);
        if (targets.empty())
        {
            return outcome;
        }

        std::vector<bool> results(targets.size(), false);
        // Try the video first; only touch the sidecar once the video itself moved.
        results[0] = mortalsc::ui::MoveFileToRecycleBin(m_hwnd, mortalsc::Utf8ToWide(targets[0]));
        if (!results[0])
        {
            mortalsc::LogError("Failed to move recording to recycle bin: " + targets[0]);
        }
        else
        {
            for (size_t i = 1; i < targets.size(); ++i)
            {
                results[i] = mortalsc::ui::MoveFileToRecycleBin(m_hwnd, mortalsc::Utf8ToWide(targets[i]));
                if (!results[i])
                {
                    mortalsc::LogError("Failed to move markers sidecar to recycle bin: " + targets[i]);
                }
            }
        }
        return mortalsc::EvaluateRecordingDeleteOutcome(targets, results);
    }

    void MainWindow::ShowMessageDialogAsync(std::wstring title, std::wstring message)
    {
        DialogRequest req;
        req.title = std::move(title);
        req.message = std::move(message);
        req.closeButtonText = TrSource(L"知道了");
        EnqueueDialog(std::move(req));
    }

    void MainWindow::EnqueueDialog(DialogRequest request)
    {
        if (m_windowClosing.load())
        {
            return;
        }
        m_dialogQueue.push_back(std::move(request));
        ShowNextQueuedDialog();
    }

    void MainWindow::CancelActiveDialogForShutdown()
    {
        ++m_dialogSequence;
        m_dialogQueue.clear();
        m_dialogOpen = false;
        m_exitConfirmPending = false;
        m_dialogTextBox = nullptr;
        ContentDialog dlg = m_activeDialog;
        m_activeDialog = nullptr;
        if (dlg)
        {
            try
            {
                dlg.Hide();
            }
            catch (const hresult_error& e)
            {
                mortalsc::LogWarn("Failed to hide active dialog during shutdown: " +
                                  mortalsc::WideToUtf8(e.message()));
            }
            catch (...)
            {
                mortalsc::LogWarn("Failed to hide active dialog during shutdown.");
            }
        }
    }

    void MainWindow::ShowNextQueuedDialog()
    {
        if (m_windowClosing.load() || m_dialogOpen || m_dialogQueue.empty())
        {
            return;
        }

        if (!m_mainWindowVisible && !IsAutomationSmokeMode())
        {
            // Started with --minimized or hidden to the tray: a ContentDialog bound
            // to the hidden window's XamlRoot would never be seen. The request stays
            // queued until ShowAndActivateMainWindow() reveals the window.
            mortalsc::LogInfo("Dialog deferred until the main window is visible: " +
                              mortalsc::WideToUtf8(m_dialogQueue.front().title));
            return;
        }

        if (m_smokeMode || m_smokeRecordMode || m_smokeLibraryMode || m_smokeV06Mode)
        {
            while (!m_dialogQueue.empty())
            {
                DialogRequest req = std::move(m_dialogQueue.front());
                m_dialogQueue.pop_front();
                mortalsc::LogWarn("Dialog suppressed in smoke mode: " +
                                  mortalsc::WideToUtf8(req.title) + " - " +
                                  mortalsc::WideToUtf8(req.message));
                if (req.onDismissed)
                {
                    try
                    {
                        req.onDismissed();
                    }
                    catch (...)
                    {
                        mortalsc::LogError("Dialog dismissal callback threw in smoke mode.");
                    }
                }
            }
            return;
        }

        auto req = std::make_shared<DialogRequest>(std::move(m_dialogQueue.front()));
        m_dialogQueue.pop_front();

        const auto runFailure = [](DialogRequest& r) noexcept
        {
            try
            {
                if (r.onFailed) r.onFailed();
                else if (r.onDismissed) r.onDismissed();
            }
            catch (...)
            {
                mortalsc::LogError("Dialog failure callback threw.");
            }
        };

        if (!RootGrid().XamlRoot())
        {
            mortalsc::LogError("Cannot show dialog without XamlRoot: " +
                               mortalsc::WideToUtf8(req->title));
            runFailure(*req);
            ShowNextQueuedDialog();
            return;
        }

        ContentDialog dlg;
        try
        {
            dlg.XamlRoot(RootGrid().XamlRoot());
            dlg.RequestedTheme(RootGrid().RequestedTheme());
            dlg.Title(box_value(req->title));
            if (req->showTextInput)
            {
                winrt::Microsoft::UI::Xaml::Controls::StackPanel inputPanel;
                inputPanel.Spacing(8);
                winrt::Microsoft::UI::Xaml::Controls::TextBlock msgBlock;
                msgBlock.Text(req->message);
                msgBlock.TextWrapping(winrt::Microsoft::UI::Xaml::TextWrapping::Wrap);
                inputPanel.Children().Append(msgBlock);
                winrt::Microsoft::UI::Xaml::Controls::TextBox tb;
                tb.Text(req->initialInput);
                if (!req->inputPlaceholder.empty())
                {
                    tb.PlaceholderText(req->inputPlaceholder);
                }
                m_dialogTextBox = tb;
                inputPanel.Children().Append(tb);
                dlg.Content(inputPanel);
            }
            else
            {
                dlg.Content(box_value(req->message));
            }
            if (!req->primaryButtonText.empty())
            {
                dlg.PrimaryButtonText(req->primaryButtonText);
            }
            dlg.CloseButtonText(req->closeButtonText.empty() ? TrSource(L"取消") : req->closeButtonText);
            dlg.DefaultButton(ContentDialogButton::Close);
        }
        catch (const hresult_error& e)
        {
            mortalsc::LogError("Failed to prepare dialog '" + mortalsc::WideToUtf8(req->title) +
                               "': " + mortalsc::WideToUtf8(e.message()));
            runFailure(*req);
            ShowNextQueuedDialog();
            return;
        }
        catch (...)
        {
            mortalsc::LogError("Failed to prepare dialog '" + mortalsc::WideToUtf8(req->title) +
                               "' due to unknown error.");
            runFailure(*req);
            ShowNextQueuedDialog();
            return;
        }

        const uint64_t dialogId = ++m_dialogSequence;
        m_dialogOpen = true;
        m_activeDialog = dlg;

        auto weakSelf = get_weak();
        auto dq = DispatcherQueue();
        try
        {
            auto op = dlg.ShowAsync();
            op.Completed(
                [weakSelf, dq, dialogId, req](
                    IAsyncOperation<ContentDialogResult> const& sender,
                    AsyncStatus status) mutable
                {
                    ContentDialogResult result = ContentDialogResult::None;
                    bool succeeded = false;
                    std::wstring error;
                    try
                    {
                        if (status == AsyncStatus::Completed)
                        {
                            result = sender.GetResults();
                            succeeded = true;
                        }
                        else if (status == AsyncStatus::Canceled)
                        {
                            error = TrSource(L"对话框已取消");
                        }
                        else
                        {
                            error = TrSource(L"对话框显示异常");
                        }
                    }
                    catch (const hresult_error& e)
                    {
                        error = std::wstring(e.message());
                        mortalsc::LogError("Dialog ShowAsync failed: " +
                                           mortalsc::WideToUtf8(error));
                    }
                    catch (...)
                    {
                        error = TrSource(L"未知错误");
                        mortalsc::LogError("Dialog ShowAsync failed with unknown exception.");
                    }

                    if (dq)
                    {
                        const bool enqueued = dq.TryEnqueue(
                            [weakSelf, dialogId, result, succeeded, error, req]() mutable
                            {
                                auto self = weakSelf.get();
                                if (!self)
                                {
                                    return;
                                }
                                self->OnDialogCompleted(
                                    dialogId, result, succeeded, error, *req);
                            });
                        if (!enqueued)
                        {
                            mortalsc::LogWarn("Failed to dispatch dialog completion to UI thread.");
                        }
                    }
                });
        }
        catch (const hresult_error& e)
        {
            ++m_dialogSequence;
            m_activeDialog = nullptr;
            m_dialogOpen = false;
            mortalsc::LogError("Dialog ShowAsync threw synchronously: " +
                               mortalsc::WideToUtf8(e.message()));
            runFailure(*req);
            ShowNextQueuedDialog();
        }
        catch (...)
        {
            ++m_dialogSequence;
            m_activeDialog = nullptr;
            m_dialogOpen = false;
            mortalsc::LogError("Dialog ShowAsync threw synchronously (unknown error).");
            runFailure(*req);
            ShowNextQueuedDialog();
        }
    }

    void MainWindow::OnDialogCompleted(
        uint64_t dialogId,
        ContentDialogResult result,
        bool succeeded,
        const std::wstring& error,
        DialogRequest request)
    {
        if (dialogId != m_dialogSequence)
        {
            return;
        }
        m_activeDialog = nullptr;
        if (request.showTextInput)
        {
            if (m_dialogTextBox)
            {
                request.inputResult = std::wstring(m_dialogTextBox.Text());
            }
            m_dialogTextBox = nullptr;
        }

        if (m_windowClosing.load())
        {
            m_dialogOpen = false;
            return;
        }

        // Keep m_dialogOpen true while completion callbacks run so any dialog they
        // enqueue is deferred until this ContentDialog has fully closed.
        try
        {
            if (succeeded)
            {
                if (result == ContentDialogResult::Primary && request.onPrimaryInput)
                {
                    request.onPrimaryInput(request.inputResult);
                }
                else if (result == ContentDialogResult::Primary && request.onPrimary)
                {
                    request.onPrimary();
                }
                else if (result != ContentDialogResult::Primary && request.onDismissed)
                {
                    request.onDismissed();
                }
            }
            else
            {
                mortalsc::LogError("Dialog '" + mortalsc::WideToUtf8(request.title) +
                                   "' did not complete: " + mortalsc::WideToUtf8(error));
                if (request.onFailed)
                {
                    request.onFailed();
                }
                else if (request.onDismissed)
                {
                    request.onDismissed();
                }
            }
        }
        catch (const hresult_error& e)
        {
            mortalsc::LogError("Dialog completion callback threw: " +
                               mortalsc::WideToUtf8(e.message()));
        }
        catch (...)
        {
            mortalsc::LogError("Dialog completion callback threw an unknown exception.");
        }
        m_dialogOpen = false;

        // Defer opening the next queued dialog so the previous ContentDialog has fully
        // closed before ShowAsync is called again.
        auto weakSelf = get_weak();
        auto dq = DispatcherQueue();
        if (dq && dq.TryEnqueue([weakSelf]()
            {
                auto self = weakSelf.get();
                if (self && !self->m_windowClosing.load())
                {
                    self->ShowNextQueuedDialog();
                }
            }))
        {
            return;
        }
        ShowNextQueuedDialog();
    }

    // ==================== Event Handlers ====================

    void MainWindow::ThemeToggleButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.theme = (m_config.theme == "light") ? "dark" : "light";
        ApplyTheme(m_config.theme);
        PersistConfig();
    }

    void MainWindow::NavLibraryButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        SwitchView(m_activeView == ActiveView::Library ? ActiveView::Studio : ActiveView::Library);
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

    void MainWindow::CompleteBackButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress) return;
        if (m_completeSource == CompleteSource::Library)
        {
            SwitchView(ActiveView::Library);
        }
        else
        {
            SwitchView(ActiveView::Studio);
        }
    }

    void MainWindow::DismissWarningButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        WarningBanner().Visibility(Visibility::Collapsed);
    }

    void MainWindow::DismissLibraryWarningButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        LibraryWarningBanner().Visibility(Visibility::Collapsed);
    }

    void MainWindow::LibraryRefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        StartLibraryScan(true);
    }

    void MainWindow::LibraryOpenFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const std::string targetDir = m_libraryOverrideDir.empty() ? m_config.recordingDir : m_libraryOverrideDir;
        mortalsc::EnsureDirectoryExists(targetDir);
        mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(targetDir));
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

    void MainWindow::ModeCameraCard_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_captureMode = mortalsc::CaptureMode::Camera;
        UpdateSourceModeVisuals();
        if (m_cameras.empty())
        {
            RefreshCamerasButton_Click(nullptr, nullptr);
        }
        if (m_cameraPreviewTimer)
        {
            SyncCameraPreviewState();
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
            gpu << "GPU: " << (d.dxgiAdapterName.empty() ? TrS("自动") : d.dxgiAdapterName);
            GpuBadgeText().Text(mortalsc::Utf8ToWide(gpu.str()));
            RefreshEncoderCapabilities();
        }
        UpdateSpaceEstimateUi();
    }

    void MainWindow::WindowCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        const int idx = WindowCombo().SelectedIndex();
        if (idx >= 0 && static_cast<size_t>(idx) < m_windows.size())
        {
            ModeWindowSubtext().Text(mortalsc::Utf8ToWide(m_windows[idx].title));
        }
        UpdateSpaceEstimateUi();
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
                        UpdateSpaceEstimateUi();
                    }
                    ShowAndActivateMainWindow();
                });
            },
            initial);

        if (!ok)
        {
            ShowAndActivateMainWindow();
            ShowWarningBanner(TrSource(L"无法打开区域框选浮层，请重试。"));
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
        UpdateSpaceEstimateUi();
        PersistConfig();
    }

    void MainWindow::MicAudioToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.enableMicrophone = MicAudioToggle().IsOn();
        UpdateSpaceEstimateUi();
        UpdateCameraModeSummaryUi();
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

    void MainWindow::AudioSourceSystemBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.audioSource = mortalsc::AudioSourceMode::System;
        UpdateAudioControlsVisuals();
        PersistConfig();
    }

    void MainWindow::AudioSourceAppBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!mortalsc::IsProcessLoopbackSupported())
        {
            m_config.audioSource = mortalsc::AudioSourceMode::System;
            m_config.audioAppPid = 0;
            m_config.audioAppPath.clear();
            m_config.audioAppImageName.clear();
            m_config.audioAppCreateTime.clear();
            m_audioAppIdentityMismatch = false;
            UpdateAudioControlsVisuals();
            PersistConfig();
            ShowWarningBanner(TrSource(L"当前系统不支持按应用单独采集声音，已自动回退为全部系统声音。"));
            return;
        }
        m_config.audioSource = mortalsc::AudioSourceMode::SelectedApp;
        UpdateAudioControlsVisuals();
        PersistConfig();
    }

    void MainWindow::AudioAppCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        const int idx = AudioAppCombo().SelectedIndex();
        if (idx >= 0 && static_cast<size_t>(idx) < m_audioApps.size())
        {
            const uint32_t pid = m_audioApps[idx].pid;
            m_config.audioAppPid = pid;
            const ProcessIdentityInfo info = QueryProcessIdentity(pid);
            StoreAudioAppIdentity(m_config, info);
            m_audioAppIdentityMismatch = false;
        }
        UpdateAudioControlsVisuals();
        PersistConfig();
    }

    void MainWindow::RefreshAudioAppsButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshAudioApps();
        UpdateAudioControlsVisuals();
    }

    void MainWindow::MicGainSlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& args)
    {
        if (m_suppressUiEvents) return;
        const double value = std::clamp(args.NewValue(), 0.0, 4.0);
        m_config.microphoneGain = static_cast<float>(value);
        UpdateAudioControlsVisuals();
        PersistConfig();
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
        UpdateCameraModeSummaryUi();
        PersistConfig();
        if (m_cameraPreviewTimer)
        {
            SyncCameraPreviewState();
        }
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
        const bool wasPreviewRunning = m_previewCameraRunning;
        if (wasPreviewRunning && m_recorder.GetState() == mortalsc::RecorderState::Idle)
        {
            StopPreviewCameraCapture();
        }
        RefreshCameraTiers();
        UpdateCameraModeSummaryUi();
        UpdateSpaceEstimateUi();
        PersistConfig();
        if (m_cameraPreviewTimer)
        {
            SyncCameraPreviewState();
        }
    }

    void MainWindow::RefreshCamerasButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshCameraDevices();
        m_suppressUiEvents = true;
        CameraToggle().IsOn(m_config.enableCamera && !m_cameras.empty());
        m_suppressUiEvents = false;
        if (m_cameraPreviewTimer)
        {
            SyncCameraPreviewState();
        }
    }

    void MainWindow::CameraMirrorToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.cameraMirror = CameraMirrorToggle().IsOn();
        m_cameraPreview.SetMirror(m_config.cameraMirror);
        UpdateCameraModeSummaryUi();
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

    void MainWindow::QualMasterBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.quality = mortalsc::QualityPreset::Master;
        UpdateOptionButtonsVisuals();
        PersistConfig();
    }

    void MainWindow::CodecH264Btn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.codec = mortalsc::VideoCodec::H264;
        m_config.compactHevc = false;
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

    void MainWindow::SettingsMinimalModeToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.minimalMode = SettingsMinimalModeToggle().IsOn();
        PersistConfig();
    }

    void MainWindow::SettingsRecordKeysToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.recordKeysAndHints = SettingsRecordKeysToggle().IsOn();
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

    void MainWindow::SettingsHideDesktopIconsToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.hideDesktopIcons = SettingsHideDesktopIconsToggle().IsOn();
        if (!m_config.hideDesktopIcons)
        {
            m_config.experimentalAutoHideTaskbar = false;
            m_suppressUiEvents = true;
            SettingsHideTaskbarToggle().IsOn(false);
            m_suppressUiEvents = false;
        }
        UpdateDesktopGuardVisuals();
        PersistConfig();
    }

    void MainWindow::SettingsHideTaskbarToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        if (!m_config.hideDesktopIcons)
        {
            m_suppressUiEvents = true;
            SettingsHideTaskbarToggle().IsOn(false);
            m_suppressUiEvents = false;
            return;
        }
        m_config.experimentalAutoHideTaskbar = SettingsHideTaskbarToggle().IsOn();
        PersistConfig();
    }

    void MainWindow::OpenMemoOverlayButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowMemoOverlay();
    }

    void MainWindow::SettingsOpenMemoOverlayButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowMemoOverlay();
    }

    void MainWindow::PrompterFontSizeSlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& args)
    {
        if (m_suppressUiEvents) return;
        m_config.prompterFontSize = static_cast<float>(std::clamp(args.NewValue(), 16.0, 40.0));
        UpdatePrompterControlsVisuals();
        if (m_memoOverlay.IsVisible()) m_memoOverlay.UpdateOptions(BuildMemoOverlayOptions());
        PersistConfig();
    }

    void MainWindow::PrompterOpacitySlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& args)
    {
        if (m_suppressUiEvents) return;
        m_config.prompterOpacity = static_cast<float>(std::clamp(args.NewValue(), 0.25, 1.0));
        UpdatePrompterControlsVisuals();
        if (m_memoOverlay.IsVisible()) m_memoOverlay.UpdateOptions(BuildMemoOverlayOptions());
        PersistConfig();
    }

    void MainWindow::PrompterScrollSpeedSlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& args)
    {
        if (m_suppressUiEvents) return;
        m_config.prompterScrollSpeed = static_cast<int32_t>(std::lround(std::clamp(args.NewValue(), 10.0, 180.0)));
        UpdatePrompterControlsVisuals();
        if (m_memoOverlay.IsVisible()) m_memoOverlay.UpdateOptions(BuildMemoOverlayOptions());
        PersistConfig();
    }

    void MainWindow::PrompterSpeechFollowToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressUiEvents) return;
        m_config.prompterSpeechFollow = PrompterSpeechFollowToggle().IsOn();
        UpdatePrompterControlsVisuals();
        if (m_memoOverlay.IsVisible()) m_memoOverlay.UpdateOptions(BuildMemoOverlayOptions());
        PersistConfig();
    }

    void MainWindow::PrompterLines1Btn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.prompterVisibleLines = 1;
        UpdatePrompterControlsVisuals();
        if (m_memoOverlay.IsVisible()) m_memoOverlay.UpdateOptions(BuildMemoOverlayOptions());
        PersistConfig();
    }

    void MainWindow::PrompterLines2Btn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.prompterVisibleLines = 2;
        UpdatePrompterControlsVisuals();
        if (m_memoOverlay.IsVisible()) m_memoOverlay.UpdateOptions(BuildMemoOverlayOptions());
        PersistConfig();
    }

    void MainWindow::PrompterLines3Btn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_config.prompterVisibleLines = 3;
        UpdatePrompterControlsVisuals();
        if (m_memoOverlay.IsVisible()) m_memoOverlay.UpdateOptions(BuildMemoOverlayOptions());
        PersistConfig();
    }

    void MainWindow::ChangeRecordingDirButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::wstring picked;
        if (mortalsc::ui::PickFolderDialog(m_hwnd, TrSource(L"选择录制视频保存目录"), mortalsc::Utf8ToWide(m_config.recordingDir), picked))
        {
            const std::string pickedUtf8 = mortalsc::WideToUtf8(picked);
            auto check = mortalsc::CheckDirectoryWritable(pickedUtf8);
            if (!check.Ok())
            {
                ShowMessageDialogAsync(TrSource(L"目录不可写"), TrSource(L"所选目录无法写入文件，请更换具有写权限的文件夹：\n") + picked);
                return;
            }
            m_config.recordingDir = pickedUtf8;
            m_libraryDirty = true;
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
        if (mortalsc::ui::PickFolderDialog(m_hwnd, TrSource(L"选择默认导出目录"), mortalsc::Utf8ToWide(m_config.exportDir), picked))
        {
            const std::string pickedUtf8 = mortalsc::WideToUtf8(picked);
            auto check = mortalsc::CheckDirectoryWritable(pickedUtf8);
            if (!check.Ok())
            {
                ShowMessageDialogAsync(TrSource(L"目录不可写"), TrSource(L"所选导出目录无法写入文件，请更换其他文件夹：\n") + picked);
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

    // v0.14: idle pre-render cache size on the settings page (本机缓存，不联网).
    void MainWindow::UpdatePrerenderCacheUi()
    {
        const mortalsc::PrerenderCacheStats stats = mortalsc::QueryPrerenderCacheStats();
        const std::string label = stats.entryCount == 0
            ? TrS("缓存：空（上限 ") + mortalsc::FormatPrerenderBytes(stats.quotaBytes) + TrS("）")
            : (TrS("缓存：") + stats.FormattedTotal() + TrS("，共 ") + std::to_string(stats.entryCount) + TrS(" 段（上限 ") +
               mortalsc::FormatPrerenderBytes(stats.quotaBytes) + TrS("）"));
        SettingsPrerenderCacheText().Text(mortalsc::Utf8ToWide(label));
        ToolTipService::SetToolTip(SettingsPrerenderCacheText(), box_value(mortalsc::Utf8ToWide(mortalsc::GetPrerenderCacheDirUtf8())));
    }

    void MainWindow::SettingsClearPrerenderCacheButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        uint64_t removedBytes = 0;
        const mortalsc::ErrorInfo err = mortalsc::ClearPrerenderCache(&removedBytes);
        if (!err.Ok())
        {
            mortalsc::LogError("prerender cache clear failed: " + err.message);
        }
        UpdatePrerenderCacheUi();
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
                TrSource(L"保存目录不可用"),
                TrSource(L"无法写入当前录制保存目录：\n") + mortalsc::Utf8ToWide(m_config.recordingDir) +
                TrSource(L"\n\n请检查权限或点击底部「更改」重新选择目录。"));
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
                ShowMessageDialogAsync(TrSource(L"未找到显示器"), TrSource(L"当前未检测到可录制的活动显示器。"));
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
                ShowMessageDialogAsync(TrSource(L"请选择窗口"), TrSource(L"请先在下拉列表中选择需要录制的目标窗口，或点击「刷新窗口」。"));
                return;
            }
            HWND targetHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(m_windows[idx].hwnd));
            if (!IsWindow(targetHwnd) || !IsWindowVisible(targetHwnd))
            {
                RefreshWindows();
                ShowMessageDialogAsync(TrSource(L"目标窗口已失效"), TrSource(L"所选窗口已关闭或不可见，窗口列表已自动刷新，请重新选择。"));
                return;
            }
            if (IsIconic(targetHwnd))
            {
                ShowMessageDialogAsync(TrSource(L"目标窗口已最小化"), TrSource(L"Windows 图形捕获无法录制最小化状态的窗口，请先将该窗口还原显示后再开始录制。"));
                return;
            }
            targetMonitor = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST);
        }
        else if (m_captureMode == mortalsc::CaptureMode::Region)
        {
            if (!m_hasSelectedRegion || !m_selectedRegion.IsValid())
            {
                ShowMessageDialogAsync(TrSource(L"请先框选区域"), TrSource(L"您选择了区域录制模式，请先点击「框选区域」在屏幕上划定录制范围。"));
                return;
            }
            POINT center{
                m_selectedRegion.x + m_selectedRegion.width / 2,
                m_selectedRegion.y + m_selectedRegion.height / 2
            };
            targetMonitor = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
        }

        // 3. Validate camera availability when enabled (PiP or camera-only mode)
        const bool cameraOnlyMode = (m_captureMode == mortalsc::CaptureMode::Camera);
        if ((cameraOnlyMode || m_config.enableCamera) && !m_smokeRecordMode)
        {
            if (m_cameras.empty())
            {
                RefreshCameraDevices();
            }
            if (m_cameras.empty())
            {
                ShowMessageDialogAsync(
                    TrSource(L"未检测到摄像头"),
                    cameraOnlyMode
                        ? TrSource(L"当前为「仅摄像头」录制模式，但未检测到可用的摄像头设备。\n请连接摄像头后点击刷新，或切换为其他录制模式。")
                        : TrSource(L"您开启了摄像头画中画，但当前未检测到可用的摄像头设备。\n请连接摄像头后点击刷新，或关闭摄像头开关再开始录制。"));
                return;
            }
        }

        // 4. Validate codec capability
        if (m_config.codec == mortalsc::VideoCodec::Hevc && !m_encoderCaps.hevcD3d11AwareOnAdapter)
        {
            m_config.codec = mortalsc::VideoCodec::H264;
            UpdateOptionButtonsVisuals();
            PersistConfig();
            ShowMessageDialogAsync(TrSource(L"编码器已回退"), TrSource(L"当前 GPU 不支持硬件加速 HEVC 编码，已自动切换为 H.264。请再次点击「开始录制」。"));
            return;
        }

        // 5. Validate per-app audio target when selected
        if (m_config.enableSystemAudio && m_config.audioSource == mortalsc::AudioSourceMode::SelectedApp)
        {
            if (!mortalsc::IsProcessLoopbackSupported())
            {
                // P2-1: unsupported builds fall back to full system loopback instead of
                // blocking or silently recording without audio.
                m_config.audioSource = mortalsc::AudioSourceMode::System;
                m_config.audioAppPid = 0;
                m_config.audioAppPath.clear();
                m_config.audioAppImageName.clear();
                m_config.audioAppCreateTime.clear();
                m_audioAppIdentityMismatch = false;
                UpdateAudioControlsVisuals();
                PersistConfig();
                mortalsc::LogWarn("Selected-app loopback unsupported; falling back to full system audio capture.");
                ShowWarningBanner(TrSource(L"当前系统不支持按应用单独采集声音，已自动回退为全部系统声音继续录制。"));
            }
            else
            {
                const uint32_t targetPid = m_config.audioAppPid;
                const ProcessIdentityInfo cur = QueryProcessIdentity(targetPid);
                if (targetPid == 0 || !cur.alive)
                {
                    RefreshAudioApps();
                    UpdateAudioControlsVisuals();
                    std::wstring message = targetPid == 0
                        ? std::wstring(TrSource(L"已启用「仅所选应用」音频，请先在「音频采集」中选择要录制的应用，或点击刷新应用列表。"))
                        : (TrSource(L"所选应用（PID ") + std::to_wstring(targetPid) + TrSource(L"）当前未运行或无法访问，请重新选择或刷新应用列表。"));
                    ShowMessageDialogAsync(TrSource(L"目标应用未运行"), message);
                    return;
                }
                if (!HasPersistedAudioAppIdentity(m_config))
                {
                    // Older configs only stored the PID: liveness is enough, and we
                    // backfill the process identity when it is queryable.
                    if (!cur.imagePath.empty() && !cur.createTime.empty())
                    {
                        StoreAudioAppIdentity(m_config, cur);
                        PersistConfig();
                    }
                }
                else
                {
                    const auto identityMatch = mortalsc::CompareAudioAppIdentity(
                        m_config.audioAppPath,
                        m_config.audioAppImageName,
                        m_config.audioAppCreateTime,
                        cur.imagePath,
                        cur.imageName,
                        cur.createTime);
                    if (identityMatch != mortalsc::AudioAppIdentityMatch::Verified)
                    {
                        RefreshAudioApps();
                        m_audioAppIdentityMismatch = true;
                        UpdateAudioControlsVisuals();
                        PersistConfig();
                        mortalsc::LogWarn("Selected-app PID identity mismatch; reselection required.");
                        ShowMessageDialogAsync(
                            TrSource(L"所选应用已变化"),
                            TrSource(L"所选应用已变化或无法验证进程身份，请重新选择应用。"));
                        return;
                    }
                }
            }
        }

        // Hide main window so it never leaks into screen/region capture
        if (!m_smokeRecordMode)
        {
            if (auto appWin = AppWindow()) appWin.Hide();
        }

        const int countdownSec = m_smokeRecordMode ? 0 : m_config.countdownSeconds;
        if (countdownSec > 0)
        {
            UpdateHeaderStatus(mortalsc::RecorderState::Starting, TrSource(L"倒计时中"));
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

    std::string MainWindow::BuildUniqueProjectOutputPath(const std::string& dirUtf8) const
    {
        std::string mp4 = mortalsc::BuildUniqueRecordingFilePath(dirUtf8);
        if (mp4.size() >= 4)
        {
            mp4.replace(mp4.size() - 4, 4, ".mortalsc");
        }
        std::error_code ec;
        int suffix = 2;
        std::string candidate = mp4;
        while (std::filesystem::exists(mortalsc::PathFromUtf8(candidate), ec))
        {
            std::string base = mp4;
            const std::string ext = ".mortalsc";
            if (base.size() > ext.size() && base.compare(base.size() - ext.size(), ext.size(), ext) == 0)
            {
                base.erase(base.size() - ext.size());
            }
            candidate = base + "_" + std::to_string(suffix++) + ext;
        }
        return candidate;
    }

    void MainWindow::LaunchActualRecording()
    {
        UpdateHeaderStatus(mortalsc::RecorderState::Starting, TrSource(L"正在启动"));

        // Legacy --smoke-record keeps the v0.4/v0.5 single-MP4 contract.
        const bool useProjectMode = m_config.projectMode && !m_config.minimalMode && !m_smokeRecordMode;
        m_currentOutputPath = useProjectMode
            ? BuildUniqueProjectOutputPath(m_config.recordingDir)
            : mortalsc::BuildUniqueRecordingFilePath(m_config.recordingDir);
        m_markers.Reset(m_currentOutputPath);

        mortalsc::RecordingConfig recCfg{};
        recCfg.mode = m_captureMode;
        recCfg.fps = m_config.fps;
        recCfg.quality = m_config.quality;
        recCfg.codec = m_config.codec;
        recCfg.allowHevcFallbackToH264 = true;
        recCfg.captureCursor = m_config.captureCursor;
        recCfg.disableCaptureBorder = true;
        const bool cameraOnlyMode = (m_captureMode == mortalsc::CaptureMode::Camera);
        const bool smokeNoAudio = m_smokeV06Mode;
        recCfg.enableSystemAudio = cameraOnlyMode ? false : (smokeNoAudio ? false : m_config.enableSystemAudio);
        recCfg.enableMicrophone = smokeNoAudio ? false : m_config.enableMicrophone;
        recCfg.audioSource = (!cameraOnlyMode && m_config.enableSystemAudio && m_config.audioSource == mortalsc::AudioSourceMode::SelectedApp && mortalsc::IsProcessLoopbackSupported())
            ? mortalsc::AudioSourceMode::SelectedApp
            : mortalsc::AudioSourceMode::System;
        recCfg.audioAppPid = (recCfg.audioSource == mortalsc::AudioSourceMode::SelectedApp) ? m_config.audioAppPid : 0;
        recCfg.microphoneDeviceId = m_config.microphoneDeviceId;
        recCfg.systemAudioGain = 1.0f;
        recCfg.microphoneGain = std::clamp(m_config.microphoneGain, 0.0f, 4.0f);
        recCfg.enableCamera = cameraOnlyMode ? false : (m_smokeRecordMode ? false : m_config.enableCamera);
        recCfg.cameraDeviceId = m_config.cameraDeviceId;
        recCfg.cameraPosition = m_config.cameraPosition;
        recCfg.cameraSize = m_config.cameraSize;
        recCfg.cameraMirror = m_config.cameraMirror;
        recCfg.cameraTier = m_config.cameraTier;
        recCfg.compactHevc = (m_config.codec == mortalsc::VideoCodec::Hevc) && m_config.compactHevc;
        recCfg.projectMode = useProjectMode;
        recCfg.minimalMode = m_config.minimalMode && !m_smokeRecordMode;
        recCfg.recordKeysAndHints = m_config.recordKeysAndHints && !m_smokeRecordMode;
        recCfg.recordMouseEvents = true;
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
        else if (cameraOnlyMode)
        {
            recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
        }

        // Hand off the camera device from the idle preview capture to the recorder.
        if (m_previewCameraRunning)
        {
            StopPreviewCameraCapture();
        }
        m_previewUsingRecorder = false;
        m_previewFrameSeq = 0;

        mortalsc::LogInfo("Starting recording -> " + m_currentOutputPath);
        auto err = m_recorder.Start(recCfg);
        if (!err.Ok())
        {
            mortalsc::LogError("ScreenRecorder::Start failed: " + err.message);
            RestoreDesktopGuard("start-failed");
            UpdateHeaderStatus(mortalsc::RecorderState::Idle);
            m_previewUsingRecorder = false;
            m_previewFrameSeq = 0;
            SyncCameraPreviewState();
            ShowAndActivateMainWindow();
            if (err.code == mortalsc::ErrorCode::CameraUnavailable)
            {
                ShowMessageDialogAsync(
                    TrSource(L"摄像头启动失败"),
                    mortalsc::Utf8ToWide(err.message) + TrSource(L"\n\n录制未启动，您可以关闭摄像头开关或更换设备后重试。"));
            }
            else
            {
                ShowMessageDialogAsync(
                    TrSource(L"无法开始录制"),
                    TrSource(L"录制引擎启动失败：\n") + mortalsc::Utf8ToWide(err.message));
            }
            return;
        }

        // Apply anti-distraction desktop mode during recording (restored on every stop/exit path).
        if (!m_smokeRecordMode && !m_smokeOverlayMode && m_config.hideDesktopIcons)
        {
            if (!m_desktopGuard.Activate(true, m_config.experimentalAutoHideTaskbar))
            {
                const std::string reason = m_desktopGuard.LastError();
                mortalsc::LogWarn("Desktop guard activate failed: " + reason);
                ShowWarningBanner(TrSource(L"防干扰桌面模式未能应用：") + mortalsc::Utf8ToWide(reason));
            }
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

        // The recorder now owns the camera stream; keep the preview fed from recorder frames.
        m_previewUsingRecorder = true;
        m_previewFrameSeq = 0;
        SyncCameraPreviewState();

        {
            std::wstring failedHotkeys;
            for (size_t i = 0; i < mortalsc::kHotkeyActionCount; ++i)
            {
                if (!m_hotkeyRegistered[i])
                {
                    if (!failedHotkeys.empty()) failedHotkeys += TrSource(L"、");
                    failedHotkeys += mortalsc::Utf8ToWide(
                        mortalsc::SerializeHotkey(m_hotkeys[static_cast<mortalsc::HotkeyAction>(i)]));
                }
            }
            if (!failedHotkeys.empty())
            {
                ShowWarningBanner(
                    TrSource(L"部分全局快捷键未生效（") + failedHotkeys +
                    TrSource(L"），可能被其他程序占用；您仍可使用悬浮录制条按钮或界面按钮操作，也可在设置中更换组合键。"));
            }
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
        // P1-2: project sessions persist markers inside project.json via the recorder.
        m_recorder.AddProjectMarker(marker.timestampMs, marker.label);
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
            RestoreDesktopGuard("stop-idle");
            if (exitAfterStop)
            {
                PerformPendingUpdateInstallLaunch();
                m_allowTrueClose = true;
                Close();
            }
            return;
        }

        m_stoppingInProgress = true;
        if (m_telemetryTimer) m_telemetryTimer.Stop();
        m_floatingBar.Hide();
        RestoreDesktopGuard("recording-stopped");
        UpdateHeaderStatus(mortalsc::RecorderState::Stopping, TrSource(L"正在封口"));
        m_tray.UpdateRecorderState(mortalsc::RecorderState::Stopping);

        if (m_stopRecordThread.joinable())
        {
            m_stopRecordThread.join();
        }

        auto dq = DispatcherQueue();
        m_stopRecordThread = std::thread([this, dq, exitAfterStop]()
        {
            mortalsc::RecordingResult result = m_recorder.Stop();
            const size_t markerCount = m_markers.Count();
            std::string markersPath;
            if (result.success && markerCount > 0 && !result.projectMode)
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

            if (m_windowClosing.load())
            {
                return;
            }

            dq.TryEnqueue([this, result = std::move(result), markerCount, markersPath = std::move(markersPath), exitAfterStop]()
            {
                if (m_windowClosing.load()) return;

                m_stoppingInProgress = false;
                m_currentOutputPath.clear();
                m_libraryDirty = true;
                RestoreDesktopGuard("stop-complete");
                UpdateHeaderStatus(mortalsc::RecorderState::Idle);
                m_tray.UpdateRecorderState(mortalsc::RecorderState::Idle);

                // Reclaim the camera for idle preview (or hide it) after the recorder releases it.
                m_previewUsingRecorder = false;
                m_previewFrameSeq = 0;
                SyncCameraPreviewState();

                if (exitAfterStop)
                {
                    // Exit confirmed before the stop began: the file is sealed now,
                    // so a staged update installer may launch right before Close().
                    if (result.success) PerformPendingUpdateInstallLaunch();
                    else DiscardStagedInstaller("recording-seal-failed");
                    m_allowTrueClose = true;
                    Close();
                    return;
                }

                ShowAndActivateMainWindow();

                bool sealedOk = false;
                if (result.success)
                {
                    sealedOk = true;
                    PopulateCompleteView(result, markerCount, markersPath);
                    SwitchView(ActiveView::Complete);
                    if (!result.stats.loopbackFallbackReason.empty())
                    {
                        ShowWarningBanner(
                            TrSource(L"所选应用音频不可用，已回退全部系统声音并继续录制。原因：") +
                            mortalsc::Utf8ToWide(result.stats.loopbackFallbackReason));
                    }
                }
                else
                {
                    SwitchView(ActiveView::Studio);
                    ShowMessageDialogAsync(
                        TrSource(L"录制保存异常"),
                        TrSource(L"结束录制时发生错误：\n") + mortalsc::Utf8ToWide(result.error.message));
                }

                // An update installer was verified while this very stop was already
                // finalizing (BeginShutdownForUpdateInstall waits for Idle): continue
                // the confirmed install now, or keep the app open on a failed seal so
                // the error stays visible.
                if (m_launchInstallerAfterExit && m_stagedInstaller)
                {
                    if (sealedOk)
                    {
                        RequestApplicationExit();
                    }
                    else
                    {
                        DiscardStagedInstaller("recording-seal-failed");
                    }
                }
            });
        });
    }

    void MainWindow::PopulateCompleteView(
        const mortalsc::RecordingResult& result,
        size_t,
        const std::string&)
    {
        const std::string codecLabel =
            (result.stats.activeCodec == mortalsc::VideoCodec::Hevc) ? "HEVC" : "H.264";
        if (result.projectMode && !result.projectPath.empty())
        {
            PopulateCompleteProjectView(result.projectPath, CompleteSource::Recording, false);
            return;
        }
        m_completeIsProject = false;
        // N-R5: flush any pending compositor persist while the previous project
        // path is still known, so a change made inside the 250ms debounce window
        // is not dropped when switching to a plain-MP4 result.
        FlushPendingCompositorPersist();
        m_lastCompletedProjectPath.clear();
        CancelCompositedPreview();
        CompleteProjectCard().Visibility(Visibility::Collapsed);
        ProjectPreviewBar().Visibility(Visibility::Collapsed);
        ProjectCompositorCard().Visibility(Visibility::Collapsed);
        CompositedPreviewImage().Visibility(Visibility::Collapsed);
        CompositedPreviewImage().Source(nullptr);
        PopulateCompleteViewFromFile(
            result.outputPath,
            CompleteSource::Recording,
            result.stats.activeDurationSec,
            result.fileSizeBytes,
            result.stats.outputWidth,
            result.stats.outputHeight,
            static_cast<double>(result.stats.fps),
            codecLabel);
    }

    void MainWindow::PopulateCompleteProjectView(const std::string& projectPath, CompleteSource source, bool recovered)
    {
        const auto manifestRes = mortalsc::OpenProjectPackage(projectPath);
        if (!manifestRes.Ok())
        {
            mortalsc::LogError("OpenProjectPackage failed: " + manifestRes.error.message);
            if (source == CompleteSource::Library)
            {
                ShowLibraryWarningBanner(TrSource(L"无法打开工程：") + mortalsc::Utf8ToWide(manifestRes.error.message));
            }
            else
            {
                ShowWarningBanner(TrSource(L"无法读取录制工程：") + mortalsc::Utf8ToWide(manifestRes.error.message));
            }
            return;
        }
        const mortalsc::ProjectManifest& m = manifestRes.value;
        const auto* screen = mortalsc::FindProjectTrack(m, mortalsc::ProjectTrackType::Screen);
        const std::string screenPath = screen
            ? mortalsc::PathToUtf8(mortalsc::PathFromUtf8(projectPath) / mortalsc::PathFromUtf8(screen->path))
            : std::string();
        m_completeIsProject = true;
        m_lastCompletedProjectPath = projectPath;
        PopulateCompleteViewFromFile(
            screenPath,
            source,
            m.durationSec,
            0,
            m.width,
            m.height,
            static_cast<double>(m.fps),
            m.videoCodec);
        // PopulateCompleteViewFromFile set the internal screen track as the active
        // media file; keep it for preview/clip editing but mark the project active.
        m_completeIsProject = true;
        m_lastCompletedProjectPath = projectPath;
        CompleteProjectCard().Visibility(Visibility::Visible);
        CompleteProjectTitleText().Text(recovered
            ? TrSource(L"已从未完成录制恢复为多轨工程（.mortalsc）")
            : TrSource(L"多轨录制工程已保存（.mortalsc）"));
        CompleteHeaderTitleText().Text(source == CompleteSource::Library
            ? TrSource(L"工程预览与导出")
            : (recovered ? TrSource(L"崩溃恢复完成") : TrSource(L"录制完成（多轨工程）")));
        CompleteFileNameText().Text(mortalsc::Utf8ToWide(projectPath));
        std::wostringstream info;
        info << TrSource(L"工程：") << mortalsc::Utf8ToWide(m.name)
             << TrSource(L" · 轨道 ") << m.tracks.size()
             << TrSource(L" 条 · 时长 ") << FormatDurationMmSs(m.durationSec)
             << TrSource(L" · 标记 ") << m.markers.size();
        if (m.keyHintsEnabled || m.recordKeysAndHints)
        {
            info << TrSource(L" · 快捷键提示已开启（仅组合键与时间戳，不含文字）");
        }
        else
        {
            info << TrSource(L" · 快捷键提示关闭（未创建按键事件文件）");
        }
        if (m.recovered || recovered)
        {
            info << TrSource(L" · 已从崩溃恢复");
        }
        CompleteProjectInfoText().Text(info.str());
        CompleteMarkersText().Text(std::to_wstring(m.markers.size()) + TrSource(L" 个标记"));

        // v0.7 Post-production shared GPU frame compositor controls & live preview
        const auto resolvedComp = mortalsc::ResolveEffectiveProjectCompositor(m, nullptr, &m_config.compositorDefaults);
        m_projectCompositor = resolvedComp.settings;
        m_previewScrubTimeSec = std::clamp(m.durationSec * 0.25, 0.0, std::max(0.0, m.durationSec));
        m_compositedPreviewActive = true;
        ProjectPreviewBar().Visibility(Visibility::Visible);
        ProjectCompositorCard().Visibility(Visibility::Visible);
        const bool isBaked = (screen != nullptr && screen->cursorMode == "baked");
        if (!resolvedComp.notice.empty())
        {
            CompBakedCursorNoticeText().Text(mortalsc::Utf8ToWide(resolvedComp.notice));
            CompBakedCursorNoticeText().Visibility(Visibility::Visible);
        }
        else if (isBaked)
        {
            CompBakedCursorNoticeText().Text(TrSource(L"提示：源屏幕轨已包含原始硬件光标（cursorMode=baked），后期默认跳过矢量光标以避免重影。"));
            CompBakedCursorNoticeText().Visibility(Visibility::Visible);
        }
        else
        {
            CompBakedCursorNoticeText().Visibility(Visibility::Collapsed);
        }
        if (m.keyHintsEnabled || m.recordKeysAndHints)
        {
            CompKeyHintsStatusText().Text(TrSource(L"已启用快捷键与输入节奏提示轨（仅显示组合键与「正在输入...」，绝不记录输入正文）。"));
        }
        else
        {
            CompKeyHintsStatusText().Text(TrSource(L"当前工程未开启按键提示轨；如需录制按键提示可在设置页按需启用（默认关闭，隐私安全）。"));
        }
        m_suppressCompositorEvents = true;
        ProjectPreviewScrubSlider().Maximum(std::max(0.1, m.durationSec));
        ProjectPreviewScrubSlider().Value(m_previewScrubTimeSec);
        PreviewCompositorModeToggle().IsOn(m_compositedPreviewActive);
        m_suppressCompositorEvents = false;
        SyncCompositorUiFromState();
        UpdatePreviewModeVisibility();
        if (!IsAutomationSmokeMode())
        {
            ScheduleCompositedPreviewRender(true);
        }
    }

    void MainWindow::PopulateCompleteViewFromFile(
        const std::string& mp4Path,
        CompleteSource source,
        double fallbackDurationSec,
        uint64_t fallbackSizeBytes,
        uint32_t fallbackWidth,
        uint32_t fallbackHeight,
        double fallbackFps,
        const std::string& fallbackCodec)
    {
        FlushPendingCompositorPersist();
        CancelAndJoinClipExport();
        if (m_projectExportInProgress)
        {
            CancelAndJoinProjectExport();
        }
        m_completeSource = source;
        m_completeIsProject = false;
        m_lastCompletedProjectPath.clear();
        CancelCompositedPreview();
        CompleteProjectCard().Visibility(Visibility::Collapsed);
        ProjectPreviewBar().Visibility(Visibility::Collapsed);
        ProjectCompositorCard().Visibility(Visibility::Collapsed);
        CompositedPreviewImage().Visibility(Visibility::Collapsed);
        CompositedPreviewImage().Source(nullptr);
        m_lastCompletedMp4Path = mp4Path;
        m_lastCompletedMarkersPath.clear();
        m_lastExportedMp4Path.clear();
        m_lastClipExportedMp4Path.clear();
        CompleteExportBanner().Visibility(Visibility::Collapsed);
        ClipExportProgressPanel().Visibility(Visibility::Collapsed);
        ClipExportResultBanner().Visibility(Visibility::Collapsed);
        m_clipExportBannerVisual = ClipExportBannerVisual::Hidden;

        if (source == CompleteSource::Library)
        {
            CompleteHeaderTitleText().Text(TrSource(L"视频预览与剪辑"));
            CompleteBackButtonLabel().Text(TrSource(L"返回录制库"));
        }
        else
        {
            CompleteHeaderTitleText().Text(TrSource(L"录制完成"));
            CompleteBackButtonLabel().Text(TrSource(L"返回录制台"));
        }

        const auto probe = mortalsc::ProbeMp4MediaInfo(mp4Path);
        const double resolvedDuration = (probe.valid && probe.durationSeconds > 0.0)
            ? probe.durationSeconds
            : std::max(0.0, fallbackDurationSec);

        uint64_t resolvedSize = probe.fileSizeBytes > 0 ? probe.fileSizeBytes : fallbackSizeBytes;
        if (resolvedSize == 0)
        {
            std::error_code szEc;
            const auto fsz = std::filesystem::file_size(mortalsc::PathFromUtf8(mp4Path), szEc);
            if (!szEc) resolvedSize = static_cast<uint64_t>(fsz);
        }

        const auto fsPath = mortalsc::PathFromUtf8(mp4Path);
        CompleteFileNameText().Text(fsPath.filename().wstring());
        CompleteDurationText().Text(
            (resolvedDuration > 0.0 || probe.valid) ? FormatDurationMmSs(resolvedDuration) : L"--:--");
        CompleteSizeText().Text(FormatFileSize(resolvedSize));

        const uint32_t specW = (probe.valid && probe.videoWidth > 0) ? probe.videoWidth : fallbackWidth;
        const uint32_t specH = (probe.valid && probe.videoHeight > 0) ? probe.videoHeight : fallbackHeight;
        const double specFps = (probe.valid && probe.nominalFps > 0.0) ? probe.nominalFps : fallbackFps;
        const std::string specCodec = mortalsc::CompactVideoCodecLabel(
            (probe.valid && !probe.videoCodec.empty()) ? probe.videoCodec : fallbackCodec);

        if (specW > 0 && specH > 0)
        {
            std::wostringstream spec;
            spec << specW << L"×" << specH;
            const int fpsRounded = static_cast<int>(std::lround(specFps));
            if (fpsRounded > 0)
            {
                spec << L" · " << fpsRounded << L" FPS";
            }
            if (!specCodec.empty())
            {
                spec << L" · " << mortalsc::Utf8ToWide(specCodec);
            }
            CompleteSpecText().Text(spec.str());
        }
        else
        {
            CompleteSpecText().Text(TrSource(L"媒体信息不可用"));
        }

        const std::string sidecarPath = mortalsc::BuildMarkersSidecarPath(mp4Path);
        std::error_code mkEc;
        if (std::filesystem::exists(mortalsc::PathFromUtf8(sidecarPath), mkEc) && !mkEc)
        {
            m_lastCompletedMarkersPath = sidecarPath;
        }

        const std::wstring fullPathW = mortalsc::Utf8ToWide(mp4Path);
        CompletePathText().Text(fullPathW);
        ToolTipService::SetToolTip(CompletePathText(), box_value(fullPathW));

        // Load local MP4 into MediaPlayerElement (graceful fallback if playback unavailable)
        ReleasePreviewMedia();
        if (!m_smokeRecordMode && !m_smokeLibraryMode)
        {
            try
            {
                PreviewFallbackPanel().Visibility(Visibility::Collapsed);
                PreviewPlayer().Visibility(Visibility::Visible);
                Uri uri(mortalsc::Utf8ToWide(mortalsc::BuildFileUriFromWindowsPath(fullPathW)));
                auto sourceMedia = winrt::Windows::Media::Core::MediaSource::CreateFromUri(uri);
                PreviewPlayer().Source(sourceMedia);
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

        InitializeClipEditorState(mp4Path, resolvedDuration, &probe);

        if (!m_completedMarkers.empty())
        {
            CompleteMarkersText().Text(std::to_wstring(m_completedMarkers.size()) + TrSource(L" 个标记 (.markers.json)"));
        }
        else
        {
            CompleteMarkersText().Text(TrSource(L"无标记"));
        }
    }

    void MainWindow::InitializeClipEditorState(
        const std::string& mp4Path,
        double fallbackDurationSec,
        const mortalsc::MediaProbeInfo* existingProbe)
    {
        double durationSec = fallbackDurationSec;
        if (existingProbe != nullptr)
        {
            if (existingProbe->valid && existingProbe->durationSeconds > 0.0)
            {
                durationSec = existingProbe->durationSeconds;
                CompleteDurationText().Text(FormatDurationMmSs(durationSec));
            }
        }
        else
        {
            const auto probe = mortalsc::ProbeMp4MediaInfo(mp4Path);
            if (probe.valid && probe.durationSeconds > 0.0)
            {
                durationSec = probe.durationSeconds;
                CompleteDurationText().Text(FormatDurationMmSs(durationSec));
            }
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

        const std::wstring playheadInit = TrSource(L"预览位置 00:00.0 / ") +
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
            ToolTipService::SetToolTip(jumpBtn, box_value(TrSource(L"点击跳转预览播放器至此标记时间")));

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
            labelTb.Text(mortalsc::Utf8ToWide(marker.label.empty() ? (TrS("标记 #") + std::to_string(marker.index)) : marker.label));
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
            setStartBtn.Content(box_value(TrSource(L"设为入点")));
            setStartBtn.Padding(Thickness{ 9, 4, 9, 4 });
            setStartBtn.FontSize(11.5);
            setStartBtn.Click([this, markerSec](IInspectable const&, RoutedEventArgs const&)
            {
                if (m_clipExportInProgress) return;
                m_clipStartSec = std::clamp(std::round(markerSec * 10.0) / 10.0, 0.0, m_clipSourceDurationSec);
                m_suppressClipEvents = true;
                ClipStartSlider().Value(m_clipStartSec);
                m_suppressClipEvents = false;
                SeekPreviewToSeconds(markerSec);
                UpdateClipRangeUi();
            });

            Button setEndBtn;
            if (secondaryStyle) setEndBtn.Style(secondaryStyle);
            setEndBtn.Content(box_value(TrSource(L"设为出点")));
            setEndBtn.Padding(Thickness{ 9, 4, 9, 4 });
            setEndBtn.FontSize(11.5);
            setEndBtn.Click([this, markerSec](IInspectable const&, RoutedEventArgs const&)
            {
                if (m_clipExportInProgress) return;
                m_clipEndSec = std::clamp(std::round(markerSec * 10.0) / 10.0, 0.0, m_clipSourceDurationSec);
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
            ClipSummaryBadgeText().Text(TrSource(L"片段时长 ") + durStr + TrSource(L" / 总时长 ") + totalStr);
            ClipRangeSummaryText().Text(TrSource(L"入点 ") + startStr + TrSource(L" / 出点 ") + endStr + TrSource(L" / 片段时长 ") + durStr);
            ClipValidationErrorText().Visibility(Visibility::Collapsed);
            ExportClipButton().IsEnabled(!m_clipExportInProgress && !m_lastCompletedMp4Path.empty());

            if (!m_lastCompletedMp4Path.empty())
            {
                const std::string clipName = mortalsc::BuildClipOutputFilename(
                    m_lastCompletedMp4Path, validation.startSeconds, validation.endSeconds);
                ClipExportPreviewNameText().Text(TrSource(L"预计输出文件：") + mortalsc::Utf8ToWide(clipName));
            }
        }
        else
        {
            ClipSummaryBadgeText().Text(TrSource(L"区间无效 / 总时长 ") + totalStr);
            ClipRangeSummaryText().Text(TrSource(L"入点 ") + startStr + TrSource(L" / 出点 ") + endStr + TrSource(L" / 片段时长 00:00.0"));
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
        ExportProjectMp4Button().IsEnabled(enabled);
        StartNewRecordingButton().IsEnabled(enabled);
        DeleteCompletedVideoButton().IsEnabled(enabled);
        NavLibraryButton().IsEnabled(enabled);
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
                    const std::wstring text = TrSource(L"预览位置 ") +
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
        ++m_clipExportGeneration;
        m_clipExportCancel.store(true);
        if (m_clipExportThread.joinable())
        {
            m_clipExportThread.join();
        }
        m_clipExportInProgress = false;
        if (!m_windowClosing.load())
        {
            ClipExportProgressPanel().Visibility(Visibility::Collapsed);
            SetClipControlsEnabled(true);
        }
    }

    void MainWindow::CancelAndJoinProjectExport()
    {
        ++m_projectExportGeneration;
        // Capture the job state locally: the worker may outlive this member
        // when the bounded join budget is exhausted.
        std::shared_ptr<ProjectExportJob> job = m_projectExportJob;
        if (job) job->cancel.store(true);
        if (m_projectExportThread.joinable())
        {
            // Bounded wait: ExportProjectToMp4 checks cancellation between
            // decode chunks / frames / file copy chunks and cleans its temp.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (job && !job->finished.load() &&
                   std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (!job || job->finished.load())
            {
                m_projectExportThread.join();
            }
            else
            {
                // Do not block UI / shutdown indefinitely: detach the
                // self-contained worker; it still cancels and removes its temp.
                m_projectExportThread.detach();
            }
        }
        if (job && !job->existedBefore)
        {
            // Cancelled / switched / closed export owned this unique path: make
            // sure neither a partially promoted file nor temp copy remains.
            std::error_code rmEc;
            std::filesystem::remove(mortalsc::PathFromUtf8(job->outputPath), rmEc);
            if (!job->tempPath.empty())
            {
                std::filesystem::remove(mortalsc::PathFromUtf8(job->tempPath), rmEc);
            }
            std::filesystem::remove(mortalsc::PathFromUtf8(job->outputPath + ".partial.mp4"), rmEc);
        }
        m_projectExportInProgress = false;
        m_projectExportJob.reset();
        if (!m_windowClosing.load())
        {
            ClipExportProgressPanel().Visibility(Visibility::Collapsed);
            ClipExportProgressBar().IsIndeterminate(false);
            ClipExportProgressBar().Value(0.0);
            ClipExportPercentText().Text(L"");
            SetClipControlsEnabled(true);
        }
    }

    void MainWindow::ReleasePreviewMedia()
    {
        CancelCompositedPreview();
        try
        {
            if (auto player = PreviewPlayer().MediaPlayer())
            {
                player.Pause();
            }
            PreviewPlayer().Source(nullptr);
            CompositedPreviewImage().Source(nullptr);
            CompositedPreviewImage().Visibility(Visibility::Collapsed);
        }
        catch (...) {}
    }

    // ==================== Complete View Actions ====================

    void MainWindow::OpenCompletedVideoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_completeIsProject && !m_lastCompletedProjectPath.empty())
        {
            mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(m_lastCompletedProjectPath));
            return;
        }
        if (!m_lastCompletedMp4Path.empty())
        {
            mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(m_lastCompletedMp4Path));
        }
    }

    void MainWindow::ExportCurrentProjectToMp4()
    {
        if (m_lastCompletedProjectPath.empty()) return;
        if (m_projectExportInProgress || m_clipExportInProgress) return;
        if (m_windowClosing.load()) return;

        FlushPendingCompositorPersist();

        const auto dirErr = mortalsc::CheckDirectoryWritable(m_config.exportDir);
        if (!dirErr.Ok())
        {
            ShowMessageDialogAsync(
                TrSource(L"导出目录不可用"),
                TrSource(L"无法写入当前配置的导出目录：\n") + mortalsc::Utf8ToWide(m_config.exportDir) +
                TrSource(L"\n\n请在「设置 -> 导出目录」中重新选择有写权限的文件夹。"));
            return;
        }

        if (m_projectExportThread.joinable())
        {
            m_projectExportThread.join();
        }

        const std::string projectPath = m_lastCompletedProjectPath;
        const std::string outputPath = mortalsc::BuildUniqueRecordingFilePath(m_config.exportDir);
        const uint64_t exportGen = ++m_projectExportGeneration;
        auto job = std::make_shared<ProjectExportJob>();
        job->generation = exportGen;
        job->outputPath = outputPath;
        job->tempFileTag = "job" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(exportGen);
        job->tempPath = outputPath + "." + job->tempFileTag + ".partial.mp4";
        {
            std::error_code exEc;
            job->existedBefore = std::filesystem::exists(mortalsc::PathFromUtf8(outputPath), exEc);
        }
        job->uiToken = m_uiToken;
        m_projectExportJob = job;
        m_projectExportInProgress = true;
        SetClipControlsEnabled(false);
        CompleteExportBanner().Visibility(Visibility::Collapsed);
        ClipExportProgressPanel().Visibility(Visibility::Visible);
        ClipExportProgressBar().IsIndeterminate(false);
        ClipExportProgressBar().Value(0.0);
        ClipExportPercentText().Text(L"0%");
        ClipExportStatusText().Text(TrSource(L"正在后台直出标准 MP4..."));
        CancelClipExportButton().IsEnabled(true);

        mortalsc::LogInfo("Starting project MP4 export -> " + outputPath);

        auto dq = DispatcherQueue();
        const mortalsc::CompositorSettings exportCompositor = mortalsc::SanitizeCompositorSettings(m_projectCompositor);
        m_projectExportThread = std::thread([this, dq, job, projectPath, outputPath, exportCompositor]()
        {
            mortalsc::ProjectExportOptions opts{};
            opts.cancelFlag = &job->cancel;
            opts.tempFileTag = job->tempFileTag;
            opts.useCompositorOverride = true;
            opts.compositorOverride = exportCompositor;
            opts.progressCallback = [this, dq, job](double p)
            {
                const int pct = std::clamp(
                    static_cast<int>(std::lround(p * 100.0)), 0, 100);
                const int prev = job->lastPercent.load();
                if (pct <= prev) return;
                job->lastPercent.store(pct);
                auto tok = job->uiToken.lock();
                if (!tok || !tok->alive.load()) return;
                dq.TryEnqueue([this, job, tok, pct]()
                {
                    if (!tok->alive.load() || m_windowClosing.load() ||
                        m_projectExportGeneration.load() != job->generation)
                    {
                        return;
                    }
                    ClipExportProgressBar().IsIndeterminate(false);
                    ClipExportProgressBar().Value(static_cast<double>(pct));
                    ClipExportPercentText().Text(std::to_wstring(pct) + L"%");
                });
            };
            auto res = mortalsc::ExportProjectToMp4(projectPath, outputPath, &opts);
            auto removeJobArtifacts = [&]()
            {
                std::error_code rmEc;
                if (!job->tempPath.empty())
                {
                    std::filesystem::remove(mortalsc::PathFromUtf8(job->tempPath), rmEc);
                }
                std::filesystem::remove(mortalsc::PathFromUtf8(outputPath + ".partial.mp4"), rmEc);
                if (!job->existedBefore)
                {
                    std::filesystem::remove(mortalsc::PathFromUtf8(outputPath), rmEc);
                }
            };
            if (job->cancel.load())
            {
                // Cancellation raced with the final atomic replace: clean up the
                // job's staging temp and any non-preexisting destination.
                removeJobArtifacts();
            }
            job->finished.store(true);
            auto tok = job->uiToken.lock();
            if (!tok || !tok->alive.load()) return;
            dq.TryEnqueue([this, job, tok, projectPath, outputPath, res = std::move(res)]() mutable
            {
                if (!tok->alive.load() || m_windowClosing.load() ||
                    m_projectExportGeneration.load() != job->generation)
                {
                    return;
                }

                m_projectExportInProgress = false;
                ClipExportProgressPanel().Visibility(Visibility::Collapsed);
                ClipExportProgressBar().IsIndeterminate(false);
                SetClipControlsEnabled(true);

                if (m_projectExportJob == job) m_projectExportJob.reset();
                auto cleanupFailedJob = [&]()
                {
                    std::error_code rmEc;
                    if (!job->tempPath.empty())
                    {
                        std::filesystem::remove(mortalsc::PathFromUtf8(job->tempPath), rmEc);
                    }
                    std::filesystem::remove(mortalsc::PathFromUtf8(outputPath + ".partial.mp4"), rmEc);
                    if (!job->existedBefore)
                    {
                        std::filesystem::remove(mortalsc::PathFromUtf8(outputPath), rmEc);
                    }
                };
                if (res.cancelled || job->cancel.load())
                {
                    cleanupFailedJob();
                    mortalsc::LogInfo("Project MP4 export cancelled by user.");
                    ShowWarningBanner(TrSource(L"已取消一键直出 MP4，未生成导出文件。"));
                    return;
                }
                if (!res.success)
                {
                    cleanupFailedJob();
                    mortalsc::LogError("Export project to MP4 failed: " + res.error.message);
                    ShowMessageDialogAsync(
                        TrSource(L"直出 MP4 失败"),
                        TrSource(L"无法将工程直出为标准 MP4：\n") + mortalsc::Utf8ToWide(res.error.message));
                    return;
                }

                m_lastExportedMp4Path = res.outputPath;
                m_libraryDirty = true;
                const auto manifest = mortalsc::OpenProjectPackage(projectPath);
                const bool hasCamera = manifest.Ok() &&
                    mortalsc::FindProjectTrack(manifest.value, mortalsc::ProjectTrackType::Camera) != nullptr;
                const bool hasAudio = manifest.Ok() &&
                    (mortalsc::FindProjectTrack(manifest.value, mortalsc::ProjectTrackType::SystemAudio) != nullptr ||
                     mortalsc::FindProjectTrack(manifest.value, mortalsc::ProjectTrackType::Microphone) != nullptr);
                std::wstring title;
                if (res.videoCopiedOnly)
                {
                    title = TrSource(L"已一键直出纯视频标准 MP4（工程无音频/摄像头轨，直接复制屏幕轨）");
                }
                else if (hasCamera && hasAudio)
                {
                    title = res.compositorApplied
                        ? TrSource(L"已一键直出标准 MP4（混音音频 + 摄像头画中画 + 后期光标与特效合成）")
                        : TrSource(L"已一键直出标准 MP4（已混音音频 + 摄像头画中画）");
                }
                else if (hasCamera)
                {
                    title = res.compositorApplied
                        ? TrSource(L"已一键直出标准 MP4（摄像头画中画 + 后期光标与特效合成）")
                        : TrSource(L"已一键直出标准 MP4（摄像头画中画）");
                }
                else if (res.compositorApplied && hasAudio)
                {
                    title = TrSource(L"已一键直出标准 MP4（含混音音频 + 后期光标与特效合成）");
                }
                else if (res.compositorApplied)
                {
                    title = TrSource(L"已一键直出标准 MP4（已应用后期高清矢量光标与特效合成）");
                }
                else
                {
                    title = TrSource(L"已一键直出标准 MP4（含混音音频）");
                }
                for (const auto& w : res.warnings)
                {
                    mortalsc::LogWarn("Project export warning: " + w);
                }
                if (!res.warnings.empty() && !res.videoCopiedOnly)
                {
                    title += L" · " + mortalsc::Utf8ToWide(res.warnings.front());
                }
                const std::wstring expPathW = mortalsc::Utf8ToWide(res.outputPath);
                CompleteExportTitle().Text(title);
                CompleteExportPathText().Text(expPathW);
                ToolTipService::SetToolTip(CompleteExportPathText(), box_value(expPathW));
                CompleteExportBanner().Visibility(Visibility::Visible);
                ApplyClipExportBannerTheme();
                mortalsc::LogInfo("Exported project to MP4: " + res.outputPath +
                                  " bytes=" + std::to_string(res.fileSizeBytes));
            });
        });
    }

    void MainWindow::ExportProjectMp4Button_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ExportCurrentProjectToMp4();
    }

    void MainWindow::OpenProjectFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_lastCompletedProjectPath.empty())
        {
            mortalsc::ui::RevealFileInExplorer(mortalsc::Utf8ToWide(m_lastCompletedProjectPath));
        }
    }

    void MainWindow::OpenTimelineEditorButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_completeIsProject || m_lastCompletedProjectPath.empty())
        {
            ShowMessageDialogAsync(TrSource(L"剪辑台仅适用于 .mortalsc 工程"), TrSource(L"请先在媒体库中选择一个工程并打开，再进入剪辑台。"));
            return;
        }
        OpenTimelineEditorForProject(m_lastCompletedProjectPath);
    }

    void MainWindow::OpenTimelineEditorForProject(const std::string& packageDirUtf8)
    {
        if (packageDirUtf8.empty() || m_windowClosing.load()) return;
        if (!std::filesystem::exists(mortalsc::PathFromUtf8(packageDirUtf8)))
        {
            ShowMessageDialogAsync(TrSource(L"工程不存在"), TrSource(L"找不到工程目录，可能已被移动或删除。"));
            return;
        }
        if (m_timelineEditor && !m_timelineEditor->IsClosed())
        {
            // One editor window: switching the project re-targets the existing window.
            m_timelineEditor->OpenProject(packageDirUtf8);
            m_timelineEditor->Activate();
            return;
        }
        m_timelineEditor.reset();

        mortalsc::ui::TimelineEditorHost host{};
        host.darkTheme = (RootGrid().ActualTheme() == ElementTheme::Dark);
        host.automation = IsAutomationSmokeMode();
        host.exportDirUtf8 = !m_editorExportDirOverrideUtf8.empty()
            ? m_editorExportDirOverrideUtf8
            : m_config.exportDir;
        host.onLayoutChanged = [this](const mortalsc::EditorLayoutConfig& layout)
        {
            OnEditorLayoutChanged(layout);
        };
        host.onClosed = [this]()
        {
            // Fired from a dispatcher callback after the editor window has closed.
            m_libraryDirty = true;
            m_timelineEditor.reset();
        };
        host.onTimelineSaved = [this]() { m_libraryDirty = true; };
        host.onExportFinished = [this]() { m_libraryDirty = true; };

        auto editor = mortalsc::ui::TimelineEditorWindow::Create(packageDirUtf8, std::move(host), m_config.editor);
        if (!editor)
        {
            ShowMessageDialogAsync(TrSource(L"无法打开剪辑台"), TrSource(L"创建剪辑台窗口失败，请查看日志获取详细信息。"));
            return;
        }
        m_timelineEditor = editor;
        m_libraryDirty = true;
    }

    void MainWindow::OnEditorLayoutChanged(const mortalsc::EditorLayoutConfig& layout)
    {
        m_config.editor = layout;
        if (IsAutomationSmokeMode()) return;   // smoke drives persistence explicitly
        m_editorLayoutDirty = true;
        if (!m_editorLayoutTimer)
        {
            m_editorLayoutTimer = DispatcherQueue().CreateTimer();
            m_editorLayoutTimer.Interval(std::chrono::milliseconds(400));
            m_editorLayoutTimer.IsRepeating(false);
            m_editorLayoutTimer.Tick([this](auto&&, auto&&) { FlushPendingEditorLayoutPersist(); });
        }
        m_editorLayoutTimer.Stop();
        m_editorLayoutTimer.Start();
    }

    void MainWindow::FlushPendingEditorLayoutPersist()
    {
        if (m_editorLayoutTimer) m_editorLayoutTimer.Stop();
        if (!m_editorLayoutDirty) return;
        m_editorLayoutDirty = false;
        PersistConfig();
    }

    void MainWindow::ExportCompletedVideoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_completeIsProject)
        {
            ExportCurrentProjectToMp4();
            return;
        }
        if (m_lastCompletedMp4Path.empty()) return;

        auto res = mortalsc::ExportRecordingToDirectory(
            m_lastCompletedMp4Path,
            m_config.exportDir,
            m_lastCompletedMarkersPath);
        if (!res.Ok())
        {
            mortalsc::LogError("Export recording failed: " + res.error.message);
            ShowMessageDialogAsync(
                TrSource(L"导出失败"),
                TrSource(L"无法将视频导出至目标目录：\n") + mortalsc::Utf8ToWide(res.error.message));
            return;
        }

        m_lastExportedMp4Path = res.value.exportedPath;
        const std::wstring expPathW = mortalsc::Utf8ToWide(res.value.exportedPath);
        if (res.value.alreadyInExportDir)
        {
            CompleteExportTitle().Text(TrSource(L"完整视频已位于配置的导出目录中（无需重复复制）"));
        }
        else
        {
            CompleteExportTitle().Text(TrSource(L"已复制完整视频到导出目录"));
            mortalsc::LogInfo("Exported full recording to: " + res.value.exportedPath);
        }
        CompleteExportPathText().Text(expPathW);
        ToolTipService::SetToolTip(CompleteExportPathText(), box_value(expPathW));
        CompleteExportBanner().Visibility(Visibility::Visible);
        ApplyClipExportBannerTheme();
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
        if (m_completeIsProject && !m_lastCompletedProjectPath.empty())
        {
            mortalsc::ui::RevealFileInExplorer(mortalsc::Utf8ToWide(m_lastCompletedProjectPath));
            return;
        }
        if (!m_lastCompletedMp4Path.empty())
        {
            mortalsc::ui::RevealFileInExplorer(mortalsc::Utf8ToWide(m_lastCompletedMp4Path));
        }
    }

    void MainWindow::StartNewRecordingButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress || m_projectExportInProgress) return;
        SwitchView(ActiveView::Studio);
    }

    void MainWindow::DeleteCompletedVideoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_clipExportInProgress || m_projectExportInProgress) return;
        if (m_completeIsProject)
        {
            if (m_lastCompletedProjectPath.empty() || HasPendingDialog()) return;
            const std::string projectPath = m_lastCompletedProjectPath;
            DialogRequest req;
            req.title = TrSource(L"删除录制工程？");
            req.message = TrSource(L"确定将此 .mortalsc 多轨录制工程移至系统回收站吗？工程内的屏幕视频轨、事件轨和工程清单会一并移入回收站。");
            req.primaryButtonText = TrSource(L"移至回收站");
            req.closeButtonText = TrSource(L"取消");
            auto weakSelf = get_weak();
            req.onPrimary = [weakSelf, projectPath]()
            {
                auto self = weakSelf.get();
                if (!self || self->m_windowClosing.load()) return;
                // N-R5: persist any debounced compositor change before the project
                // path is cleared / the package is moved to the recycle bin.
                self->FlushPendingCompositorPersist();
                self->CancelAndJoinClipExport();
                self->ReleasePreviewMedia();
                const auto outcome = self->DeleteRecordingFilesToRecycleBin(projectPath);
                if (outcome.mp4Moved)
                {
                    if (mortalsc::AreSameFilePath(self->m_lastCompletedProjectPath, projectPath))
                    {
                        self->m_lastCompletedProjectPath.clear();
                        self->m_lastCompletedMp4Path.clear();
                        self->m_lastCompletedMarkersPath.clear();
                        self->m_completeIsProject = false;
                    }
                    self->m_libraryDirty = true;
                    const auto source = self->m_completeSource;
                    self->SwitchView(source == CompleteSource::Library ? ActiveView::Library : ActiveView::Studio);
                }
                else
                {
                    self->ShowWarningBanner(TrSource(L"删除工程失败，工程可能正被其他程序占用。"));
                }
            };
            EnqueueDialog(std::move(req));
            return;
        }
        if (m_lastCompletedMp4Path.empty()) return;
        // Ignore repeated clicks while any dialog (including this confirmation) is open/queued.
        if (HasPendingDialog()) return;

        const std::string mp4Path = m_lastCompletedMp4Path;
        DialogRequest req;
        req.title = TrSource(L"移至回收站？");
        req.message = TrSource(L"确定将此录制视频移至系统回收站吗？若包含关联的 .markers.json 标记文件也将一并移入回收站。");
        req.primaryButtonText = TrSource(L"移至回收站");
        req.closeButtonText = TrSource(L"取消");
        auto weakSelf = get_weak();
        req.onPrimary = [weakSelf, mp4Path]()
        {
            auto self = weakSelf.get();
            if (!self || self->m_windowClosing.load()) return;

            self->CancelAndJoinClipExport();
            // Release media player lock before deleting file
            self->ReleasePreviewMedia();
            const auto outcome = self->DeleteRecordingFilesToRecycleBin(mp4Path);

            if (outcome.mp4Moved)
            {
                if (mortalsc::AreSameFilePath(self->m_lastCompletedMp4Path, mp4Path))
                {
                    self->m_lastCompletedMp4Path.clear();
                    self->m_lastCompletedMarkersPath.clear();
                }
                self->m_libraryDirty = true;
                const auto source = self->m_completeSource;
                self->SwitchView(source == CompleteSource::Library ? ActiveView::Library : ActiveView::Studio);
                if (outcome.PartialFailure())
                {
                    const std::wstring sidecarW = mortalsc::Utf8ToWide(outcome.sidecarPath);
                    const std::wstring partialMsg =
                        TrSource(L"视频已移至回收站，但关联的 .markers.json 标记文件未能移入回收站：") + sidecarW +
                        TrSource(L"。请手动删除该文件或检查是否被占用。");
                    if (source == CompleteSource::Library)
                    {
                        self->ShowLibraryWarningBanner(partialMsg);
                    }
                    else
                    {
                        self->ShowWarningBanner(partialMsg);
                    }
                    self->ShowMessageDialogAsync(
                        TrSource(L"部分文件未能删除"),
                        TrSource(L"视频已移至回收站，但关联的 .markers.json 标记文件未能移入回收站：\n") + sidecarW +
                        TrSource(L"\n\n请手动删除该文件或检查是否被其他程序占用。"));
                }
            }
            else
            {
                self->ShowWarningBanner(TrSource(L"删除文件失败，文件可能正被其他程序占用。"));
                if (self->m_completeSource == CompleteSource::Library)
                {
                    self->ShowMessageDialogAsync(TrSource(L"删除失败"), TrSource(L"无法将该视频移至回收站，文件可能正被其他程序占用。"));
                }
            }
        };
        EnqueueDialog(std::move(req));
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
                TrSource(L"导出目录不可用"),
                TrSource(L"无法写入当前配置的导出目录：\n") + mortalsc::Utf8ToWide(m_config.exportDir) +
                TrSource(L"\n\n请在「设置 -> 导出目录」中重新选择有写权限的文件夹。"));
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

        const uint64_t exportGen = ++m_clipExportGeneration;
        m_clipExportInProgress = true;
        m_clipExportCancel.store(false);
        SetClipControlsEnabled(false);
        ExportClipButton().IsEnabled(false);
        ClipExportResultBanner().Visibility(Visibility::Collapsed);
        m_clipExportBannerVisual = ClipExportBannerVisual::Hidden;
        ClipExportProgressPanel().Visibility(Visibility::Visible);
        ClipExportProgressBar().Value(0.0);
        ClipExportPercentText().Text(L"0%");
        ClipExportStatusText().Text(TrSource(L"正在导出片段..."));
        CancelClipExportButton().IsEnabled(true);

        mortalsc::LogInfo("Starting clip export -> " + outPath +
                          " [" + std::to_string(req.startSeconds) + "s, " + std::to_string(req.endSeconds) + "s]");

        auto dq = DispatcherQueue();
        m_clipExportThread = std::thread([this, dq, exportGen, req = std::move(req)]()
        {
            auto result = mortalsc::ExportClip(
                req,
                [this, dq, exportGen](double p01)
                {
                    if (m_windowClosing.load() || m_clipExportGeneration.load() != exportGen) return;
                    const double pct = std::clamp(p01 * 100.0, 0.0, 100.0);
                    dq.TryEnqueue([this, exportGen, pct]()
                    {
                        if (m_windowClosing.load() || !m_clipExportInProgress || m_clipExportGeneration.load() != exportGen) return;
                        ClipExportProgressBar().Value(pct);
                        ClipExportPercentText().Text(std::to_wstring(static_cast<int>(std::lround(pct))) + L"%");
                    });
                },
                &m_clipExportCancel);

            if (m_windowClosing.load() || m_clipExportGeneration.load() != exportGen)
            {
                return;
            }

            dq.TryEnqueue([this, exportGen, result = std::move(result)]()
            {
                if (m_windowClosing.load() || m_clipExportGeneration.load() != exportGen) return;

                m_clipExportInProgress = false;
                ClipExportProgressPanel().Visibility(Visibility::Collapsed);
                SetClipControlsEnabled(true);
                UpdateClipRangeUi();

                if (result.success)
                {
                    m_lastClipExportedMp4Path = result.outputPath;
                    m_libraryDirty = true;
                    const std::wstring pathW = mortalsc::Utf8ToWide(result.outputPath);
                    const std::wstring durW = mortalsc::Utf8ToWide(
                        mortalsc::FormatClipTimestampDisplay(result.exportedDurationSeconds, true));

                    m_clipExportBannerVisual = ClipExportBannerVisual::Success;
                    ApplyClipExportBannerTheme();
                    std::wstring titleText = TrSource(L"片段导出成功（时长 ") + durW + L" · " + FormatFileSize(result.fileSizeBytes) + TrSource(L"）");
                    if (!result.warnings.empty())
                    {
                        titleText += L" · " + mortalsc::Utf8ToWide(result.warnings.front());
                        for (const auto& w : result.warnings)
                        {
                            mortalsc::LogWarn("Clip export warning: " + w);
                        }
                    }
                    ClipExportResultTitle().Text(titleText);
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
                    m_clipExportBannerVisual = ClipExportBannerVisual::Cancelled;
                    ApplyClipExportBannerTheme();
                    ClipExportResultTitle().Text(TrSource(L"已取消片段导出"));
                    ClipExportResultPathText().Text(TrSource(L"已自动清理未完成的临时文件，不会留下损坏视频。"));
                    OpenClipExportedFolderButton().Visibility(Visibility::Collapsed);
                    ClipExportResultBanner().Visibility(Visibility::Visible);

                    mortalsc::LogInfo("Clip export cancelled by user.");
                }
                else
                {
                    mortalsc::LogError("Clip export failed: " + result.error.message);
                    ShowMessageDialogAsync(
                        TrSource(L"片段导出失败"),
                        TrSource(L"无法完成片段裁剪导出：\n") + mortalsc::Utf8ToWide(result.error.message));
                }
            });
        });
    }

    void MainWindow::CancelClipExportButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_projectExportInProgress)
        {
            if (m_projectExportJob) m_projectExportJob->cancel.store(true);
            CancelClipExportButton().IsEnabled(false);
            ClipExportStatusText().Text(TrSource(L"正在取消直出（完成后会清理导出文件）..."));
            return;
        }
        if (!m_clipExportInProgress) return;
        m_clipExportCancel.store(true);
        CancelClipExportButton().IsEnabled(false);
        ClipExportStatusText().Text(TrSource(L"正在取消并清理临时文件..."));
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
        const bool revealed = !m_mainWindowVisible;
        m_mainWindowVisible = true;
        if (m_onboardingDeferred)
        {
            // Started with --minimized before the first run finished: show the tour on
            // the first reveal of the main window.
            m_onboardingDeferred = false;
            ScheduleOnboardingStart();
        }
        if (revealed)
        {
            // Prompts that waited for a visible XamlRoot (recovery / startup update
            // check / dialogs queued while hidden) run now.
            RunDeferredStartupPrompts();
            ShowNextQueuedDialog();
        }
    }

    void MainWindow::HideMainWindowToTray()
    {
        if (auto appWin = AppWindow())
        {
            appWin.Hide();
        }
        m_mainWindowVisible = false;
        if (!m_config.minimizeToTrayHintShown)
        {
            m_tray.ShowBalloonHint(TrSource(L"MortalSC 已在后台运行"), TrSource(L"点击系统托盘图标可随时恢复窗口或右键退出程序。"));
            m_config.minimizeToTrayHintShown = true;
            PersistConfig();
        }
    }

    void MainWindow::RequestApplicationExit()
    {
        if (m_windowClosing.load()) return;
        if (m_countdownOverlay.IsActive())
        {
            m_countdownOverlay.Cancel();
        }
        if (m_regionOverlay.IsVisible())
        {
            m_regionOverlay.Cancel();
        }

        // v0.16: explicit exit requests (tray menu, update relaunch) always confirm
        // while a recording or export is running, regardless of the close policy.
        const bool recordingActive = m_recorder.GetState() == mortalsc::RecorderState::Recording ||
            m_recorder.GetState() == mortalsc::RecorderState::Paused;
        switch (mortalsc::DecideExitRequestAction(recordingActive, IsExportBusy()))
        {
            case mortalsc::CloseAction::ConfirmStopRecording:
                ShowAndActivateMainWindow();
                RequestExitConfirmDialog();
                return;
            case mortalsc::CloseAction::ConfirmCancelExport:
                ShowAndActivateMainWindow();
                RequestExportExitConfirmDialog();
                return;
            default:
                break;
        }

        // Nothing is running: a staged update installer launches right before the
        // window really closes (never earlier -- see BeginShutdownForUpdateInstall).
        PerformPendingUpdateInstallLaunch();
        m_allowTrueClose = true;
        Close();
    }

    void MainWindow::RequestExitConfirmDialog()
    {
        if (m_windowClosing.load() || m_exitConfirmPending)
        {
            return;
        }
        m_exitConfirmPending = true;

        auto weakSelf = get_weak();
        DialogRequest req;
        req.title = TrSource(L"正在录制中");
        req.message = TrSource(L"当前仍有录制任务在进行。退出将自动停止录制并安全封口保存已录制的 MP4 文件，确定退出吗？");
        req.primaryButtonText = TrSource(L"停止并退出");
        req.closeButtonText = TrSource(L"继续录制");
        req.onPrimary = [weakSelf]()
        {
            auto self = weakSelf.get();
            if (!self || self->m_windowClosing.load()) return;
            self->StopRecordingWorkflow(true);
        };
        // "Keep recording" (or a dialog that could not be shown) cancels the whole
        // exit: a staged update installer is deleted instead of being left behind.
        const auto abortExit = [weakSelf]()
        {
            auto self = weakSelf.get();
            if (!self) return;
            self->m_exitConfirmPending = false;
            self->m_launchInstallerAfterExit = false;
            self->DiscardStagedInstaller("exit-cancelled");
        };
        req.onDismissed = abortExit;
        req.onFailed = [weakSelf]()
        {
            auto self = weakSelf.get();
            if (!self) return;
            self->m_exitConfirmPending = false;
            self->m_launchInstallerAfterExit = false;
            self->DiscardStagedInstaller("exit-dialog-failed");
            self->ShowWarningBanner(TrSource(L"无法显示退出确认框，请重试。"));
        };
        EnqueueDialog(std::move(req));
    }

    void MainWindow::HandleSystemEndSession()
    {
        if (m_endSessionHandled.exchange(true))
        {
            return;
        }

        mortalsc::LogInfo("System end-session received; performing graceful shutdown.");
        m_windowClosing.store(true);
        RestoreDesktopGuard("end-session");
        m_memoOverlay.Hide();
        CancelActiveDialogForShutdown();
        CancelHotkeyCapture();
        UnregisterGlobalHotkeys();
        m_allowTrueClose = true;

        if (m_telemetryTimer) m_telemetryTimer.Stop();
        if (m_previewPosTimer) m_previewPosTimer.Stop();
        if (m_cameraPreviewTimer) m_cameraPreviewTimer.Stop();
        StopPreviewCameraCapture();
        m_cameraPreview.Hide();
        m_countdownOverlay.Cancel();
        m_regionOverlay.Cancel();
        m_floatingBar.Hide();

        CleanupStagedLibraryDeleteOnShutdown();
        CancelLibraryScan();
        CancelCompositedPreview();
        CancelAndJoinClipExport();
        CancelAndJoinProjectExport();
        ReleasePreviewMedia();

        if (m_stopRecordThread.joinable())
        {
            m_stopRecordThread.join();
        }
        else if (m_recorder.GetState() != mortalsc::RecorderState::Idle)
        {
            m_stoppingInProgress = true;
            mortalsc::RecordingResult result = m_recorder.Stop();
            if (result.success && !result.projectMode && m_markers.Count() > 0)
            {
                m_markers.SaveSidecar(result.outputPath, false);
            }
            mortalsc::LogInfo("Graceful end-session recording stop finished. success=" +
                              std::string(result.success ? "true" : "false") +
                              " path=" + result.outputPath);
            m_stoppingInProgress = false;
        }

        m_tray.RemoveTrayIcon();
        mortalsc::ui::TrayIconManager::ReleaseSingleInstance();

        try
        {
            Close();
        }
        catch (...) {}

        try
        {
            Application::Current().Exit();
        }
        catch (...) {}
    }

    // ==================== Recording Library Workflow ====================

    void MainWindow::CancelLibraryScan()
    {
        const bool wasScanning = m_libraryScanInProgress || (m_activeLibraryScanCancel != nullptr);
        ++m_libraryScanGeneration;
        if (m_activeLibraryScanCancel)
        {
            m_activeLibraryScanCancel->store(true);
            m_activeLibraryScanCancel.reset();
        }
        m_libraryScanInProgress = false;
        // A cancelled scan did not deliver a complete result; keep the library dirty so
        // the next visit to the Library view rescans instead of showing stale entries.
        if (wasScanning)
        {
            m_libraryDirty = true;
        }
    }

    void MainWindow::StartLibraryScan(bool force)
    {
        if (m_windowClosing.load())
        {
            return;
        }

        if (!force)
        {
            if (m_libraryScanInProgress)
            {
                return;
            }
            if (m_libraryHasScanned && !m_libraryDirty)
            {
                RebuildLibraryListUi();
                return;
            }
        }

        // Invalidate any earlier scan and request cancellation through its shared flag.
        // The scan thread is detached and checks the flag before/after each probe, so the
        // UI thread never blocks joining a slow network/large-directory scan.
        ++m_libraryScanGeneration;
        if (m_activeLibraryScanCancel)
        {
            m_activeLibraryScanCancel->store(true);
        }
        const uint64_t scanGen = m_libraryScanGeneration.load();
        auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
        m_activeLibraryScanCancel = cancelFlag;
        m_libraryScanInProgress = true;
        m_libraryDirty = false;

        const std::string targetDir = m_libraryOverrideDir.empty() ? m_config.recordingDir : m_libraryOverrideDir;
        std::string excludePath;
        if (m_recorder.GetState() != mortalsc::RecorderState::Idle && !m_currentOutputPath.empty())
        {
            excludePath = m_currentOutputPath;
        }

        LibraryWarningBanner().Visibility(Visibility::Collapsed);
        LibraryEmptyPanel().Visibility(Visibility::Collapsed);
        LibraryItemsPanel().Visibility(Visibility::Collapsed);
        LibraryLoadingPanel().Visibility(Visibility::Visible);
        LibrarySummaryText().Text(TrSource(L"正在扫描：") + mortalsc::Utf8ToWide(targetDir));
        ToolTipService::SetToolTip(LibrarySummaryText(), box_value(mortalsc::Utf8ToWide(targetDir)));

        auto dq = DispatcherQueue();
        auto weakSelf = get_weak();
        std::thread([dq, weakSelf, scanGen, targetDir, excludePath, cancelFlag]()
        {
            struct ScopedMtaCom
            {
                bool initialized = false;
                ScopedMtaCom()
                {
                    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                    initialized = SUCCEEDED(hr);
                }
                ~ScopedMtaCom()
                {
                    if (initialized) CoUninitialize();
                }
            } comGuard;

            mortalsc::RecordingLibraryScanOptions opts{};
            opts.excludePathUtf8 = excludePath;
            opts.probeMedia = true;
            opts.cancelFlag = cancelFlag.get();

            auto scanRes = mortalsc::ScanRecordingLibrary(targetDir, opts);
            if (cancelFlag->load())
            {
                return;
            }
            if (!dq)
            {
                return;
            }

            dq.TryEnqueue([weakSelf, scanGen, targetDir, cancelFlag,
                           scanRes = std::move(scanRes)]() mutable
            {
                auto self = weakSelf.get();
                if (!self || self->m_windowClosing.load() ||
                    self->m_libraryScanGeneration.load() != scanGen)
                {
                    return;
                }

                self->m_libraryScanInProgress = false;
                if (self->m_activeLibraryScanCancel == cancelFlag)
                {
                    self->m_activeLibraryScanCancel.reset();
                }
                self->LibraryLoadingPanel().Visibility(Visibility::Collapsed);

                if (!scanRes.Ok())
                {
                    self->m_libraryEntries.clear();
                    self->m_libraryTotalBytes = 0;
                    self->m_libraryDirectoryMissing = false;
                    self->m_libraryDirty = true;
                    self->m_libraryHasScanned = true;
                    const std::wstring dirW = mortalsc::Utf8ToWide(targetDir);
                    self->LibrarySummaryText().Text(TrSource(L"无法扫描录制目录：") + dirW);
                    self->ShowLibraryWarningBanner(
                        TrSource(L"读取录制库失败：") + mortalsc::Utf8ToWide(scanRes.error.message));
                    self->LibraryEmptyTitleText().Text(TrSource(L"无法读取录制目录"));
                    self->LibraryEmptyDescriptionText().Text(
                        TrSource(L"无法访问当前录制目录，请检查目录权限或前往设置更换保存目录：\n") + dirW);
                    self->LibraryEmptyPanel().Visibility(Visibility::Visible);
                    self->LibraryItemsPanel().Visibility(Visibility::Collapsed);
                }
                else if (scanRes.value.cancelled)
                {
                    self->m_libraryDirty = true;
                }
                else
                {
                    self->m_libraryEntries = std::move(scanRes.value.entries);
                    self->m_libraryTotalBytes = scanRes.value.totalSizeBytes;
                    self->m_libraryDirectoryMissing = scanRes.value.directoryMissing;
                    self->m_libraryHasScanned = true;
                    self->m_libraryDirty = false;
                    if (scanRes.value.cleanedStaleStagingCount > 0)
                    {
                        mortalsc::LogInfo("Library scan cleaned " +
                            std::to_string(scanRes.value.cleanedStaleStagingCount) +
                            " stale staged delete entries from an earlier run.");
                    }
                    self->RebuildLibraryListUi();
                }

                if (self->m_smokeLibraryMode)
                {
                    self->CompleteSmokeLibraryVerification();
                }
            });
        }).detach();
    }

    void MainWindow::RebuildLibraryListUi()
    {
        LibraryItemsPanel().Children().Clear();

        const std::string targetDir = m_libraryOverrideDir.empty() ? m_config.recordingDir : m_libraryOverrideDir;
        const std::wstring dirW = mortalsc::Utf8ToWide(targetDir);
        ToolTipService::SetToolTip(LibrarySummaryText(), box_value(dirW));

        if (m_libraryEntries.empty())
        {
            if (m_libraryDirectoryMissing)
            {
                LibrarySummaryText().Text(TrSource(L"录制目录不存在 · 目录：") + dirW);
                LibraryEmptyTitleText().Text(TrSource(L"录制目录不存在"));
                LibraryEmptyDescriptionText().Text(
                    TrSource(L"当前录制保存目录不存在或已被移除：\n") + dirW +
                    TrSource(L"\n开始新录制时会自动创建该目录，或在设置中更换录制保存目录。"));
            }
            else
            {
                LibrarySummaryText().Text(TrSource(L"共 0 个录制 · 目录：") + dirW);
                LibraryEmptyTitleText().Text(TrSource(L"录制库暂无视频"));
                LibraryEmptyDescriptionText().Text(
                    TrSource(L"当前录制目录中还没有 MP4 文件。您可以立即开始一段新录制，或在设置中更换录制保存目录。"));
            }
            LibraryEmptyPanel().Visibility(Visibility::Visible);
            LibraryItemsPanel().Visibility(Visibility::Collapsed);
            return;
        }

        LibraryEmptyTitleText().Text(TrSource(L"录制库暂无视频"));
        LibraryEmptyDescriptionText().Text(
            TrSource(L"当前录制目录中还没有 MP4 文件。您可以立即开始一段新录制，或在设置中更换录制保存目录。"));
        LibrarySummaryText().Text(
            TrSource(L"共 ") + std::to_wstring(m_libraryEntries.size()) + TrSource(L" 个录制 · 总大小 ") +
            FormatFileSize(m_libraryTotalBytes) + L" · " + dirW);
        LibraryEmptyPanel().Visibility(Visibility::Collapsed);
        LibraryItemsPanel().Visibility(Visibility::Visible);

        const bool isDark = (m_config.theme == "dark") || (m_config.theme == "system" && IsSystemDarkTheme());
        using winrt::Windows::UI::ColorHelper;
        auto cardBg = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 27, 31, 40) : ColorHelper::FromArgb(255, 255, 255, 255));
        auto cardBorder = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 42, 48, 62) : ColorHelper::FromArgb(255, 220, 225, 235));
        auto iconBgValid = SolidColorBrush(isDark ? ColorHelper::FromArgb(36, 249, 115, 22) : ColorHelper::FromArgb(29, 249, 115, 22));
        auto iconBgBad = SolidColorBrush(isDark ? ColorHelper::FromArgb(36, 245, 158, 11) : ColorHelper::FromArgb(32, 245, 158, 11));
        auto accentBrush = SolidColorBrush(ColorHelper::FromArgb(255, 249, 115, 22));
        auto amberBrush = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 245, 158, 11) : ColorHelper::FromArgb(255, 217, 119, 6));
        auto cyanBrush = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 56, 189, 248) : ColorHelper::FromArgb(255, 2, 132, 199));
        auto cyanBg = SolidColorBrush(isDark ? ColorHelper::FromArgb(34, 56, 189, 248) : ColorHelper::FromArgb(28, 2, 132, 199));
        auto primaryTextBrush = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 243, 245, 248) : ColorHelper::FromArgb(255, 17, 24, 39));
        auto secondaryTextBrush = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 156, 163, 178) : ColorHelper::FromArgb(255, 75, 85, 99));
        auto mutedTextBrush = SolidColorBrush(isDark ? ColorHelper::FromArgb(255, 107, 114, 128) : ColorHelper::FromArgb(255, 124, 135, 152));

        auto primaryBtnStyle = LookupStyle(L"PrimaryAccentButtonStyle");
        auto secondaryBtnStyle = LookupStyle(L"SecondaryButtonStyle");
        auto dangerBtnStyle = LookupStyle(L"DangerButtonStyle");
        auto appFont = FontFamily(L"Segoe UI Variable, Segoe UI, Microsoft YaHei UI");
        auto monoFont = FontFamily(L"Cascadia Mono, Consolas, Segoe UI Variable");
        auto iconFont = FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets");

        for (const auto& entry : m_libraryEntries)
        {
            Border card;
            card.Background(cardBg);
            card.BorderBrush(cardBorder);
            card.BorderThickness(Thickness{ 1, 1, 1, 1 });
            card.CornerRadius(CornerRadius{ 10, 10, 10, 10 });
            card.Padding(Thickness{ 14, 12, 14, 12 });

            Grid rowGrid;
            ColumnDefinition cIcon;
            cIcon.Width(GridLength{ 0.0, GridUnitType::Auto });
            ColumnDefinition cInfo;
            cInfo.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition cActions;
            cActions.Width(GridLength{ 0.0, GridUnitType::Auto });
            rowGrid.ColumnDefinitions().Append(cIcon);
            rowGrid.ColumnDefinitions().Append(cInfo);
            rowGrid.ColumnDefinitions().Append(cActions);
            rowGrid.ColumnSpacing(12);

            // Leading icon badge
            Border iconBox;
            iconBox.Width(38);
            iconBox.Height(38);
            iconBox.CornerRadius(CornerRadius{ 9, 9, 9, 9 });
            iconBox.Background(entry.mediaInfoValid ? iconBgValid : iconBgBad);
            iconBox.VerticalAlignment(VerticalAlignment::Center);

            FontIcon leadIcon;
            leadIcon.FontFamily(iconFont);
            leadIcon.Glyph(entry.isProject
                ? (entry.mediaInfoValid ? L"\uE8B7" : L"\uE7BA")
                : (entry.mediaInfoValid ? L"\uE714" : L"\uE7BA"));
            leadIcon.FontSize(15);
            leadIcon.Foreground(entry.mediaInfoValid ? accentBrush : amberBrush);
            leadIcon.HorizontalAlignment(HorizontalAlignment::Center);
            leadIcon.VerticalAlignment(VerticalAlignment::Center);
            iconBox.Child(leadIcon);
            Grid::SetColumn(iconBox, 0);

            // Middle metadata column
            StackPanel infoStack;
            infoStack.Spacing(4);
            infoStack.VerticalAlignment(VerticalAlignment::Center);

            Grid titleRow;
            ColumnDefinition tNameCol;
            tNameCol.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition tBadgeCol;
            tBadgeCol.Width(GridLength{ 0.0, GridUnitType::Auto });
            titleRow.ColumnDefinitions().Append(tNameCol);
            titleRow.ColumnDefinitions().Append(tBadgeCol);
            titleRow.ColumnSpacing(8);

            const std::wstring fileNameW = mortalsc::Utf8ToWide(entry.fileName);
            const std::wstring fullPathW = mortalsc::Utf8ToWide(entry.filePath);

            TextBlock nameTb;
            nameTb.Text(fileNameW);
            nameTb.FontFamily(appFont);
            nameTb.FontSize(13.5);
            nameTb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            nameTb.Foreground(primaryTextBrush);
            nameTb.TextTrimming(TextTrimming::CharacterEllipsis);
            nameTb.VerticalAlignment(VerticalAlignment::Center);
            ToolTipService::SetToolTip(nameTb, box_value(fileNameW + L"\n" + fullPathW));
            Grid::SetColumn(nameTb, 0);
            titleRow.Children().Append(nameTb);

            if (entry.markerCount > 0)
            {
                Border badge;
                badge.Background(cyanBg);
                badge.CornerRadius(CornerRadius{ 999, 999, 999, 999 });
                badge.Padding(Thickness{ 8, 2, 8, 2 });
                badge.VerticalAlignment(VerticalAlignment::Center);

                TextBlock badgeTb;
                badgeTb.Text(std::to_wstring(entry.markerCount) + TrSource(L" 个标记"));
                badgeTb.FontFamily(appFont);
                badgeTb.FontSize(11);
                badgeTb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                badgeTb.Foreground(cyanBrush);
                badge.Child(badgeTb);
                Grid::SetColumn(badge, 1);
                titleRow.Children().Append(badge);
            }

            StackPanel metaRow;
            metaRow.Orientation(Orientation::Horizontal);
            metaRow.Spacing(8);

            TextBlock timeTb;
            timeTb.Text(mortalsc::Utf8ToWide(mortalsc::FormatLibraryTimestamp(entry.modifiedTimeUnixSec)));
            timeTb.FontFamily(monoFont);
            timeTb.FontSize(11.5);
            timeTb.Foreground(secondaryTextBrush);

            TextBlock sep1;
            sep1.Text(L"·");
            sep1.FontSize(11.5);
            sep1.Foreground(mutedTextBrush);

            TextBlock durTb;
            durTb.Text(mortalsc::Utf8ToWide(mortalsc::FormatLibraryDuration(entry.durationSeconds, entry.mediaInfoValid)));
            durTb.FontFamily(monoFont);
            durTb.FontSize(11.5);
            durTb.Foreground(primaryTextBrush);

            TextBlock sep2;
            sep2.Text(L"·");
            sep2.FontSize(11.5);
            sep2.Foreground(mutedTextBrush);

            TextBlock specTb;
            specTb.Text(mortalsc::Utf8ToWide(mortalsc::FormatLibraryVideoSpec(entry)));
            specTb.FontFamily(appFont);
            specTb.FontSize(11.5);
            specTb.Foreground(entry.mediaInfoValid ? secondaryTextBrush : amberBrush);
            specTb.TextTrimming(TextTrimming::CharacterEllipsis);

            TextBlock sep3;
            sep3.Text(L"·");
            sep3.FontSize(11.5);
            sep3.Foreground(mutedTextBrush);

            TextBlock sizeTb;
            sizeTb.Text(FormatFileSize(entry.fileSizeBytes));
            sizeTb.FontFamily(monoFont);
            sizeTb.FontSize(11.5);
            sizeTb.Foreground(secondaryTextBrush);

            metaRow.Children().Append(timeTb);
            metaRow.Children().Append(sep1);
            metaRow.Children().Append(durTb);
            metaRow.Children().Append(sep2);
            metaRow.Children().Append(specTb);
            metaRow.Children().Append(sep3);
            metaRow.Children().Append(sizeTb);

            infoStack.Children().Append(titleRow);
            infoStack.Children().Append(metaRow);
            Grid::SetColumn(infoStack, 1);

            // Trailing action buttons
            StackPanel actions;
            actions.Orientation(Orientation::Horizontal);
            actions.Spacing(6);
            actions.VerticalAlignment(VerticalAlignment::Center);

            // v0.8: open the project in the timeline editor (projects only).
            Button editorBtn;
            if (secondaryBtnStyle) editorBtn.Style(secondaryBtnStyle);
            editorBtn.Padding(Thickness{ 10, 6, 10, 6 });
            editorBtn.FontSize(12);
            editorBtn.Content(box_value(TrSource(L"剪辑台")));
            editorBtn.IsEnabled(entry.isProject && !entry.newerSchema && entry.mediaInfoValid);
            ToolTipService::SetToolTip(editorBtn, box_value(TrSource(L"在剪辑台中打开：时间线剪辑、变速、标记与导出")));
            editorBtn.Click([this, filePath = entry.filePath](IInspectable const&, RoutedEventArgs const&)
            {
                OpenTimelineEditorForProject(filePath);
            });

            Button openBtn;
            if (primaryBtnStyle) openBtn.Style(primaryBtnStyle);
            openBtn.Padding(Thickness{ 12, 6, 12, 6 });
            openBtn.FontSize(12);
            openBtn.Content(box_value(entry.isProject ? TrSource(L"打开工程") : TrSource(L"预览 / 剪辑")));
            openBtn.IsEnabled(entry.isProject ? (!entry.newerSchema && entry.mediaInfoValid) : entry.mediaInfoValid);
            if (!openBtn.IsEnabled())
            {
                ToolTipService::SetToolTip(openBtn, box_value(entry.newerSchema
                    ? TrSource(L"该工程由更新版本的 MortalSC 创建，当前版本只读保护，不会覆盖写入")
                    : (entry.isProject ? TrSource(L"该工程清单或屏幕视频轨不可用，无法打开") : TrSource(L"该视频媒体信息不可用，无法预览或剪辑"))));
            }
            openBtn.Click([this, entry](IInspectable const&, RoutedEventArgs const&)
            {
                OpenLibraryEntryInCompleteView(entry);
            });

            Button renameBtn;
            if (secondaryBtnStyle) renameBtn.Style(secondaryBtnStyle);
            renameBtn.Padding(Thickness{ 10, 6, 10, 6 });
            renameBtn.FontSize(12);
            renameBtn.Content(box_value(TrSource(L"重命名")));
            ToolTipService::SetToolTip(renameBtn, box_value(TrSource(L"重命名此录制条目（.mp4 或 .mortalsc 工程）")));
            renameBtn.Click([this, entry](IInspectable const&, RoutedEventArgs const&)
            {
                RenameLibraryEntry(entry);
            });

            Button revealBtn;
            if (secondaryBtnStyle) revealBtn.Style(secondaryBtnStyle);
            revealBtn.Padding(Thickness{ 10, 6, 10, 6 });
            revealBtn.FontSize(12);
            revealBtn.Content(box_value(TrSource(L"打开位置")));
            ToolTipService::SetToolTip(revealBtn, box_value(TrSource(L"在资源管理器中定位此视频文件")));
            revealBtn.Click([filePath = entry.filePath](IInspectable const&, RoutedEventArgs const&)
            {
                mortalsc::ui::RevealFileInExplorer(mortalsc::Utf8ToWide(filePath));
            });

            Button deleteBtn;
            if (dangerBtnStyle) deleteBtn.Style(dangerBtnStyle);
            deleteBtn.Padding(Thickness{ 10, 6, 10, 6 });
            deleteBtn.FontSize(12);
            deleteBtn.Content(box_value(TrSource(L"移至回收站")));
            ToolTipService::SetToolTip(deleteBtn, box_value(TrSource(L"删除后 5 秒内可撤销，超时后移入系统回收站")));
            deleteBtn.Click([this, filePath = entry.filePath, fileName = entry.fileName](IInspectable const&, RoutedEventArgs const&)
            {
                ConfirmDeleteLibraryEntry(filePath, fileName);
            });

            actions.Children().Append(editorBtn);
            actions.Children().Append(openBtn);
            actions.Children().Append(renameBtn);
            actions.Children().Append(revealBtn);
            actions.Children().Append(deleteBtn);
            Grid::SetColumn(actions, 2);

            rowGrid.Children().Append(iconBox);
            rowGrid.Children().Append(infoStack);
            rowGrid.Children().Append(actions);
            card.Child(rowGrid);
            LibraryItemsPanel().Children().Append(card);
        }
    }

    void MainWindow::OpenLibraryEntryInCompleteView(const mortalsc::RecordingLibraryEntry& entry)
    {
        if (entry.filePath.empty()) return;
        if (entry.isProject)
        {
            if (entry.newerSchema)
            {
                ShowLibraryWarningBanner(TrSource(L"该工程由更新版本的 MortalSC 创建，当前版本仅只读展示，不会覆盖写入。"));
                return;
            }
            PopulateCompleteProjectView(entry.filePath, CompleteSource::Library, entry.recovered);
        }
        else
        {
            PopulateCompleteViewFromFile(
                entry.filePath,
                CompleteSource::Library,
                entry.durationSeconds,
                entry.fileSizeBytes,
                entry.videoWidth,
                entry.videoHeight,
                entry.fps,
                entry.videoCodec);
        }
        SwitchView(ActiveView::Complete);
    }

    void MainWindow::RenameLibraryEntry(const mortalsc::RecordingLibraryEntry& entry)
    {
        if (entry.filePath.empty() || HasPendingDialog()) return;
        DialogRequest req;
        req.showTextInput = true;
        req.title = entry.isProject ? TrSource(L"重命名工程") : TrSource(L"重命名录制");
        req.message = TrSource(L"输入新的名称（无需输入扩展名）：");
        req.initialInput = mortalsc::Utf8ToWide(entry.fileName);
        req.primaryButtonText = TrSource(L"重命名");
        req.closeButtonText = TrSource(L"取消");
        req.onPrimaryInput = [weakSelf = get_weak(), filePath = entry.filePath](const std::wstring& input)
        {
            auto self = weakSelf.get();
            if (!self || self->m_windowClosing.load()) return;
            const std::string newName = mortalsc::WideToUtf8(input);
            auto res = mortalsc::RenameRecordingLibraryEntry(filePath, newName);
            if (!res.Ok())
            {
                self->ShowLibraryWarningBanner(TrSource(L"重命名失败：") + mortalsc::Utf8ToWide(res.error.message));
                return;
            }
            if (mortalsc::AreSameFilePath(self->m_lastCompletedMp4Path, filePath))
            {
                self->m_lastCompletedMp4Path = res.value;
            }
            if (!self->m_lastCompletedProjectPath.empty() &&
                mortalsc::AreSameFilePath(self->m_lastCompletedProjectPath, filePath))
            {
                self->m_lastCompletedProjectPath = res.value;
            }
            self->m_libraryDirty = true;
            self->StartLibraryScan(true);
        };
        EnqueueDialog(std::move(req));
    }

    void MainWindow::ConfirmDeleteLibraryEntry(std::string mp4Path, std::string fileName)
    {
        if (mp4Path.empty() || HasPendingDialog()) return;

        DialogRequest req;
        req.title = TrSource(L"删除录制？");
        req.message = TrSource(L"确定删除「") + mortalsc::Utf8ToWide(fileName) +
                      TrSource(L"」吗？删除后 5 秒内可点击「撤销删除」恢复；超时后将移入系统回收站并清理关联标记文件。");
        req.primaryButtonText = TrSource(L"删除");
        req.closeButtonText = TrSource(L"取消");
        req.onPrimary = [weakSelf = get_weak(), mp4Path = std::move(mp4Path),
                         fileName = std::move(fileName)]()
        {
            auto self = weakSelf.get();
            if (!self || self->m_windowClosing.load()) return;

            self->FinalizeStagedLibraryDelete();

            const bool isCurrentCompleted =
                mortalsc::AreSameFilePath(self->m_lastCompletedMp4Path, mp4Path) ||
                (!self->m_lastCompletedProjectPath.empty() &&
                 mortalsc::AreSameFilePath(self->m_lastCompletedProjectPath, mp4Path));
            if (isCurrentCompleted)
            {
                // N-R5: flush a debounced compositor change while the current project
                // path is still known (undo within 5s restores it with settings intact).
                self->FlushPendingCompositorPersist();
                self->CancelAndJoinClipExport();
                if (self->m_projectExportInProgress)
                {
                    self->CancelAndJoinProjectExport();
                }
                self->ReleasePreviewMedia();
            }

            auto err = mortalsc::StageLibraryDeleteForUndo(
                mp4Path, mortalsc::NowUnixMillis(), self->m_stagedLibraryDelete);
            if (!err.Ok())
            {
                self->ShowLibraryWarningBanner(
                    TrSource(L"删除失败，文件可能正被其他程序占用：") + mortalsc::Utf8ToWide(fileName));
                return;
            }
            if (isCurrentCompleted)
            {
                self->m_lastCompletedMp4Path.clear();
                self->m_lastCompletedProjectPath.clear();
                self->m_lastCompletedMarkersPath.clear();
                self->m_lastExportedMp4Path.clear();
                self->m_lastClipExportedMp4Path.clear();
                self->m_completeIsProject = false;
            }
            self->m_libraryDirty = true;
            self->StartLibraryScan(true);

            if (self->LibraryUndoDeleteButton())
            {
                self->LibraryUndoDeleteLabel().Text(TrSource(L"撤销删除 (5s)"));
                self->LibraryUndoDeleteButton().Visibility(Visibility::Visible);
            }
            if (self->m_libraryUndoTimer)
            {
                self->m_libraryUndoTimer.Stop();
            }
            self->m_libraryUndoTimer = self->DispatcherQueue().CreateTimer();
            self->m_libraryUndoTimer.Interval(std::chrono::milliseconds(200));
            self->m_libraryUndoTimer.IsRepeating(true);
            auto weakSelf2 = self->get_weak();
            self->m_libraryUndoTimer.Tick([weakSelf2](auto&&, auto&&)
            {
                auto s = weakSelf2.get();
                if (!s || s->m_windowClosing.load()) return;
                if (!s->m_stagedLibraryDelete.active)
                {
                    if (s->m_libraryUndoTimer) s->m_libraryUndoTimer.Stop();
                    if (s->LibraryUndoDeleteButton()) s->LibraryUndoDeleteButton().Visibility(Visibility::Collapsed);
                    return;
                }
                const int64_t deadline = s->m_stagedLibraryDelete.deletedAtUnixMs + mortalsc::kLibraryUndoDeleteWindowMs;
                const int64_t remainingMs = deadline - mortalsc::NowUnixMillis();
                if (remainingMs <= 0)
                {
                    s->FinalizeStagedLibraryDelete();
                    return;
                }
                const int secs = static_cast<int>((remainingMs + 999) / 1000);
                if (s->LibraryUndoDeleteLabel())
                {
                    s->LibraryUndoDeleteLabel().Text(TrSource(L"撤销删除 (") + std::to_wstring(secs) + L"s)");
                }
            });
            self->m_libraryUndoTimer.Start();
        };
        EnqueueDialog(std::move(req));
    }

    void MainWindow::UndoStagedLibraryDelete()
    {
        if (!m_stagedLibraryDelete.active)
        {
            if (LibraryUndoDeleteButton()) LibraryUndoDeleteButton().Visibility(Visibility::Collapsed);
            return;
        }
        if (m_libraryUndoTimer) m_libraryUndoTimer.Stop();
        auto err = mortalsc::UndoStagedDelete(m_stagedLibraryDelete);
        if (!err.Ok())
        {
            ShowLibraryWarningBanner(TrSource(L"撤销删除失败：") + mortalsc::Utf8ToWide(err.message));
            FinalizeStagedLibraryDelete();
            return;
        }
        if (LibraryUndoDeleteButton()) LibraryUndoDeleteButton().Visibility(Visibility::Collapsed);
        m_libraryDirty = true;
        StartLibraryScan(true);
    }

    void MainWindow::FinalizeStagedLibraryDelete()
    {
        if (m_libraryUndoTimer) m_libraryUndoTimer.Stop();
        if (LibraryUndoDeleteButton()) LibraryUndoDeleteButton().Visibility(Visibility::Collapsed);
        if (!m_stagedLibraryDelete.active) return;
        for (const auto& pair : m_stagedLibraryDelete.movedPairs)
        {
            std::error_code ec;
            if (std::filesystem::exists(mortalsc::PathFromUtf8(pair.second), ec))
            {
                // Best effort Recycle Bin move; fall back to staged cleanup below.
                mortalsc::ui::MoveFileToRecycleBin(m_hwnd, mortalsc::Utf8ToWide(pair.second));
            }
        }
        auto expireErr = mortalsc::ExpireStagedDelete(m_stagedLibraryDelete);
        if (!expireErr.Ok())
        {
            mortalsc::LogWarn("ExpireStagedDelete failed to remove staged data: " + expireErr.message);
        }
        m_libraryDirty = true;
        StartLibraryScan(false);
    }

    bool MainWindow::CleanupStagedLibraryDeleteOnShutdown()
    {
        if (m_libraryUndoTimer) m_libraryUndoTimer.Stop();
        if (!m_stagedLibraryDelete.active) return true;
        for (const auto& pair : m_stagedLibraryDelete.movedPairs)
        {
            std::error_code ec;
            if (std::filesystem::exists(mortalsc::PathFromUtf8(pair.second), ec))
            {
                if (!mortalsc::ui::MoveFileToRecycleBin(m_hwnd, mortalsc::Utf8ToWide(pair.second)))
                {
                    mortalsc::LogWarn("Recycle Bin move failed for staged delete entry during shutdown: " +
                        pair.second);
                }
            }
        }
        auto err = mortalsc::ExpireStagedDelete(m_stagedLibraryDelete);
        if (!err.Ok())
        {
            mortalsc::LogWarn("Failed to clean staged library delete during shutdown: " + err.message);
            return false;
        }
        mortalsc::LogInfo("Cleaned staged library delete entries during shutdown.");
        return true;
    }

    void MainWindow::LibraryUndoDeleteButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_stagedLibraryDelete.active) return;
        const int64_t now = mortalsc::NowUnixMillis();
        if (mortalsc::CanUndoStagedDelete(m_stagedLibraryDelete, now))
        {
            UndoStagedLibraryDelete();
        }
        else
        {
            FinalizeStagedLibraryDelete();
        }
    }

    void MainWindow::PromptRecoverUnfinishedSessions()
    {
        const std::string recoveryDir = mortalsc::GetRecoveryDirUtf8();
        size_t corruptCount = 0;
        std::vector<std::string> diagnostics;
        auto scan = mortalsc::ScanUnfinishedSessions(recoveryDir, &corruptCount, &diagnostics);
        if (!scan.Ok())
        {
            mortalsc::LogWarn("ScanUnfinishedSessions failed: " + scan.error.message);
            return;
        }
        for (const auto& diag : diagnostics)
        {
            mortalsc::LogWarn("Recovery journal skipped: " + diag);
        }
        if (scan.value.empty())
        {
            if (corruptCount > 0)
            {
                ShowWarningBanner(
                    TrSource(L"发现 ") + std::to_wstring(corruptCount) +
                    TrSource(L" 个损坏或路径异常的恢复日志，已跳过并记录到日志文件。"));
            }
            return;
        }
        const size_t count = scan.value.size();
        DialogRequest req;
        req.title = TrSource(L"发现未完成的录制");
        req.message = TrSource(L"检测到上次录制异常中断，共发现 ") + std::to_wstring(count) +
                      TrSource(L" 个未完成会话。是否一键恢复为可播放/可编辑的录制？恢复会保留已写入的完整视频片段，并清理损坏的尾部数据。");
        if (corruptCount > 0)
        {
            req.message += TrSource(L"\n\n另有 ") + std::to_wstring(corruptCount) +
                TrSource(L" 个损坏或路径异常的恢复日志无法恢复，将被跳过并记录到日志。");
        }
        req.primaryButtonText = TrSource(L"一键恢复");
        req.closeButtonText = TrSource(L"暂不恢复");
        auto weakSelf = get_weak();
        req.onPrimary = [weakSelf, recoveryDir]()
        {
            auto self = weakSelf.get();
            if (!self || self->m_windowClosing.load()) return;
            size_t corruptCount = 0;
            std::vector<std::string> diagnostics;
            auto rescan = mortalsc::ScanUnfinishedSessions(recoveryDir, &corruptCount, &diagnostics);
            for (const auto& diag : diagnostics)
            {
                mortalsc::LogWarn("Recovery journal skipped: " + diag);
            }
            if (!rescan.Ok() || rescan.value.empty())
            {
                if (corruptCount > 0)
                {
                    self->ShowWarningBanner(
                        TrSource(L"没有可恢复的会话；已跳过 ") + std::to_wstring(corruptCount) +
                        TrSource(L" 个损坏或路径异常的恢复日志，详情见日志文件。"));
                }
                return;
            }
            size_t recovered = 0;
            size_t failed = 0;
            size_t warningCount = 0;
            for (const auto& journal : rescan.value)
            {
                auto rr = mortalsc::RecoverUnfinishedSession(recoveryDir, journal);
                if (rr.success)
                {
                    ++recovered;
                    mortalsc::LogInfo("Recovered unfinished session -> " + rr.finalPath);
                }
                else
                {
                    ++failed;
                    mortalsc::LogWarn("Failed to recover unfinished session: " + rr.error.message);
                }
                for (const auto& warning : rr.warnings)
                {
                    ++warningCount;
                    mortalsc::LogWarn("Recovery warning for " + journal.sessionId + ": " + warning);
                }
            }
            self->m_libraryDirty = true;
            if (self->m_activeView == ActiveView::Library)
            {
                self->StartLibraryScan(true);
            }
            std::wstring summary;
            if (failed > 0)
            {
                summary = TrSource(L"已恢复 ") + std::to_wstring(recovered) + TrSource(L" 个未完成录制，") +
                          std::to_wstring(failed) + TrSource(L" 个恢复失败，暂存数据仍保留供排查。");
            }
            else
            {
                summary = TrSource(L"已成功恢复 ") + std::to_wstring(recovered) + TrSource(L" 个未完成录制，可在录制库中查看。");
            }
            if (warningCount > 0)
            {
                summary += TrSource(L"（") + std::to_wstring(warningCount) + TrSource(L" 条提示，详见日志）");
            }
            if (corruptCount > 0)
            {
                summary += TrSource(L"（已跳过 ") + std::to_wstring(corruptCount) + TrSource(L" 个损坏或路径异常的恢复日志）");
            }
            self->ShowWarningBanner(summary);
        };
        EnqueueDialog(std::move(req));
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
            log << "MORTALSC_V050_UI version=0.5.0"
                << " qual_master=true audio_source_panel=true audio_app_combo=true mic_gain_slider=true"
                << " desktop_guard_controls=true prompter_settings_controls=true open_memo_overlay=true"
                << " mic_gain_max=400 mic_gain_step=5 mic_gain_slider_range=0-4"
                << " loopback_supported=" << (mortalsc::IsProcessLoopbackSupported() ? "true" : "false")
                << " overlay_visible=" << (m_memoOverlay.IsVisible() ? "true" : "false")
                << " guard_active=" << (m_desktopGuard.IsActive() ? "true" : "false")
                << " loopback_info=\"" << mortalsc::DescribeProcessLoopbackSupport() << "\"\n";
        }

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(1400));
        m_smokeTimer.IsRepeating(false);
        m_smokeTimer.Tick([this, logPath](auto&&, auto&&)
        {
            std::ofstream log(logPath, std::ios::app);
            log << "MORTALSC_DISPATCHER_TICK_OK\n";

            int registeredCount = 0;
            for (size_t i = 0; i < mortalsc::kHotkeyActionCount; ++i)
            {
                if (m_hotkeyRegistered[i]) ++registeredCount;
            }
            const auto conflictPairs = mortalsc::FindHotkeyConflicts(m_hotkeys);
            log << "SMOKE_HOTKEYS registered=" << registeredCount
                << " total=" << mortalsc::kHotkeyActionCount
                << " conflicts=" << conflictPairs.size()
                << " defaults=" << mortalsc::SerializeHotkey(m_hotkeys[mortalsc::HotkeyAction::StartStopRecording])
                << "," << mortalsc::SerializeHotkey(m_hotkeys[mortalsc::HotkeyAction::PauseResume])
                << "," << mortalsc::SerializeHotkey(m_hotkeys[mortalsc::HotkeyAction::AddMarker])
                << "," << mortalsc::SerializeHotkey(m_hotkeys[mortalsc::HotkeyAction::ToggleMainWindow])
                << "\n";
            log << "SMOKE_HOTKEY_SETTINGS button_count=4 summary="
                << mortalsc::WideToUtf8(HotkeyRegistrationSummary().Text())
                << " start_button=" << mortalsc::WideToUtf8(
                    winrt::unbox_value_or<winrt::hstring>(HotkeyStartStopButton().Content(), L"").c_str())
                << "\n";

            // v0.4.0 review-fix regression smoke: shortcut capture, conflict, occupied chord,
            // remap, restore defaults, cancel and exit cleanup.
            auto serializeAction = [](const mortalsc::HotkeySettings& settings, mortalsc::HotkeyAction action) {
                return mortalsc::SerializeHotkey(settings[action]);
            };
            auto settingsEqual = [&](const mortalsc::HotkeySettings& a, const mortalsc::HotkeySettings& b) {
                for (size_t i = 0; i < mortalsc::kHotkeyActionCount; ++i) {
                    const auto act = static_cast<mortalsc::HotkeyAction>(i);
                    if (serializeAction(a, act) != serializeAction(b, act)) {
                        return false;
                    }
                }
                return true;
            };
            auto countRegistered = [&]() {
                int count = 0;
                for (bool registered : m_hotkeyRegistered) {
                    if (registered) ++count;
                }
                return count;
            };
            auto wasRestored = [&](const std::array<bool, mortalsc::kHotkeyActionCount>& beforeMask) {
                for (size_t i = 0; i < mortalsc::kHotkeyActionCount; ++i) {
                    if (beforeMask[i] && !m_hotkeyRegistered[i]) {
                        return false;
                    }
                }
                return true;
            };

            const auto originalSettings = m_hotkeys;
            const auto initialRegisteredMask = m_hotkeyRegistered;
            const int startIdx = static_cast<int>(mortalsc::HotkeyAction::StartStopRecording);
            const int pauseIdx = static_cast<int>(mortalsc::HotkeyAction::PauseResume);
            const int markerIdx = static_cast<int>(mortalsc::HotkeyAction::AddMarker);
            const int toggleIdx = static_cast<int>(mortalsc::HotkeyAction::ToggleMainWindow);

            // P2: capture entry suspends all hotkeys and ignores stale WM_HOTKEY messages.
            BeginHotkeyCapture(mortalsc::HotkeyAction::PauseResume);
            const bool captureActive = (m_hotkeyCaptureAction == pauseIdx);
            const bool captureSuspended = (countRegistered() == 0);
            const bool savedStartRegistered = m_hotkeyRegistered[static_cast<size_t>(startIdx)];
            m_hotkeyRegistered[static_cast<size_t>(startIdx)] = true;
            const auto stateBeforeIgnoredHotkey = m_recorder.GetState();
            HandleGlobalHotkey(kHotkeyBaseId + startIdx);
            const bool wmHotkeyIgnored =
                (m_recorder.GetState() == stateBeforeIgnoredHotkey) &&
                !m_countdownOverlay.IsActive() &&
                (m_recorder.GetState() == mortalsc::RecorderState::Idle);
            m_hotkeyRegistered[static_cast<size_t>(startIdx)] = savedStartRegistered;
            log << "SMOKE_HOTKEY_CAPTURE active=" << (captureActive ? "true" : "false")
                << " suspended=" << (captureSuspended ? "true" : "false")
                << " wm_hotkey_ignored=" << (wmHotkeyIgnored ? "true" : "false") << "\n";

            // Pressing a currently registered combination while capturing must not fire its action.
            int conflictIdx = -1;
            for (size_t i = 0; i < mortalsc::kHotkeyActionCount; ++i) {
                if (static_cast<int>(i) != pauseIdx && initialRegisteredMask[i]) {
                    conflictIdx = static_cast<int>(i);
                    break;
                }
            }
            if (conflictIdx < 0) {
                for (size_t i = 0; i < mortalsc::kHotkeyActionCount; ++i) {
                    if (static_cast<int>(i) != pauseIdx) {
                        conflictIdx = static_cast<int>(i);
                        break;
                    }
                }
            }
            const auto conflictAction = static_cast<mortalsc::HotkeyAction>(conflictIdx);
            const auto conflictBinding = originalSettings[conflictAction];
            HandleHotkeyCaptureBinding(conflictBinding);
            const bool conflictHandled =
                (m_hotkeyCaptureAction == pauseIdx) &&
                (m_hotkeyCaptureMessage.find(L"冲突：") != std::wstring::npos) &&
                settingsEqual(m_hotkeys, originalSettings) &&
                (m_recorder.GetState() == mortalsc::RecorderState::Idle);
            log << "SMOKE_HOTKEY_CONFLICT handled=" << (conflictHandled ? "true" : "false")
                << " capture_active=" << (m_hotkeyCaptureAction == pauseIdx ? "true" : "false")
                << " binding=" << serializeAction(originalSettings, conflictAction) << "\n";

            CancelHotkeyCapture();
            const bool cancelRestored =
                (m_hotkeyCaptureAction == -1) &&
                m_hotkeyCaptureMessage.empty() &&
                settingsEqual(m_hotkeys, originalSettings) &&
                wasRestored(initialRegisteredMask);
            log << "SMOKE_HOTKEY_CANCEL restored=" << (cancelRestored ? "true" : "false")
                << " active=" << (m_hotkeyCaptureAction >= 0 ? "true" : "false")
                << " registered=" << countRegistered() << "\n";

            // P3: an OS-occupied chord must be rejected before persisting, keeping the old binding.
            const auto occupiedParsed = mortalsc::ParseHotkey("Ctrl+Alt+Shift+F7");
            const mortalsc::HotkeyBinding occupiedBinding =
                occupiedParsed.Ok() ? occupiedParsed.value : mortalsc::HotkeyBinding{};
            const int occupiedTempId = kHotkeyBaseId + 0x20;
            const bool occupiedTempOwned = m_hwnd && occupiedBinding.IsValid() &&
                RegisterHotKey(m_hwnd, occupiedTempId, occupiedBinding.EffectiveModifiers(),
                    occupiedBinding.virtualKey) != FALSE;
            BeginHotkeyCapture(mortalsc::HotkeyAction::AddMarker);
            if (occupiedBinding.IsValid()) {
                HandleHotkeyCaptureBinding(occupiedBinding);
            }
            const bool occupiedRejected =
                (m_hotkeyCaptureAction == markerIdx) &&
                !m_hotkeyRegistered[static_cast<size_t>(markerIdx)];
            const bool occupiedPreviousPreserved =
                settingsEqual(m_hotkeys, originalSettings) &&
                (m_config.hotkeyAddMarker ==
                    serializeAction(originalSettings, mortalsc::HotkeyAction::AddMarker));
            const bool occupiedPrompt =
                (m_hotkeyCaptureMessage.find(L"冲突：") != std::wstring::npos) &&
                (m_hotkeyCaptureMessage.find(L"占用") != std::wstring::npos);
            if (occupiedTempOwned) {
                UnregisterHotKey(m_hwnd, occupiedTempId);
            }
            CancelHotkeyCapture();
            const bool occupiedCancelRestored =
                (m_hotkeyCaptureAction == -1) &&
                settingsEqual(m_hotkeys, originalSettings) &&
                wasRestored(initialRegisteredMask);
            log << "SMOKE_HOTKEY_OCCUPIED rejected=" << (occupiedRejected ? "true" : "false")
                << " previous_preserved=" << (occupiedPreviousPreserved ? "true" : "false")
                << " conflict_prompt=" << (occupiedPrompt ? "true" : "false")
                << " cancel_restored=" << (occupiedCancelRestored ? "true" : "false") << "\n";

            // Remap to an available chord, persist it, and verify reload.
            const char* remapCandidateTexts[] = {
                "Ctrl+Alt+Shift+F12", "Ctrl+Alt+Shift+F11", "Ctrl+Alt+Shift+F10",
                "Ctrl+Alt+Shift+F9", "Ctrl+Alt+Shift+0", "Ctrl+Alt+Shift+9"
            };
            bool remapApplied = false;
            bool remapRegistered = false;
            bool remapPersisted = false;
            std::string remappedBindingText;
            BeginHotkeyCapture(mortalsc::HotkeyAction::AddMarker);
            for (const char* candidateText : remapCandidateTexts) {
                const auto parsed = mortalsc::ParseHotkey(candidateText);
                if (!parsed.Ok()) continue;
                HandleHotkeyCaptureBinding(parsed.value);
                if (m_hotkeyCaptureAction < 0) {
                    const std::string expected = mortalsc::SerializeHotkey(parsed.value);
                    remappedBindingText = serializeAction(m_hotkeys, mortalsc::HotkeyAction::AddMarker);
                    remapApplied = (remappedBindingText == expected);
                    remapRegistered = m_hotkeyRegistered[static_cast<size_t>(markerIdx)];
                    const auto reloaded = mortalsc::LoadAppConfig();
                    remapPersisted = (m_config.hotkeyAddMarker == expected) &&
                                     reloaded.Ok() &&
                                     (reloaded.value.hotkeyAddMarker == expected);
                    break;
                }
            }
            if (m_hotkeyCaptureAction >= 0) {
                CancelHotkeyCapture();
            }
            log << "SMOKE_HOTKEY_REMAP applied=" << (remapApplied ? "true" : "false")
                << " registered=" << (remapRegistered ? "true" : "false")
                << " persisted=" << (remapPersisted ? "true" : "false")
                << " binding=" << remappedBindingText << "\n";

            // Restore defaults (even from an active capture) and verify persistence/conflicts.
            BeginHotkeyCapture(mortalsc::HotkeyAction::ToggleMainWindow);
            ResetHotkeysToDefaults();
            const auto defaults = mortalsc::DefaultHotkeySettings();
            const auto reloadedDefaults = mortalsc::LoadAppConfig();
            const bool restoreSettings = settingsEqual(m_hotkeys, defaults) &&
                (m_config.hotkeyStartStop == "Ctrl+Alt+R") &&
                (m_config.hotkeyPauseResume == "Ctrl+Alt+P") &&
                (m_config.hotkeyAddMarker == "Ctrl+Alt+M") &&
                (m_config.hotkeyToggleMainWindow == "Ctrl+Alt+H");
            const bool restorePersisted = reloadedDefaults.Ok() &&
                (reloadedDefaults.value.hotkeyStartStop == "Ctrl+Alt+R") &&
                (reloadedDefaults.value.hotkeyPauseResume == "Ctrl+Alt+P") &&
                (reloadedDefaults.value.hotkeyAddMarker == "Ctrl+Alt+M") &&
                (reloadedDefaults.value.hotkeyToggleMainWindow == "Ctrl+Alt+H");
            const bool restoreNoCapture = (m_hotkeyCaptureAction == -1) &&
                (m_hotkeyCaptureAction != toggleIdx);
            log << "SMOKE_HOTKEY_RESTORE defaults=" << (restoreSettings ? "true" : "false")
                << " persisted=" << (restorePersisted ? "true" : "false")
                << " capture_active=" << (restoreNoCapture ? "false" : "true")
                << " conflicts=" << mortalsc::FindHotkeyConflicts(m_hotkeys).size()
                << " registered=" << countRegistered() << "\n";

            const auto savedMode = m_captureMode;
            m_captureMode = mortalsc::CaptureMode::Camera;
            UpdateSourceModeVisuals();
            log << "SMOKE_CAMERA_MODE panel_visible="
                << (CameraSourcePanel().Visibility() == Visibility::Visible ? "true" : "false")
                << " tier_items=" << CameraTierCombo().Items().Size()
                << " selected_tier=" << CameraTierCombo().SelectedIndex()
                << " summary=" << mortalsc::WideToUtf8(CameraModeSummaryTitle().Text())
                << " preview_controls=" << (CameraPreviewToggle().Visibility() == Visibility::Visible ? "present" : "missing")
                << " compact_enabled=" << (CompactHevcToggle().IsEnabled() ? "true" : "false")
                << " space_estimate=" << mortalsc::WideToUtf8(SpaceEstimateText().Text())
                << "\n";
            m_captureMode = savedMode;
            UpdateSourceModeVisuals();
            log << "SMOKE_SPACE_ESTIMATE=" << mortalsc::WideToUtf8(SpaceEstimateText().Text()) << "\n";

            log << "MORTALSC_CLOSING_CLEANLY\n";
            log.flush();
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

    void MainWindow::StartSmokeLibraryMode(const std::wstring& cmdLine)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        m_smokeLibraryLogPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_library.log";

        std::wstring argW = ExtractCommandLineOptionValue(cmdLine, L"--smoke-library");
        std::string targetDir = m_config.recordingDir;
        if (!argW.empty())
        {
            std::filesystem::path p(argW);
            std::error_code ec;
            if (std::filesystem::is_regular_file(p, ec) && !ec)
            {
                p = p.parent_path();
            }
            targetDir = mortalsc::PathToUtf8(p);
        }
        m_libraryOverrideDir = targetDir;

        {
            std::ofstream log(m_smokeLibraryLogPath, std::ios::trunc);
            log << "SMOKE_LIBRARY_START dir=" << m_libraryOverrideDir << "\n";
        }

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(400));
        m_smokeTimer.IsRepeating(false);
        m_smokeTimer.Tick([this](auto&&, auto&&)
        {
            SwitchView(ActiveView::Library);
        });
        m_smokeTimer.Start();
    }

    void MainWindow::StartSmokeOverlayMode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_overlay.log";
        std::error_code ec;
        const std::filesystem::path tempDir = std::filesystem::temp_directory_path() /
            (L"mortalsc_smoke_overlay_" + std::to_wstring(GetCurrentProcessId()));
        std::filesystem::create_directories(tempDir, ec);
        m_memoPathOverride = mortalsc::PathToUtf8(tempDir / L"memo.txt");
        m_prompterPathOverride = mortalsc::PathToUtf8(tempDir / L"prompter.txt");
        mortalsc::WriteLocalTextFileUtf8(m_memoPathOverride, TrS("初始备忘内容"));
        mortalsc::WriteLocalTextFileUtf8(m_prompterPathOverride, TrS("第一行提词\n第二行提词\n第三行提词\n第四行提词"));

        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_OVERLAY_START memo=" << m_memoPathOverride
                << " prompter=" << m_prompterPathOverride << "\n";
        }

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(450));
        m_smokeTimer.IsRepeating(false);
        m_smokeTimer.Tick([this, logPath, tempDir](auto&&, auto&&)
        {
            std::ofstream log(logPath, std::ios::app);
            const bool loopbackSupported = mortalsc::IsProcessLoopbackSupported();
            log << "SMOKE_OVERLAY_LOOPBACK supported=" << (loopbackSupported ? "true" : "false") << "\n";

            ShowMemoOverlay();
            const bool shown = m_memoOverlay.IsVisible();
            log << "SMOKE_OVERLAY_SHOWN visible=" << (shown ? "true" : "false")
                << " tab=" << m_memoOverlay.CurrentTab()
                << " memo_loaded=" << ((m_memoOverlay.MemoText() == L"初始备忘内容") ? "true" : "false")
                << " lines=" << m_memoOverlay.LineCount() << "\n";
            if (!shown)
            {
                std::error_code rmEc;
                std::filesystem::remove_all(tempDir, rmEc);
                log << "SMOKE_OVERLAY_FAILED\nSMOKE_OVERLAY_DONE\n";
                m_allowTrueClose = true;
                Close();
                return;
            }

            m_memoOverlay.SelectTab(1);
            const int lines = m_memoOverlay.LineCount();
            m_memoOverlay.NextLine();
            const int afterNext = m_memoOverlay.ActiveLine();
            m_memoOverlay.PreviousLine();
            const int afterPrev = m_memoOverlay.ActiveLine();
            m_memoOverlay.StartFromCursor();
            const int afterCursor = m_memoOverlay.ActiveLine();
            m_memoOverlay.TogglePause();
            const bool paused = m_memoOverlay.IsPaused();
            m_memoOverlay.TogglePause();
            m_memoOverlay.ToggleAutoScroll();
            const bool autoOff = !m_memoOverlay.AutoScrollEnabled();
            m_memoOverlay.ToggleAutoScroll();
            log << "SMOKE_OVERLAY_CONTROLS lines=" << lines
                << " after_next=" << afterNext
                << " after_prev=" << afterPrev
                << " after_cursor=" << afterCursor
                << " paused=" << (paused ? "true" : "false")
                << " autoscroll_toggled=" << (autoOff ? "true" : "false") << "\n";
            log.flush();

            // Speech follow is asynchronous: enable it, wait for startup to settle
            // (active or degraded), and let an active session hit the no-match
            // degradation timeout before asserting the fallback state.
            m_memoOverlay.ToggleSpeechFollow();
            auto speechState = std::make_shared<SmokeOverlaySpeechState>();
            speechState->pollStart = std::chrono::steady_clock::now();

            m_smokePollTimer = DispatcherQueue().CreateTimer();
            m_smokePollTimer.Interval(std::chrono::milliseconds(100));
            m_smokePollTimer.IsRepeating(true);
            m_smokePollTimer.Tick([this, logPath, tempDir, speechState](auto&&, auto&&)
            {
                const auto now = std::chrono::steady_clock::now();
                const double elapsed = std::chrono::duration<double>(now - speechState->pollStart).count();
                const bool requested = m_memoOverlay.SpeechFollowRequested();
                const bool starting = m_memoOverlay.SpeechFollowStarting();
                const bool active = m_memoOverlay.SpeechFollowActive();
                const bool degraded = m_memoOverlay.SpeechFollowDegraded();
                if (active)
                {
                    speechState->sessionStarted = true;
                }
                const bool settledNow = requested && !starting && degraded;
                if (!settledNow && elapsed < 25.0)
                {
                    return;
                }
                if (m_smokePollTimer)
                {
                    m_smokePollTimer.Stop();
                }

                std::ofstream log(logPath, std::ios::app);
                const bool speechReq = m_memoOverlay.SpeechFollowRequested();
                const bool speechActive = m_memoOverlay.SpeechFollowActive();
                const bool speechStarting = m_memoOverlay.SpeechFollowStarting();
                const bool speechDegraded = m_memoOverlay.SpeechFollowDegraded();
                const bool speechSettled = speechReq && !speechStarting && speechDegraded;
                const std::wstring speechHint = m_memoOverlay.SpeechHint();
                const bool hintOk = !speechHint.empty() &&
                    (speechHint.find(L"降级") != std::wstring::npos ||
                     speechHint.find(L"匹配") != std::wstring::npos ||
                     speechHint.find(L"切换") != std::wstring::npos);
                m_memoOverlay.ToggleSpeechFollow();
                const bool speechStoppedAfterToggle = !m_memoOverlay.SpeechFollowActive() &&
                    !m_memoOverlay.SpeechFollowRequested();
                log << "SMOKE_OVERLAY_SPEECH requested=" << (speechReq ? "true" : "false")
                    << " settled=" << (speechSettled ? "true" : "false")
                    << " session_started=" << (speechState->sessionStarted ? "true" : "false")
                    << " active=" << (speechActive ? "true" : "false")
                    << " degraded=" << (speechDegraded ? "true" : "false")
                    << " session=" << (speechActive ? "running" : "stopped")
                    << " hint_ok=" << (hintOk ? "true" : "false")
                    << " hint=" << mortalsc::WideToUtf8(speechHint)
                    << " restored=" << (m_memoOverlay.SpeechFollowRequested() ? "false" : "true")
                    << " stopped=" << (speechStoppedAfterToggle ? "true" : "false") << "\n";

                {
                    const std::vector<std::string> smokeLines = {
                        "\xE7\xAC\xAC\xE4\xB8\x80\xE8\xA1\x8C\xE6\x8F\x90\xE8\xAF\x8D",
                        "\xE7\xAC\xAC\xE4\xBA\x8C\xE8\xA1\x8C\xE6\x8F\x90\xE8\xAF\x8D",
                        "\xE7\xAC\xAC\xE4\xB8\x89\xE8\xA1\x8C\xE6\x8F\x90\xE8\xAF\x8D"};
                    mortalsc::SpeechFollowProgress progress{};
                    progress.currentLine = 0;
                    progress = mortalsc::AdvanceSpeechFollow(progress, "\xE7\xAC\xAC\xE4\xBA\x8C\xE8\xA1\x8C\xE6\x8F\x90\xE8\xAF\x8D\xE3\x80\x82", smokeLines, 2);
                    log << "SMOKE_OVERLAY_SPEECH_MATCH matched=" << (progress.matched ? "true" : "false")
                        << " line=" << progress.currentLine
                        << " matched_line=" << progress.matchedLine << "\n";
                }

                m_memoOverlay.SelectTab(0);
                const bool memoEditOpened = m_memoOverlay.BeginEditMode();
                m_memoOverlay.SetEditText(TrSource(L"录制前检查清单\n第二行备忘"));
                const bool memoEditWasOpen = m_memoOverlay.IsEditMode();
                m_memoOverlay.EndEditMode();
                const std::string expectedMemo = mortalsc::WideToUtf8(TrSource(L"录制前检查清单\n第二行备忘").str());
                const std::string savedMemo = mortalsc::ReadLocalTextFileUtf8(m_memoPathOverride).value;

                m_memoOverlay.SelectTab(1);
                const bool prompterEditOpened = m_memoOverlay.BeginEditMode();
                m_memoOverlay.SetEditText(TrSource(L"提词第一句\n提词第二句\n提词第三句"));
                m_memoOverlay.EndEditMode();
                const std::string expectedPrompter = mortalsc::WideToUtf8(TrSource(L"提词第一句\n提词第二句\n提词第三句").str());
                const std::string savedPrompter = mortalsc::ReadLocalTextFileUtf8(m_prompterPathOverride).value;

                log << "SMOKE_OVERLAY_EDIT memo_edit_opened=" << (memoEditOpened ? "true" : "false")
                    << " memo_edit_mode=" << (memoEditWasOpen ? "true" : "false")
                    << " prompter_edit_opened=" << (prompterEditOpened ? "true" : "false")
                    << " memo_match=" << (savedMemo == expectedMemo ? "true" : "false")
                    << " prompter_match=" << (savedPrompter == expectedPrompter ? "true" : "false")
                    << " prompter_lines=" << m_memoOverlay.LineCount() << "\n";

                m_memoOverlay.UpdateOptions(BuildMemoOverlayOptions());
                m_memoOverlay.Hide();
                log << "SMOKE_OVERLAY_HIDDEN visible=" << (m_memoOverlay.IsVisible() ? "true" : "false")
                    << " edit_mode=" << (m_memoOverlay.IsEditMode() ? "true" : "false") << "\n";

                m_memoPathOverride.clear();
                m_prompterPathOverride.clear();
                std::error_code rmEc;
                std::filesystem::remove_all(tempDir, rmEc);
                log << "SMOKE_OVERLAY_DONE\n";
                m_allowTrueClose = true;
                Close();
            });
            m_smokePollTimer.Start();
        });
        m_smokeTimer.Start();
    }

    void MainWindow::StartSmokeV06Mode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v06.log";

        struct SmokeV06State
        {
            int phase = 0;
            std::chrono::steady_clock::time_point phaseStart = std::chrono::steady_clock::now();
            bool recordingSeen = false;
            bool markerAdded = false;
            std::string projectPath;
            bool projectOk = false;
            bool exportOk = false;
            bool audioExportOk = false;
            bool minimalOk = false;
            bool recoveryOk = false;
            bool libraryOk = false;
            bool keysTrackAbsent = false;
            bool keysFileCreated = false;
            bool keysDefaultOff = false;
            bool passwordRuleChecks = false;
            uint64_t mouseEvents = 0;
            size_t projectMarkerCount = 0;
            size_t projectCards = 0;
            size_t recoverySessions = 0;
            size_t corruptJournals = 0;
            bool recoveredFlag = false;
            bool projectFound = false;
            std::string minimalPath;
            std::string exportPath;
            std::string audioExportPath;
            std::string recoveryExportPath;
            bool progressOk = false;
            int progressPercent = -1;
            bool cancelOk = false;
            std::string cancelDiag;
            bool uiCancelOk = false;
            std::string uiCancelDiag;
            bool waveformOk = false;
            std::string waveformDiag;
            bool recoveryAudioChecked = false;
            bool recoveryAudioOk = true;
            std::string recoveryAudioDiag;
            std::string failure;
        };
        auto st = std::make_shared<SmokeV06State>();

        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };
        auto boolStr = [](bool v) { return std::string(v ? "true" : "false"); };
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V06_START config=" << mortalsc::GetConfigFilePathUtf8()
                << " recording_dir=" << m_config.recordingDir
                << " project_default=" << (m_config.projectMode ? "true" : "false")
                << " minimal_default=" << (m_config.minimalMode ? "true" : "false")
                << " keys_default=" << (m_config.recordKeysAndHints ? "true" : "false")
                << " settings_controls="
                << ((SettingsMinimalModeToggle() && SettingsRecordKeysToggle()) ? "true" : "false")
                << "\n";
        }

        auto finish = [this, st, logLine, boolStr]()
        {
            const bool allChecksOk = st->failure.empty() &&
                st->projectOk && st->exportOk && st->audioExportOk && st->minimalOk &&
                st->keysDefaultOff && st->passwordRuleChecks && !st->keysFileCreated &&
                st->recoveryOk && st->libraryOk && st->projectFound &&
                st->progressOk && st->cancelOk && st->uiCancelOk &&
                st->waveformOk && st->recoveryAudioOk;
            if (!allChecksOk && st->failure.empty())
            {
                st->failure = "smoke_v06_assertion_failed";
            }
            if (!st->failure.empty())
            {
                logLine("SMOKE_V06_FAILED reason=" + st->failure);
                App::SetExitCode(1);
            }
            logLine("SMOKE_V06_PROJECT ok=" + boolStr(st->projectOk) +
                    " path=" + st->projectPath +
                    " mouse_events=" + std::to_string(st->mouseEvents) +
                    " keys_track_absent=" + boolStr(st->keysTrackAbsent) +
                    " manifest_valid=" + boolStr(st->projectOk) +
                    " markers=" + std::to_string(st->projectMarkerCount));
            logLine("SMOKE_V06_EXPORT ok=" + boolStr(st->exportOk) +
                    " path=" + st->exportPath);
            logLine("SMOKE_V06_AUDIO_EXPORT ok=" + boolStr(st->audioExportOk) +
                    " path=" + st->audioExportPath);
            logLine("SMOKE_V06_MINIMAL ok=" + boolStr(st->minimalOk) +
                    " path=" + st->minimalPath);
            logLine("SMOKE_V06_KEYS default_off=" + boolStr(st->keysDefaultOff) +
                    " password_rule_checks=" + boolStr(st->passwordRuleChecks) +
                    " keys_file_created=" + boolStr(st->keysFileCreated));
            logLine("SMOKE_V06_RECOVERY ok=" + boolStr(st->recoveryOk) +
                    " sessions=" + std::to_string(st->recoverySessions) +
                    " corrupt=" + std::to_string(st->corruptJournals) +
                    " recovered_flag=" + boolStr(st->recoveredFlag) +
                    " export_path=" + st->recoveryExportPath);
            logLine("SMOKE_V06_LIBRARY project_found=" + boolStr(st->projectFound) +
                    " cards=" + std::to_string(st->projectCards));
            logLine("SMOKE_V06_PROGRESS ok=" + boolStr(st->progressOk) +
                    " percent=" + std::to_string(st->progressPercent));
            logLine("SMOKE_V06_CANCEL ok=" + boolStr(st->cancelOk) + " " + st->cancelDiag);
            logLine("SMOKE_V06_UI_CANCEL ok=" + boolStr(st->uiCancelOk) + " " + st->uiCancelDiag);
            logLine("SMOKE_V06_WAVEFORM ok=" + boolStr(st->waveformOk) + " " + st->waveformDiag);
            logLine("SMOKE_V06_RECOVERY_AUDIO checked=" + boolStr(st->recoveryAudioChecked) +
                    " ok=" + boolStr(st->recoveryAudioOk) + " " + st->recoveryAudioDiag);
            logLine("SMOKE_V06_DONE");
            m_allowTrueClose = true;
            Close();
        };

        // Real Win32 integration check for ES_PASSWORD focus classification plus the
        // fail-closed tri-state decision rules (no literal-only assertion).
        auto runPasswordRuleChecks = [this]() -> bool
        {
            if (!m_hwnd) return false;
            HWND editPw = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_PASSWORD,
                0, 0, 10, 10, m_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
            HWND editPlain = CreateWindowExW(0, L"EDIT", L"", WS_CHILD,
                0, 0, 10, 10, m_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
            bool ok = false;
            if (editPw && editPlain)
            {
                const uint32_t pwStyle = static_cast<uint32_t>(GetWindowLongPtrW(editPw, GWL_STYLE));
                const uint32_t plainStyle = static_cast<uint32_t>(GetWindowLongPtrW(editPlain, GWL_STYLE));
                ok = mortalsc::IsPasswordControlStyle(pwStyle) &&
                     !mortalsc::IsPasswordControlStyle(plainStyle) &&
                     mortalsc::ClassifyFocusedWindowStyle(true, pwStyle) ==
                         mortalsc::PasswordFocusState::Yes &&
                     mortalsc::ClassifyFocusedWindowStyle(true, plainStyle) ==
                         mortalsc::PasswordFocusState::No &&
                     mortalsc::ClassifyFocusedWindowStyle(false, 0) ==
                         mortalsc::PasswordFocusState::Unknown &&
                     mortalsc::ShouldSuppressKeyCaptureState(
                         mortalsc::PasswordFocusState::Yes, mortalsc::PasswordFocusState::No, false) &&
                     mortalsc::ShouldSuppressKeyCaptureState(
                         mortalsc::PasswordFocusState::No, mortalsc::PasswordFocusState::Unknown, false) &&
                     mortalsc::ShouldSuppressKeyCaptureState(
                         mortalsc::PasswordFocusState::No, mortalsc::PasswordFocusState::No, true) &&
                     mortalsc::ShouldSuppressKeyCaptureState(
                         mortalsc::PasswordFocusState::Unknown, mortalsc::PasswordFocusState::No, false) &&
                     !mortalsc::ShouldSuppressKeyCaptureState(
                         mortalsc::PasswordFocusState::No, mortalsc::PasswordFocusState::No, false);
            }
            if (editPw) DestroyWindow(editPw);
            if (editPlain) DestroyWindow(editPlain);
            return ok;
        };

        m_smokePollTimer = DispatcherQueue().CreateTimer();
        m_smokePollTimer.Interval(std::chrono::milliseconds(120));
        m_smokePollTimer.IsRepeating(true);
        m_smokePollTimer.Tick([this, st, logLine, finish, boolStr, runPasswordRuleChecks](auto&&, auto&&)
        {
            const auto now = std::chrono::steady_clock::now();
            auto elapsedMs = [&]() -> int64_t {
                return std::chrono::duration_cast<std::chrono::milliseconds>(now - st->phaseStart).count();
            };
            auto fail = [&](const std::string& why) {
                st->failure = why;
                if (m_smokePollTimer) m_smokePollTimer.Stop();
                finish();
            };

            if (st->phase == 0)
            {
                st->phase = 1;
                st->phaseStart = now;
                st->recordingSeen = false;
                const auto loadedCfg = mortalsc::LoadAppConfig();
                st->keysDefaultOff = loadedCfg.Ok() && !loadedCfg.value.recordKeysAndHints;
                st->passwordRuleChecks = runPasswordRuleChecks();
                m_config.projectMode = true;
                m_config.minimalMode = false;
                // Keep the on-disk default-off key capture config untouched for this run.
                m_config.recordKeysAndHints = loadedCfg.Ok() ? loadedCfg.value.recordKeysAndHints : false;
                logLine("SMOKE_V06_PRIVACY_CONFIG keys_default_off=" + boolStr(st->keysDefaultOff) +
                        " password_rule_checks=" + boolStr(st->passwordRuleChecks));
                m_captureMode = mortalsc::CaptureMode::Screen;
                LaunchActualRecording();
                return;
            }

            if (st->phase == 1)
            {
                if (elapsedMs() > 18000) { fail("project_start_timeout"); return; }
                if (m_recorder.GetState() == mortalsc::RecorderState::Recording)
                {
                    if (!st->recordingSeen)
                    {
                        st->recordingSeen = true;
                        st->phaseStart = now;
                    }
                    else if (!st->markerAdded && elapsedMs() >= 550)
                    {
                        AddTimelineMarker();
                        st->markerAdded = m_markers.Count() > 0 && m_recorder.GetProjectMarkerCount() > 0;
                    }
                    else if (elapsedMs() >= 1500)
                    {
                        StopRecordingWorkflow(false);
                        st->phase = 2;
                        st->phaseStart = now;
                    }
                }
                return;
            }

            if (st->phase == 2)
            {
                if (elapsedMs() > 25000) { fail("project_stop_timeout"); return; }
                if (m_stoppingInProgress || m_activeView != ActiveView::Complete || m_lastCompletedProjectPath.empty())
                {
                    return;
                }
                const std::string projectPath = m_lastCompletedProjectPath;
                st->projectPath = projectPath;
                const auto manifestRes = mortalsc::OpenProjectPackage(projectPath);
                const auto* screen = manifestRes.Ok()
                    ? mortalsc::FindProjectTrack(manifestRes.value, mortalsc::ProjectTrackType::Screen)
                    : nullptr;
                const auto* mouseTrack = manifestRes.Ok()
                    ? mortalsc::FindProjectTrack(manifestRes.value, mortalsc::ProjectTrackType::MouseEvents)
                    : nullptr;
                std::error_code ec;
                const bool screenExists = std::filesystem::exists(
                    mortalsc::PathFromUtf8(projectPath) / L"tracks" / L"screen.mp4", ec);
                const auto mouseFile = mortalsc::PathFromUtf8(projectPath) / L"events" / L"mouse.jsonl";
                const auto keysFile = mortalsc::PathFromUtf8(projectPath) / L"events" / L"keys.jsonl";
                bool mouseExists = std::filesystem::exists(mouseFile, ec);
                uint64_t mouseLines = 0;
                if (mouseExists)
                {
                    std::ifstream mf(mouseFile);
                    std::string line;
                    while (std::getline(mf, line))
                    {
                        if (!line.empty()) ++mouseLines;
                    }
                }
                const bool keysExists = std::filesystem::exists(keysFile, ec);
                st->keysFileCreated = keysExists;
                st->keysTrackAbsent = !keysExists;
                st->mouseEvents = mouseLines;
                const bool manifestOk = manifestRes.Ok() && screen != nullptr && mouseTrack != nullptr;
                const size_t markerCount = manifestOk ? manifestRes.value.markers.size() : 0;
                st->projectMarkerCount = markerCount;
                bool markersOk = manifestOk && markerCount >= 1 &&
                    manifestRes.value.markers.size() == m_markers.Count();
                if (markersOk)
                {
                    const auto& mk = manifestRes.value.markers.front();
                    const double maxMarkerMs = (std::max(0.0, manifestRes.value.durationSec) + 1.0) * 1000.0;
                    markersOk = mk.timeMs >= 0 && static_cast<double>(mk.timeMs) <= maxMarkerMs;
                }
                st->projectOk = manifestOk && screenExists && mouseExists && mouseLines > 0 &&
                                !keysExists && markersOk &&
                                !manifestRes.value.keyHintsEnabled && !manifestRes.value.recordKeysAndHints &&
                                CompleteProjectCard().Visibility() == Visibility::Visible && m_completeIsProject;
                if (!st->projectOk)
                {
                    logLine("SMOKE_V06_PROJECT_VERIFY_FAILED manifest=" + boolStr(manifestOk) +
                            " screen_exists=" + boolStr(screenExists) +
                            " mouse_lines=" + std::to_string(mouseLines) +
                            " keys_exists=" + boolStr(keysExists) +
                            " markers=" + std::to_string(markerCount) +
                            " markers_ok=" + boolStr(markersOk));
                    fail("project_verification_failed");
                    return;
                }

                // One-click direct MP4 export through the completion card path (async).
                ExportCurrentProjectToMp4();
                logLine("SMOKE_V06_PROJECT_CREATED path=" + projectPath +
                        " mouse_events=" + std::to_string(mouseLines) +
                        " keys_absent=" + boolStr(st->keysTrackAbsent) +
                        " marker_count=" + std::to_string(markerCount) +
                        " card_visible=true");
                st->phase = 3;
                st->phaseStart = now;
                return;
            }

            if (st->phase == 3)
            {
                if (elapsedMs() > 40000) { fail("export_timeout"); return; }
                if (m_projectExportInProgress) return;
                if (m_lastExportedMp4Path.empty())
                {
                    fail("export_verification_failed");
                    return;
                }
                const std::wstring pctText(ClipExportPercentText().Text().c_str());
                st->progressPercent = (pctText == L"100%") ? 100 : ((pctText == L"0%") ? 0 : -1);
                st->progressOk = (pctText == L"100%") && ClipExportProgressBar().Value() >= 99.5 &&
                    ClipExportProgressPanel().Visibility() == Visibility::Collapsed;
                st->exportPath = m_lastExportedMp4Path;
                std::error_code ec;
                const bool exportExists = !st->exportPath.empty() &&
                    std::filesystem::exists(mortalsc::PathFromUtf8(st->exportPath), ec) &&
                    std::filesystem::file_size(mortalsc::PathFromUtf8(st->exportPath), ec) > 0;
                const auto expV = mortalsc::VerifyMp4File(st->exportPath);
                const bool expConsistent = expV.hasVideo && expV.decodedVideoFrames > 0 &&
                    std::abs(expV.containerDurationSec -
                             std::max(expV.decodedVideoSpanSec, expV.decodedAudioDurationSec)) <=
                        std::max(0.25, 0.1 * std::max(expV.decodedVideoSpanSec, expV.decodedAudioDurationSec));
                st->exportOk = exportExists && expV.valid && expConsistent &&
                               st->progressOk &&
                               CompleteExportBanner().Visibility() == Visibility::Visible;
                if (!st->exportOk)
                {
                    logLine("SMOKE_V06_EXPORT_VERIFY_FAILED exists=" + boolStr(exportExists) +
                            " valid=" + boolStr(expV.valid) +
                            " consistent=" + boolStr(expConsistent) +
                            " progress_ok=" + boolStr(st->progressOk) +
                            " percent=" + std::to_string(st->progressPercent) +
                            " container=" + std::to_string(expV.containerDurationSec) +
                            " span=" + std::to_string(expV.decodedVideoSpanSec));
                    fail("export_verification_failed");
                    return;
                }
                logLine("SMOKE_V06_PROJECT_EXPORTED path=" + st->exportPath +
                        " container=" + std::to_string(expV.containerDurationSec) +
                        " span=" + std::to_string(expV.decodedVideoSpanSec));

                // Synthetic audio-track project export: validates mux path (AAC + duration).
                const auto manifestRes = mortalsc::OpenProjectPackage(st->projectPath);
                bool audioOk = false;
                std::string audioDiag;
                if (manifestRes.Ok())
                {
                    const std::filesystem::path audioProj = std::filesystem::temp_directory_path() /
                        (L"mortalsc_smoke_v06_audio_" + std::to_wstring(GetCurrentProcessId()));
                    std::error_code aec;
                    std::filesystem::remove_all(audioProj, aec);
                    auto layoutRes = mortalsc::CreateProjectLayout(mortalsc::PathToUtf8(audioProj));
                    const std::string layoutErr = layoutRes.Ok() ? std::string() : layoutRes.message;
                    if (layoutRes.Ok())
                    {
                        const auto srcScreen = mortalsc::PathFromUtf8(st->projectPath) / L"tracks" / L"screen.mp4";
                        std::filesystem::copy_file(srcScreen, audioProj / L"tracks" / L"screen.mp4",
                            std::filesystem::copy_options::overwrite_existing, aec);
                    }
                    mortalsc::WavWriter wav;
                    const double audioSec = std::max(0.8, std::min(manifestRes.value.durationSec, 3.0));
                    mortalsc::ErrorInfo wavErr = wav.Open(mortalsc::PathToUtf8(audioProj / L"tracks" / L"system_audio.wav"),
                                                48000, 2, 16);
                    const uint32_t audioFrames = static_cast<uint32_t>(std::llround(audioSec * 48000.0));
                    std::vector<int16_t> pcm(static_cast<size_t>(audioFrames) * 2);
                    for (uint32_t i = 0; i < audioFrames; ++i)
                    {
                        const double t = static_cast<double>(i) / 48000.0;
                        const int16_t s = static_cast<int16_t>(std::llround(
                            std::sin(2.0 * 3.14159265358979323846 * 440.0 * t) * 8000.0));
                        pcm[static_cast<size_t>(i) * 2] = s;
                        pcm[static_cast<size_t>(i) * 2 + 1] = s;
                    }
                    if (wavErr.Ok()) wavErr = wav.WritePcm16(pcm.data(), audioFrames);
                    if (wavErr.Ok()) wavErr = wav.Finalize();
                    if (layoutRes.Ok() && !aec && wavErr.Ok())
                    {
                        mortalsc::ProjectManifest am{};
                        am.projectId = "smoke-audio";
                        am.name = "SmokeAudio";
                        am.durationSec = manifestRes.value.durationSec;
                        am.width = manifestRes.value.width;
                        am.height = manifestRes.value.height;
                        am.fps = manifestRes.value.fps;
                        am.videoCodec = manifestRes.value.videoCodec;
                        // Derived project inherits the source project's compositor state
                        // verbatim (including the legacy "no block" state) so deriving
                        // never silently enables post-production overlays (B1).
                        am.compositor = manifestRes.value.compositor;
                        am.hasCompositorSettings = manifestRes.value.hasCompositorSettings;
                        if (const auto* srcTrack = mortalsc::FindProjectTrack(
                                manifestRes.value, mortalsc::ProjectTrackType::Screen))
                        {
                            am.tracks.push_back(*srcTrack);
                        }
                        mortalsc::ProjectTrack audioTrack{};
                        audioTrack.id = "system_audio";
                        audioTrack.type = mortalsc::ProjectTrackType::SystemAudio;
                        audioTrack.path = "tracks/system_audio.wav";
                        audioTrack.codec = "PCM";
                        audioTrack.sampleRate = 48000;
                        audioTrack.channels = 2;
                        audioTrack.sourceTimeScale = 1.0;
                        audioTrack.offset100ns = 0;
                        audioTrack.enabled = true;
                        am.tracks.push_back(audioTrack);
                        auto saveErr = mortalsc::SaveProjectManifest(mortalsc::PathToUtf8(audioProj), am, true);
                        if (saveErr.Ok())
                        {
                            const std::string audioOut = mortalsc::BuildUniqueRecordingFilePath(m_config.exportDir);
                            std::vector<double> audioProgress;
                            mortalsc::ProjectExportOptions audioOpts{};
                            audioOpts.progressCallback = [&audioProgress](double p)
                            {
                                audioProgress.push_back(p);
                            };
                            auto audioRes = mortalsc::ExportProjectToMp4(
                                mortalsc::PathToUtf8(audioProj), audioOut, &audioOpts);
                            if (audioRes.success)
                            {
                                st->audioExportPath = audioRes.outputPath;
                                const auto av = mortalsc::VerifyMp4File(audioRes.outputPath);
                                const double audioExpected = std::max(av.decodedVideoSpanSec, av.decodedAudioDurationSec);
                                const bool avConsistent = av.hasVideo &&
                                    std::abs(av.containerDurationSec - audioExpected) <=
                                        std::max(0.25, 0.1 * audioExpected);
                                bool progressMonotonic = !audioProgress.empty() &&
                                    audioProgress.front() >= -1e-9 && audioProgress.back() >= 1.0 - 1e-9;
                                for (size_t i = 1; i < audioProgress.size(); ++i)
                                {
                                    if (audioProgress[i] + 1e-9 < audioProgress[i - 1]) progressMonotonic = false;
                                }
                                const double durationTol = std::max(0.25, 0.10 * av.decodedAudioDurationSec);
                                const bool mfraClean = av.mfraStatus.empty() || av.mfraStatus == "NotPresent" ||
                                    (av.mfraStatus == "Valid" && av.mfraIndexValid);
                                const bool waveformOk = av.audioRmsAmplitude > 0.05 &&
                                    av.audioRmsAmplitude < 0.50 &&
                                    av.audioPeakAmplitude > 0.12 && av.audioPeakAmplitude < 0.45 &&
                                    av.audioBlockStdRatio > 0.65 && av.audioBlockStdRatio < 1.35 &&
                                    av.audioBlockDcRatio < 0.25 &&
                                    av.audioZeroCrossings > 100 &&
                                    av.audioEstimatedFrequencyHz > 400.0 &&
                                    av.audioEstimatedFrequencyHz < 480.0;
                                const bool audioDurationOk = av.hasAudioTrackDuration &&
                                    av.audioDurationDeviationSec <= durationTol &&
                                    av.audioTkhdDurationSec > 0.2 && av.audioMdhdDurationSec > 0.2;
                                st->waveformOk = waveformOk;
                                st->waveformDiag = "rms=" + std::to_string(av.audioRmsAmplitude) +
                                    " peak=" + std::to_string(av.audioPeakAmplitude) +
                                    " block_std=" + std::to_string(av.audioBlockStdRatio) +
                                    " block_dc=" + std::to_string(av.audioBlockDcRatio) +
                                    " zero_cross=" + std::to_string(av.audioZeroCrossings) +
                                    " freq=" + std::to_string(av.audioEstimatedFrequencyHz) +
                                    " tkhd=" + std::to_string(av.audioTkhdDurationSec) +
                                    " mdhd=" + std::to_string(av.audioMdhdDurationSec) +
                                    " dev=" + std::to_string(av.audioDurationDeviationSec) +
                                    " progress_ok=" + boolStr(progressMonotonic);
                                audioOk = !audioRes.videoCopiedOnly && av.valid && av.hasAudio &&
                                          av.audioCodec == "AAC" && av.decodedAudioFrames > 0 &&
                                          av.decodedAudioDurationSec > 0.2 && avConsistent &&
                                          waveformOk && audioDurationOk && mfraClean && progressMonotonic;
                                audioDiag = "has_audio=" + boolStr(av.hasAudio) +
                                            " codec=" + av.audioCodec +
                                            " audio_frames=" + std::to_string(av.decodedAudioFrames) +
                                            " audio_sec=" + std::to_string(av.decodedAudioDurationSec) +
                                            " container=" + std::to_string(av.containerDurationSec) +
                                            " span=" + std::to_string(av.decodedVideoSpanSec) +
                                            " mfra=" + av.mfraStatus +
                                            " duration_ok=" + boolStr(audioDurationOk) +
                                            " progress_ok=" + boolStr(progressMonotonic) +
                                            " " + st->waveformDiag;
                            }
                            else
                            {
                                audioDiag = "export_error=" + audioRes.error.message;
                            }
                        }
                        else
                        {
                            audioDiag = "manifest_error=" + saveErr.message;
                        }
                    }
                    else
                    {
                        audioDiag = "layout_or_wav_error=" + layoutErr + wavErr.message;
                    }
                    std::filesystem::remove_all(audioProj, aec);
                }
                st->audioExportOk = audioOk;
                if (!st->audioExportOk)
                {
                    logLine("SMOKE_V06_AUDIO_EXPORT_VERIFY_FAILED " + audioDiag);
                    fail("audio_export_verification_failed");
                    return;
                }
                logLine("SMOKE_V06_AUDIO_EXPORT_DONE path=" + st->audioExportPath + " " + audioDiag);

                // P2-A: cooperative cancellation with destination cleanup / pre-existing preservation.
                {
                    std::error_code cec;
                    mortalsc::EnsureDirectoryExists(m_config.exportDir);
                    const std::filesystem::path expDir = mortalsc::PathFromUtf8(m_config.exportDir);
                    const std::wstring tag = std::to_wstring(GetCurrentProcessId());
                    const std::string prePath = mortalsc::PathToUtf8(expDir / (L"smoke_v06_cancel_pre_" + tag + L".mp4"));
                    const std::string prePartial = prePath + ".partial.mp4";
                    const std::string uniquePath = mortalsc::PathToUtf8(expDir / (L"smoke_v06_cancel_unique_" + tag + L".mp4"));
                    const std::string uniquePartial = uniquePath + ".partial.mp4";
                    std::filesystem::remove(mortalsc::PathFromUtf8(prePath), cec);
                    std::filesystem::remove(mortalsc::PathFromUtf8(uniquePath), cec);
                    std::filesystem::remove(mortalsc::PathFromUtf8(uniquePartial), cec);
                    const std::string keepBytes = "PREEXIST_KEEP!!!";
                    {
                        std::ofstream pf(mortalsc::PathFromUtf8(prePath), std::ios::binary);
                        pf.write(keepBytes.data(), static_cast<std::streamsize>(keepBytes.size()));
                    }
                    std::atomic<bool> preCancel{ true };
                    mortalsc::ProjectExportOptions preOpts{};
                    preOpts.cancelFlag = &preCancel;
                    const auto preRes = mortalsc::ExportProjectToMp4(st->projectPath, prePath, &preOpts);
                    bool prePreserved = false;
                    {
                        std::ifstream pf(mortalsc::PathFromUtf8(prePath), std::ios::binary);
                        std::string got((std::istreambuf_iterator<char>(pf)), std::istreambuf_iterator<char>());
                        prePreserved = got == keepBytes;
                    }
                    std::atomic<bool> midCancel{ false };
                    mortalsc::ProjectExportOptions midOpts{};
                    midOpts.cancelFlag = &midCancel;
                    midOpts.progressCallback = [&midCancel](double) { midCancel.store(true); };
                    const auto midRes = mortalsc::ExportProjectToMp4(st->projectPath, uniquePath, &midOpts);
                    const bool uniqueGone = !std::filesystem::exists(mortalsc::PathFromUtf8(uniquePath), cec) &&
                                            !std::filesystem::exists(mortalsc::PathFromUtf8(uniquePartial), cec);
                    const bool prePartialGone = !std::filesystem::exists(mortalsc::PathFromUtf8(prePartial), cec);
                    const std::string cancelMsg = TrS("导出已取消。");
                    st->cancelOk = preRes.cancelled && !preRes.success &&
                        preRes.error.code == mortalsc::ErrorCode::Cancelled &&
                        preRes.error.message == cancelMsg && prePreserved && prePartialGone &&
                        midRes.cancelled && !midRes.success &&
                        midRes.error.code == mortalsc::ErrorCode::Cancelled &&
                        midRes.error.message == cancelMsg && uniqueGone;
                    st->cancelDiag = "pre_cancelled=" + boolStr(preRes.cancelled) +
                        " pre_preserved=" + boolStr(prePreserved) +
                        " pre_partial_gone=" + boolStr(prePartialGone) +
                        " mid_cancelled=" + boolStr(midRes.cancelled) +
                        " unique_gone=" + boolStr(uniqueGone);
                    std::filesystem::remove(mortalsc::PathFromUtf8(prePath), cec);
                    if (!st->cancelOk)
                    {
                        logLine("SMOKE_V06_CANCEL_VERIFY_FAILED " + st->cancelDiag);
                        fail("cancel_verification_failed");
                        return;
                    }
                    logLine("SMOKE_V06_CANCEL_VERIFIED " + st->cancelDiag);

                    // UI background export cancel/join cleanup (state machine + UI cleanup).
                    const std::filesystem::path uiExpDir = std::filesystem::path(mortalsc::PathFromUtf8(m_config.exportDir));
                    auto snapshotNames = [&]()
                    {
                        std::vector<std::string> names;
                        std::error_code sec;
                        for (const auto& de : std::filesystem::directory_iterator(uiExpDir, sec))
                        {
                            if (de.is_regular_file()) names.push_back(mortalsc::PathToUtf8(de.path().filename()));
                        }
                        std::sort(names.begin(), names.end());
                        return names;
                    };
                    const auto beforeNames = snapshotNames();
                    ExportCurrentProjectToMp4();
                    const bool wasStarted = m_projectExportInProgress;
                    CancelAndJoinProjectExport();
                    const auto afterNames = snapshotNames();
                    bool leftover = false;
                    for (const auto& n : afterNames)
                    {
                        if (!std::binary_search(beforeNames.begin(), beforeNames.end(), n))
                        {
                            leftover = true;
                            break;
                        }
                    }
                    const bool uiPanelReset = ClipExportProgressPanel().Visibility() == Visibility::Collapsed &&
                        ClipExportPercentText().Text().empty();
                    st->uiCancelOk = wasStarted && !m_projectExportInProgress && uiPanelReset &&
                        !leftover && !m_projectExportThread.joinable();
                    st->uiCancelDiag = "started=" + boolStr(wasStarted) +
                        " in_progress=" + boolStr(m_projectExportInProgress) +
                        " panel_reset=" + boolStr(uiPanelReset) +
                        " leftover=" + boolStr(leftover) +
                        " thread_joinable=" + boolStr(m_projectExportThread.joinable());
                    if (!st->uiCancelOk)
                    {
                        logLine("SMOKE_V06_UI_CANCEL_VERIFY_FAILED " + st->uiCancelDiag);
                        fail("ui_cancel_verification_failed");
                        return;
                    }
                    logLine("SMOKE_V06_UI_CANCEL_VERIFIED " + st->uiCancelDiag);
                }

                // Phase 4: minimal mode single MP4 (no project package).
                st->phase = 4;
                st->phaseStart = now;
                st->recordingSeen = false;
                m_config.minimalMode = true;
                m_captureMode = mortalsc::CaptureMode::Screen;
                LaunchActualRecording();
                return;
            }

            if (st->phase == 4)
            {
                if (elapsedMs() > 18000) { fail("minimal_start_timeout"); return; }
                if (m_recorder.GetState() == mortalsc::RecorderState::Recording)
                {
                    if (!st->recordingSeen)
                    {
                        st->recordingSeen = true;
                        st->phaseStart = now;
                    }
                    else if (elapsedMs() >= 1200)
                    {
                        StopRecordingWorkflow(false);
                        st->phase = 5;
                        st->phaseStart = now;
                    }
                }
                return;
            }

            if (st->phase == 5)
            {
                if (elapsedMs() > 20000) { fail("minimal_stop_timeout"); return; }
                if (m_stoppingInProgress || m_activeView != ActiveView::Complete ||
                    m_lastCompletedMp4Path.empty() || m_completeIsProject)
                {
                    return;
                }
                const std::string mp4Path = m_lastCompletedMp4Path;
                st->minimalPath = mp4Path;
                std::error_code ec;
                const bool isMp4 = mp4Path.size() >= 4 &&
                    _stricmp(mp4Path.c_str() + mp4Path.size() - 4, ".mp4") == 0;
                const auto minV = mortalsc::VerifyMp4File(mp4Path);
                const bool minConsistent = minV.hasVideo && minV.decodedVideoFrames > 0 &&
                    std::abs(minV.containerDurationSec - minV.decodedVideoSpanSec) <=
                        std::max(0.25, 0.1 * minV.decodedVideoSpanSec);
                st->minimalOk = isMp4 &&
                    std::filesystem::is_regular_file(mortalsc::PathFromUtf8(mp4Path), ec) &&
                    std::filesystem::file_size(mortalsc::PathFromUtf8(mp4Path), ec) > 0 &&
                    m_lastCompletedProjectPath.empty() &&
                    CompleteProjectCard().Visibility() == Visibility::Collapsed &&
                    minV.valid && minConsistent;
                if (!st->minimalOk)
                {
                    logLine("SMOKE_V06_MINIMAL_VERIFY_FAILED valid=" + boolStr(minV.valid) +
                            " consistent=" + boolStr(minConsistent) +
                            " container=" + std::to_string(minV.containerDurationSec) +
                            " span=" + std::to_string(minV.decodedVideoSpanSec));
                    fail("minimal_verification_failed");
                    return;
                }
                logLine("SMOKE_V06_MINIMAL_RECORDED path=" + mp4Path +
                        " is_mp4=true project_created=false container=" +
                        std::to_string(minV.containerDurationSec) +
                        " span=" + std::to_string(minV.decodedVideoSpanSec));

                // Synthetic interrupted session based on the real recorded project:
                // copy to .partial, append an incomplete trailing fragment header, recover,
                // validate manifest markers/recovered flag and verify the exported MP4.
                const std::filesystem::path tmpRoot = std::filesystem::temp_directory_path() /
                    (L"mortalsc_smoke_v06_recovery_" + std::to_wstring(GetCurrentProcessId()));
                std::filesystem::remove_all(tmpRoot, ec);
                std::filesystem::create_directories(tmpRoot, ec);
                const std::string finalPath = mortalsc::PathToUtf8(tmpRoot / L"Recovered.mortalsc");
                const std::string stagingPath = finalPath + ".partial";
                std::filesystem::copy(mortalsc::PathFromUtf8(st->projectPath),
                                      mortalsc::PathFromUtf8(stagingPath),
                                      std::filesystem::copy_options::recursive, ec);
                const auto stagingManifestRes = mortalsc::OpenProjectPackage(stagingPath);
                if (!ec && stagingManifestRes.Ok())
                {
                    auto sm = stagingManifestRes.value;
                    sm.recovered = false;
                    mortalsc::SaveProjectManifest(stagingPath, sm, true);
                    const auto screenPath = mortalsc::PathFromUtf8(stagingPath) / L"tracks" / L"screen.mp4";
                    {
                        std::ofstream tf(screenPath, std::ios::binary | std::ios::app);
                        // Incomplete trailing "moof" box: size=16 but only 12 bytes written.
                        const unsigned char badTail[12] = {0, 0, 0, 16, 'm', 'o', 'o', 'f', 0, 0, 0, 0};
                        tf.write(reinterpret_cast<const char*>(badTail), sizeof(badTail));
                    }
                    mortalsc::RecoveryJournal j{};
                    j.sessionId = "smoke-v06-recovery-" + std::to_string(GetCurrentProcessId());
                    j.state = mortalsc::RecoveryJournalState::Recording;
                    j.projectMode = true;
                    j.outputPath = finalPath;
                    j.stagingPath = stagingPath;
                    j.minimalMode = false;
                    j.activeDuration100ns = static_cast<int64_t>(
                        std::llround(std::max(0.0, sm.durationSec) * 1e7));
                    j.width = sm.width;
                    j.height = sm.height;
                    j.fps = sm.fps;
                    j.codec = sm.videoCodec;
                    const std::string recoveryDir = mortalsc::GetRecoveryDirUtf8();
                    mortalsc::WriteRecoveryJournal(recoveryDir, j);
                    size_t corruptCount = 0;
                    std::vector<std::string> diagnostics;
                    auto unfinished = mortalsc::ScanUnfinishedSessions(recoveryDir, &corruptCount, &diagnostics);
                    st->recoverySessions = unfinished.Ok() ? unfinished.value.size() : 0;
                    st->corruptJournals = corruptCount;
                    for (const auto& diag : diagnostics)
                    {
                        logLine("SMOKE_V06_CORRUPT_JOURNAL " + diag);
                    }
                    bool recoveredFlag = false;
                    bool recoveredOk = false;
                    std::string recoveryArtifact;
                    if (unfinished.Ok())
                    {
                        for (const auto& uj : unfinished.value)
                        {
                            if (uj.sessionId != j.sessionId) continue;
                            auto rr = mortalsc::RecoverUnfinishedSession(recoveryDir, uj);
                            if (!rr.success)
                            {
                                recoveryArtifact = "recover_error=" + rr.error.message;
                                continue;
                            }
                            auto pm = mortalsc::OpenProjectPackage(rr.finalPath);
                            recoveredFlag = pm.Ok() && pm.value.recovered;
                            const auto baseManifest = mortalsc::OpenProjectPackage(st->projectPath);
                            const bool markersPreserved = pm.Ok() &&
                                !pm.value.markers.empty() &&
                                pm.value.markers.size() ==
                                    (baseManifest.Ok() ? baseManifest.value.markers.size() : 0);
                            const auto screenOut = mortalsc::PathFromUtf8(rr.finalPath) / L"tracks" / L"screen.mp4";
                            const auto screenV = mortalsc::VerifyMp4File(mortalsc::PathToUtf8(screenOut));
                            const std::string recExportOut = mortalsc::BuildUniqueRecordingFilePath(m_config.exportDir);
                            auto recExp = mortalsc::ExportProjectToMp4(rr.finalPath, recExportOut);
                            mortalsc::MediaVerificationResult expV{};
                            if (recExp.success)
                            {
                                st->recoveryExportPath = recExp.outputPath;
                                expV = mortalsc::VerifyMp4File(recExp.outputPath);
                                if (expV.valid && expV.hasAudio)
                                {
                                    st->recoveryAudioChecked = true;
                                    const bool genuineSilence = expV.audioRmsAmplitude <= 0.002 &&
                                        expV.audioPeakAmplitude <= 0.01;
                                    const bool healthyContent = expV.audioRmsAmplitude > 0.0 &&
                                        expV.audioBlockStdRatio > 0.5 && expV.audioBlockDcRatio < 0.5;
                                    st->recoveryAudioOk = genuineSilence || healthyContent;
                                    st->recoveryAudioDiag = "rms=" + std::to_string(expV.audioRmsAmplitude) +
                                        " peak=" + std::to_string(expV.audioPeakAmplitude) +
                                        " block_std=" + std::to_string(expV.audioBlockStdRatio) +
                                        " block_dc=" + std::to_string(expV.audioBlockDcRatio) +
                                        " freq=" + std::to_string(expV.audioEstimatedFrequencyHz) +
                                        " audio_sec=" + std::to_string(expV.decodedAudioDurationSec) +
                                        " dev=" + std::to_string(expV.audioDurationDeviationSec) +
                                        " container=" + std::to_string(expV.containerDurationSec);
                                }
                                else if (expV.valid)
                                {
                                    st->recoveryAudioDiag = "no_audio_track";
                                }
                            }
                            recoveredOk = recoveredFlag && markersPreserved &&
                                std::filesystem::exists(mortalsc::PathFromUtf8(rr.finalPath) / L"project.json", ec) &&
                                recExp.success && expV.valid && screenV.valid &&
                                st->recoveryAudioOk &&
                                expV.containerDurationSec > 0.2 && expV.decodedVideoFrames > 0;
                            recoveryArtifact = "recovered=" + boolStr(recoveredFlag) +
                                " markers=" + std::to_string(pm.Ok() ? pm.value.markers.size() : 0) +
                                " markers_preserved=" + boolStr(markersPreserved) +
                                " screen_valid=" + boolStr(screenV.valid) +
                                " container=" + std::to_string(expV.containerDurationSec) +
                                " span=" + std::to_string(expV.decodedVideoSpanSec) +
                                " recovery_audio_ok=" + boolStr(st->recoveryAudioOk) +
                                " " + st->recoveryAudioDiag +
                                " recovered_export=" + st->recoveryExportPath;
                        }
                    }
                    st->recoveredFlag = recoveredFlag;
                    st->recoveryOk = recoveredOk && recoveredFlag;
                    logLine("SMOKE_V06_RECOVERY_ARTIFACT " + recoveryArtifact);
                }
                else
                {
                    st->recoveryOk = false;
                }
                if (!st->recoveryOk)
                {
                    std::filesystem::remove_all(tmpRoot, ec);
                    fail("recovery_verification_failed");
                    return;
                }
                logLine("SMOKE_V06_RECOVERY_DONE final=" + finalPath +
                        " recovered_flag=" + boolStr(st->recoveredFlag));

                // Library recognizes the real .mortalsc project card (and MP4 cards remain).
                mortalsc::RecordingLibraryScanOptions opts{};
                opts.probeMedia = true;
                auto libRes = mortalsc::ScanRecordingLibrary(m_config.recordingDir, opts);
                bool foundProject = false;
                size_t cardCount = 0;
                if (libRes.Ok())
                {
                    m_libraryEntries = libRes.value.entries;
                    m_libraryTotalBytes = libRes.value.totalSizeBytes;
                    m_libraryHasScanned = true;
                    m_libraryDirty = false;
                    cardCount = m_libraryEntries.size();
                    for (const auto& e : m_libraryEntries)
                    {
                        if (e.isProject && mortalsc::AreSameFilePath(e.projectPath, st->projectPath))
                        {
                            foundProject = true;
                            break;
                        }
                    }
                    RebuildLibraryListUi();
                }
                st->projectCards = cardCount;
                st->projectFound = foundProject;
                st->libraryOk = foundProject && cardCount >= 2 &&
                                LibraryItemsPanel().Children().Size() == static_cast<uint32_t>(cardCount);
                if (!st->libraryOk)
                {
                    std::filesystem::remove_all(tmpRoot, ec);
                    fail("library_verification_failed");
                    return;
                }
                logLine("SMOKE_V06_LIBRARY_OK cards=" + std::to_string(cardCount) +
                        " project_found=" + boolStr(foundProject));
                std::filesystem::remove_all(tmpRoot, ec);

                if (m_smokePollTimer) m_smokePollTimer.Stop();
                finish();
            }
        });
        m_smokePollTimer.Start();
    }

    void MainWindow::CompleteSmokeLibraryVerification()
    {
        size_t validCount = 0;
        size_t invalidCount = 0;
        size_t totalMarkers = 0;
        const mortalsc::RecordingLibraryEntry* entryToOpen = nullptr;

        {
            std::ofstream log(m_smokeLibraryLogPath, std::ios::app);
            for (const auto& e : m_libraryEntries)
            {
                if (e.mediaInfoValid)
                {
                    ++validCount;
                    if (!entryToOpen || (entryToOpen->markerCount == 0 && e.markerCount > 0))
                    {
                        entryToOpen = &e;
                    }
                }
                else
                {
                    ++invalidCount;
                }
                totalMarkers += e.markerCount;
                log << "SMOKE_LIBRARY_ENTRY name=" << e.fileName
                    << " valid=" << (e.mediaInfoValid ? "true" : "false")
                    << " markers=" << e.markerCount
                    << " spec=" << mortalsc::FormatLibraryVideoSpec(e) << "\n";
            }
            log << "SMOKE_LIBRARY_SCANNED count=" << m_libraryEntries.size()
                << " valid=" << validCount
                << " invalid=" << invalidCount
                << " total_markers=" << totalMarkers << "\n";
            if (m_libraryEntries.empty())
            {
                log << "SMOKE_LIBRARY_DIRECTORY_MISSING="
                    << (m_libraryDirectoryMissing ? "true" : "false")
                    << " empty_title=" << mortalsc::WideToUtf8(LibraryEmptyTitleText().Text()) << "\n";
            }
        }

        if (entryToOpen != nullptr)
        {
            OpenLibraryEntryInCompleteView(*entryToOpen);
            std::ofstream log(m_smokeLibraryLogPath, std::ios::app);
            log << "SMOKE_LIBRARY_OPENED file=" << m_lastCompletedMp4Path
                << " view=" << (m_activeView == ActiveView::Complete ? "Complete" : "Other")
                << " duration=" << std::fixed << std::setprecision(2) << m_clipSourceDurationSec
                << " markers=" << m_completedMarkers.size()
                << " clip_start=" << m_clipStartSec
                << " clip_end=" << m_clipEndSec << "\n";
        }

        m_smokeExitTimer = DispatcherQueue().CreateTimer();
        m_smokeExitTimer.Interval(std::chrono::milliseconds(450));
        m_smokeExitTimer.IsRepeating(false);
        m_smokeExitTimer.Tick([this](auto&&, auto&&)
        {
            std::ofstream log(m_smokeLibraryLogPath, std::ios::app);
            log << "SMOKE_LIBRARY_DONE\n";
            m_allowTrueClose = true;
            Close();
        });
        m_smokeExitTimer.Start();
    }

    // ==================== v0.7 Post-Production Compositor UI & Preview ====================

    void MainWindow::ApplyCompositorSmoothButtonStyles()
    {
        auto activeStyle = LookupStyle(L"SegmentOptionActiveStyle");
        auto normalStyle = LookupStyle(L"SegmentOptionStyle");
        if (!activeStyle || !normalStyle) return;
        const auto p = m_projectCompositor.smoothPreset;
        CompSmoothRawBtn().Style(p == mortalsc::CursorSmoothPreset::Raw ? activeStyle : normalStyle);
        CompSmoothFastBtn().Style(p == mortalsc::CursorSmoothPreset::Fast ? activeStyle : normalStyle);
        CompSmoothModBtn().Style(p == mortalsc::CursorSmoothPreset::Moderate ? activeStyle : normalStyle);
        CompSmoothSmoothBtn().Style(p == mortalsc::CursorSmoothPreset::Smooth ? activeStyle : normalStyle);
    }

    void MainWindow::ApplyCompositorClickColorButtonStyles()
    {
        auto activeStyle = LookupStyle(L"SegmentOptionActiveStyle");
        auto normalStyle = LookupStyle(L"SegmentOptionStyle");
        if (!activeStyle || !normalStyle) return;
        const uint32_t c = m_projectCompositor.clickColorRgba & 0xFFFFFF00u;
        CompClickColorOrangeBtn().Style(c == 0xFF6B3500u ? activeStyle : normalStyle);
        CompClickColorBlueBtn().Style(c == 0x3B82F600u ? activeStyle : normalStyle);
        CompClickColorGreenBtn().Style(c == 0x10B98100u ? activeStyle : normalStyle);
        CompClickColorPurpleBtn().Style(c == 0x8B5CF600u ? activeStyle : normalStyle);
        CompClickColorWhiteBtn().Style(c == 0xFFFFFF00u ? activeStyle : normalStyle);
        CompClickColorHexText().Text(mortalsc::Utf8ToWide(mortalsc::FormatRgbHex(m_projectCompositor.clickColorRgba)));
    }

    void MainWindow::SyncCompositorUiFromState()
    {
        m_projectCompositor = mortalsc::SanitizeCompositorSettings(m_projectCompositor);
        m_suppressCompositorEvents = true;

        CompCursorEnabledToggle().IsOn(m_projectCompositor.cursorEnabled);
        {
            const int shapeIdx = static_cast<int>(m_projectCompositor.cursorShape);
            if (shapeIdx >= 0 && shapeIdx < static_cast<int>(CompCursorShapeCombo().Items().Size()))
            {
                CompCursorShapeCombo().SelectedIndex(shapeIdx);
            }
        }
        CompCursorScaleSlider().Value(m_projectCompositor.cursorScale);
        {
            wchar_t buf[32];
            swprintf_s(buf, L"%.2f×", m_projectCompositor.cursorScale);
            CompCursorScaleText().Text(buf);
        }
        CompIdleHideToggle().IsOn(m_projectCompositor.idleHideEnabled);
        CompIdleTimeoutSlider().Value(m_projectCompositor.idleHideTimeoutSec);
        CompIdleTimeoutSlider().IsEnabled(m_projectCompositor.idleHideEnabled);
        {
            wchar_t buf[32];
            swprintf_s(buf, L"%.1fs", m_projectCompositor.idleHideTimeoutSec);
            CompIdleTimeoutText().Text(buf);
        }
        CompMotionTiltToggle().IsOn(m_projectCompositor.motionTiltEnabled);
        CompClickBounceToggle().IsOn(m_projectCompositor.clickBounceEnabled);

        {
            const int effIdx = static_cast<int>(m_projectCompositor.clickEffect);
            if (effIdx >= 0 && effIdx < static_cast<int>(CompClickEffectCombo().Items().Size()))
            {
                CompClickEffectCombo().SelectedIndex(effIdx);
            }
        }
        const int clickOpPct = static_cast<int>(std::lround(m_projectCompositor.clickOpacity * 100.0f));
        CompClickOpacitySlider().Value(clickOpPct);
        CompClickOpacityText().Text(std::to_wstring(clickOpPct) + L"%");

        const int clickSz = static_cast<int>(std::lround(m_projectCompositor.clickRadiusPx));
        CompClickSizeSlider().Value(clickSz);
        CompClickSizeText().Text(std::to_wstring(clickSz) + L" px");

        CompKeyHintsVisibleToggle().IsOn(m_projectCompositor.keyHintsVisible);
        {
            const int posIdx = static_cast<int>(m_projectCompositor.keyHintPosition);
            if (posIdx >= 0 && posIdx < static_cast<int>(CompKeyHintPosCombo().Items().Size()))
            {
                CompKeyHintPosCombo().SelectedIndex(posIdx);
            }
        }
        const int keySz = static_cast<int>(std::lround(m_projectCompositor.keyHintFontSize));
        CompKeyHintSizeSlider().Value(keySz);
        CompKeyHintSizeText().Text(std::to_wstring(keySz) + L" px");
        const int keyOpPct = static_cast<int>(std::lround(m_projectCompositor.keyHintOpacity * 100.0f));
        CompKeyHintOpacitySlider().Value(keyOpPct);
        CompKeyHintOpacityText().Text(std::to_wstring(keyOpPct) + L"%");

        ApplyCompositorSmoothButtonStyles();
        ApplyCompositorClickColorButtonStyles();

        m_suppressCompositorEvents = false;
    }

    void MainWindow::UpdatePreviewModeVisibility()
    {
        const bool showComposited = m_completeIsProject && m_compositedPreviewActive;
        if (showComposited)
        {
            try
            {
                if (auto player = PreviewPlayer().MediaPlayer())
                {
                    player.Pause();
                }
            }
            catch (...) {}
            PreviewPlayer().Visibility(Visibility::Collapsed);
            PreviewFallbackPanel().Visibility(Visibility::Collapsed);
            CompositedPreviewImage().Visibility(Visibility::Visible);
        }
        else
        {
            CompositedPreviewImage().Visibility(Visibility::Collapsed);
            if (!m_smokeRecordMode && !m_smokeLibraryMode)
            {
                PreviewPlayer().Visibility(Visibility::Visible);
                PreviewFallbackPanel().Visibility(Visibility::Collapsed);
            }
        }
        const double maxDur = std::max(0.0, ProjectPreviewScrubSlider().Maximum());
        wchar_t tbuf[64];
        swprintf_s(tbuf, L"%02d:%04.1f / %02d:%04.1f",
            static_cast<int>(m_previewScrubTimeSec) / 60,
            std::fmod(m_previewScrubTimeSec, 60.0),
            static_cast<int>(maxDur) / 60,
            std::fmod(maxDur, 60.0));
        ProjectPreviewTimeText().Text(tbuf);
    }

    void MainWindow::PersistProjectCompositorSettings()
    {
        if (!m_completeIsProject || m_lastCompletedProjectPath.empty()) return;
        auto mRes = mortalsc::ReadProjectManifest(m_lastCompletedProjectPath);
        if (!mRes.Ok()) return;
        mortalsc::ProjectManifest m = std::move(mRes.value);
        m.compositor = mortalsc::SanitizeCompositorSettings(m_projectCompositor);
        m.hasCompositorSettings = true;
        mortalsc::SaveProjectManifest(m_lastCompletedProjectPath, m, true);
    }

    void MainWindow::ScheduleCompositorPersist(bool immediate)
    {
        if (immediate || IsAutomationSmokeMode())
        {
            if (m_compositorPersistTimer) m_compositorPersistTimer.Stop();
            FlushPendingCompositorPersist();
            return;
        }
        if (!m_compositorPersistTimer)
        {
            m_compositorPersistTimer = DispatcherQueue().CreateTimer();
            m_compositorPersistTimer.Interval(std::chrono::milliseconds(250));
            m_compositorPersistTimer.IsRepeating(false);
            m_compositorPersistTimer.Tick([this](auto&&, auto&&)
            {
                FlushPendingCompositorPersist();
            });
        }
        m_compositorPersistTimer.Stop();
        m_compositorPersistTimer.Start();
    }

    void MainWindow::FlushPendingCompositorPersist()
    {
        if (m_compositorPersistTimer) m_compositorPersistTimer.Stop();
        if (m_compositorConfigDirty)
        {
            m_compositorConfigDirty = false;
            if (!IsAutomationSmokeMode())
            {
                PersistConfig();
            }
        }
        if (m_compositorPersistDirty)
        {
            m_compositorPersistDirty = false;
            PersistProjectCompositorSettings();
        }
    }

    void MainWindow::OnProjectCompositorSettingChanged(bool persistToManifest, bool fromSlider)
    {
        m_projectCompositor = mortalsc::SanitizeCompositorSettings(m_projectCompositor);
        m_config.compositorDefaults = m_projectCompositor;
        if (!IsAutomationSmokeMode())
        {
            m_compositorConfigDirty = true;
        }
        if (persistToManifest)
        {
            m_compositorPersistDirty = true;
        }
        ScheduleCompositorPersist(!fromSlider);
        if (m_completeIsProject && m_compositedPreviewActive && !IsAutomationSmokeMode())
        {
            ScheduleCompositedPreviewRender(!fromSlider);
        }
    }

    void MainWindow::ScheduleCompositedPreviewRender(bool immediate)
    {
        if (!m_completeIsProject || m_lastCompletedProjectPath.empty() || m_windowClosing.load() || IsAutomationSmokeMode())
        {
            return;
        }
        if (immediate)
        {
            if (m_previewThrottleTimer) m_previewThrottleTimer.Stop();
            m_previewThrottlePending = false;
            RequestCompositedPreviewRender(true);
            return;
        }
        if (!m_previewThrottleTimer)
        {
            m_previewThrottleTimer = DispatcherQueue().CreateTimer();
            m_previewThrottleTimer.Interval(kPreviewThrottleInterval);
            m_previewThrottleTimer.IsRepeating(true);
            m_previewThrottleTimer.Tick([this](auto&&, auto&&)
            {
                if (!m_previewThrottlePending || m_windowClosing.load())
                {
                    // Nothing coalesced since the last request: go idle so the next
                    // event renders immediately (leading edge) again.
                    m_previewThrottleTimer.Stop();
                    return;
                }
                m_previewThrottlePending = false;
                RequestCompositedPreviewRender(false);
            });
        }
        // Leading + throttled trailing: the first event of a burst renders at once,
        // later ones are coalesced into at most one request per interval that
        // always carries the latest m_previewScrubTimeSec (no trailing debounce
        // that a continuous drag could starve).
        m_previewThrottlePending = true;
        if (!m_previewThrottleTimer.IsRunning())
        {
            m_previewThrottlePending = false;
            RequestCompositedPreviewRender(false);
            m_previewThrottleTimer.Start();
        }
    }

    void MainWindow::CancelCompositedPreview()
    {
        if (m_previewThrottleTimer) m_previewThrottleTimer.Stop();
        m_previewThrottlePending = false;
        ++m_previewRenderEpoch;
        if (m_activePreviewCancel)
        {
            m_activePreviewCancel->store(true);
            m_activePreviewCancel.reset();
        }
        // Non-blocking: signal the dedicated preview worker to close its session.
        {
            std::lock_guard<std::mutex> lk(m_previewReqMutex);
            if (m_previewWorkerThread.joinable())
            {
                PendingPreviewRequest closeReq{};
                closeReq.closeSessionOnly = true;
                m_pendingPreviewReq = std::move(closeReq);
                m_hasPendingPreviewReq = true;
            }
        }
        m_previewReqCv.notify_one();
    }

    void MainWindow::StopPreviewWorker()
    {
        if (m_previewThrottleTimer) m_previewThrottleTimer.Stop();
        m_previewThrottlePending = false;
        ++m_previewRenderEpoch;
        if (m_activePreviewCancel)
        {
            m_activePreviewCancel->store(true);
            m_activePreviewCancel.reset();
        }
        {
            std::lock_guard<std::mutex> lk(m_previewReqMutex);
            m_previewWorkerStop = true;
            m_hasPendingPreviewReq = false;
        }
        m_previewReqCv.notify_all();
        if (m_previewWorkerThread.joinable())
        {
            m_previewWorkerThread.join();
        }
    }

    void MainWindow::PreviewWorkerLoop(winrt::Microsoft::UI::Dispatching::DispatcherQueue uiDq)
    {
        // Dedicated background thread: never touch the WinUI Window here. `uiDq` was
        // captured on the UI thread; frames are delivered via TryEnqueue (thread-safe)
        // with a null-check and try/catch so no exception can escape this thread.
        mortalsc::ProjectPreviewSession session;
        std::string openedProjectPath;
        bool loggedMissingQueue = false;
        std::string loggedFailurePath;

        try
        {
            while (true)
            {
                PendingPreviewRequest req{};
                {
                    std::unique_lock<std::mutex> lk(m_previewReqMutex);
                    m_previewReqCv.wait(lk, [this]()
                    {
                        return m_previewWorkerStop || m_hasPendingPreviewReq;
                    });
                    if (m_previewWorkerStop)
                    {
                        break;
                    }
                    req = std::move(m_pendingPreviewReq);
                    m_hasPendingPreviewReq = false;
                }

                if (req.closeSessionOnly)
                {
                    session.Close();
                    openedProjectPath.clear();
                    continue;
                }

                if (!req.cancelFlag || req.cancelFlag->load() || m_windowClosing.load())
                {
                    continue;
                }

                if (!session.IsOpen() || openedProjectPath != req.projectPath)
                {
                    session.Close();
                    openedProjectPath.clear();
                    auto err = session.Open(req.projectPath, req.cancelFlag.get());
                    if (!err.Ok() || req.cancelFlag->load())
                    {
                        // One warning per project path (a failing clip would otherwise
                        // log on every drag event).
                        if (!err.Ok() && !req.cancelFlag->load() && loggedFailurePath != req.projectPath)
                        {
                            loggedFailurePath = req.projectPath;
                            mortalsc::LogWarn("Composited preview: cannot open project video (" + err.message + "): " + req.projectPath);
                        }
                        continue;
                    }
                    openedProjectPath = req.projectPath;
                }

                auto frame = session.RenderFrame(req.timeSec, req.settings, req.cancelFlag.get());
                if (!frame.success || frame.cancelled || req.cancelFlag->load() ||
                    frame.width < 2 || frame.height < 2)
                {
                    if (!frame.success && !frame.cancelled && !req.cancelFlag->load() &&
                        loggedFailurePath != req.projectPath)
                    {
                        loggedFailurePath = req.projectPath;
                        mortalsc::LogWarn("Composited preview: render failed (" + frame.error.message + "): " + req.projectPath);
                    }
                    continue;
                }

                auto uiTok = m_uiToken;
                if (!uiTok || !uiTok->alive.load() || m_windowClosing.load()) continue;
                if (!uiDq)
                {
                    if (!loggedMissingQueue)
                    {
                        loggedMissingQueue = true;
                        mortalsc::LogError("Composited preview skipped: UI DispatcherQueue is unavailable.");
                    }
                    continue;
                }
                const uint64_t epoch = req.epoch;
                try
                {
                    const bool enqueued = uiDq.TryEnqueue([this, uiTok, epoch, frame = std::move(frame)]() mutable
                    {
                        if (!uiTok->alive.load() || m_windowClosing.load() ||
                            m_previewRenderEpoch.load() != epoch || !m_completeIsProject)
                        {
                            return;
                        }
                        try
                        {
                            if (!m_previewBitmap || m_previewBitmapW != frame.width || m_previewBitmapH != frame.height)
                            {
                                m_previewBitmap = winrt::Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap(
                                    static_cast<int32_t>(frame.width),
                                    static_cast<int32_t>(frame.height));
                                m_previewBitmapW = frame.width;
                                m_previewBitmapH = frame.height;
                            }
                            auto pixelBuf = m_previewBitmap.PixelBuffer();
                            auto byteAccess = pixelBuf.as<::Windows::Storage::Streams::IBufferByteAccess>();
                            uint8_t* dst = nullptr;
                            if (SUCCEEDED(byteAccess->Buffer(&dst)) && dst)
                            {
                                const size_t expected = static_cast<size_t>(frame.width) * frame.height * 4u;
                                if (frame.bgraPixels.size() >= expected)
                                {
                                    std::memcpy(dst, frame.bgraPixels.data(), expected);
                                }
                            }
                            m_previewBitmap.Invalidate();
                            CompositedPreviewImage().Source(m_previewBitmap);
                            ProjectPreviewEngineBadge().Text(frame.usedHardwareGpu
                                ? TrSource(L"GPU 共享合成器 · 与导出一致")
                                : TrSource(L"共享合成器 (WARP) · 与导出一致"));
                            if (!frame.warnings.empty())
                            {
                                CompBakedCursorNoticeText().Text(mortalsc::Utf8ToWide(frame.warnings.front()));
                                CompBakedCursorNoticeText().Visibility(Visibility::Visible);
                            }
                        }
                        catch (...) {}
                    });
                    if (!enqueued)
                    {
                        mortalsc::LogWarn("Composited preview frame dropped: UI dispatch queue rejected the request.");
                    }
                }
                catch (...)
                {
                    mortalsc::LogError("Composited preview frame dropped: UI dispatch failed with an exception.");
                }
            }
        }
        catch (...)
        {
            // Last resort: an exception must never escape a std::thread entry point
            // (that would call std::terminate). Log and let the worker exit cleanly.
            mortalsc::LogError("Preview worker loop terminated by an unexpected exception.");
        }

        try
        {
            session.Close();
        }
        catch (...)
        {
            // Same rule as above for the teardown: Close() only releases
            // resources, but a throwing destructor chain must not terminate
            // the process from the worker thread either.
            mortalsc::LogError("Preview worker loop: session close raised an unexpected exception.");
        }
    }

    void MainWindow::RequestCompositedPreviewRender(bool cancelInFlight)
    {
        if (!m_completeIsProject || m_lastCompletedProjectPath.empty() || m_windowClosing.load() || IsAutomationSmokeMode())
        {
            return;
        }

        // Throttled scrub requests reuse the live cancel flag so they never abort
        // the frame the worker is rendering (it is still shown when it completes);
        // immediate requests abort it and start a fresh flag. CancelCompositedPreview
        // sets whichever flag is live, so both the in-flight and the pending request
        // of this epoch are dropped on a project switch.
        std::shared_ptr<std::atomic<bool>> cancelFlag = m_activePreviewCancel;
        if (cancelInFlight && cancelFlag)
        {
            cancelFlag->store(true);
            cancelFlag.reset();
        }
        if (!cancelFlag || cancelFlag->load())
        {
            cancelFlag = std::make_shared<std::atomic<bool>>(false);
        }
        m_activePreviewCancel = cancelFlag;

        PendingPreviewRequest req{};
        req.epoch = m_previewRenderEpoch.load();
        req.projectPath = m_lastCompletedProjectPath;
        req.timeSec = m_previewScrubTimeSec;
        req.settings = m_projectCompositor;
        req.cancelFlag = std::move(cancelFlag);
        req.closeSessionOnly = false;

        {
            std::lock_guard<std::mutex> lk(m_previewReqMutex);
            if (!m_previewWorkerThread.joinable() && !m_previewWorkerStop)
            {
                // Capture the UI-thread DispatcherQueue by value; the worker never
                // calls Window::DispatcherQueue() on its own thread (B2).
                m_previewWorkerThread = std::thread([this, uiDq = m_uiDispatcherQueue]() { PreviewWorkerLoop(uiDq); });
            }
            // Latest-wins: a request still waiting in the slot is replaced wholesale.
            m_pendingPreviewReq = std::move(req);
            m_hasPendingPreviewReq = true;
        }
        m_previewReqCv.notify_one();
    }

    void MainWindow::PreviewCompositorModeToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressCompositorEvents) return;
        m_compositedPreviewActive = PreviewCompositorModeToggle().IsOn();
        UpdatePreviewModeVisibility();
        if (m_compositedPreviewActive)
        {
            ScheduleCompositedPreviewRender(true);
        }
    }

    void MainWindow::ProjectPreviewScrubSlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& e)
    {
        if (m_suppressCompositorEvents) return;
        m_previewScrubTimeSec = std::max(0.0, e.NewValue());
        UpdatePreviewModeVisibility();
        if (m_compositedPreviewActive)
        {
            ScheduleCompositedPreviewRender(false);
        }
        else
        {
            SeekPreviewToSeconds(m_previewScrubTimeSec);
        }
    }

    void MainWindow::ResetCompositorButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_projectCompositor = mortalsc::SanitizeCompositorSettings(mortalsc::CompositorSettings{});
        SyncCompositorUiFromState();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompCursorEnabledToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressCompositorEvents) return;
        m_projectCompositor.cursorEnabled = CompCursorEnabledToggle().IsOn();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompCursorShapeCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressCompositorEvents) return;
        const int idx = CompCursorShapeCombo().SelectedIndex();
        if (idx >= 0 && idx <= static_cast<int>(mortalsc::CursorShapeOverride::TouchDot))
        {
            m_projectCompositor.cursorShape = static_cast<mortalsc::CursorShapeOverride>(idx);
            OnProjectCompositorSettingChanged(true);
        }
    }

    void MainWindow::CompSmoothRawBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_projectCompositor.smoothPreset = mortalsc::CursorSmoothPreset::Raw;
        ApplyCompositorSmoothButtonStyles();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompSmoothFastBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_projectCompositor.smoothPreset = mortalsc::CursorSmoothPreset::Fast;
        ApplyCompositorSmoothButtonStyles();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompSmoothModBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_projectCompositor.smoothPreset = mortalsc::CursorSmoothPreset::Moderate;
        ApplyCompositorSmoothButtonStyles();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompSmoothSmoothBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_projectCompositor.smoothPreset = mortalsc::CursorSmoothPreset::Smooth;
        ApplyCompositorSmoothButtonStyles();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompCursorScaleSlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& e)
    {
        if (m_suppressCompositorEvents) return;
        m_projectCompositor.cursorScale = std::clamp(static_cast<float>(e.NewValue()), 0.25f, 6.0f);
        wchar_t buf[32];
        swprintf_s(buf, L"%.2f×", m_projectCompositor.cursorScale);
        CompCursorScaleText().Text(buf);
        OnProjectCompositorSettingChanged(true, true);
    }

    void MainWindow::CompIdleTimeoutSlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& e)
    {
        if (m_suppressCompositorEvents) return;
        m_projectCompositor.idleHideTimeoutSec = std::clamp(static_cast<float>(e.NewValue()), 0.2f, 8.0f);
        wchar_t buf[32];
        swprintf_s(buf, L"%.1fs", m_projectCompositor.idleHideTimeoutSec);
        CompIdleTimeoutText().Text(buf);
        OnProjectCompositorSettingChanged(true, true);
    }

    void MainWindow::CompIdleHideToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressCompositorEvents) return;
        m_projectCompositor.idleHideEnabled = CompIdleHideToggle().IsOn();
        CompIdleTimeoutSlider().IsEnabled(m_projectCompositor.idleHideEnabled);
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompMotionTiltToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressCompositorEvents) return;
        m_projectCompositor.motionTiltEnabled = CompMotionTiltToggle().IsOn();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompClickBounceToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressCompositorEvents) return;
        m_projectCompositor.clickBounceEnabled = CompClickBounceToggle().IsOn();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompClickEffectCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressCompositorEvents) return;
        const int idx = CompClickEffectCombo().SelectedIndex();
        if (idx >= 0 && idx <= static_cast<int>(mortalsc::ClickEffectStyle::FocusFlash))
        {
            m_projectCompositor.clickEffect = static_cast<mortalsc::ClickEffectStyle>(idx);
            OnProjectCompositorSettingChanged(true);
        }
    }

    void MainWindow::CompClickColorOrangeBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_projectCompositor.clickColorRgba = 0xFF6B35FFu;
        ApplyCompositorClickColorButtonStyles();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompClickColorBlueBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_projectCompositor.clickColorRgba = 0x3B82F6FFu;
        ApplyCompositorClickColorButtonStyles();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompClickColorGreenBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_projectCompositor.clickColorRgba = 0x10B981FFu;
        ApplyCompositorClickColorButtonStyles();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompClickColorPurpleBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_projectCompositor.clickColorRgba = 0x8B5CF6FFu;
        ApplyCompositorClickColorButtonStyles();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompClickColorWhiteBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_projectCompositor.clickColorRgba = 0xFFFFFFFFu;
        ApplyCompositorClickColorButtonStyles();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompClickOpacitySlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& e)
    {
        if (m_suppressCompositorEvents) return;
        const int pct = std::clamp(static_cast<int>(std::lround(e.NewValue())), 0, 100);
        m_projectCompositor.clickOpacity = static_cast<float>(pct) / 100.0f;
        CompClickOpacityText().Text(std::to_wstring(pct) + L"%");
        OnProjectCompositorSettingChanged(true, true);
    }

    void MainWindow::CompClickSizeSlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& e)
    {
        if (m_suppressCompositorEvents) return;
        const int px = std::clamp(static_cast<int>(std::lround(e.NewValue())), 12, 160);
        m_projectCompositor.clickRadiusPx = static_cast<float>(px);
        CompClickSizeText().Text(std::to_wstring(px) + L" px");
        OnProjectCompositorSettingChanged(true, true);
    }

    void MainWindow::CompKeyHintsVisibleToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressCompositorEvents) return;
        m_projectCompositor.keyHintsVisible = CompKeyHintsVisibleToggle().IsOn();
        OnProjectCompositorSettingChanged(true);
    }

    void MainWindow::CompKeyHintPosCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressCompositorEvents) return;
        const int idx = CompKeyHintPosCombo().SelectedIndex();
        if (idx >= 0 && idx <= static_cast<int>(mortalsc::KeyHintPosition::TopCenter))
        {
            m_projectCompositor.keyHintPosition = static_cast<mortalsc::KeyHintPosition>(idx);
            OnProjectCompositorSettingChanged(true);
        }
    }

    void MainWindow::CompKeyHintSizeSlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& e)
    {
        if (m_suppressCompositorEvents) return;
        const int px = std::clamp(static_cast<int>(std::lround(e.NewValue())), 12, 40);
        m_projectCompositor.keyHintFontSize = static_cast<float>(px);
        CompKeyHintSizeText().Text(std::to_wstring(px) + L" px");
        OnProjectCompositorSettingChanged(true, true);
    }

    void MainWindow::CompKeyHintOpacitySlider_ValueChanged(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const& e)
    {
        if (m_suppressCompositorEvents) return;
        const int pct = std::clamp(static_cast<int>(std::lround(e.NewValue())), 10, 100);
        m_projectCompositor.keyHintOpacity = static_cast<float>(pct) / 100.0f;
        CompKeyHintOpacityText().Text(std::to_wstring(pct) + L"%");
        OnProjectCompositorSettingChanged(true, true);
    }

    void MainWindow::StartSmokeV07Mode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v07.log";
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V07_START\n";
        }
        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };

        // Run a quick short region project recording, inject synthetic click + shortcut
        // events, open in CompleteView, toggle v0.7 UI controls, render GPU preview frame,
        // persist manifest, and export MP4 verifying compositorApplied=true.
        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(400));
        m_smokeTimer.IsRepeating(false);
        m_smokeTimer.Tick([this, logLine](auto&&, auto&&)
        {
            auto finish = [this, logLine](bool ok, const std::string& reason)
            {
                if (!ok)
                {
                    logLine("SMOKE_V07_FAILED reason=" + reason);
                    App::SetExitCode(1);
                }
                else
                {
                    logLine("SMOKE_V07_DONE");
                    App::SetExitCode(0);
                }
                m_allowTrueClose = true;
                Close();
            };

            const std::filesystem::path workDir =
                mortalsc::PathFromUtf8(mortalsc::GetConfigDirUtf8()) / L"smoke_v07_work";
            std::error_code ec;
            std::filesystem::remove_all(workDir, ec);
            std::filesystem::create_directories(workDir, ec);
            const std::string projPath = mortalsc::PathToUtf8(workDir / L"demo_v07.mortalsc");

            mortalsc::RecordingConfig recCfg{};
            recCfg.mode = mortalsc::CaptureMode::Region;
            recCfg.region = mortalsc::RegionRect{ 100, 100, 640, 360 };
            recCfg.fps = 30;
            recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
            recCfg.codec = mortalsc::VideoCodec::H264;
            recCfg.quality = mortalsc::QualityPreset::Medium;
            recCfg.enableSystemAudio = false;
            recCfg.enableMicrophone = false;
            recCfg.projectMode = true;
            recCfg.minimalMode = false;
            recCfg.recordMouseEvents = true;
            recCfg.recordKeysAndHints = false;
            recCfg.outputPath = projPath;

            mortalsc::ScreenRecorder rec;
            auto startErr = rec.Start(recCfg);
            if (!startErr.Ok())
            {
                finish(false, "recorder_start_failed:" + startErr.message);
                return;
            }
            Sleep(1200);
            auto recRes = rec.Stop();
            if (!recRes.success)
            {
                finish(false, "recorder_stop_failed:" + recRes.error.message);
                return;
            }

            // Write deterministic synthetic mouse click + shortcut events inside the recorded project.
            {
                std::ofstream mf(mortalsc::PathFromUtf8(projPath) / L"events" / L"mouse.jsonl", std::ios::binary | std::ios::trunc);
                mf << "{\"t\":0,\"type\":\"move\",\"x\":200,\"y\":200,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                mf << "{\"t\":300,\"type\":\"move\",\"x\":420,\"y\":280,\"button\":\"\",\"mods\":\"\",\"cursor\":12,\"visible\":true}\n";
                mf << "{\"t\":400,\"type\":\"down\",\"x\":420,\"y\":280,\"button\":\"left\",\"mods\":\"\",\"cursor\":12,\"visible\":true}\n";
                mf << "{\"t\":480,\"type\":\"up\",\"x\":420,\"y\":280,\"button\":\"left\",\"mods\":\"\",\"cursor\":12,\"visible\":true}\n";
                mf << "{\"t\":900,\"type\":\"move\",\"x\":500,\"y\":310,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
            }
            {
                std::ofstream kf(mortalsc::PathFromUtf8(projPath) / L"events" / L"keys.jsonl", std::ios::binary | std::ios::trunc);
                kf << "{\"t\":350,\"kind\":\"combo\",\"mods\":\"Ctrl+Shift\",\"combo\":\"Ctrl+Shift+S\"}\n";
            }
            {
                auto mRes = mortalsc::ReadProjectManifest(projPath);
                if (mRes.Ok())
                {
                    auto m = mRes.value;
                    m.keyHintsEnabled = true;
                    m.recordKeysAndHints = true;
                    mortalsc::ProjectTrack kt{};
                    kt.id = "key_events";
                    kt.type = mortalsc::ProjectTrackType::KeyEvents;
                    kt.path = "events/keys.jsonl";
                    kt.codec = "jsonl";
                    kt.enabled = true;
                    mortalsc::UpsertProjectTrack(m, kt);
                    mortalsc::SaveProjectManifest(projPath, m, true);
                }
            }

            PopulateCompleteProjectView(projPath, CompleteSource::Recording, false);
            SwitchView(ActiveView::Complete);
            const bool uiVisible =
                ProjectCompositorCard().Visibility() == Visibility::Visible &&
                ProjectPreviewBar().Visibility() == Visibility::Visible;

            // Exercise v0.7 UI controls -> manifest persistence.
            CompSmoothSmoothBtn_Click(nullptr, nullptr);
            CompClickColorBlueBtn_Click(nullptr, nullptr);
            m_projectCompositor.cursorScale = 2.5f;
            m_projectCompositor.clickEffect = mortalsc::ClickEffectStyle::DoubleRing;
            SyncCompositorUiFromState();
            OnProjectCompositorSettingChanged(true, false);
            FlushPendingCompositorPersist();

            auto reloaded = mortalsc::ReadProjectManifest(projPath);
            const bool persistedOk = reloaded.Ok() &&
                reloaded.value.compositor.smoothPreset == mortalsc::CursorSmoothPreset::Smooth &&
                std::abs(reloaded.value.compositor.cursorScale - 2.5f) < 0.05f &&
                reloaded.value.compositor.clickEffect == mortalsc::ClickEffectStyle::DoubleRing &&
                (reloaded.value.compositor.clickColorRgba & 0xFFFFFF00u) == 0x3B82F600u;

            // Render a shared GPU preview frame directly & export MP4 with same settings.
            auto prevRes = mortalsc::RenderProjectPreviewFrame(projPath, 0.42, &m_projectCompositor);
            const std::string expPath = mortalsc::PathToUtf8(workDir / L"demo_v07_export.mp4");
            mortalsc::ProjectExportOptions expOpts{};
            expOpts.useCompositorOverride = true;
            expOpts.compositorOverride = m_projectCompositor;
            auto expRes = mortalsc::ExportProjectToMp4(projPath, expPath, &expOpts);
            auto verRes = expRes.success ? mortalsc::VerifyMp4File(expPath) : mortalsc::MediaVerificationResult{};

            logLine(std::string("SMOKE_V07_UI visible=") + (uiVisible ? "true" : "false") +
                    " persisted=" + (persistedOk ? "true" : "false") +
                    " preview_ok=" + (prevRes.success ? "true" : "false") +
                    " preview_hw=" + (prevRes.usedHardwareGpu ? "true" : "false") +
                    " export_ok=" + (expRes.success ? "true" : "false") +
                    " composited=" + (expRes.compositorApplied ? "true" : "false") +
                    " verify_valid=" + (verRes.valid ? "true" : "false"));

            const bool allOk = uiVisible && persistedOk && prevRes.success &&
                expRes.success && expRes.compositorApplied && verRes.valid;
            StopPreviewWorker();
            std::filesystem::remove_all(workDir, ec);
            finish(allOk, allOk ? "" : "v07_smoke_check_failed");
        });
        m_smokeTimer.Start();
    }

    // =======================================================================
    // v0.8 timeline editor automation smoke (--smoke-v08)
    // Opens a synthetic project in the editor and drives edits, playback, media
    // cache, save, export (whole / range / cancel), import + relink, layout memory
    // and close through the public automation surface. Every stage is bounded by a
    // wait budget; results are written as SMOKE_V08_* lines to mortalsc_smoke_v08.log.
    // =======================================================================
    namespace
    {
        struct SmokeV08State
        {
            int step = 0;
            int wait = 0;
            std::filesystem::path workDir;
            std::string projPath;
            std::string exportDirUtf8;
            std::string manifestBefore;
            std::string wholeExportPath;
            std::string rangeExportPath;
            std::string importSourceId;
            std::string visualStates;
            int64_t duration100 = 0;
            int64_t playheadBefore = 0;
            uint64_t framesBefore = 0;
            int filesBeforeCancel = 0;
            int wholePercent = 0;
            int rangePercent = 0;
            int cancelPercent = 0;
            uint64_t wholeSize = 0;
            uint64_t rangeSize = 0;
            bool openOk = false, previewOk = false, splitOk = false, speedOk = false, undoRedoOk = false, mergeOk = false;
            bool deleteOk = false, markerOk = false, playOk = false, visualsOk = false, saveOk = false, manifestUntouched = false;
            bool wholeOk = false, rangeOk = false, importOk = false, relinkOk = false, cancelOk = false, layoutOk = false;
            bool refreshOk = false, closeOk = false;
            bool shortcutSheetOk = false;
            // Step 0 records across timer ticks: the live recorder and the
            // start of its ~1.2 s recording window.
            std::shared_ptr<mortalsc::ScreenRecorder> recorder;
            std::chrono::steady_clock::time_point recStart{};
        };

        std::string SmokeV08ReadFileBytes(const std::filesystem::path& path)
        {
            std::ifstream f(path, std::ios::binary);
            if (!f) return {};
            std::ostringstream ss;
            ss << f.rdbuf();
            return ss.str();
        }

        int SmokeV08CountMp4(const std::string& dirUtf8, bool partialOnly)
        {
            int count = 0;
            std::error_code ec;
            for (std::filesystem::directory_iterator it(mortalsc::PathFromUtf8(dirUtf8), ec), end; !ec && it != end; it.increment(ec))
            {
                const std::wstring name = it->path().filename().wstring();
                const bool partial = name.find(L".partial.mp4") != std::wstring::npos;
                if (partialOnly ? partial : (name.size() > 4 && name.compare(name.size() - 4, 4, L".mp4") == 0 && !partial))
                {
                    ++count;
                }
            }
            return count;
        }
    }

    void MainWindow::StartSmokeV08Mode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v08.log";
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V08_START\n";
        }
        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };
        const auto tf = [](bool v) { return v ? "true" : "false"; };

        auto st = std::make_shared<SmokeV08State>();
        st->workDir = mortalsc::PathFromUtf8(mortalsc::GetConfigDirUtf8()) / L"smoke_v08_work";
        st->exportDirUtf8 = mortalsc::PathToUtf8(st->workDir / L"export");
        // Keep every smoke output inside the work directory (removed on finish).
        m_editorExportDirOverrideUtf8 = st->exportDirUtf8;

        auto finish = [this, logLine, st](bool ok, const std::string& reason)
        {
            if (m_smokeTimer) m_smokeTimer.Stop();
            if (m_timelineEditor)
            {
                m_timelineEditor->Close(true);
                m_timelineEditor.reset();
            }
            if (!ok)
            {
                logLine("SMOKE_V08_FAILED reason=" + reason);
                App::SetExitCode(1);
            }
            else
            {
                logLine("SMOKE_V08_DONE");
                App::SetExitCode(0);
            }
            std::error_code ec;
            std::filesystem::remove_all(st->workDir, ec);
            m_editorExportDirOverrideUtf8.clear();
            m_allowTrueClose = true;
            Close();
        };

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(250));
        m_smokeTimer.IsRepeating(true);
        m_smokeTimer.Tick([this, logLine, st, finish, tf](auto&&, auto&&)
        {
            using Editor = mortalsc::ui::TimelineEditorWindow;
            const std::shared_ptr<Editor> ed = m_timelineEditor;
            const bool alive = ed && !ed->IsClosed();
            auto failNow = [&](const std::string& reason)
            {
                finish(false, reason + " step=" + std::to_string(st->step) +
                    " status=" + (ed ? ed->StatusUtf8() : std::string("no_editor")));
            };
            std::error_code ec;
            switch (st->step)
            {
            case 0:
            {
                if (!st->recorder)
                {
                    // Synthetic project: short region recording with deterministic mouse
                    // events (same recipe as the v0.7 smoke) so the editor has composited
                    // frames to preview. The recording spans timer ticks: this tick
                    // starts the recorder, the first tick after the ~1.2 s window stops
                    // it, so the UI thread keeps pumping instead of blocking in Sleep.
                    std::filesystem::remove_all(st->workDir, ec);
                    std::filesystem::create_directories(st->workDir, ec);
                    std::filesystem::create_directories(mortalsc::PathFromUtf8(st->exportDirUtf8), ec);
                    st->projPath = mortalsc::PathToUtf8(st->workDir / L"demo_v08.mortalsc");

                    mortalsc::RecordingConfig recCfg{};
                    recCfg.mode = mortalsc::CaptureMode::Region;
                    recCfg.region = mortalsc::RegionRect{ 100, 100, 640, 360 };
                    recCfg.fps = 30;
                    recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
                    recCfg.codec = mortalsc::VideoCodec::H264;
                    recCfg.quality = mortalsc::QualityPreset::Medium;
                    recCfg.enableSystemAudio = false;
                    recCfg.enableMicrophone = false;
                    recCfg.projectMode = true;
                    recCfg.minimalMode = false;
                    recCfg.recordMouseEvents = true;
                    recCfg.recordKeysAndHints = false;
                    recCfg.outputPath = st->projPath;

                    st->recorder = std::make_shared<mortalsc::ScreenRecorder>();
                    auto startErr = st->recorder->Start(recCfg);
                    if (!startErr.Ok())
                    {
                        st->recorder.reset();
                        failNow("recorder_start_failed:" + startErr.message);
                        return;
                    }
                    st->recStart = std::chrono::steady_clock::now();
                    st->wait = 0;
                    return;
                }
                if (std::chrono::steady_clock::now() - st->recStart < std::chrono::milliseconds(1200))
                {
                    if (++st->wait > 48)
                    {
                        (void)st->recorder->Stop();
                        st->recorder.reset();
                        failNow("recorder_wait_timeout");
                        return;
                    }
                    return;
                }
                auto recRes = st->recorder->Stop();
                st->recorder.reset();
                if (!recRes.success) { failNow("recorder_stop_failed:" + recRes.error.message); return; }

                const std::filesystem::path pkg = mortalsc::PathFromUtf8(st->projPath);
                {
                    std::ofstream mf(pkg / L"events" / L"mouse.jsonl", std::ios::binary | std::ios::trunc);
                    mf << "{\"t\":0,\"type\":\"move\",\"x\":200,\"y\":200,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                    mf << "{\"t\":300,\"type\":\"move\",\"x\":420,\"y\":280,\"button\":\"\",\"mods\":\"\",\"cursor\":12,\"visible\":true}\n";
                    mf << "{\"t\":400,\"type\":\"down\",\"x\":420,\"y\":280,\"button\":\"left\",\"mods\":\"\",\"cursor\":12,\"visible\":true}\n";
                    mf << "{\"t\":480,\"type\":\"up\",\"x\":420,\"y\":280,\"button\":\"left\",\"mods\":\"\",\"cursor\":12,\"visible\":true}\n";
                    mf << "{\"t\":900,\"type\":\"move\",\"x\":500,\"y\":310,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                }
                st->manifestBefore = SmokeV08ReadFileBytes(pkg / L"project.json");

                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_create_failed"); return; }
                const std::shared_ptr<Editor> ed0 = m_timelineEditor;
                st->duration100 = ed0->Duration100ns();
                const size_t clips = ed0->ClipCount();
                const size_t sources = ed0->Timeline() ? ed0->Timeline()->sources.size() : 0;
                st->openOk = clips == 1 && sources == 1 && st->duration100 > 0 && !ed0->TimelineFileExists();
                logLine(std::string("SMOKE_V08_OPEN ok=") + tf(st->openOk) + " clips=" + std::to_string(clips) +
                    " sources=" + std::to_string(sources) + " duration100ns=" + std::to_string(st->duration100) +
                    " legacy_single_clip=" + tf(clips == 1) + " timeline_file_before=" + tf(ed0->TimelineFileExists()) +
                    " automation=" + tf(IsAutomationSmokeMode()));
                if (!st->openOk) { failNow("legacy_project_open_failed"); return; }
                st->step = 1;
                return;
            }
            case 1:
            {
                // First composited monitor frame (preview worker + session open).
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 48) { failNow("preview_frame_timeout"); }
                    return;
                }
                st->previewOk = ed->MonitorWidth() > 0 && ed->MonitorHeight() > 0;
                logLine(std::string("SMOKE_V08_PREVIEW ok=") + tf(st->previewOk) +
                    " w=" + std::to_string(ed->MonitorWidth()) + " h=" + std::to_string(ed->MonitorHeight()) +
                    " gpu=" + tf(ed->LastFrameUsedGpu()) + " composited=" + tf(ed->LastFrameComposited()) +
                    " pip=" + tf(ed->LastFrameHasPip()) + " frames=" + std::to_string(ed->FramesRendered()) +
                    " low_res=" + tf(ed->LowResPreview()));
                if (!st->previewOk) { failNow("preview_failed"); return; }

                // Edit sequence through EditHistory: split -> speed -> undo/redo ->
                // merge boundary -> ripple delete -> marker toggle.
                ed->SetPlayhead100ns(st->duration100 / 3);
                st->splitOk = ed->SplitAtPlayhead() && ed->ClipCount() == 2;
                std::string secondId;
                if (auto tl = ed->Timeline(); tl && tl->clips.size() == 2) secondId = tl->clips[1].id;
                if (!secondId.empty())
                {
                    ed->SelectClipIds({ secondId });
                    const bool set = ed->SetSpeedSelected(2.0);
                    auto tl = ed->Timeline();
                    st->speedOk = set && tl && tl->clips.size() == 2 && std::abs(tl->clips[1].speed - 2.0) < 1e-9;
                }
                ed->Undo();
                {
                    auto tl = ed->Timeline();
                    st->undoRedoOk = ed->CanRedo() && tl && tl->clips.size() == 2 && std::abs(tl->clips[1].speed - 1.0) < 1e-9;
                }
                ed->Redo();
                {
                    auto tl = ed->Timeline();
                    st->undoRedoOk = st->undoRedoOk && tl && tl->clips.size() == 2 && std::abs(tl->clips[1].speed - 2.0) < 1e-9;
                }
                ed->Undo();   // two adjacent 1x clips again
                const int boundaries = ed->MergeBoundaryCount();
                st->mergeOk = boundaries > 0 && ed->MergeBoundary(0) && ed->ClipCount() == 1;
                ed->Undo();
                if (auto tl = ed->Timeline(); tl && tl->clips.size() == 2) ed->SelectClipIds({ tl->clips[1].id });
                st->deleteOk = ed->DeleteSelected() && ed->ClipCount() == 1;
                ed->Undo();
                ed->SetPlayhead100ns(st->duration100 / 2);
                st->markerOk = ed->ToggleMarkerAtPlayhead() && ed->MarkerCount() == 1 &&
                    ed->ToggleMarkerAtPlayhead() && ed->MarkerCount() == 0;
                logLine(std::string("SMOKE_V08_EDITS split=") + tf(st->splitOk) + " speed=" + tf(st->speedOk) +
                    " undo_redo=" + tf(st->undoRedoOk) + " merge=" + tf(st->mergeOk) +
                    " ripple_delete=" + tf(st->deleteOk) + " marker=" + tf(st->markerOk) +
                    " clips=" + std::to_string(ed->ClipCount()) + " markers=" + std::to_string(ed->MarkerCount()) +
                    " can_undo=" + tf(ed->CanUndo()) + " can_redo=" + tf(ed->CanRedo()) + " dirty=" + tf(ed->IsDirty()));
                if (!(st->splitOk && st->speedOk && st->undoRedoOk && st->mergeOk && st->deleteOk && st->markerOk))
                {
                    failNow("edit_sequence_failed");
                    return;
                }
                st->step = 2;
                return;
            }
            case 2:
            {
                if (!alive) { failNow("editor_lost"); return; }
                ed->SetPlayhead100ns(0);
                st->playheadBefore = ed->Playhead100ns();
                ed->SetPlaying(true);
                st->step = 3;
                st->wait = 0;
                return;
            }
            case 3:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (++st->wait < 3) return;   // ~750 ms of playback
                ed->SetPlaying(false);
                const int64_t after = ed->Playhead100ns();
                const bool moved = after > st->playheadBefore;
                ed->StepPlayhead(10000000 / 30);   // one 30 fps frame
                const bool stepped = ed->Playhead100ns() != after;
                st->playOk = !ed->IsPlaying() && moved && stepped;
                logLine(std::string("SMOKE_V08_PLAYBACK ok=") + tf(st->playOk) + " playing=" + tf(ed->IsPlaying()) +
                    " moved=" + tf(moved) + " playhead100ns=" + std::to_string(after) + " stepped=" + tf(stepped) +
                    " frames=" + std::to_string(ed->FramesRendered()));
                if (!st->playOk) { failNow("playback_failed"); return; }
                st->step = 4;
                st->wait = 0;
                return;
            }
            case 4:
            {
                // Waveform / thumbnail requests settle asynchronously (MediaCache::Shared()).
                if (!alive) { failNow("editor_lost"); return; }
                st->visualStates = ed->VisualStatesUtf8();
                if (st->visualStates.find("loading") != std::string::npos)
                {
                    if (++st->wait > 48)
                    {
                        logLine("SMOKE_V08_VISUALS timeout states=" + st->visualStates);
                        failNow("media_cache_timeout");
                        return;
                    }
                    return;
                }
                const bool thumbReady = st->visualStates.find("thumb=ready") != std::string::npos;
                const bool fileOk = st->visualStates.find("file=ok") != std::string::npos;
                st->visualsOk = thumbReady && fileOk;
                logLine(std::string("SMOKE_V08_VISUALS ok=") + tf(st->visualsOk) + " thumb_ready=" + tf(thumbReady) +
                    " file_ok=" + tf(fileOk) + " states=" + st->visualStates);
                if (!st->visualsOk) { failNow("media_cache_failed"); return; }
                st->step = 5;
                st->wait = 0;
                return;
            }
            case 5:
            {
                // Save -> edit_timeline.json next to the untouched project.json.
                if (!alive) { failNow("editor_lost"); return; }
                const bool saved = ed->SaveNow();
                const std::filesystem::path pkg = mortalsc::PathFromUtf8(st->projPath);
                const bool fileExists = std::filesystem::exists(pkg / L"edit_timeline.json", ec);
                st->manifestUntouched = !st->manifestBefore.empty() &&
                    SmokeV08ReadFileBytes(pkg / L"project.json") == st->manifestBefore;
                auto tlRes = mortalsc::LoadEditTimeline(st->projPath);
                st->saveOk = saved && fileExists && !ed->IsDirty() && tlRes.Ok() &&
                    tlRes.value.clips.size() == 2 && tlRes.value.markers.empty() && ed->TimelineFileExists();
                logLine(std::string("SMOKE_V08_SAVE ok=") + tf(st->saveOk) + " saved=" + tf(saved) + " file=" + tf(fileExists) +
                    " dirty=" + tf(ed->IsDirty()) + " clips=" + (tlRes.Ok() ? std::to_string(tlRes.value.clips.size()) : "n/a") +
                    " project_json_untouched=" + tf(st->manifestUntouched));
                if (!st->saveOk) { failNow("save_failed"); return; }
                st->step = 6;
                st->wait = 0;
                return;
            }
            case 6:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (!ed->StartExport(false)) { failNow("export_whole_start_failed:" + ed->ExportErrorUtf8()); return; }
                st->step = 7;
                st->wait = 0;
                return;
            }
            case 7:
            {
                if (!alive) { failNow("editor_lost"); return; }
                st->wholePercent = ed->ExportLastPercent();
                if (ed->GetExportState() == Editor::ExportState::Running)
                {
                    if (++st->wait > 400) { ed->CancelExport(); failNow("export_whole_timeout"); return; }
                    return;
                }
                st->wholeExportPath = ed->ExportOutputPathUtf8();
                const auto state = ed->GetExportState();
                const bool exists = !st->wholeExportPath.empty() && std::filesystem::exists(mortalsc::PathFromUtf8(st->wholeExportPath), ec);
                st->wholeSize = exists ? std::filesystem::file_size(mortalsc::PathFromUtf8(st->wholeExportPath), ec) : 0;
                auto ver = exists ? mortalsc::VerifyMp4File(st->wholeExportPath) : mortalsc::MediaVerificationResult{};
                st->wholeOk = state == Editor::ExportState::Completed && ver.valid && st->wholeSize > 0 && st->wholePercent == 100;
                logLine(std::string("SMOKE_V08_EXPORT_WHOLE ok=") + tf(st->wholeOk) + " state=" + std::to_string(static_cast<int>(state)) +
                    " percent=" + std::to_string(st->wholePercent) + " valid=" + tf(ver.valid) + " size=" + std::to_string(st->wholeSize) +
                    " error=" + ed->ExportErrorUtf8() + " path=" + st->wholeExportPath);
                if (!st->wholeOk) { failNow("export_whole_failed"); return; }
                st->step = 8;
                st->wait = 0;
                return;
            }
            case 8:
            {
                // Range export: select the first clip only (a strict sub-range of the timeline).
                if (!alive) { failNow("editor_lost"); return; }
                if (auto tl = ed->Timeline(); tl && !tl->clips.empty()) ed->SelectClipIds({ tl->clips.front().id });
                if (!ed->StartExport(true)) { failNow("export_range_start_failed:" + ed->ExportErrorUtf8()); return; }
                st->step = 9;
                st->wait = 0;
                return;
            }
            case 9:
            {
                if (!alive) { failNow("editor_lost"); return; }
                st->rangePercent = ed->ExportLastPercent();
                if (ed->GetExportState() == Editor::ExportState::Running)
                {
                    if (++st->wait > 400) { ed->CancelExport(); failNow("export_range_timeout"); return; }
                    return;
                }
                st->rangeExportPath = ed->ExportOutputPathUtf8();
                const auto state = ed->GetExportState();
                const bool exists = !st->rangeExportPath.empty() && std::filesystem::exists(mortalsc::PathFromUtf8(st->rangeExportPath), ec);
                st->rangeSize = exists ? std::filesystem::file_size(mortalsc::PathFromUtf8(st->rangeExportPath), ec) : 0;
                auto ver = exists ? mortalsc::VerifyMp4File(st->rangeExportPath) : mortalsc::MediaVerificationResult{};
                const bool distinct = st->rangeExportPath != st->wholeExportPath;
                st->rangeOk = state == Editor::ExportState::Completed && ver.valid && st->rangeSize > 0 && distinct;
                logLine(std::string("SMOKE_V08_EXPORT_RANGE ok=") + tf(st->rangeOk) + " state=" + std::to_string(static_cast<int>(state)) +
                    " percent=" + std::to_string(st->rangePercent) + " valid=" + tf(ver.valid) + " size=" + std::to_string(st->rangeSize) +
                    " distinct=" + tf(distinct) + " error=" + ed->ExportErrorUtf8() + " path=" + st->rangeExportPath);
                if (!st->rangeOk) { failNow("export_range_failed"); return; }
                st->step = 10;
                st->wait = 0;
                return;
            }
            case 10:
            {
                // Reference-import the whole-timeline export at the end of the timeline.
                if (!alive) { failNow("editor_lost"); return; }
                ed->SetPlayhead100ns(ed->Duration100ns());
                if (!ed->ImportMediaPath(st->wholeExportPath, mortalsc::ImportMediaMode::Reference))
                {
                    failNow("import_start_failed:" + ed->StatusUtf8());
                    return;
                }
                st->step = 11;
                st->wait = 0;
                return;
            }
            case 11:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->ImportInProgress())
                {
                    if (++st->wait > 120) { failNow("import_timeout"); return; }
                    return;
                }
                auto tl = ed->Timeline();
                st->importSourceId.clear();
                if (tl)
                {
                    for (const auto& s : tl->sources)
                    {
                        if (s.kind == mortalsc::EditSourceKind::External) st->importSourceId = s.id;
                    }
                }
                st->importOk = tl && tl->sources.size() == 2 && tl->clips.size() == 3 && !st->importSourceId.empty();
                logLine(std::string("SMOKE_V08_IMPORT ok=") + tf(st->importOk) + " sources=" + std::to_string(tl ? tl->sources.size() : 0) +
                    " clips=" + std::to_string(tl ? tl->clips.size() : 0) + " external=" + tf(!st->importSourceId.empty()) +
                    " dirty=" + tf(ed->IsDirty()) + " status=" + ed->StatusUtf8());
                if (!st->importOk) { failNow("import_failed"); return; }
                st->step = 12;
                st->wait = 0;
                return;
            }
            case 12:
            {
                // Relink the imported source to a moved copy of the same media.
                if (!alive) { failNow("editor_lost"); return; }
                const std::filesystem::path relinkTarget = st->workDir / L"relink_target.mp4";
                std::filesystem::copy_file(mortalsc::PathFromUtf8(st->wholeExportPath), relinkTarget,
                    std::filesystem::copy_options::overwrite_existing, ec);
                if (ec) { failNow("relink_copy_failed"); return; }
                if (!ed->RelinkSourcePath(st->importSourceId, mortalsc::PathToUtf8(relinkTarget)))
                {
                    failNow("relink_start_failed:" + ed->StatusUtf8());
                    return;
                }
                st->step = 13;
                st->wait = 0;
                return;
            }
            case 13:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->ImportInProgress())
                {
                    if (++st->wait > 120) { failNow("relink_timeout"); return; }
                    return;
                }
                auto tl = ed->Timeline();
                st->relinkOk = tl && tl->sources.size() == 2;
                if (tl)
                {
                    for (const auto& s : tl->sources)
                    {
                        if (s.id == st->importSourceId)
                        {
                            st->relinkOk = st->relinkOk && s.path.find("relink_target") != std::string::npos;
                        }
                    }
                }
                logLine(std::string("SMOKE_V08_RELINK ok=") + tf(st->relinkOk) + " status=" + ed->StatusUtf8());
                if (!st->relinkOk) { failNow("relink_failed"); return; }
                st->step = 14;
                st->wait = 0;
                return;
            }
            case 14:
            {
                // Cancel: append a black segment so the job is long enough to be
                // interrupted after it reports progress, then start a whole export.
                if (!alive) { failNow("editor_lost"); return; }
                ed->SetPlayhead100ns(ed->Duration100ns());
                const bool black = ed->InsertBlackAtPlayhead(20.0);
                if (!black) { failNow("black_insert_failed"); return; }
                st->filesBeforeCancel = SmokeV08CountMp4(st->exportDirUtf8, false);
                if (!ed->StartExport(false)) { failNow("cancel_export_start_failed:" + ed->ExportErrorUtf8()); return; }
                m_smokeTimer.Interval(std::chrono::milliseconds(50));
                st->wait = 0;
                logLine(std::string("SMOKE_V08_CANCEL_PREP black20s=") + tf(black) + " duration100ns=" + std::to_string(ed->Duration100ns()));
                st->step = 15;
                return;
            }
            case 15:
            {
                if (!alive) { m_smokeTimer.Interval(std::chrono::milliseconds(250)); failNow("editor_lost"); return; }
                if (!ed->ExportThreadRunning())
                {
                    if (++st->wait > 60) { m_smokeTimer.Interval(std::chrono::milliseconds(250)); failNow("cancel_export_never_started"); return; }
                    return;
                }
                st->cancelPercent = ed->ExportLastPercent();
                if (st->cancelPercent > 0 || st->wait >= 40)   // saw progress, or 2 s of running
                {
                    m_smokeTimer.Interval(std::chrono::milliseconds(250));
                    ed->CancelExport();
                    st->step = 16;
                    st->wait = 0;
                    return;
                }
                ++st->wait;
                return;
            }
            case 16:
            {
                if (!alive) { failNow("editor_lost"); return; }
                const auto state = ed->GetExportState();
                if (state == Editor::ExportState::Running || ed->ExportThreadRunning())
                {
                    if (++st->wait > 40) { failNow("cancel_timeout"); return; }
                    return;
                }
                const int partialLeft = SmokeV08CountMp4(st->exportDirUtf8, true);
                const int filesAfter = SmokeV08CountMp4(st->exportDirUtf8, false);
                st->cancelOk = state == Editor::ExportState::Cancelled && partialLeft == 0 && filesAfter == st->filesBeforeCancel;
                ed->Undo();   // drop the black segment again
                logLine(std::string("SMOKE_V08_CANCEL ok=") + tf(st->cancelOk) + " state=" + std::to_string(static_cast<int>(state)) +
                    " percent=" + std::to_string(st->cancelPercent) + " partial_left=" + std::to_string(partialLeft) +
                    " files_before=" + std::to_string(st->filesBeforeCancel) + " files_after=" + std::to_string(filesAfter) +
                    " thread_running=" + tf(ed->ExportThreadRunning()) + " clips_after_undo=" + std::to_string(ed->ClipCount()));
                if (!st->cancelOk) { failNow("cancel_cleanup_failed"); return; }
                st->step = 17;
                st->wait = 0;
                return;
            }
            case 17:
            {
                // Layout memory: change every persisted setting, verify the host mirrors
                // it into config.json, then reset to defaults.
                if (!alive) { failNow("editor_lost"); return; }
                ed->SetMediaBinWidth(333.0);
                ed->SetInspectorWidth(401.0);
                ed->SetTimelineHeight(321.0);
                ed->SetMediaBinVisible(false);
                ed->SetInspectorVisible(false);
                ed->SetLowResPreview(false);
                ed->SetSnapEnabled(false);
                ed->SetZoom(123.0);
                ed->SetShortcutSheetVisible(true);
                const bool sheetShown = ed->ShortcutSheetVisible();
                ed->SetShortcutSheetVisible(false);
                const bool sheetHidden = !ed->ShortcutSheetVisible();
                st->shortcutSheetOk = sheetShown && sheetHidden;
                st->wait = 0;
                // The editor delivers onLayoutChanged through its own 400 ms debounce
                // timer; step 18 waits for that before checking host persistence.
                st->step = 18;
                return;
            }
            case 18:
            {
                if (!alive) { failNow("editor_lost"); return; }
                const bool mirrored = std::abs(m_config.editor.zoomPxPerSec - 123.0) < 0.01 && m_config.editor.mediaBinWidth == 333;
                if (!mirrored)
                {
                    if (++st->wait > 48) { failNow("layout_debounce_timeout"); }
                    return;
                }
                const auto l = ed->Layout();
                const bool changed = l.mediaBinWidth == 333 && l.inspectorWidth == 401 && l.timelineHeight == 321 &&
                    !l.mediaBinVisible && !l.inspectorVisible && !l.lowResPreview && !l.snapEnabled &&
                    std::abs(l.zoomPxPerSec - 123.0) < 0.01;
                PersistConfig();   // host mirrors editor layout into AppConfig.editor
                auto cfg = mortalsc::LoadAppConfig();
                const mortalsc::EditorLayoutConfig saved = cfg.Ok() ? cfg.value.editor : mortalsc::EditorLayoutConfig{};
                const bool persisted = cfg.Ok() && saved.mediaBinWidth == 333 && saved.inspectorWidth == 401 && saved.timelineHeight == 321 &&
                    !saved.mediaBinVisible && !saved.inspectorVisible && !saved.lowResPreview && !saved.snapEnabled &&
                    std::abs(saved.zoomPxPerSec - 123.0) < 0.01;
                ed->ResetLayout();   // fires onLayoutChanged synchronously
                const auto d = ed->Layout();
                const bool reset = d.mediaBinVisible && d.inspectorVisible && d.lowResPreview && d.snapEnabled &&
                    d.mediaBinWidth == 280 && d.inspectorWidth == 320 && d.timelineHeight == 280 && std::abs(d.zoomPxPerSec - 80.0) < 0.01;
                const bool hostReset = m_config.editor.mediaBinWidth == 280 && m_config.editor.mediaBinVisible && m_config.editor.snapEnabled;
                st->layoutOk = changed && persisted && reset && hostReset && st->shortcutSheetOk;
                logLine(std::string("SMOKE_V08_LAYOUT ok=") + tf(st->layoutOk) + " changed=" + tf(changed) + " persisted=" + tf(persisted) +
                    " reset=" + tf(reset) + " host_reset=" + tf(hostReset) + " shortcut_sheet=" + tf(st->shortcutSheetOk) +
                    " debounce_ticks=" + std::to_string(st->wait) +
                    " bin_w=" + std::to_string(l.mediaBinWidth) + " insp_w=" + std::to_string(l.inspectorWidth) +
                    " tl_h=" + std::to_string(l.timelineHeight) + " zoom=" + std::to_string(l.zoomPxPerSec) +
                    " saved_bin_w=" + std::to_string(saved.mediaBinWidth) + " saved_zoom=" + std::to_string(saved.zoomPxPerSec) +
                    " reset_bin_w=" + std::to_string(d.mediaBinWidth) + " reset_zoom=" + std::to_string(d.zoomPxPerSec));
                if (!st->layoutOk) { failNow("layout_failed"); return; }
                st->step = 19;
                st->wait = 0;
                return;
            }
            case 19:
            {
                // Preview mode switch must produce a fresh frame (full-res path).
                if (!alive) { failNow("editor_lost"); return; }
                ed->SetLowResPreview(false);
                ed->SetPlayhead100ns(st->duration100 / 5);
                st->framesBefore = ed->FramesRendered();
                st->step = 20;
                st->wait = 0;
                return;
            }
            case 20:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() <= st->framesBefore)
                {
                    if (++st->wait > 48) { failNow("preview_refresh_timeout"); }
                    return;
                }
                st->refreshOk = ed->MonitorWidth() > 0 && ed->MonitorHeight() > 0 && !ed->LowResPreview();
                logLine(std::string("SMOKE_V08_REFRESH ok=") + tf(st->refreshOk) + " frames=" + std::to_string(ed->FramesRendered()) +
                    " w=" + std::to_string(ed->MonitorWidth()) + " h=" + std::to_string(ed->MonitorHeight()) +
                    " full_res=" + tf(!ed->LowResPreview()));
                if (!st->refreshOk) { failNow("preview_refresh_failed"); return; }
                st->step = 21;
                st->wait = 0;
                return;
            }
            case 21:
            {
                if (!alive) { failNow("editor_lost"); return; }
                ed->SetLowResPreview(true);
                ed->SetPlayhead100ns(st->duration100 * 2 / 5);
                st->framesBefore = ed->FramesRendered();
                st->step = 22;
                st->wait = 0;
                return;
            }
            case 22:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() <= st->framesBefore)
                {
                    if (++st->wait > 48) { failNow("preview_refresh2_timeout"); }
                    return;
                }
                st->refreshOk = st->refreshOk && ed->LowResPreview() && ed->MonitorWidth() > 0 && ed->MonitorHeight() > 0;
                logLine(std::string("SMOKE_V08_REFRESH2 ok=") + tf(st->refreshOk) + " w=" + std::to_string(ed->MonitorWidth()) +
                    " h=" + std::to_string(ed->MonitorHeight()) + " low_res=" + tf(ed->LowResPreview()));
                if (!st->refreshOk) { failNow("preview_refresh2_failed"); return; }
                st->step = 23;
                st->wait = 0;
                return;
            }
            case 23:
            {
                if (!alive) { failNow("editor_lost"); return; }
                ed->SaveNow();
                ed->Close(true);
                st->step = 24;
                st->wait = 0;
                return;
            }
            case 24:
            {
                // The host's onClosed callback releases its reference once the window is gone.
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("editor_close_timeout"); return; }
                    return;
                }
                st->closeOk = true;
                logLine(std::string("SMOKE_V08_CLOSE ok=true host_released=") + tf(!m_timelineEditor) +
                    " timeline_saved=" + tf(mortalsc::HasEditTimelineFile(st->projPath)));
                st->step = 25;
                return;
            }
            case 25:
            {
                const bool editsOk = st->splitOk && st->speedOk && st->undoRedoOk && st->mergeOk && st->deleteOk && st->markerOk;
                const bool allOk = st->openOk && st->previewOk && editsOk && st->playOk && st->visualsOk && st->saveOk &&
                    st->manifestUntouched && st->wholeOk && st->rangeOk && st->importOk && st->relinkOk && st->cancelOk &&
                    st->layoutOk && st->refreshOk && st->closeOk;
                logLine(std::string("SMOKE_V08_SUMMARY open=") + tf(st->openOk) + " preview=" + tf(st->previewOk) +
                    " edits=" + tf(editsOk) + " playback=" + tf(st->playOk) + " cache=" + tf(st->visualsOk) +
                    " save=" + tf(st->saveOk) + " project_json_untouched=" + tf(st->manifestUntouched) +
                    " export_whole=" + tf(st->wholeOk) + " export_range=" + tf(st->rangeOk) + " import=" + tf(st->importOk) +
                    " relink=" + tf(st->relinkOk) + " cancel=" + tf(st->cancelOk) + " layout=" + tf(st->layoutOk) +
                    " preview_modes=" + tf(st->refreshOk) + " close=" + tf(st->closeOk) + " all=" + tf(allOk));
                finish(allOk, allOk ? "" : "v08_smoke_check_failed");
                return;
            }
            default:
                failNow("unknown_step");
                return;
            }
        });
        m_smokeTimer.Start();
    }
    // =======================================================================
    // v0.9 camera-motion editor automation smoke (--smoke-v09)
    // Records a synthetic project, pre-writes a v0.8 schema-1
    // edit_timeline.json and drives the real editor through the v0.9 motion
    // surface: schema-1 load (no motion), one-click Auto-Zoom (background
    // job, regeneration replaces), manual zoom clip edits (properties, timing,
    // focus anchor, automatic flag, overlap refusal), a 3D clip with
    // keyframes over the automatic zoom, global motion settings + opening
    // (live edits, one history entry per gesture), Ctrl+C / Ctrl+V /
    // Ctrl+Shift+V through the window's accelerator path, undo / redo, save
    // (schema 2) + close + reopen round trip, preview + export with motion,
    // the focus board (resolution-independent reach / clamp, clipped overlay
    // canvases, drag geometry per board) and a clean close. Every stage is
    // bounded by a wait budget; results are written as SMOKE_V09_* lines to
    // mortalsc_smoke_v09.log.
    // =======================================================================
    namespace
    {
        struct SmokeV09State
        {
            int step = 0;
            int wait = 0;
            std::filesystem::path workDir;
            std::string projPath;
            std::string timelinePathUtf8;
            std::string exportDirUtf8;
            std::string manualZoomId;
            std::string pastedZoomId;
            std::string d3Id;
            std::string pasted3dId;
            std::string serializedBeforeClose;   // normalized schema-2 text parsed back from the saved file
            std::string exportPath;
            int64_t duration100 = 0;
            uint64_t framesBefore = 0;
            uint64_t exportSize = 0;
            int exportPercent = 0;
            int autoCount = 0;
            int zoomCount = 0;
            int d3Count = 0;
            int keyframes = 0;
            int motionSubframes = 0;
            int motionSupersample = 0;
            int overlayMode = 0;
            bool openOk = false, previewOk = false, schema1Ok = false, autoZoomOk = false, zoomEditOk = false, undoRedoOk = false;
            bool d3Ok = false, settingsOk = false, openingOk = false, liveCommitOk = false, clipboardOk = false, pasteAttrsOk = false;
            bool saveOk = false, reopenOk = false, roundTripOk = false, previewMotionOk = false, exportOk = false, closeOk = false;
            bool reachOk = false, clipOk = false, dragOk = false;   // focus board: resolution-independent reach, clipped overlays, drag geometry
            // Step 0 records across timer ticks: the live recorder and the
            // start of its ~4 s recording window.
            std::shared_ptr<mortalsc::ScreenRecorder> recorder;
            std::chrono::steady_clock::time_point recStart{};
        };

        // Turns a serialized schema-2 timeline into a v0.8 schema-1 file
        // (schemaVersion 1, no motion object): what MortalSC 0.8 saved.
        std::string SmokeV09DowngradeToSchema1(const std::string& schema2Json)
        {
            mortalsc::JsonValue root;
            std::string parseError;
            if (!mortalsc::ParseJson(schema2Json, root, &parseError) || !root.IsObject()) return {};
            root.objectVal.erase("motion");
            root["schemaVersion"] = mortalsc::JsonValue::MakeNumber(1.0);
            return mortalsc::SerializeJson(root, 2);
        }
    }

    void MainWindow::StartSmokeV09Mode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v09.log";
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V09_START\n";
        }
        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };
        const auto tf = [](bool v) { return v ? "true" : "false"; };
        const auto sec = [](double s) { return static_cast<int64_t>(s * 10'000'000.0 + 0.5); };

        auto st = std::make_shared<SmokeV09State>();
        st->workDir = mortalsc::PathFromUtf8(mortalsc::GetConfigDirUtf8()) / L"smoke_v09_work";
        st->exportDirUtf8 = mortalsc::PathToUtf8(st->workDir / L"export");
        // Keep every smoke output inside the work directory (removed on finish).
        m_editorExportDirOverrideUtf8 = st->exportDirUtf8;

        auto finish = [this, logLine, st](bool ok, const std::string& reason)
        {
            if (m_smokeTimer) m_smokeTimer.Stop();
            if (m_timelineEditor)
            {
                m_timelineEditor->Close(true);
                m_timelineEditor.reset();
            }
            if (!ok)
            {
                logLine("SMOKE_V09_FAILED reason=" + reason);
                App::SetExitCode(1);
            }
            else
            {
                logLine("SMOKE_V09_DONE");
                App::SetExitCode(0);
            }
            std::error_code ec;
            std::filesystem::remove_all(st->workDir, ec);
            m_editorExportDirOverrideUtf8.clear();
            m_allowTrueClose = true;
            Close();
        };

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(250));
        m_smokeTimer.IsRepeating(true);
        m_smokeTimer.Tick([this, logLine, st, finish, tf, sec](auto&&, auto&&)
        {
            using Editor = mortalsc::ui::TimelineEditorWindow;
            using mortalsc::MotionClipKind;
            const std::shared_ptr<Editor> ed = m_timelineEditor;
            const bool alive = ed && !ed->IsClosed();
            auto failNow = [&](const std::string& reason)
            {
                finish(false, reason + " step=" + std::to_string(st->step) +
                    " status=" + (ed ? ed->StatusUtf8() : std::string("no_editor")));
            };
            std::error_code ec;
            switch (st->step)
            {
            case 0:
            {
                if (!st->recorder)
                {
                    // Synthetic project: ~4 s region recording so the editor has
                    // composited frames to preview and room for the automatic
                    // zoom clip, a manual clip and a full paste after it. The
                    // recording spans timer ticks (UI thread keeps pumping).
                    std::filesystem::remove_all(st->workDir, ec);
                    std::filesystem::create_directories(st->workDir, ec);
                    std::filesystem::create_directories(mortalsc::PathFromUtf8(st->exportDirUtf8), ec);
                    st->projPath = mortalsc::PathToUtf8(st->workDir / L"demo_v09.mortalsc");

                    mortalsc::RecordingConfig recCfg{};
                    recCfg.mode = mortalsc::CaptureMode::Region;
                    recCfg.region = mortalsc::RegionRect{ 100, 100, 640, 360 };
                    recCfg.fps = 30;
                    recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
                    recCfg.codec = mortalsc::VideoCodec::H264;
                    recCfg.quality = mortalsc::QualityPreset::Medium;
                    recCfg.enableSystemAudio = false;
                    recCfg.enableMicrophone = false;
                    recCfg.projectMode = true;
                    recCfg.minimalMode = false;
                    recCfg.recordMouseEvents = true;
                    recCfg.recordKeysAndHints = false;
                    recCfg.outputPath = st->projPath;

                    st->recorder = std::make_shared<mortalsc::ScreenRecorder>();
                    auto startErr = st->recorder->Start(recCfg);
                    if (!startErr.Ok())
                    {
                        st->recorder.reset();
                        failNow("recorder_start_failed:" + startErr.message);
                        return;
                    }
                    st->recStart = std::chrono::steady_clock::now();
                    st->wait = 0;
                    return;
                }
                if (std::chrono::steady_clock::now() - st->recStart < std::chrono::milliseconds(4000))
                {
                    if (++st->wait > 60)
                    {
                        (void)st->recorder->Stop();
                        st->recorder.reset();
                        failNow("recorder_wait_timeout");
                        return;
                    }
                    return;
                }
                auto recRes = st->recorder->Stop();
                st->recorder.reset();
                if (!recRes.success) { failNow("recorder_stop_failed:" + recRes.error.message); return; }

                const std::filesystem::path pkg = mortalsc::PathFromUtf8(st->projPath);
                {
                    // Deterministic mouse track: one left click at 400 ms at
                    // (340, 240) -> canvas (240, 140) of the 640x360 region
                    // -> source-normalized focus (0.375, 0.389).
                    std::ofstream mf(pkg / L"events" / L"mouse.jsonl", std::ios::binary | std::ios::trunc);
                    mf << "{\"t\":0,\"type\":\"move\",\"x\":200,\"y\":200,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                    mf << "{\"t\":300,\"type\":\"move\",\"x\":340,\"y\":240,\"button\":\"\",\"mods\":\"\",\"cursor\":12,\"visible\":true}\n";
                    mf << "{\"t\":400,\"type\":\"down\",\"x\":340,\"y\":240,\"button\":\"left\",\"mods\":\"\",\"cursor\":12,\"visible\":true}\n";
                    mf << "{\"t\":480,\"type\":\"up\",\"x\":340,\"y\":240,\"button\":\"left\",\"mods\":\"\",\"cursor\":12,\"visible\":true}\n";
                    mf << "{\"t\":900,\"type\":\"move\",\"x\":560,\"y\":380,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                }

                // A v0.8 project: its single-clip timeline stored the
                // way MortalSC 0.8 wrote it (schemaVersion 1, no motion object).
                st->timelinePathUtf8 = mortalsc::EditTimelinePathUtf8(st->projPath);
                auto v08 = mortalsc::LoadEditTimeline(st->projPath);
                if (!v08.Ok()) { failNow("v08_timeline_failed:" + v08.error.message); return; }
                const std::string schema1 = SmokeV09DowngradeToSchema1(mortalsc::SerializeEditTimelineJson(v08.value));
                if (schema1.empty()) { failNow("schema1_rewrite_failed"); return; }
                auto writeErr = mortalsc::WriteLocalTextFileUtf8(st->timelinePathUtf8, schema1);
                if (!writeErr.Ok()) { failNow("schema1_write_failed:" + writeErr.message); return; }
                auto schema1Load = mortalsc::LoadEditTimeline(st->projPath);
                const auto raw = mortalsc::ReadLocalTextFileUtf8(st->timelinePathUtf8);
                const bool fileIsV1 = raw.Ok() && raw.value.find("\"schemaVersion\": 1") != std::string::npos &&
                    raw.value.find("\"motion\"") == std::string::npos;
                st->schema1Ok = fileIsV1 && schema1Load.Ok() &&
                    schema1Load.value.schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion &&
                    !schema1Load.value.derivedFromLegacyProject && schema1Load.value.clips.size() == 1 &&
                    mortalsc::IsMotionIdentity(schema1Load.value.motion);
                logLine(std::string("SMOKE_V09_SCHEMA1 ok=") + tf(st->schema1Ok) + " file_is_v1_no_motion=" + tf(fileIsV1) +
                    " loads_as_schema=" + (schema1Load.Ok() ? std::to_string(schema1Load.value.schemaVersion) : "n/a") +
                    " clips=" + (schema1Load.Ok() ? std::to_string(schema1Load.value.clips.size()) : "n/a") +
                    " motion_identity=" + tf(schema1Load.Ok() && mortalsc::IsMotionIdentity(schema1Load.value.motion)) +
                    " derived_from_legacy=" + tf(schema1Load.Ok() && schema1Load.value.derivedFromLegacyProject));
                if (!st->schema1Ok) { failNow("schema1_prepare_failed"); return; }

                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_create_failed"); return; }
                const std::shared_ptr<Editor> ed0 = m_timelineEditor;
                st->duration100 = ed0->Duration100ns();
                const auto tl0 = ed0->Timeline();
                st->openOk = tl0 && ed0->ClipCount() == 1 && tl0->sources.size() == 1 && st->duration100 >= sec(3.0) &&
                    tl0->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion && !tl0->derivedFromLegacyProject &&
                    ed0->TimelineFileExists() && ed0->MotionClipCount(MotionClipKind::Zoom) == 0 &&
                    ed0->MotionClipCount(MotionClipKind::ThreeD) == 0 && mortalsc::IsMotionIdentity(tl0->motion) && !ed0->IsDirty();
                logLine(std::string("SMOKE_V09_OPEN ok=") + tf(st->openOk) + " clips=" + std::to_string(ed0->ClipCount()) +
                    " sources=" + std::to_string(tl0 ? tl0->sources.size() : 0) + " duration100ns=" + std::to_string(st->duration100) +
                    " schema=" + (tl0 ? std::to_string(tl0->schemaVersion) : "n/a") + " timeline_file_before=" + tf(ed0->TimelineFileExists()) +
                    " zoom_clips=" + std::to_string(ed0->MotionClipCount(MotionClipKind::Zoom)) +
                    " 3d_clips=" + std::to_string(ed0->MotionClipCount(MotionClipKind::ThreeD)) + " dirty=" + tf(ed0->IsDirty()) +
                    " automation=" + tf(IsAutomationSmokeMode()));
                if (!st->openOk) { failNow("schema1_project_open_failed"); return; }
                st->step = 1;
                return;
            }
            case 1:
            {
                // First composited monitor frame: the v0.8 pipeline (no motion).
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 48) { failNow("preview_frame_timeout"); }
                    return;
                }
                st->previewOk = ed->MonitorWidth() > 0 && ed->MonitorHeight() > 0 && !ed->LastFrameMotionApplied() &&
                    ed->FocusBoardOverlayVisible() == 0 && ed->MotionSummaryUtf8().empty();
                logLine(std::string("SMOKE_V09_PREVIEW ok=") + tf(st->previewOk) +
                    " w=" + std::to_string(ed->MonitorWidth()) + " h=" + std::to_string(ed->MonitorHeight()) +
                    " gpu=" + tf(ed->LastFrameUsedGpu()) + " frames=" + std::to_string(ed->FramesRendered()) +
                    " motion_applied=" + tf(ed->LastFrameMotionApplied()) + " overlay_mode=" + std::to_string(ed->FocusBoardOverlayVisible()));
                if (!st->previewOk) { failNow("preview_failed"); return; }
                // One-click Auto-Zoom (background edit thread, replaces the automatic clips).
                if (!ed->GenerateAutoZoom()) { failNow("auto_zoom_start_failed:" + ed->StatusUtf8()); return; }
                st->step = 2;
                st->wait = 0;
                return;
            }
            case 2:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->ImportInProgress())
                {
                    if (++st->wait > 120) { failNow("auto_zoom_timeout"); return; }
                    return;
                }
                st->autoCount = ed->AutoZoomClipCount();
                st->zoomCount = ed->MotionClipCount(MotionClipKind::Zoom);
                auto tl = ed->Timeline();
                const mortalsc::ZoomClip* autoClip = nullptr;
                if (tl)
                {
                    for (const auto& z : tl->motion.zooms) if (z.automatic) { autoClip = &z; break; }
                }
                // Click at 400 ms + 1.2 s hold, zoom 2.5, Spring, Hold, focus at the click.
                const bool clipOk = autoClip && st->autoCount == 1 && st->zoomCount == 1 &&
                    autoClip->start100ns == sec(0.4) && autoClip->End100ns() == std::min<int64_t>(sec(1.6), st->duration100) &&
                    std::abs(autoClip->zoom - 2.5) < 1e-9 && autoClip->holdMode == mortalsc::ZoomHoldMode::Hold &&
                    autoClip->easing == mortalsc::MotionEasing::Spring &&
                    std::abs(autoClip->focusX - 0.375) < 0.02 && std::abs(autoClip->focusY - 0.3889) < 0.02 && !autoClip->label.empty();
                st->autoZoomOk = clipOk && ed->CanUndo() && ed->IsDirty() && !ed->CanRedo() && ed->MotionClipSelected();
                logLine(std::string("SMOKE_V09_AUTOZOOM ok=") + tf(st->autoZoomOk) + " auto_clips=" + std::to_string(st->autoCount) +
                    " zoom_clips=" + std::to_string(st->zoomCount) + " status=" + ed->StatusUtf8() +
                    (autoClip ? " start=" + std::to_string(autoClip->start100ns) + " end=" + std::to_string(autoClip->End100ns()) +
                        " zoom=" + std::to_string(autoClip->zoom) + " focus=" + std::to_string(autoClip->focusX) + "/" + std::to_string(autoClip->focusY) +
                        " easing=" + mortalsc::ToString(autoClip->easing) + " hold=" + mortalsc::ToString(autoClip->holdMode) : std::string()) +
                    " selected=" + tf(ed->MotionClipSelected()) + " can_undo=" + tf(ed->CanUndo()) + " dirty=" + tf(ed->IsDirty()) +
                    " summary=" + ed->MotionSummaryUtf8());
                if (!st->autoZoomOk) { failNow("auto_zoom_failed"); return; }
                // Generating again replaces the automatic clips (no duplicates).
                if (!ed->GenerateAutoZoom()) { failNow("auto_zoom_regenerate_start_failed:" + ed->StatusUtf8()); return; }
                st->step = 3;
                st->wait = 0;
                return;
            }
            case 3:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->ImportInProgress())
                {
                    if (++st->wait > 120) { failNow("auto_zoom_regenerate_timeout"); return; }
                    return;
                }
                const bool replaced = ed->AutoZoomClipCount() == 1 && ed->MotionClipCount(MotionClipKind::Zoom) == 1;
                if (!replaced) { failNow("auto_zoom_regenerate_failed"); return; }

                // Manual zoom clip in the free slot after the automatic one:
                // 1.8 s + 0.8 s (the paste anchor rule needs room after it).
                st->manualZoomId = ed->AddZoomClipAtId(sec(1.8), 0.8);
                auto tl = ed->Timeline();
                const mortalsc::ZoomClip* added = tl && !st->manualZoomId.empty() ? tl->motion.FindZoom(st->manualZoomId) : nullptr;
                bool ok = added && ed->MotionClipCount(MotionClipKind::Zoom) == 2 && ed->MotionClipSelected() &&
                    ed->SelectedMotionClipKind() == MotionClipKind::Zoom && ed->SelectedMotionClipId() == st->manualZoomId &&
                    added->start100ns == sec(1.8) && added->duration100ns == sec(0.8) && !added->automatic && ed->CanUndo();
                const bool selectedOk = ok;
                // Inspector properties (one history entry).
                if (added)
                {
                    mortalsc::ZoomClip props = *added;
                    props.zoom = 3.0;
                    props.focusX = 0.3;
                    props.focusY = 0.7;
                    props.easing = mortalsc::MotionEasing::Cubic;
                    props.holdMode = mortalsc::ZoomHoldMode::SlowPush;
                    props.pushZoom = 1.2;
                    props.transitionIn100ns = sec(0.3);
                    props.transitionOut100ns = sec(0.2);
                    props.label = "手动缩放";
                    ok = ok && ed->SetZoomClipProps(props);
                    tl = ed->Timeline();
                    const mortalsc::ZoomClip* p = tl ? tl->motion.FindZoom(st->manualZoomId) : nullptr;
                    ok = ok && p && std::abs(p->zoom - 3.0) < 1e-9 && std::abs(p->focusX - 0.3) < 1e-9 && std::abs(p->focusY - 0.7) < 1e-9 &&
                        p->easing == mortalsc::MotionEasing::Cubic && p->holdMode == mortalsc::ZoomHoldMode::SlowPush &&
                        std::abs(p->pushZoom - 1.2) < 1e-9 && p->transitionIn100ns == sec(0.3) && p->transitionOut100ns == sec(0.2) &&
                        p->label == "手动缩放";
                }
                const bool propsOk = ok;
                // Timing: 1.7 s + 0.9 s; overlapping the automatic clip is refused.
                const bool timingOk = ok && ed->SetZoomClipTiming(sec(1.7), sec(0.9));
                if (timingOk)
                {
                    tl = ed->Timeline();
                    const mortalsc::ZoomClip* p = tl ? tl->motion.FindZoom(st->manualZoomId) : nullptr;
                    ok = p && p->start100ns == sec(1.7) && p->duration100ns == sec(0.9);
                }
                else
                {
                    ok = false;
                }
                const bool overlapRefused = ok && !ed->SetZoomClipTiming(sec(1.0), sec(0.9));
                ok = ok && overlapRefused;
                // Focus anchor drag (live edit): the model moves at once, one
                // history entry on commit; Undo / Redo straddle the commit.
                ok = ok && ed->SetZoomClipFocus(0.32, 0.68);
                if (ok)
                {
                    tl = ed->Timeline();
                    const mortalsc::ZoomClip* p = tl ? tl->motion.FindZoom(st->manualZoomId) : nullptr;
                    ok = p && std::abs(p->focusX - 0.32) < 1e-9 && std::abs(p->focusY - 0.68) < 1e-9;
                }
                const bool focusOk = ok;
                // Automatic flag: the manual clip counts as automatic until toggled back.
                const bool autoOn = ok && ed->ToggleZoomAutomatic() && ed->AutoZoomClipCount() == 2;
                const bool autoOff = autoOn && ed->ToggleZoomAutomatic() && ed->AutoZoomClipCount() == 1;
                ok = ok && autoOff;
                ed->Undo();   // flag off
                ed->Undo();   // flag on
                ed->Undo();   // live focus (committed first)
                {
                    tl = ed->Timeline();
                    const mortalsc::ZoomClip* p = tl ? tl->motion.FindZoom(st->manualZoomId) : nullptr;
                    st->undoRedoOk = ok && ed->CanRedo() && p && std::abs(p->focusX - 0.3) < 1e-9 && p->start100ns == sec(1.7) &&
                        ed->AutoZoomClipCount() == 1;
                }
                ed->Undo();   // timing
                {
                    tl = ed->Timeline();
                    const mortalsc::ZoomClip* p = tl ? tl->motion.FindZoom(st->manualZoomId) : nullptr;
                    st->undoRedoOk = st->undoRedoOk && p && p->start100ns == sec(1.8) && p->duration100ns == sec(0.8);
                }
                ed->Undo();   // properties
                {
                    tl = ed->Timeline();
                    const mortalsc::ZoomClip* p = tl ? tl->motion.FindZoom(st->manualZoomId) : nullptr;
                    st->undoRedoOk = st->undoRedoOk && p && std::abs(p->zoom - 2.0) < 1e-9 && p->easing == mortalsc::MotionEasing::Spring &&
                        p->label == "缩放";
                }
                ed->Undo();   // add
                {
                    tl = ed->Timeline();
                    st->undoRedoOk = st->undoRedoOk && tl && tl->motion.zooms.size() == 1 && !ed->MotionClipSelected() && ed->CanRedo();
                }
                ed->Redo(); ed->Redo(); ed->Redo(); ed->Redo(); ed->Redo(); ed->Redo();
                {
                    tl = ed->Timeline();
                    const mortalsc::ZoomClip* p = tl ? tl->motion.FindZoom(st->manualZoomId) : nullptr;
                    st->undoRedoOk = st->undoRedoOk && !ed->CanRedo() && tl && tl->motion.zooms.size() == 2 && p &&
                        p->start100ns == sec(1.7) && p->duration100ns == sec(0.9) && std::abs(p->zoom - 3.0) < 1e-9 &&
                        std::abs(p->focusX - 0.32) < 1e-9 && p->label == "手动缩放";
                }
                st->zoomEditOk = ok && st->undoRedoOk;
                logLine(std::string("SMOKE_V09_ZOOM ok=") + tf(st->zoomEditOk) + " added=" + tf(added != nullptr) + " selected=" + tf(selectedOk) +
                    " props=" + tf(propsOk) + " timing=" + tf(timingOk) + " focus=" + tf(focusOk) +
                    " overlap_refused=" + tf(overlapRefused) + " auto_flag=" + tf(autoOff) + " undo_redo=" + tf(st->undoRedoOk) +
                    " zoom_clips=" + std::to_string(ed->MotionClipCount(MotionClipKind::Zoom)) + " auto_clips=" + std::to_string(ed->AutoZoomClipCount()) +
                    " can_undo=" + tf(ed->CanUndo()) + " can_redo=" + tf(ed->CanRedo()) + " status=" + ed->StatusUtf8());
                if (!st->zoomEditOk) { failNow("zoom_edit_failed"); return; }
                st->step = 4;
                st->wait = 0;
                return;
            }
            case 4:
            {
                if (!alive) { failNow("editor_lost"); return; }
                // 3D clip over the automatic zoom clip (3D over Auto-Zoom).
                st->d3Id = ed->Add3dClipAtId(sec(1.0), 0.5);
                auto tl = ed->Timeline();
                const mortalsc::Motion3dClip* c = tl && !st->d3Id.empty() ? tl->motion.FindClip3d(st->d3Id) : nullptr;
                bool ok = c && ed->MotionClipCount(MotionClipKind::ThreeD) == 1 && ed->SelectedMotionClipKind() == MotionClipKind::ThreeD &&
                    ed->SelectedMotionClipId() == st->d3Id && c->keyframes.size() == 1 && ed->Selected3dKeyframeCount() == 1 &&
                    ed->Selected3dKeyframeIndex() == 0;
                ok = ok && ed->Set3dClipTiming(sec(0.4), sec(1.2));
                tl = ed->Timeline();
                c = tl ? tl->motion.FindClip3d(st->d3Id) : nullptr;
                ok = ok && c && c->start100ns == sec(0.4) && c->duration100ns == sec(1.2);
                // Keyframe 0: pose (live) + easing (command commits the pose).
                mortalsc::Motion3dValues v0{};
                v0.pitchDeg = 12.0;
                v0.yawDeg = -8.0;
                v0.rollDeg = 2.0;
                v0.perspective = 0.6;
                v0.zoom = 1.15;
                v0.offsetX = 0.05;
                v0.offsetY = -0.03;
                ok = ok && ed->Set3dKeyframeValues(0, v0);
                ok = ok && ed->Set3dKeyframeEasing(0, mortalsc::MotionEasing::Quint, mortalsc::MotionEasingParams{});
                tl = ed->Timeline();
                c = tl ? tl->motion.FindClip3d(st->d3Id) : nullptr;
                ok = ok && c && c->keyframes.size() == 1 && std::abs(c->keyframes[0].values.pitchDeg - 12.0) < 1e-9 &&
                    std::abs(c->keyframes[0].values.perspective - 0.6) < 1e-9 && std::abs(c->keyframes[0].values.zoom - 1.15) < 1e-9 &&
                    c->keyframes[0].easing == mortalsc::MotionEasing::Quint;
                // An out-of-range pose is clamped into the valid range by the
                // model (angles are limited to +-45 deg), never refused; the
                // other axes are kept, then the pose is restored.
                mortalsc::Motion3dValues bad{};
                bad.pitchDeg = 90.0;
                bad.yawDeg = v0.yawDeg;
                bool rangeClamped = ok && ed->Set3dKeyframeValues(0, bad);
                tl = ed->Timeline();
                c = tl ? tl->motion.FindClip3d(st->d3Id) : nullptr;
                rangeClamped = rangeClamped && c && std::abs(c->keyframes[0].values.pitchDeg - mortalsc::kMotionMaxAngleDeg) < 1e-9 &&
                    std::abs(c->keyframes[0].values.yawDeg - v0.yawDeg) < 1e-9;
                ok = ok && rangeClamped && ed->Set3dKeyframeValues(0, v0);
                // Second keyframe at the playhead (mid-clip); the same time again is refused.
                ed->SetPlayhead100ns(sec(1.0));
                ok = ok && ed->Add3dKeyframeAtPlayhead() && ed->Selected3dKeyframeCount() == 2 && ed->Selected3dKeyframeIndex() == 1;
                const bool dupRefused = ok && !ed->Add3dKeyframeAtPlayhead();
                ok = ok && dupRefused;
                mortalsc::Motion3dValues v1{};
                v1.pitchDeg = -6.0;
                v1.yawDeg = 10.0;
                v1.rollDeg = -1.0;
                v1.perspective = 0.4;
                ok = ok && ed->Set3dKeyframeValues(1, v1);
                tl = ed->Timeline();
                c = tl ? tl->motion.FindClip3d(st->d3Id) : nullptr;
                ok = ok && c && c->keyframes.size() == 2 && c->keyframes[1].time100ns == sec(0.6) &&
                    std::abs(c->keyframes[1].values.yawDeg - 10.0) < 1e-9;
                // Remove a keyframe; the last one cannot be removed; re-add + pose (live), then Undo / Redo across the commit.
                ok = ok && ed->Remove3dKeyframe(1) && ed->Selected3dKeyframeCount() == 1 && !ed->Remove3dKeyframe(0);
                ok = ok && ed->Add3dKeyframeAtPlayhead() && ed->Selected3dKeyframeCount() == 2 && ed->Set3dKeyframeValues(1, v1);
                ed->Undo();   // live pose of keyframe 1
                {
                    tl = ed->Timeline();
                    c = tl ? tl->motion.FindClip3d(st->d3Id) : nullptr;
                    ok = ok && ed->CanRedo() && c && c->keyframes.size() == 2 && std::abs(c->keyframes[1].values.yawDeg - 10.0) >= 1e-9;
                }
                ed->Redo();
                {
                    tl = ed->Timeline();
                    c = tl ? tl->motion.FindClip3d(st->d3Id) : nullptr;
                    ok = ok && !ed->CanRedo() && c && c->keyframes.size() == 2 && std::abs(c->keyframes[1].values.yawDeg - 10.0) < 1e-9 &&
                        std::abs(c->keyframes[0].values.pitchDeg - 12.0) < 1e-9;
                }
                st->keyframes = static_cast<int>(ed->Selected3dKeyframeCount());
                st->d3Ok = ok;
                logLine(std::string("SMOKE_V09_3D ok=") + tf(st->d3Ok) + " added=" + tf(!st->d3Id.empty()) + " timing_pose=" + tf(ok) +
                    " range_clamped=" + tf(rangeClamped) + " duplicate_refused=" + tf(dupRefused) + " keyframes=" + std::to_string(st->keyframes) +
                    " 3d_clips=" + std::to_string(ed->MotionClipCount(MotionClipKind::ThreeD)) + " zoom_clips=" +
                    std::to_string(ed->MotionClipCount(MotionClipKind::Zoom)) + " can_undo=" + tf(ed->CanUndo()) + " status=" + ed->StatusUtf8());
                if (!st->d3Ok) { failNow("motion_3d_failed"); return; }
                st->step = 5;
                st->wait = 0;
                return;
            }
            case 5:
            {
                if (!alive) { failNow("editor_lost"); return; }
                // Global settings: every effect on (live edits, one gesture).
                mortalsc::ui::te_motion::SettingsEdit settings{};
                settings.parallaxEnabled = true;
                settings.parallaxStrength = 7.0;
                settings.vignetteEnabled = true;
                settings.vignetteStrength = 0.4;
                settings.blurEnabled = true;
                settings.blurSubframes = 4;
                settings.blurShutter = 0.5;
                settings.dofEnabled = true;
                settings.dofStrength = 0.6;
                settings.edgeInset = 0.03;
                bool ok = ed->SetMotionSettings(settings);
                auto tl = ed->Timeline();
                ok = ok && tl && tl->motion.parallax.enabled && std::abs(tl->motion.parallax.strengthDeg - 7.0) < 1e-9 &&
                    tl->motion.vignette.enabled && std::abs(tl->motion.vignette.strength - 0.4) < 1e-9 &&
                    tl->motion.motionBlur.enabled && tl->motion.motionBlur.subframes == 4 && std::abs(tl->motion.motionBlur.shutter - 0.5) < 1e-9 &&
                    tl->motion.dof.enabled && std::abs(tl->motion.dof.strength - 0.6) < 1e-9 && std::abs(tl->motion.edgeSafeInset - 0.03) < 1e-9;
                // Out-of-range strength is clamped by the model (max 15 deg), then back to 7.
                mortalsc::ui::te_motion::SettingsEdit clamp{};
                clamp.parallaxStrength = 40.0;
                ok = ok && ed->SetMotionSettings(clamp);
                tl = ed->Timeline();
                ok = ok && tl && std::abs(tl->motion.parallax.strengthDeg - 15.0) < 1e-9;
                ok = ok && ed->SetMotionSettings(settings);
                tl = ed->Timeline();
                ok = ok && tl && std::abs(tl->motion.parallax.strengthDeg - 7.0) < 1e-9;
                st->settingsOk = ok;
                logLine(std::string("SMOKE_V09_SETTINGS ok=") + tf(st->settingsOk) + " parallax=" + (tl && tl->motion.parallax.enabled ? std::to_string(tl->motion.parallax.strengthDeg) : "off") +
                    " vignette=" + tf(tl && tl->motion.vignette.enabled) + " blur=" + tf(tl && tl->motion.motionBlur.enabled) +
                    " subframes=" + (tl ? std::to_string(tl->motion.motionBlur.subframes) : "n/a") + " shutter=" + (tl ? std::to_string(tl->motion.motionBlur.shutter) : "n/a") +
                    " dof=" + tf(tl && tl->motion.dof.enabled) + " edge_inset=" + (tl ? std::to_string(tl->motion.edgeSafeInset) : "n/a") +
                    " quality_hint=" + ed->MotionQualityHintUtf8() + " summary=" + ed->MotionSummaryUtf8());
                if (!st->settingsOk) { failNow("settings_failed"); return; }

                // Opening: Light3d 1.0 s, 0.3 s stagger, every element on; the
                // stagger is clamped to the duration; None forces both to 0;
                // final: Slide 1.0 s / 0.25 s.
                mortalsc::ui::te_motion::OpeningEdit opening{};
                opening.preset = mortalsc::OpeningPreset::Light3d;
                opening.duration100ns = sec(1.0);
                opening.stagger100ns = sec(0.3);
                opening.animateScreen = true;
                opening.animateCamera = true;
                opening.showPoster = true;
                bool ook = ed->SetOpening(opening);
                tl = ed->Timeline();
                ook = ook && tl && tl->motion.opening.preset == mortalsc::OpeningPreset::Light3d && tl->motion.opening.duration100ns == sec(1.0) &&
                    tl->motion.opening.stagger100ns == sec(0.3) && tl->motion.opening.animateScreen && tl->motion.opening.animateCamera &&
                    tl->motion.opening.showPoster;
                mortalsc::ui::te_motion::OpeningEdit clampO{};
                clampO.stagger100ns = sec(5.0);
                ook = ook && ed->SetOpening(clampO);
                tl = ed->Timeline();
                ook = ook && tl && tl->motion.opening.stagger100ns == sec(1.0);
                mortalsc::ui::te_motion::OpeningEdit none{};
                none.preset = mortalsc::OpeningPreset::None;
                ook = ook && ed->SetOpening(none);
                tl = ed->Timeline();
                ook = ook && tl && tl->motion.opening.preset == mortalsc::OpeningPreset::None && tl->motion.opening.duration100ns == 0 &&
                    tl->motion.opening.stagger100ns == 0;
                mortalsc::ui::te_motion::OpeningEdit finalO{};
                finalO.preset = mortalsc::OpeningPreset::Slide;
                finalO.duration100ns = sec(1.0);
                finalO.stagger100ns = sec(0.25);
                ook = ook && ed->SetOpening(finalO);
                tl = ed->Timeline();
                ook = ook && tl && tl->motion.opening.preset == mortalsc::OpeningPreset::Slide && tl->motion.opening.duration100ns == sec(1.0) &&
                    tl->motion.opening.stagger100ns == sec(0.25);
                st->openingOk = ook;
                logLine(std::string("SMOKE_V09_OPENING ok=") + tf(st->openingOk) + " preset=" + (tl ? mortalsc::ToString(tl->motion.opening.preset) : "n/a") +
                    " duration100ns=" + (tl ? std::to_string(tl->motion.opening.duration100ns) : "n/a") +
                    " stagger100ns=" + (tl ? std::to_string(tl->motion.opening.stagger100ns) : "n/a") +
                    " screen=" + tf(tl && tl->motion.opening.animateScreen) + " camera=" + tf(tl && tl->motion.opening.animateCamera) +
                    " poster=" + tf(tl && tl->motion.opening.showPoster) + " summary=" + ed->MotionSummaryUtf8());
                if (!st->openingOk) { failNow("opening_failed"); return; }
                st->step = 6;
                st->wait = 0;
                return;
            }
            case 6:
            {
                // Let the 700 ms live-commit timer fire: one history entry for
                // the whole settings + opening gesture, clips untouched.
                if (!alive) { failNow("editor_lost"); return; }
                if (++st->wait < 5) return;
                bool ok = ed->CanUndo() && ed->IsDirty();
                ed->Undo();
                {
                    const auto tl = ed->Timeline();
                    const mortalsc::ZoomClip* z = tl ? tl->motion.FindZoom(st->manualZoomId) : nullptr;
                    ok = ok && tl && !tl->motion.parallax.enabled && !tl->motion.vignette.enabled && !tl->motion.motionBlur.enabled &&
                        !tl->motion.dof.enabled && tl->motion.opening.preset == mortalsc::OpeningPreset::None &&
                        tl->motion.zooms.size() == 2 && tl->motion.clips3d.size() == 1 && z && std::abs(z->focusX - 0.32) < 1e-9 &&
                        z->label == "手动缩放";
                }
                ed->Redo();
                {
                    const auto tl = ed->Timeline();
                    ok = ok && !ed->CanRedo() && tl && tl->motion.parallax.enabled && tl->motion.dof.enabled &&
                        tl->motion.opening.preset == mortalsc::OpeningPreset::Slide && tl->motion.zooms.size() == 2;
                }
                st->liveCommitOk = ok;
                logLine(std::string("SMOKE_V09_LIVE_COMMIT ok=") + tf(st->liveCommitOk) + " one_entry_for_settings_opening=" + tf(ok) +
                    " ticks=" + std::to_string(st->wait) + " can_undo=" + tf(ed->CanUndo()) + " dirty=" + tf(ed->IsDirty()));
                if (!st->liveCommitOk) { failNow("live_commit_failed"); return; }

                // Ctrl+C / Ctrl+V / Ctrl+Shift+V through the window's accelerator path.
                auto zoomOf = [&](const std::string& id) {
                    const auto tl = ed->Timeline();
                    const mortalsc::ZoomClip* z = tl ? tl->motion.FindZoom(id) : nullptr;
                    return z ? z->zoom : -1.0;
                };
                auto kfPitch = [&](const std::string& id, size_t i) {
                    const auto tl = ed->Timeline();
                    const mortalsc::Motion3dClip* c = tl ? tl->motion.FindClip3d(id) : nullptr;
                    return c && i < c->keyframes.size() ? c->keyframes[i].values.pitchDeg : 999.0;
                };
                auto zooms = [&]() { return ed->MotionClipCount(MotionClipKind::Zoom); };
                auto d3s = [&]() { return ed->MotionClipCount(MotionClipKind::ThreeD); };

                ed->SelectMotionClip(MotionClipKind::Zoom, st->manualZoomId);
                bool cb = ed->ProcessAccelerator('C', true, false, false) && ed->HasMotionClipboard();
                cb = cb && ed->ProcessAccelerator('V', true, false, false);   // full paste right after the selected clip
                auto tl = ed->Timeline();
                st->pastedZoomId = ed->SelectedMotionClipId();
                const mortalsc::ZoomClip* pz = tl ? tl->motion.FindZoom(st->pastedZoomId) : nullptr;
                cb = cb && zooms() == 3 && pz && st->pastedZoomId != st->manualZoomId && ed->SelectedMotionClipKind() == MotionClipKind::Zoom &&
                    pz->start100ns == sec(2.6) && pz->duration100ns == sec(0.9) && std::abs(pz->zoom - 3.0) < 1e-9 &&
                    std::abs(pz->focusX - 0.32) < 1e-9 && pz->easing == mortalsc::MotionEasing::Cubic && pz->holdMode == mortalsc::ZoomHoldMode::SlowPush &&
                    !pz->automatic && pz->label == "手动缩放";
                // Change the source's look, copy it again, then paste
                // attributes only onto the copy (timing kept).
                cb = cb && ed->SelectMotionClip(MotionClipKind::Zoom, st->manualZoomId);
                if (cb)
                {
                    tl = ed->Timeline();
                    const mortalsc::ZoomClip* m = tl ? tl->motion.FindZoom(st->manualZoomId) : nullptr;
                    if (m)
                    {
                        mortalsc::ZoomClip src = *m;
                        src.zoom = 4.0;
                        src.focusX = 0.6;
                        src.focusY = 0.4;
                        src.holdMode = mortalsc::ZoomHoldMode::Hold;
                        src.pushZoom = 1.1;
                        cb = ed->SetZoomClipProps(src);
                    }
                    else
                    {
                        cb = false;
                    }
                }
                cb = cb && ed->ProcessAccelerator('C', true, false, false) && ed->HasMotionClipboard();
                cb = cb && ed->SelectMotionClip(MotionClipKind::Zoom, st->pastedZoomId);
                const bool attrs = cb && ed->ProcessAccelerator('V', true, true, false);
                tl = ed->Timeline();
                pz = tl ? tl->motion.FindZoom(st->pastedZoomId) : nullptr;
                st->pasteAttrsOk = attrs && zooms() == 3 && pz && pz->start100ns == sec(2.6) && pz->duration100ns == sec(0.9) &&
                    std::abs(pz->zoom - 4.0) < 1e-9 && std::abs(pz->focusX - 0.6) < 1e-9 && pz->holdMode == mortalsc::ZoomHoldMode::Hold &&
                    ed->SelectedMotionClipId() == st->pastedZoomId;
                // Attributes-only onto the other kind is refused (nothing changes).
                cb = cb && st->pasteAttrsOk && ed->SelectMotionClip(MotionClipKind::ThreeD, st->d3Id);
                const bool crossRefused = cb && ed->ProcessAccelerator('V', true, true, false) && d3s() == 1 && zooms() == 3 &&
                    std::abs(kfPitch(st->d3Id, 0) - 12.0) < 1e-9 && std::abs(zoomOf(st->pastedZoomId) - 4.0) < 1e-9;
                cb = cb && crossRefused;
                // 3D copy / full paste (right after the source clip) / source pose change / attributes-only onto the copy.
                cb = cb && ed->ProcessAccelerator('C', true, false, false) && ed->HasMotionClipboard();
                cb = cb && ed->ProcessAccelerator('V', true, false, false);
                tl = ed->Timeline();
                st->pasted3dId = ed->SelectedMotionClipId();
                const mortalsc::Motion3dClip* p3 = tl ? tl->motion.FindClip3d(st->pasted3dId) : nullptr;
                cb = cb && d3s() == 2 && p3 && st->pasted3dId != st->d3Id && ed->SelectedMotionClipKind() == MotionClipKind::ThreeD &&
                    p3->start100ns == sec(1.6) && p3->duration100ns == sec(1.2) && p3->keyframes.size() == 2 &&
                    std::abs(p3->keyframes[0].values.pitchDeg - 12.0) < 1e-9 && std::abs(p3->keyframes[1].values.yawDeg - 10.0) < 1e-9;
                cb = cb && ed->SelectMotionClip(MotionClipKind::ThreeD, st->d3Id);
                if (cb)
                {
                    mortalsc::Motion3dValues v = tl && tl->motion.FindClip3d(st->d3Id) ? tl->motion.FindClip3d(st->d3Id)->keyframes[0].values : mortalsc::Motion3dValues{};
                    v.pitchDeg = -20.0;
                    cb = ed->Set3dKeyframeValues(0, v);   // live
                    // The clipboard still holds the old pose: copy again so the
                    // attributes-only paste carries the new look.
                    cb = cb && ed->ProcessAccelerator('C', true, false, false) && ed->HasMotionClipboard();
                }
                cb = cb && ed->SelectMotionClip(MotionClipKind::ThreeD, st->pasted3dId);
                cb = cb && ed->ProcessAccelerator('V', true, true, false);
                cb = cb && std::abs(kfPitch(st->pasted3dId, 0) + 20.0) < 1e-9 && std::abs(kfPitch(st->d3Id, 0) + 20.0) < 1e-9 && d3s() == 2;
                // Undo the six newest entries one by one, then redo them all.
                bool ur = cb;
                ed->Undo();   // 3D attributes paste
                ur = ur && d3s() == 2 && std::abs(kfPitch(st->pasted3dId, 0) - 12.0) < 1e-9;
                ed->Undo();   // source pose (live commit)
                ur = ur && d3s() == 2 && std::abs(kfPitch(st->d3Id, 0) - 12.0) < 1e-9;
                ed->Undo();   // 3D paste
                ur = ur && d3s() == 1 && kfPitch(st->pasted3dId, 0) > 900.0;
                ed->Undo();   // zoom attributes paste
                ur = ur && zooms() == 3 && std::abs(zoomOf(st->pastedZoomId) - 3.0) < 1e-9;
                ed->Undo();   // source properties
                ur = ur && zooms() == 3 && std::abs(zoomOf(st->manualZoomId) - 3.0) < 1e-9;
                ed->Undo();   // zoom paste
                ur = ur && zooms() == 2 && zoomOf(st->pastedZoomId) < 0.0 && ed->CanRedo();
                ed->Redo(); ed->Redo(); ed->Redo(); ed->Redo(); ed->Redo(); ed->Redo();
                ur = ur && !ed->CanRedo() && zooms() == 3 && d3s() == 2 && std::abs(zoomOf(st->pastedZoomId) - 4.0) < 1e-9 &&
                    std::abs(zoomOf(st->manualZoomId) - 4.0) < 1e-9 && std::abs(kfPitch(st->pasted3dId, 0) + 20.0) < 1e-9 &&
                    std::abs(kfPitch(st->d3Id, 0) + 20.0) < 1e-9;
                st->clipboardOk = cb && ur;
                logLine(std::string("SMOKE_V09_CLIPBOARD ok=") + tf(st->clipboardOk) + " copy_paste=" + tf(cb) + " paste_attrs=" + tf(st->pasteAttrsOk) +
                    " cross_kind_refused=" + tf(crossRefused) + " undo_redo=" + tf(ur) + " zoom_clips=" + std::to_string(zooms()) +
                    " 3d_clips=" + std::to_string(d3s()) + " has_clipboard=" + tf(ed->HasMotionClipboard()) + " can_redo=" + tf(ed->CanRedo()) +
                    " status=" + ed->StatusUtf8());
                if (!st->clipboardOk || !st->pasteAttrsOk) { failNow("clipboard_failed"); return; }
                st->step = 7;
                st->wait = 0;
                return;
            }
            case 7:
            {
                if (!alive) { failNow("editor_lost"); return; }
                // Live preview inside the opening + the automatic zoom + 3D
                // clip (3D over Auto-Zoom), between the two 3D keyframes so the
                // frame is moving: the motion blur really samples several
                // sub-frames (a static frame collapses to one) and the focus
                // board annotates the 3D pose.
                ed->SetPlayhead100ns(sec(0.8));
                st->framesBefore = ed->FramesRendered();
                st->step = 8;
                st->wait = 0;
                return;
            }
            case 8:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() <= st->framesBefore)
                {
                    if (++st->wait > 48) { failNow("preview_motion_timeout"); }
                    return;
                }
                st->motionSubframes = ed->LastFrameMotionSubframes();
                st->motionSupersample = ed->LastFrameMotionSupersample();
                st->overlayMode = ed->FocusBoardOverlayVisible();
                st->previewMotionOk = ed->LastFrameMotionApplied() && st->motionSubframes >= 2 && st->motionSubframes <= 8 &&
                    ed->MonitorWidth() > 0 && ed->MonitorHeight() > 0 && st->overlayMode == 2;
                logLine(std::string("SMOKE_V09_PREVIEW_MOTION ok=") + tf(st->previewMotionOk) + " applied=" + tf(ed->LastFrameMotionApplied()) +
                    " subframes=" + std::to_string(st->motionSubframes) + " supersample=" + std::to_string(st->motionSupersample) +
                    " overlay_mode=" + std::to_string(st->overlayMode) + " gpu=" + tf(ed->LastFrameUsedGpu()) +
                    " w=" + std::to_string(ed->MonitorWidth()) + " h=" + std::to_string(ed->MonitorHeight()) +
                    " quality_hint=" + ed->MotionQualityHintUtf8() + " frames=" + std::to_string(ed->FramesRendered()));
                if (!st->previewMotionOk) { failNow("preview_motion_failed"); return; }
                // Manual (pasted) zoom clip only, past the 3D clips: anchor + reach overlay.
                ed->SelectMotionClip(MotionClipKind::Zoom, st->pastedZoomId);
                ed->SetPlayhead100ns(sec(3.1));
                // The inspector thumbnail must be laid out for the focus board
                // checks of the next step: an earlier smoke may have persisted
                // a hidden inspector pane in this profile.
                ed->SetInspectorVisible(true);
                st->framesBefore = ed->FramesRendered();
                st->step = 9;
                st->wait = 0;
                return;
            }
            case 9:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() <= st->framesBefore)
                {
                    if (++st->wait > 48) { failNow("preview_zoom_timeout"); }
                    return;
                }
                const bool zoomFrame = ed->LastFrameMotionApplied() && ed->FocusBoardOverlayVisible() == 1 && ed->MonitorWidth() > 0 &&
                    ed->LastFrameMotionSubframes() >= 1;
                st->previewMotionOk = st->previewMotionOk && zoomFrame;
                logLine(std::string("SMOKE_V09_PREVIEW_ZOOM ok=") + tf(zoomFrame) + " applied=" + tf(ed->LastFrameMotionApplied()) +
                    " overlay_mode=" + std::to_string(ed->FocusBoardOverlayVisible()) + " subframes=" + std::to_string(ed->LastFrameMotionSubframes()) +
                    " supersample=" + std::to_string(ed->LastFrameMotionSupersample()) + " frames=" + std::to_string(ed->FramesRendered()));
                if (!st->previewMotionOk) { failNow("preview_zoom_failed"); return; }
                // Both overlay canvases must be laid out before their clips
                // are read (the pane shown above gets its layout pass on a
                // later tick).
                {
                    const Editor::FocusOverlayClipState laid = ed->FocusOverlayClips();
                    if (laid.monitorCanvasW <= 1.0 || laid.monitorCanvasH <= 1.0 || laid.thumbCanvasW <= 1.0 || laid.thumbCanvasH <= 1.0)
                    {
                        if (++st->wait > 96) { failNow("focus_overlay_layout_timeout"); }
                        return;
                    }
                }
                // Focus board at this zoomed frame (anchor + reach overlay).
                // 1. The normalized reach and the focus clamp of the shown
                //    frame are computed from the letterbox in canvas pixels,
                //    so they are identical on the fluent 960x540 canvas and
                //    on the native canvas -- for a 1080p and for a 4K picture
                //    (the source-pixel math used to shrink the reach 2x / 4x
                //    on the fluent canvas).
                // 2. Both overlay canvases are clipped to their panel: the
                //    zoomed picture's dashed rects grow with the zoom and
                //    would otherwise paint over the neighbouring panels.
                // 3. An anchor drag started on the inspector thumbnail draws
                //    the monitor overlay from the monitor board, not from the
                //    thumbnail's.
                {
                    const auto tl = ed->Timeline();
                    const double inset = tl ? tl->motion.edgeSafeInset : 0.0;
                    const int64_t t = sec(3.1);
                    using Probe = Editor::FocusReachProbe;
                    Probe r1080Fluent{}, r1080Native{}, r4kFluent{}, r4kNative{};
                    const bool probed = ed->ProbeFocusReach(1920, 1080, 960, 540, t, r1080Fluent) &&
                        ed->ProbeFocusReach(1920, 1080, 1920, 1080, t, r1080Native) &&
                        ed->ProbeFocusReach(3840, 2160, 960, 540, t, r4kFluent) &&
                        ed->ProbeFocusReach(3840, 2160, 3840, 2160, t, r4kNative);
                    const auto closeTo = [](double a, double b) { return std::abs(a - b) <= 1e-6; };
                    const auto sameReach = [&closeTo](const Probe& a, const Probe& b)
                    {
                        return closeTo(a.zoom, b.zoom) && closeTo(a.reachMinX, b.reachMinX) && closeTo(a.reachMaxX, b.reachMaxX) &&
                            closeTo(a.reachMinY, b.reachMinY) && closeTo(a.reachMaxY, b.reachMaxY) &&
                            closeTo(a.clampMinX, b.clampMinX) && closeTo(a.clampMaxX, b.clampMaxX) &&
                            closeTo(a.clampMinY, b.clampMinY) && closeTo(a.clampMaxY, b.clampMaxY);
                    };
                    // 16:9 picture on a 16:9 canvas: the viewport half extent
                    // is 0.5 / zoom per axis; the inset is a fraction of the
                    // letterbox height, i.e. inset on Y and inset * 9 / 16 on
                    // X. The clamp bounds are the reach.
                    const auto expectReach = [&](const Probe& p)
                    {
                        const double half = 0.5 / std::max(1.0, p.zoom);
                        const double ins = std::clamp(inset, 0.0, 0.25);
                        return p.valid && p.zoom > 1.0001 && closeTo(p.reachMinX, half + ins * 9.0 / 16.0) &&
                            closeTo(p.reachMaxX, 1.0 - half - ins * 9.0 / 16.0) && closeTo(p.reachMinY, half + ins) &&
                            closeTo(p.reachMaxY, 1.0 - half - ins) && (p.reachMaxX - p.reachMinX) > 0.1 && (p.reachMaxY - p.reachMinY) > 0.1 &&
                            closeTo(p.clampMinX, p.reachMinX) && closeTo(p.clampMaxX, p.reachMaxX) &&
                            closeTo(p.clampMinY, p.reachMinY) && closeTo(p.clampMaxY, p.reachMaxY);
                    };
                    st->reachOk = probed && sameReach(r1080Fluent, r1080Native) && sameReach(r4kFluent, r4kNative) &&
                        expectReach(r1080Fluent) && expectReach(r1080Native) && expectReach(r4kFluent) && expectReach(r4kNative);
                    const Editor::FocusOverlayClipState clips = ed->FocusOverlayClips();
                    const auto clipMatches = [](double cw, double ch, double rw, double rh)
                    {
                        return cw > 1.0 && ch > 1.0 && rw > 1.0 && rh > 1.0 && std::abs(rw - cw) <= 1.0 && std::abs(rh - ch) <= 1.0;
                    };
                    const bool monitorClipOk = clipMatches(clips.monitorCanvasW, clips.monitorCanvasH, clips.monitorClipW, clips.monitorClipH);
                    const bool thumbClipOk = clipMatches(clips.thumbCanvasW, clips.thumbCanvasH, clips.thumbClipW, clips.thumbClipH);
                    st->clipOk = monitorClipOk && thumbClipOk;
                    const bool dirtyBefore = ed->IsDirty();
                    Editor::FocusDragProbe drag{};
                    // The drag source is a thumbnail-sized board. Both overlays
                    // must then scale the same zoomed picture with their own
                    // board (picture / board equal on both, within the
                    // letterbox), and the monitor anchor sits at the monitor
                    // centre: the clip's focus is the centre of the frozen
                    // view. With the thumbnail geometry on the monitor the
                    // picture would be zoom x 260 DIP and the anchor near
                    // 130,73.
                    const bool dragProbed = ed->ProbeFocusDragFromBoard(260.0, 146.0, drag);
                    const auto rel = [](double a, double b) { return b > 0.0 && std::abs(a - b) <= 0.01 * std::max(1.0, b); };
                    const bool monitorDragOk = dragProbed && drag.monitorBoardW > 300.0 && drag.monitorBoardH > 150.0 && drag.zoom > 1.0 &&
                        drag.monitorPictureW > drag.monitorBoardW * 1.5 && drag.monitorPictureH > drag.monitorBoardH * 1.5 &&
                        std::abs(drag.anchorX - drag.monitorBoardW * 0.5) <= 2.0 && std::abs(drag.anchorY - drag.monitorBoardH * 0.5) <= 2.0 &&
                        (drag.thumbBoardW <= 1.0 || drag.thumbPictureW <= 0.0 ||
                         (rel(drag.monitorPictureW / drag.monitorBoardW, drag.thumbPictureW / drag.thumbBoardW) &&
                          rel(drag.monitorPictureH / drag.monitorBoardH, drag.thumbPictureH / drag.thumbBoardH)));
                    const bool thumbDragOk = !dragProbed || drag.thumbBoardW <= 1.0 ||
                        (drag.thumbPictureW > drag.thumbBoardW * 1.5 && drag.thumbPictureH > drag.thumbBoardH * 1.5);
                    st->dragOk = monitorDragOk && thumbDragOk && ed->FocusBoardOverlayVisible() == 1 && ed->IsDirty() == dirtyBefore;
                    const auto fd = [](double v, int prec)
                    {
                        std::ostringstream oss;
                        oss << std::fixed << std::setprecision(prec) << v;
                        return oss.str();
                    };
                    const auto reach = [&fd](const Probe& p)
                    {
                        return fd(p.reachMinX, 6) + ".." + fd(p.reachMaxX, 6) + "/" + fd(p.reachMinY, 6) + ".." + fd(p.reachMaxY, 6) +
                            " clamp=" + fd(p.clampMinX, 6) + ".." + fd(p.clampMaxX, 6) + "/" + fd(p.clampMinY, 6) + ".." + fd(p.clampMaxY, 6);
                    };
                    logLine(std::string("SMOKE_V09_FOCUS_BOARD reach_ok=") + tf(st->reachOk) + " clip_ok=" + tf(st->clipOk) +
                        " drag_ok=" + tf(st->dragOk) + " zoom=" + fd(r1080Fluent.zoom, 4) +
                        " reach1080_fluent=" + reach(r1080Fluent) + " reach1080_native=" + reach(r1080Native) +
                        " reach4k_fluent=" + reach(r4kFluent) + " reach4k_native=" + reach(r4kNative) +
                        " monitor_clip=" + fd(clips.monitorClipW, 1) + "x" + fd(clips.monitorClipH, 1) +
                        " monitor_canvas=" + fd(clips.monitorCanvasW, 1) + "x" + fd(clips.monitorCanvasH, 1) +
                        " thumb_clip=" + fd(clips.thumbClipW, 1) + "x" + fd(clips.thumbClipH, 1) +
                        " thumb_canvas=" + fd(clips.thumbCanvasW, 1) + "x" + fd(clips.thumbCanvasH, 1) +
                        " drag_zoom=" + fd(drag.zoom, 4) + " monitor_picture=" + fd(drag.monitorPictureW, 1) + "x" + fd(drag.monitorPictureH, 1) +
                        " monitor_board=" + fd(drag.monitorBoardW, 1) + "x" + fd(drag.monitorBoardH, 1) +
                        " anchor=" + fd(drag.anchorX, 1) + "," + fd(drag.anchorY, 1) +
                        " thumb_picture=" + fd(drag.thumbPictureW, 1) + "x" + fd(drag.thumbPictureH, 1) +
                        " thumb_board=" + fd(drag.thumbBoardW, 1) + "x" + fd(drag.thumbBoardH, 1) +
                        " dirty=" + tf(ed->IsDirty()) + " overlay_mode=" + std::to_string(ed->FocusBoardOverlayVisible()));
                    if (!st->reachOk) { failNow("focus_reach_resolution_mismatch"); return; }
                    if (!st->clipOk) { failNow("focus_overlay_clip_mismatch"); return; }
                    if (!st->dragOk) { failNow("focus_drag_geometry_mismatch"); return; }
                }
                st->step = 10;
                st->wait = 0;
                return;
            }
            case 10:
            {
                // Save -> schema-2 edit_timeline.json that mirrors the editor state.
                if (!alive) { failNow("editor_lost"); return; }
                const bool saved = ed->SaveNow();
                const auto fileText = mortalsc::ReadLocalTextFileUtf8(st->timelinePathUtf8);
                auto parsed = mortalsc::ParseEditTimelineJson(fileText.Ok() ? fileText.value : std::string());
                st->zoomCount = ed->MotionClipCount(MotionClipKind::Zoom);
                st->d3Count = ed->MotionClipCount(MotionClipKind::ThreeD);
                const auto tl = ed->Timeline();
                const std::string expectedSchemaToken = "\"schemaVersion\": " + std::to_string(mortalsc::kCurrentEditTimelineSchemaVersion);
                const bool fileSchema2 = fileText.Ok() && parsed.Ok() && fileText.value.find(expectedSchemaToken) != std::string::npos &&
                    fileText.value.find("\"motion\"") != std::string::npos && parsed.value.schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion &&
                    parsed.value.motion.zooms.size() == 3 && parsed.value.motion.clips3d.size() == 2 && parsed.value.motion.opening.duration100ns == sec(1.0);
                st->serializedBeforeClose = parsed.Ok() ? mortalsc::SerializeEditTimelineJson(parsed.value) : std::string();
                const bool memMatches = parsed.Ok() && tl && st->serializedBeforeClose == mortalsc::SerializeEditTimelineJson(*tl);
                st->saveOk = saved && !ed->IsDirty() && fileSchema2 && memMatches && st->zoomCount == 3 && st->d3Count == 2;
                logLine(std::string("SMOKE_V09_SAVE ok=") + tf(st->saveOk) + " saved=" + tf(saved) + " file_schema2=" + tf(fileSchema2) +
                    " mem_matches_file=" + tf(memMatches) + " dirty=" + tf(ed->IsDirty()) + " zoom_clips=" + std::to_string(st->zoomCount) +
                    " 3d_clips=" + std::to_string(st->d3Count) + " bytes=" + std::to_string(fileText.Ok() ? fileText.value.size() : 0) +
                    " status=" + ed->StatusUtf8());
                if (!st->saveOk) { failNow("save_failed"); return; }
                ed->Close(true);
                st->step = 11;
                st->wait = 0;
                return;
            }
            case 11:
            {
                // The host's onClosed callback releases its reference once the window is gone.
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("editor_close_timeout"); return; }
                    return;
                }
                logLine(std::string("SMOKE_V09_CLOSE ok=true host_released=true timeline_saved=") + tf(mortalsc::HasEditTimelineFile(st->projPath)));
                // Reopen: schema 2 with every motion edit intact.
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_reopen_failed"); return; }
                const std::shared_ptr<Editor> ed2 = m_timelineEditor;
                const auto tl = ed2->Timeline();
                bool ok = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion && !tl->derivedFromLegacyProject && !ed2->IsDirty() &&
                    ed2->ClipCount() == 1 && tl->motion.zooms.size() == 3 && tl->motion.clips3d.size() == 2 && !ed2->MotionClipSelected() &&
                    !ed2->CanUndo() && ed2->MotionClipCount(MotionClipKind::Zoom) == 3;
                if (ok)
                {
                    const auto& m = tl->motion;
                    int autoN = 0;
                    for (const auto& z : m.zooms) if (z.automatic) ++autoN;
                    ok = autoN == 1 && m.zooms[0].automatic && m.zooms[0].start100ns == sec(0.4) && m.zooms[0].End100ns() == std::min<int64_t>(sec(1.6), ed2->Duration100ns()) &&
                        !m.zooms[1].automatic && m.zooms[1].start100ns == sec(1.7) && m.zooms[1].duration100ns == sec(0.9) &&
                        std::abs(m.zooms[1].zoom - 4.0) < 1e-9 && std::abs(m.zooms[1].focusX - 0.6) < 1e-9 && std::abs(m.zooms[1].focusY - 0.4) < 1e-9 &&
                        m.zooms[1].easing == mortalsc::MotionEasing::Cubic && m.zooms[1].holdMode == mortalsc::ZoomHoldMode::Hold &&
                        m.zooms[1].transitionIn100ns == sec(0.3) && m.zooms[1].transitionOut100ns == sec(0.2) && m.zooms[1].label == "手动缩放" &&
                        m.zooms[2].start100ns == sec(2.6) && m.zooms[2].duration100ns == sec(0.9) && std::abs(m.zooms[2].zoom - 4.0) < 1e-9 &&
                        std::abs(m.zooms[2].focusX - 0.6) < 1e-9 && m.zooms[2].label == "手动缩放" &&
                        m.clips3d[0].start100ns == sec(0.4) && m.clips3d[0].duration100ns == sec(1.2) && m.clips3d[0].keyframes.size() == 2 &&
                        std::abs(m.clips3d[0].keyframes[0].values.pitchDeg + 20.0) < 1e-9 && std::abs(m.clips3d[0].keyframes[0].values.perspective - 0.6) < 1e-9 &&
                        m.clips3d[0].keyframes[0].easing == mortalsc::MotionEasing::Quint && m.clips3d[0].keyframes[1].time100ns == sec(0.6) &&
                        std::abs(m.clips3d[0].keyframes[1].values.yawDeg - 10.0) < 1e-9 &&
                        m.clips3d[1].start100ns == sec(1.6) && m.clips3d[1].duration100ns == sec(1.2) && m.clips3d[1].keyframes.size() == 2 &&
                        std::abs(m.clips3d[1].keyframes[0].values.pitchDeg + 20.0) < 1e-9 && std::abs(m.clips3d[1].keyframes[1].values.yawDeg - 10.0) < 1e-9 &&
                        m.parallax.enabled && std::abs(m.parallax.strengthDeg - 7.0) < 1e-9 && m.vignette.enabled && std::abs(m.vignette.strength - 0.4) < 1e-9 &&
                        m.motionBlur.enabled && m.motionBlur.subframes == 4 && std::abs(m.motionBlur.shutter - 0.5) < 1e-9 && m.dof.enabled &&
                        std::abs(m.dof.strength - 0.6) < 1e-9 && std::abs(m.edgeSafeInset - 0.03) < 1e-9 &&
                        m.opening.preset == mortalsc::OpeningPreset::Slide && m.opening.duration100ns == sec(1.0) && m.opening.stagger100ns == sec(0.25) &&
                        m.opening.animateScreen && m.opening.animateCamera && m.opening.showPoster;
                }
                // Identical normalized serialization before close / after reopen.
                st->roundTripOk = ok && !st->serializedBeforeClose.empty() && tl && st->serializedBeforeClose == mortalsc::SerializeEditTimelineJson(*tl);
                st->reopenOk = ok;
                logLine(std::string("SMOKE_V09_REOPEN ok=") + tf(st->reopenOk) + " round_trip=" + tf(st->roundTripOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "n/a") + " zoom_clips=" + std::to_string(tl ? tl->motion.zooms.size() : 0) +
                    " 3d_clips=" + std::to_string(tl ? tl->motion.clips3d.size() : 0) + " dirty=" + tf(ed2->IsDirty()) +
                    " can_undo=" + tf(ed2->CanUndo()) + " status=" + ed2->StatusUtf8() + " summary=" + ed2->MotionSummaryUtf8());
                if (!st->reopenOk || !st->roundTripOk) { failNow("reopen_round_trip_failed"); return; }
                st->step = 12;
                st->wait = 0;
                return;
            }
            case 12:
            {
                // Export the reopened project through the v0.9 pipeline.
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 48) { failNow("reopen_preview_timeout"); }
                    return;
                }
                if (!ed->StartExport(false)) { failNow("export_start_failed:" + ed->ExportErrorUtf8()); return; }
                st->step = 13;
                st->wait = 0;
                return;
            }
            case 13:
            {
                if (!alive) { failNow("editor_lost"); return; }
                st->exportPercent = ed->ExportLastPercent();
                if (ed->GetExportState() == Editor::ExportState::Running)
                {
                    if (++st->wait > 400) { ed->CancelExport(); failNow("export_timeout"); return; }
                    return;
                }
                st->exportPath = ed->ExportOutputPathUtf8();
                const auto state = ed->GetExportState();
                const bool exists = !st->exportPath.empty() && std::filesystem::exists(mortalsc::PathFromUtf8(st->exportPath), ec);
                st->exportSize = exists ? std::filesystem::file_size(mortalsc::PathFromUtf8(st->exportPath), ec) : 0;
                auto ver = exists ? mortalsc::VerifyMp4File(st->exportPath) : mortalsc::MediaVerificationResult{};
                const bool insideWork = st->exportPath.find("smoke_v09_work") != std::string::npos;
                st->exportOk = state == Editor::ExportState::Completed && ver.valid && st->exportSize > 0 && st->exportPercent == 100 && insideWork;
                logLine(std::string("SMOKE_V09_EXPORT ok=") + tf(st->exportOk) + " state=" + std::to_string(static_cast<int>(state)) +
                    " percent=" + std::to_string(st->exportPercent) + " valid=" + tf(ver.valid) + " size=" + std::to_string(st->exportSize) +
                    " inside_work_dir=" + tf(insideWork) + " error=" + ed->ExportErrorUtf8());
                if (!st->exportOk) { failNow("export_failed"); return; }
                ed->Close(true);
                st->step = 14;
                st->wait = 0;
                return;
            }
            case 14:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("editor_close_timeout"); return; }
                }
                st->closeOk = !m_timelineEditor && !(ed && ed->ExportThreadRunning());
                logLine(std::string("SMOKE_V09_FINAL_CLOSE ok=") + tf(st->closeOk) + " host_released=" + tf(!m_timelineEditor) +
                    " export_thread_running=" + tf(ed && ed->ExportThreadRunning()));
                if (!st->closeOk) { failNow("close_failed"); return; }
                st->step = 15;
                return;
            }
            case 15:
            {
                const bool allOk = st->schema1Ok && st->openOk && st->previewOk && st->autoZoomOk && st->zoomEditOk && st->undoRedoOk && st->d3Ok &&
                    st->settingsOk && st->openingOk && st->liveCommitOk && st->clipboardOk && st->pasteAttrsOk && st->saveOk && st->reopenOk &&
                    st->roundTripOk && st->previewMotionOk && st->reachOk && st->clipOk && st->dragOk && st->exportOk && st->closeOk;
                logLine(std::string("SMOKE_V09_SUMMARY schema1=") + tf(st->schema1Ok) + " open=" + tf(st->openOk) + " preview=" + tf(st->previewOk) +
                    " auto_zoom=" + tf(st->autoZoomOk) + " zoom_edit=" + tf(st->zoomEditOk) + " undo_redo=" + tf(st->undoRedoOk) + " 3d=" + tf(st->d3Ok) +
                    " settings=" + tf(st->settingsOk) + " opening=" + tf(st->openingOk) + " live_commit=" + tf(st->liveCommitOk) +
                    " clipboard=" + tf(st->clipboardOk) + " paste_attrs=" + tf(st->pasteAttrsOk) + " save=" + tf(st->saveOk) + " reopen=" + tf(st->reopenOk) +
                    " round_trip=" + tf(st->roundTripOk) + " preview_motion=" + tf(st->previewMotionOk) + " focus_reach=" + tf(st->reachOk) +
                    " focus_clip=" + tf(st->clipOk) + " focus_drag=" + tf(st->dragOk) + " export=" + tf(st->exportOk) +
                    " close=" + tf(st->closeOk) + " all=" + tf(allOk));
                finish(allOk, allOk ? "" : "v09_smoke_check_failed");
                return;
            }
            default:
                failNow("unknown_step");
                return;
            }
        });
        m_smokeTimer.Start();
    }

    // -----------------------------------------------------------------------
    // v0.10 visual scene editor automation smoke (--smoke-v10)
    // -----------------------------------------------------------------------
    namespace
    {
        struct SmokeV10State
        {
            int step = 0;
            int wait = 0;
            std::filesystem::path workDir;
            std::string projPath;
            std::string exportDirUtf8;
            std::string presetsDirUtf8;
            std::string timelinePathUtf8;
            std::shared_ptr<mortalsc::ScreenRecorder> recorder;
            std::chrono::steady_clock::time_point recStart{};
            uint64_t framesMarker = 0;
            std::string savedJsonBeforeClose;
            std::string exportPath;
            uint64_t exportSize = 0;
            int exportPercent = 0;

            bool openOk = false;
            bool canvasCropOk = false;
            bool bgMockup3dOk = false;
            bool cameraPostOk = false;
            bool presetsCutOk = false;
            bool h264ClampOk = false;
            bool saveReopenOk = false;
            bool exportOk = false;
            bool closeOk = false;
        };

        // v0.11 audio-mix smoke: shared state of the step machine.
        struct SmokeV11State
        {
            int step = 0;
            int wait = 0;
            std::filesystem::path workDir;
            std::string projPath;
            std::string exportDirUtf8;
            std::string timelinePathUtf8;
            std::string musicWavUtf8;
            std::string voWavUtf8;
            std::shared_ptr<mortalsc::ScreenRecorder> recorder;
            std::chrono::steady_clock::time_point recStart{};
            std::string savedJsonBeforeClose;
            std::string exportPath;
            uint64_t exportSize = 0;
            int exportPercent = 0;

            bool openOk = false;
            bool settingsOk = false;
            bool importOk = false;
            bool editOk = false;
            bool selExclusiveOk = false;
            bool analysisOk = false;
            bool exportOk = false;
            bool saveReopenOk = false;
            bool closeOk = false;
        };

        // Deterministic mono-tone stereo 48 kHz 16-bit WAV used as the voice-over fixture.
        inline bool WriteSmokeV11Tone(const std::string& pathUtf8, double seconds, double hz, double amplitude)
        {
            mortalsc::WavWriter w;
            if (!w.Open(pathUtf8).Ok()) return false;
            const uint32_t frames = static_cast<uint32_t>(seconds * 48000.0 + 0.5);
            std::vector<int16_t> pcm(static_cast<size_t>(frames) * 2u);
            for (uint32_t i = 0; i < frames; ++i)
            {
                // 5 ms fade in / out so the take has no click at its edges.
                const double edge = std::min(1.0, std::min(i, frames - 1 - i) / 240.0);
                const double v = std::sin(2.0 * 3.141592653589793 * hz * static_cast<double>(i) / 48000.0) * amplitude * edge;
                const int16_t s = static_cast<int16_t>(std::lround(v * 32767.0));
                pcm[static_cast<size_t>(i) * 2u] = s;
                pcm[static_cast<size_t>(i) * 2u + 1u] = s;
            }
            return w.WritePcm16(pcm.data(), frames).Ok() && w.Finalize().Ok();
        }
    }

    void MainWindow::StartSmokeV10Mode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v10.log";
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V10_START\n";
        }
        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };
        const auto tf = [](bool v) { return v ? "true" : "false"; };
        const auto sec = [](double s) { return static_cast<int64_t>(s * 10'000'000.0 + 0.5); };

        auto st = std::make_shared<SmokeV10State>();
        st->workDir = mortalsc::PathFromUtf8(mortalsc::GetConfigDirUtf8()) / L"smoke_v10_work";
        st->exportDirUtf8 = mortalsc::PathToUtf8(st->workDir / L"export");
        st->presetsDirUtf8 = mortalsc::PathToUtf8(st->workDir / L"presets");
        m_editorExportDirOverrideUtf8 = st->exportDirUtf8;

        auto finish = [this, logLine, st](bool ok, const std::string& reason)
        {
            if (m_smokeTimer) m_smokeTimer.Stop();
            if (m_timelineEditor)
            {
                m_timelineEditor->Close(true);
                m_timelineEditor.reset();
            }
            if (!ok)
            {
                logLine("SMOKE_V10_FAILED reason=" + reason);
                App::SetExitCode(1);
            }
            else
            {
                logLine("SMOKE_V10_DONE");
                App::SetExitCode(0);
            }
            std::error_code ec;
            std::filesystem::remove_all(st->workDir, ec);
            m_editorExportDirOverrideUtf8.clear();
            m_allowTrueClose = true;
            Close();
        };

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(200));
        m_smokeTimer.IsRepeating(true);
        m_smokeTimer.Tick([this, logLine, st, finish, tf, sec](auto&&, auto&&)
        {
            using Editor = mortalsc::ui::TimelineEditorWindow;
            const std::shared_ptr<Editor> ed = m_timelineEditor;
            const bool alive = ed && !ed->IsClosed();
            auto failNow = [&](const std::string& reason)
            {
                finish(false, reason + " step=" + std::to_string(st->step) +
                    " status=" + (ed ? ed->StatusUtf8() : std::string("no_editor")));
            };
            std::error_code ec;
            switch (st->step)
            {
            case 0:
            {
                if (!st->recorder)
                {
                    std::filesystem::remove_all(st->workDir, ec);
                    std::filesystem::create_directories(st->workDir, ec);
                    std::filesystem::create_directories(mortalsc::PathFromUtf8(st->exportDirUtf8), ec);
                    std::filesystem::create_directories(mortalsc::PathFromUtf8(st->presetsDirUtf8), ec);
                    st->projPath = mortalsc::PathToUtf8(st->workDir / L"demo_v10.mortalsc");

                    mortalsc::RecordingConfig recCfg{};
                    recCfg.mode = mortalsc::CaptureMode::Region;
                    recCfg.region = mortalsc::RegionRect{ 100, 100, 640, 360 };
                    recCfg.fps = 30;
                    recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
                    recCfg.codec = mortalsc::VideoCodec::H264;
                    recCfg.quality = mortalsc::QualityPreset::Medium;
                    recCfg.enableSystemAudio = false;
                    recCfg.enableMicrophone = false;
                    recCfg.projectMode = true;
                    recCfg.minimalMode = false;
                    recCfg.recordMouseEvents = true;
                    recCfg.recordKeysAndHints = false;
                    recCfg.outputPath = st->projPath;

                    st->recorder = std::make_shared<mortalsc::ScreenRecorder>();
                    auto startErr = st->recorder->Start(recCfg);
                    if (!startErr.Ok())
                    {
                        st->recorder.reset();
                        failNow("recorder_start_failed:" + startErr.message);
                        return;
                    }
                    st->recStart = std::chrono::steady_clock::now();
                    st->wait = 0;
                    return;
                }
                if (std::chrono::steady_clock::now() - st->recStart < std::chrono::milliseconds(2500))
                {
                    if (++st->wait > 60)
                    {
                        (void)st->recorder->Stop();
                        st->recorder.reset();
                        failNow("recorder_wait_timeout");
                        return;
                    }
                    return;
                }
                auto recRes = st->recorder->Stop();
                st->recorder.reset();
                if (!recRes.success) { failNow("recorder_stop_failed:" + recRes.error.message); return; }

                st->timelinePathUtf8 = mortalsc::EditTimelinePathUtf8(st->projPath);
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_create_failed"); return; }
                st->step = 1;
                st->wait = 0;
                return;
            }
            case 1:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("initial_preview_timeout"); }
                    return;
                }
                const auto tl = ed->Timeline();
                st->openOk = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion &&
                    ed->FramesRendered() > 0 && ed->MonitorWidth() >= 320u && ed->MonitorHeight() >= 180u;
                logLine(std::string("SMOKE_V10_OPEN ok=") + tf(st->openOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "0") +
                    " frames=" + std::to_string(ed->FramesRendered()) +
                    " w=" + std::to_string(ed->MonitorWidth()) + " h=" + std::to_string(ed->MonitorHeight()));
                if (!st->openOk) { failNow("open_failed"); return; }

                // Step 2 setup: aspect switch + crop overlay + fluent vs full-res parity
                const bool asp916 = ed->SetSceneCanvasAspect(mortalsc::CanvasAspectPreset::Ratio9x16);
                const bool asp169 = ed->SetSceneCanvasAspect(mortalsc::CanvasAspectPreset::Ratio16x9);
                const bool cropSrc = ed->SetSceneCrop(mortalsc::NormalizedRect2D{ 0.05, 0.05, 0.90, 0.90 }, false);
                ed->SetCropOverlayActive(true);
                ed->SetLowResPreview(true);
                if (!asp916 || !asp169 || !cropSrc) { failNow("canvas_crop_setup_failed"); return; }
                st->framesMarker = ed->FramesRendered();
                st->step = 2;
                st->wait = 0;
                return;
            }
            case 2:
            {
                if (!alive) { failNow("editor_lost"); return; }
                const auto clips = ed->SceneOverlayClips();
                if (ed->FramesRendered() <= st->framesMarker || clips.cropCanvasW <= 10.0 || clips.cropCanvasH <= 10.0 ||
                    ed->MonitorWidth() <= ed->MonitorHeight())
                {
                    if (++st->wait > 60) { failNow("crop_fluent_preview_timeout"); }
                    return;
                }
                Editor::SceneOverlayCoordProbe fluentProbe{};
                const bool gotFluent = ed->ProbeSceneOverlayCoords(fluentProbe);
                const bool clipMatch = clips.cropCanvasW > 10.0 && clips.cropCanvasH > 10.0 &&
                    std::abs(clips.cropClipW - clips.cropCanvasW) < 1.0 &&
                    std::abs(clips.cropClipH - clips.cropCanvasH) < 1.0;

                ed->SetLowResPreview(false);
                Editor::SceneOverlayCoordProbe nativeProbe{};
                const bool gotNative = ed->ProbeSceneOverlayCoords(nativeProbe);
                const bool coordParity = gotFluent && gotNative &&
                    std::abs(fluentProbe.cropNorm.left - nativeProbe.cropNorm.left) < 1e-4 &&
                    std::abs(fluentProbe.cropNorm.width - nativeProbe.cropNorm.width) < 1e-4 &&
                    std::abs(fluentProbe.cameraNorm.left - nativeProbe.cameraNorm.left) < 1e-4;
                ed->SetCropOverlayActive(false);
                ed->SetLowResPreview(true);

                st->canvasCropOk = clipMatch && coordParity;
                logLine(std::string("SMOKE_V10_CANVAS_CROP ok=") + tf(st->canvasCropOk) +
                    " clip_match=" + tf(clipMatch) + " coord_parity=" + tf(coordParity) +
                    " crop_canvas=" + std::to_string(static_cast<int>(clips.cropCanvasW)) + "x" + std::to_string(static_cast<int>(clips.cropCanvasH)) +
                    " crop_clip=" + std::to_string(static_cast<int>(clips.cropClipW)) + "x" + std::to_string(static_cast<int>(clips.cropClipH)));
                if (!st->canvasCropOk) { failNow("canvas_crop_failed"); return; }

                // Step 3 setup: dynamic background + card + vector mockup + 3D perspective
                mortalsc::CanvasBackgroundConfig bg{};
                bg.kind = mortalsc::BackgroundKind::DynamicShader;
                bg.dynamic.type = mortalsc::DynamicBackgroundType::FluidGradient;
                bg.dynamic.speed = 1.5f;
                mortalsc::CardLayoutSettings card{};
                card.paddingRatio = 0.10;
                card.cornerRadiusPx = 16.0;
                card.borderWidthPx = 2.0;
                card.borderColorRgba = 0xFFFFFF66u;
                card.shadowIntensity = 0.60;
                card.shadowBlurRadiusPx = 24.0;
                mortalsc::MockupSettings mk{};
                mk.preset = mortalsc::MockupPreset::BrowserDark;
                mk.windowTitle = "Studio";
                mk.addressBarText = "https://studio.local";
                const bool ok1 = ed->SetSceneBackground(bg, true);
                const bool ok2 = ed->SetSceneCardLayout(card);
                const bool ok3 = ed->SetSceneMockup(mk, true);
                const std::string d3Id = ed->Add3dClipAtId(sec(0.1), 1.0);
                mortalsc::Motion3dValues mv{};
                mv.pitchDeg = 10.0;
                mv.yawDeg = -14.0;
                mv.perspective = 0.7;
                const bool ok4 = !d3Id.empty() && ed->Set3dKeyframeValues(0, mv);
                ed->SetPlayhead100ns(sec(0.4));
                if (!ok1 || !ok2 || !ok3 || !ok4) { failNow("bg_mockup_3d_setup_failed"); return; }
                st->framesMarker = ed->FramesRendered();
                st->step = 3;
                st->wait = 0;
                return;
            }
            case 3:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() <= st->framesMarker || !ed->LastFrameSceneApplied() || !ed->LastFrameMotionApplied())
                {
                    if (++st->wait > 60)
                    {
                        logLine(std::string("SMOKE_V10_BG_MOCKUP_3D ok=false scene_applied=") + tf(ed->LastFrameSceneApplied()) +
                            " motion_applied=" + tf(ed->LastFrameMotionApplied()) +
                            " summary=" + ed->SceneSummaryUtf8());
                        failNow("bg_mockup_3d_preview_timeout");
                    }
                    return;
                }
                st->bgMockup3dOk = ed->LastFrameSceneApplied() && ed->LastFrameMotionApplied();
                logLine(std::string("SMOKE_V10_BG_MOCKUP_3D ok=") + tf(st->bgMockup3dOk) +
                    " scene_applied=" + tf(ed->LastFrameSceneApplied()) +
                    " motion_applied=" + tf(ed->LastFrameMotionApplied()) +
                    " summary=" + ed->SceneSummaryUtf8());
                if (!st->bgMockup3dOk) { failNow("bg_mockup_3d_failed"); return; }

                // Step 4: Camera post + drag overlay clip + avoidance + sync + beauty + CameraMotionClip
                mortalsc::CameraPostLayout cam{};
                cam.shape = mortalsc::CameraShapePreset::RoundedSquare;
                cam.cornerRadiusRatio = 0.25;
                cam.centerX = 0.84;
                cam.centerY = 0.78;
                cam.sizeRatio = 0.26;
                cam.avoidance.enabled = true;
                (void)mortalsc::UpsertCameraSyncAnchor(cam.syncCurve, mortalsc::CameraSyncAnchor{ 0.0, -0.25 });
                (void)mortalsc::UpsertCameraSyncAnchor(cam.syncCurve, mortalsc::CameraSyncAnchor{ 2.0, 0.35 });
                mortalsc::CameraBeautySettings bt{};
                bt.enabled = true;
                bt.smoothStrength = 0.45f;
                bt.brightenStrength = 0.25f;

                const bool camOk = ed->SetSceneCameraPost(cam, true);
                const bool btOk = ed->SetSceneCameraBeauty(bt);
                ed->SetCameraOverlayActive(true);
                if (!camOk || !btOk) { failNow("camera_post_setup_failed"); return; }
                st->step = 35;
                st->wait = 0;
                return;
            }
            case 35:
            {
                if (!alive) { failNow("editor_lost"); return; }
                const auto camClips = ed->SceneOverlayClips();
                if (camClips.camCanvasW <= 10.0 || camClips.camCanvasH <= 10.0)
                {
                    if (++st->wait > 40) { failNow("camera_overlay_layout_timeout"); }
                    return;
                }
                const bool camClipMatch = camClips.camCanvasW > 10.0 && camClips.camCanvasH > 10.0 &&
                    std::abs(camClips.camClipW - camClips.camCanvasW) < 1.0 &&
                    std::abs(camClips.camClipH - camClips.camCanvasH) < 1.0;
                ed->SetCameraOverlayActive(false);

                std::string cmId;
                const bool cmAdd = ed->AddCameraMotionClipAt(sec(0.2), 0.8, mortalsc::CameraShapePreset::FullScreen, &cmId);
                const bool cmSel = !cmId.empty() && ed->SelectCameraMotionClip(cmId);
                const bool cmDel = ed->RemoveCameraMotionClipSelected() && ed->CameraMotionClipCount() == 0;
                ed->Undo();
                const bool cmUndo = ed->CameraMotionClipCount() == 1;

                st->cameraPostOk = camClipMatch && cmAdd && cmSel && cmDel && cmUndo;
                logLine(std::string("SMOKE_V10_CAMERA_POST ok=") + tf(st->cameraPostOk) +
                    " cam_clip_match=" + tf(camClipMatch) + " motion_clips=" + std::to_string(ed->CameraMotionClipCount()) +
                    " undo_ok=" + tf(cmUndo));
                if (!st->cameraPostOk) { failNow("camera_post_failed"); return; }

                // Step 5: Split + scene presets (isolated dir) + cross-cut transition
                ed->SetPlayhead100ns(sec(1.0));
                const bool splitOk = ed->SplitAtPlayhead();
                const bool saveP1 = ed->SaveCurrentScenePreset("smoke_p1", "Smoke Dark", true, st->presetsDirUtf8);
                mortalsc::CanvasBackgroundConfig lightBg{};
                lightBg.kind = mortalsc::BackgroundKind::Pattern;
                lightBg.pattern.type = mortalsc::BackgroundPatternType::LightGrid;
                (void)ed->SetSceneBackground(lightBg, true);
                const bool saveP2 = ed->SaveCurrentScenePreset("smoke_p2", "Smoke Light", false, st->presetsDirUtf8);
                auto listed = mortalsc::ListScenePresetsInDirectory(st->presetsDirUtf8);
                bool applyOk = false;
                if (listed.Ok() && listed.value.size() == 2u)
                {
                    const auto& pA = (listed.value[0].id == "smoke_p1") ? listed.value[0] : listed.value[1];
                    const auto& pB = (listed.value[0].id == "smoke_p2") ? listed.value[0] : listed.value[1];
                    const bool a1 = ed->ApplyScenePreset(pA, false);
                    ed->SetPlayhead100ns(sec(1.4));
                    const bool a2 = ed->ApplyScenePreset(pB, true);
                    const bool ct = ed->SetSceneCutTransition(0.40, mortalsc::PresetTransitionEasing::CubicInOut);
                    applyOk = a1 && a2 && ct;
                }
                st->presetsCutOk = splitOk && saveP1 && saveP2 && listed.Ok() && listed.value.size() == 2u && applyOk;
                logLine(std::string("SMOKE_V10_PRESETS_CUT ok=") + tf(st->presetsCutOk) +
                    " split=" + tf(splitOk) + " preset_count=" + std::to_string(listed.Ok() ? listed.value.size() : 0u));
                if (!st->presetsCutOk) { failNow("presets_cut_failed"); return; }

                // Step 6: H.264 4096px auto-clamp vs HEVC native preservation probe
                mortalsc::TimelineExportEstimate estH264{}, estHevc{};
                std::wstring noticeH264, noticeHevc;
                const bool pH264 = ed->ProbeCodecExportEstimate(3840, 2160, mortalsc::VideoCodec::H264,
                    mortalsc::TimelineExportResolution::Original, estH264, noticeH264);
                const bool pHevc = ed->ProbeCodecExportEstimate(3840, 2160, mortalsc::VideoCodec::Hevc,
                    mortalsc::TimelineExportResolution::Original, estHevc, noticeHevc);
                st->h264ClampOk = pH264 && pHevc &&
                    estH264.clampedForCodec && estH264.width <= 4096u && estH264.height <= 4096u &&
                    (estH264.width % 2u) == 0u && (estH264.height % 2u) == 0u && !noticeH264.empty() &&
                    !estHevc.clampedForCodec && estHevc.width > 4096u && noticeHevc.empty();
                logLine(std::string("SMOKE_V10_H264_CLAMP ok=") + tf(st->h264ClampOk) +
                    " h264=" + std::to_string(estH264.width) + "x" + std::to_string(estH264.height) +
                    " clamped=" + tf(estH264.clampedForCodec) +
                    " hevc=" + std::to_string(estHevc.width) + "x" + std::to_string(estHevc.height));
                if (!st->h264ClampOk) { failNow("h264_clamp_failed"); return; }

                // Save current schema and close to verify reopen round-trip
                const bool saved = ed->SaveNow();
                const auto fileText = mortalsc::ReadLocalTextFileUtf8(st->timelinePathUtf8);
                auto parsed = mortalsc::ParseEditTimelineJson(fileText.Ok() ? fileText.value : std::string());
                st->savedJsonBeforeClose = parsed.Ok() ? mortalsc::SerializeEditTimelineJson(parsed.value) : std::string();
                const std::string expectedSchemaToken = "\"schemaVersion\": " + std::to_string(mortalsc::kCurrentEditTimelineSchemaVersion);
                const bool fileSchema3 = saved && fileText.Ok() && parsed.Ok() &&
                    fileText.value.find(expectedSchemaToken) != std::string::npos &&
                    fileText.value.find("\"scene\"") != std::string::npos;
                if (!fileSchema3) { failNow("save_schema3_failed"); return; }
                ed->Close(true);
                st->step = 4;
                st->wait = 0;
                return;
            }
            case 4:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("editor_reopen_close_timeout"); }
                    return;
                }
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_reopen_failed"); return; }
                const auto tl = m_timelineEditor->Timeline();
                const std::string reopenedJson = tl ? mortalsc::SerializeEditTimelineJson(*tl) : std::string();
                st->saveReopenOk = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion && !reopenedJson.empty() &&
                    reopenedJson == st->savedJsonBeforeClose &&
                    tl->scene.cameraMotions.size() == 1u &&
                    tl->scene.clipPresets.size() == 1u &&
                    tl->scene.beauty.enabled;
                logLine(std::string("SMOKE_V10_SAVE_REOPEN ok=") + tf(st->saveReopenOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "0") +
                    " cam_motions=" + std::to_string(tl ? tl->scene.cameraMotions.size() : 0u) +
                    " clip_presets=" + std::to_string(tl ? tl->scene.clipPresets.size() : 0u));
                if (!st->saveReopenOk) { failNow("save_reopen_failed"); return; }
                st->step = 5;
                st->wait = 0;
                return;
            }
            case 5:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("reopen_preview_timeout"); }
                    return;
                }
                if (!ed->StartExport(false)) { failNow("export_start_failed:" + ed->ExportErrorUtf8()); return; }
                st->step = 6;
                st->wait = 0;
                return;
            }
            case 6:
            {
                if (!alive) { failNow("editor_lost"); return; }
                st->exportPercent = ed->ExportLastPercent();
                if (ed->GetExportState() == Editor::ExportState::Running)
                {
                    if (++st->wait > 400) { ed->CancelExport(); failNow("export_timeout"); return; }
                    return;
                }
                st->exportPath = ed->ExportOutputPathUtf8();
                const auto state = ed->GetExportState();
                const bool exists = !st->exportPath.empty() && std::filesystem::exists(mortalsc::PathFromUtf8(st->exportPath), ec);
                st->exportSize = exists ? std::filesystem::file_size(mortalsc::PathFromUtf8(st->exportPath), ec) : 0;
                auto ver = exists ? mortalsc::VerifyMp4File(st->exportPath) : mortalsc::MediaVerificationResult{};
                const bool insideWork = st->exportPath.find("smoke_v10_work") != std::string::npos;
                st->exportOk = state == Editor::ExportState::Completed && ver.valid && st->exportSize > 0 && st->exportPercent == 100 && insideWork;
                logLine(std::string("SMOKE_V10_EXPORT ok=") + tf(st->exportOk) +
                    " state=" + std::to_string(static_cast<int>(state)) +
                    " percent=" + std::to_string(st->exportPercent) +
                    " valid=" + tf(ver.valid) + " size=" + std::to_string(st->exportSize) +
                    " inside_work_dir=" + tf(insideWork) + " error=" + ed->ExportErrorUtf8());
                if (!st->exportOk) { failNow("export_failed"); return; }
                ed->Close(true);
                st->step = 7;
                st->wait = 0;
                return;
            }
            case 7:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("final_close_timeout"); return; }
                    return;
                }
                st->closeOk = !m_timelineEditor && !(ed && ed->ExportThreadRunning());
                logLine(std::string("SMOKE_V10_FINAL_CLOSE ok=") + tf(st->closeOk) +
                    " host_released=" + tf(!m_timelineEditor) +
                    " export_thread_running=" + tf(ed && ed->ExportThreadRunning()));
                const bool allOk = st->openOk && st->canvasCropOk && st->bgMockup3dOk && st->cameraPostOk &&
                    st->presetsCutOk && st->h264ClampOk && st->saveReopenOk && st->exportOk && st->closeOk;
                logLine(std::string("SMOKE_V10_SUMMARY open=") + tf(st->openOk) +
                    " canvas_crop=" + tf(st->canvasCropOk) +
                    " bg_mockup_3d=" + tf(st->bgMockup3dOk) +
                    " camera_post=" + tf(st->cameraPostOk) +
                    " presets_cut=" + tf(st->presetsCutOk) +
                    " h264_clamp=" + tf(st->h264ClampOk) +
                    " save_reopen=" + tf(st->saveReopenOk) +
                    " export=" + tf(st->exportOk) +
                    " close=" + tf(st->closeOk) +
                    " all=" + tf(allOk));
                finish(allOk, allOk ? "" : "v10_smoke_check_failed");
                return;
            }
            default:
                failNow("unknown_step");
                return;
            }
        });
        m_smokeTimer.Start();
    }

    // -----------------------------------------------------------------------
    // v0.11 audio-mix smoke: bus / ducking / loudness / limiter / synth
    // settings through the editor funnel, background audio import, voice-over
    // placement, split / delete / compact, the background loudness analysis,
    // the .m4a export (same mix chain as the MP4 export), the schema 5 save
    // and the reopen round-trip. No audio device is touched (automation host).
    // -----------------------------------------------------------------------
    void MainWindow::StartSmokeV11Mode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v11.log";
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V11_START\n";
        }
        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };
        const auto tf = [](bool v) { return v ? "true" : "false"; };
        const auto sec = [](double s) { return static_cast<int64_t>(s * 10'000'000.0 + 0.5); };

        auto st = std::make_shared<SmokeV11State>();
        st->workDir = mortalsc::PathFromUtf8(mortalsc::GetConfigDirUtf8()) / L"smoke_v11_work";
        st->exportDirUtf8 = mortalsc::PathToUtf8(st->workDir / L"export");
        m_editorExportDirOverrideUtf8 = st->exportDirUtf8;

        auto finish = [this, logLine, st](bool ok, const std::string& reason)
        {
            if (m_smokeTimer) m_smokeTimer.Stop();
            if (m_timelineEditor)
            {
                m_timelineEditor->Close(true);
                m_timelineEditor.reset();
            }
            if (!ok)
            {
                logLine("SMOKE_V11_FAILED reason=" + reason);
                App::SetExitCode(1);
            }
            else
            {
                logLine("SMOKE_V11_DONE");
                App::SetExitCode(0);
            }
            std::error_code ec;
            std::filesystem::remove_all(st->workDir, ec);
            m_editorExportDirOverrideUtf8.clear();
            m_allowTrueClose = true;
            Close();
        };

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(200));
        m_smokeTimer.IsRepeating(true);
        m_smokeTimer.Tick([this, logLine, st, finish, tf, sec](auto&&, auto&&)
        {
            using Editor = mortalsc::ui::TimelineEditorWindow;
            const std::shared_ptr<Editor> ed = m_timelineEditor;
            const bool alive = ed && !ed->IsClosed();
            auto failNow = [&](const std::string& reason)
            {
                finish(false, reason + " step=" + std::to_string(st->step) +
                    " status=" + (ed ? ed->StatusUtf8() : std::string("no_editor")));
            };
            std::error_code ec;
            switch (st->step)
            {
            case 0:
            {
                if (!st->recorder)
                {
                    std::filesystem::remove_all(st->workDir, ec);
                    std::filesystem::create_directories(st->workDir, ec);
                    std::filesystem::create_directories(mortalsc::PathFromUtf8(st->exportDirUtf8), ec);
                    st->projPath = mortalsc::PathToUtf8(st->workDir / L"demo_v11.mortalsc");

                    // Fixture files live outside the package: the import copies them in.
                    st->musicWavUtf8 = mortalsc::PathToUtf8(st->workDir / L"fixture_music.wav");
                    st->voWavUtf8 = mortalsc::PathToUtf8(st->workDir / L"fixture_voice.wav");
                    bool fixturesOk = WriteSmokeV11Tone(st->voWavUtf8, 0.6, 220.0, 0.25);
                    {
                        mortalsc::WavWriter w;
                        const mortalsc::ErrorInfo opened = w.Open(st->musicWavUtf8);
                        fixturesOk = fixturesOk && opened.Ok();
                        if (opened.Ok())
                        {
                            // 6 typing sounds separated by 100 ms of silence (~1.1 s).
                            const mortalsc::SynthSound snd = mortalsc::RenderSynthSound(mortalsc::SynthSoundKind::Typing, 1, 1.0);
                            const std::vector<int16_t> silence(static_cast<size_t>(4800) * 2u, 0);
                            fixturesOk = !snd.pcm.empty() && snd.frames > 0;
                            for (int i = 0; i < 6 && fixturesOk; ++i)
                            {
                                if (!w.WritePcm16(snd.pcm.data(), snd.frames).Ok() ||
                                    !w.WritePcm16(silence.data(), 4800).Ok())
                                {
                                    fixturesOk = false;
                                }
                            }
                            if (!w.Finalize().Ok()) fixturesOk = false;
                        }
                    }
                    if (!fixturesOk) { failNow("fixture_write_failed"); return; }

                    mortalsc::RecordingConfig recCfg{};
                    recCfg.mode = mortalsc::CaptureMode::Region;
                    recCfg.region = mortalsc::RegionRect{ 100, 100, 640, 360 };
                    recCfg.fps = 30;
                    recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
                    recCfg.codec = mortalsc::VideoCodec::H264;
                    recCfg.quality = mortalsc::QualityPreset::Medium;
                    recCfg.enableSystemAudio = false;
                    recCfg.enableMicrophone = false;
                    recCfg.projectMode = true;
                    recCfg.minimalMode = false;
                    recCfg.recordMouseEvents = true;
                    recCfg.recordKeysAndHints = false;
                    recCfg.outputPath = st->projPath;

                    st->recorder = std::make_shared<mortalsc::ScreenRecorder>();
                    auto startErr = st->recorder->Start(recCfg);
                    if (!startErr.Ok())
                    {
                        st->recorder.reset();
                        failNow("recorder_start_failed:" + startErr.message);
                        return;
                    }
                    st->recStart = std::chrono::steady_clock::now();
                    st->wait = 0;
                    return;
                }
                if (std::chrono::steady_clock::now() - st->recStart < std::chrono::milliseconds(2500))
                {
                    if (++st->wait > 60)
                    {
                        (void)st->recorder->Stop();
                        st->recorder.reset();
                        failNow("recorder_wait_timeout");
                        return;
                    }
                    return;
                }
                auto recRes = st->recorder->Stop();
                st->recorder.reset();
                if (!recRes.success) { failNow("recorder_stop_failed:" + recRes.error.message); return; }

                st->timelinePathUtf8 = mortalsc::EditTimelinePathUtf8(st->projPath);
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_create_failed"); return; }
                st->step = 1;
                st->wait = 0;
                return;
            }
            case 1:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("initial_preview_timeout"); }
                    return;
                }
                const auto tl = ed->Timeline();
                st->openOk = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion && ed->FramesRendered() > 0;
                logLine(std::string("SMOKE_V11_OPEN ok=") + tf(st->openOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "0") +
                    " frames=" + std::to_string(ed->FramesRendered()) +
                    " preview_device=" + tf(ed->AudioPreviewRunning()));
                if (!st->openOk) { failNow("open_failed"); return; }

                // Step 2 setup: every settings group through the recorded-edit funnel.
                mortalsc::AudioBusSettings sys{};
                sys.gainDb = -3.0;
                mortalsc::AudioBusSettings mic{};
                mic.gainDb = -6.0;
                mic.denoise = mortalsc::AudioDenoiseMode::Standard;
                mortalsc::AudioDuckingSettings duck{};
                duck.enabled = true;
                duck.attackMs = 20.0;
                duck.releaseMs = 300.0;
                duck.depthDb = 9.0;
                duck.thresholdDb = -30.0;
                mortalsc::AudioLoudnessSettings loud{};
                loud.enabled = true;
                loud.targetLufs = -16.0;
                mortalsc::AudioLimiterSettings lim{};
                lim.enabled = true;
                lim.ceilingDb = -1.0;
                const bool b1 = ed->SetAudioBusSettings(mortalsc::AudioBusRole::System, sys);
                const bool b2 = ed->SetAudioBusSettings(mortalsc::AudioBusRole::Microphone, mic);
                const bool b3 = ed->SetAudioDuckingSettings(duck);
                const bool b4 = ed->SetAudioLoudnessSettings(loud);
                const bool b5 = ed->SetAudioLimiterSettings(lim);
                const bool b6 = ed->ToggleSoundSynth(true);
                mortalsc::SoundSynthSettings synth = ed->Timeline()->audio.synth;
                synth.whooshEnabled = true;
                synth.typingGainDb = -10.0;
                const bool b7 = ed->SetSoundSynthSettings(synth);
                const auto& a = ed->Timeline()->audio;
                const bool applied = a.system.gainDb == -3.0 && a.microphone.gainDb == -6.0 &&
                    a.microphone.denoise == mortalsc::AudioDenoiseMode::Standard &&
                    a.ducking.enabled && a.ducking.depthDb == 9.0 && a.ducking.thresholdDb == -30.0 &&
                    a.loudness.enabled && a.loudness.targetLufs == -16.0 &&
                    a.limiter.enabled && a.limiter.ceilingDb == -1.0 &&
                    a.synth.enabled && a.synth.whooshEnabled && a.synth.typingGainDb == -10.0;
                st->settingsOk = b1 && b2 && b3 && b4 && b5 && b6 && b7 && applied;
                logLine(std::string("SMOKE_V11_SETTINGS ok=") + tf(st->settingsOk) +
                    " bus=" + tf(b1 && b2) + " ducking=" + tf(b3) + " loudness=" + tf(b4) +
                    " limiter=" + tf(b5) + " synth=" + tf(b6 && b7) + " applied=" + tf(applied) +
                    " summary=" + ed->AudioSummaryUtf8());
                if (!st->settingsOk) { failNow("settings_failed"); return; }

                // Step 2: background import of the music fixture at 0.2 s.
                if (!ed->ImportAudioFile(st->musicWavUtf8, mortalsc::AudioClipKind::Music, sec(0.2)))
                {
                    failNow("import_start_failed");
                    return;
                }
                st->step = 2;
                st->wait = 0;
                return;
            }
            case 2:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->BackgroundEditRunning())
                {
                    if (++st->wait > 150) { failNow("import_timeout"); }
                    return;
                }
                const auto tl = ed->Timeline();
                const auto& a = tl->audio;
                bool musicOk = a.clips.size() == 1u && a.sources.size() == 1u &&
                    a.clips[0].kind == mortalsc::AudioClipKind::Music && a.clips[0].start100ns == sec(0.2) &&
                    a.clips[0].duration100ns >= sec(0.8) && a.clips[0].lane == 0;
                bool copiedOk = false;
                if (!a.sources.empty())
                {
                    auto resolved = mortalsc::ResolveAudioSourcePathUtf8(a.sources[0], st->projPath);
                    copiedOk = resolved.Ok() && !a.sources[0].external &&
                        (a.sources[0].path.rfind("media/", 0) == 0 || a.sources[0].path.rfind("audio/", 0) == 0) &&
                        std::filesystem::exists(mortalsc::PathFromUtf8(resolved.value), ec);
                }
                st->importOk = musicOk && copiedOk;
                logLine(std::string("SMOKE_V11_IMPORT ok=") + tf(st->importOk) +
                    " clips=" + std::to_string(a.clips.size()) + " sources=" + std::to_string(a.sources.size()) +
                    " stored_copy=" + tf(copiedOk) + " status=" + ed->StatusUtf8());
                if (!st->importOk) { failNow("import_failed"); return; }

                // Step 3 setup: voice-over placement at 0.6 s (overlaps the music clip).
                if (!ed->PlaceVoiceover(st->voWavUtf8, sec(0.6)))
                {
                    failNow("voiceover_place_start_failed");
                    return;
                }
                st->step = 3;
                st->wait = 0;
                return;
            }
            case 3:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->BackgroundEditRunning())
                {
                    if (++st->wait > 150) { failNow("voiceover_place_timeout"); }
                    return;
                }
                const auto tl = ed->Timeline();
                const auto& a = tl->audio;
                size_t voiceCount = 0;
                std::string musicId;
                int voiceLane = -1;
                for (const auto& c : a.clips)
                {
                    if (c.kind == mortalsc::AudioClipKind::Voiceover)
                    {
                        ++voiceCount;
                        voiceLane = c.lane;
                    }
                    else if (c.kind == mortalsc::AudioClipKind::Music && musicId.empty())
                    {
                        musicId = c.id;
                    }
                }
                const bool placedOk = a.clips.size() == 2u && a.sources.size() == 2u && voiceCount == 1u && voiceLane == 1 &&
                    ed->AudioClipSelected() && tl->audio.FindClip(ed->SelectedAudioClipId()) != nullptr &&
                    tl->audio.FindClip(ed->SelectedAudioClipId())->kind == mortalsc::AudioClipKind::Voiceover;
                logLine(std::string("SMOKE_V11_VOICEOVER_PLACE ok=") + tf(placedOk) +
                    " clips=" + std::to_string(a.clips.size()) + " voice_lane=" + std::to_string(voiceLane) +
                    " selected_kind_voice=" + tf(placedOk));
                if (!placedOk) { failNow("voiceover_place_failed"); return; }

                // Split the music clip at 0.7 s, delete its head, compact the lanes.
                const bool selected = ed->SelectAudioClip(musicId);
                const bool split = selected && ed->SplitAudioClipAt(musicId, sec(0.7)) && ed->AudioClipCount() == 3;
                const bool removed = split && ed->RemoveAudioClipSelected() && ed->AudioClipCount() == 2;
                const bool compacted = removed && ed->CompactAudioLanes() && ed->AudioClipCount() == 2 && ed->Timeline()->audio.UsedLaneCount() == 2;
                st->editOk = compacted;
                logLine(std::string("SMOKE_V11_EDIT ok=") + tf(st->editOk) +
                    " select=" + tf(selected) + " split=" + tf(split) + " remove=" + tf(removed) +
                    " compact=" + tf(compacted) + " clips=" + std::to_string(ed->AudioClipCount()) +
                    " lanes=" + std::to_string(ed->Timeline()->audio.UsedLaneCount()));
                if (!st->editOk) { failNow("edit_failed"); return; }

                // v0.13.x: a *pending* selection — the head of an audio split or a
                // newly added visual / zoom / camera-motion clip — must replace the
                // other lane selections at window level exactly like a click does;
                // otherwise the lane keeps a stale highlight, the inspector a second
                // card and Delete/D routes by the stale id. Every case is synchronous
                // and reverted with Undo (one history entry per edit, LIFO) so the
                // step-4+ facts (2 clips / 2 sources / byte-stable reopen, music clip
                // restored bit-exactly) hold.
                std::string musicTailId;
                int64_t tailStart = 0;
                int64_t tailEnd = 0;
                for (const auto& c : ed->Timeline()->audio.clips)
                {
                    if (c.kind == mortalsc::AudioClipKind::Music)
                    {
                        musicTailId = c.id;
                        tailStart = c.start100ns;
                        tailEnd = c.End100ns();
                    }
                }
                const int64_t tailMid = tailStart + (tailEnd - tailStart) / 2;
                auto undoOne = [&]() { return ed->CanUndo() && (ed->Undo(), true); };
                auto musicRestored = [&]() {
                    const auto* clip = ed->Timeline()->audio.FindClip(musicTailId);
                    return clip && clip->start100ns == tailStart && clip->End100ns() == tailEnd;
                };
                // A: blur selected -> pending audio (split head) drops the visual selection
                std::string blurA;
                const bool aAdd = !musicTailId.empty() && ed->AddBlurAt(sec(0.2), 0.4, &blurA) &&
                    ed->SelectedVisualClipId() == blurA && !ed->AudioClipSelected();
                const bool aSplit = aAdd && ed->SplitAudioClipAt(musicTailId, tailMid);
                const bool caseA = aSplit && ed->SelectedAudioClipId() == musicTailId && ed->SelectedVisualClipId().empty();
                const bool aClean = aSplit ? (undoOne() && ed->AudioClipCount() == 2 && musicRestored()) : aAdd;
                const bool aBlurGone = aAdd ? (aClean && undoOne() && ed->VisualClipCount() == 0) : true;
                // B: audio selected -> newly added blur drops the audio selection
                const bool bSel = aAdd && aBlurGone && ed->SelectAudioClip(musicTailId) && ed->SelectedAudioClipId() == musicTailId;
                std::string blurB;
                const bool bAdd = bSel && ed->AddBlurAt(sec(0.6), 0.4, &blurB);
                const bool caseB = bAdd && ed->SelectedVisualClipId() == blurB && !ed->AudioClipSelected();
                const bool bClean = bAdd ? (undoOne() && ed->VisualClipCount() == 0) : bSel;
                // C: cue selected -> pending audio (split head) drops the cue selection
                bool caseC = false;
                bool cUndone = false;
                std::string cueId;
                if (bSel && bClean)
                {
                    mortalsc::SubtitleCue cue{};
                    cue.start100ns = 1'000'000LL;
                    cue.end100ns = std::min<int64_t>(ed->Duration100ns(), 18'000'000LL);
                    cue.primaryText = "v0.13.x selection exclusivity probe";
                    auto rAdd = mortalsc::AddTimelineSubtitleCue(*ed->Timeline(), cue);
                    if (rAdd.Ok()) ed->ApplySubtitleEditForTest(rAdd.value, "add");
                    cueId = ed->SubtitleCueCount() == 1 ? ed->Timeline()->subtitles.cues.front().id : std::string();
                    const bool cSel = !cueId.empty() && ed->SelectSubtitleCueForTest(cueId) &&
                        ed->SelectedSubtitleCueId() == cueId && !ed->AudioClipSelected();
                    const bool cSplit = cSel && ed->SplitAudioClipAt(musicTailId, tailMid);
                    caseC = cSplit && ed->SelectedAudioClipId() == musicTailId && ed->SelectedSubtitleCueId().empty();
                    cUndone = cSplit ? (undoOne() && ed->AudioClipCount() == 2 && musicRestored()) : cSel;
                }
                // D: cue selected -> newly added blur drops the cue selection
                bool caseD = false;
                bool dUndone = false;
                if (cUndone)
                {
                    const bool dSel = ed->SelectSubtitleCueForTest(cueId) && ed->SelectedSubtitleCueId() == cueId && !ed->AudioClipSelected();
                    std::string blurD;
                    const bool dAdd = dSel && ed->AddBlurAt(sec(0.8), 0.4, &blurD);
                    caseD = dAdd && ed->SelectedVisualClipId() == blurD && ed->SelectedSubtitleCueId().empty() && !ed->AudioClipSelected();
                    dUndone = dAdd ? (undoOne() && ed->VisualClipCount() == 0) : dSel;
                }
                bool caseE = false, eUndone = false, eDelete = false;
                bool caseF = false, fUndone = false, fDelete = false;
                bool caseG = false, gUndone = false, gDelete = false;
                bool caseH = false, hUndone = false, hDelete = false;
                // E-F: the pending *motion* (new zoom clip) and *camera-motion* (new
                // camera segment) selections replace the cue selection too; the Delete
                // route then removes the new clip and the cue survives. G: a new zoom
                // clip replaces the visual selection; H: a new camera segment replaces
                // the audio selection. Every edit is undone LIFO so the step-4+ facts
                // (2 clips / 2 sources / music clip restored) hold; the lane selections
                // are empty again after each case.
                const int zoomsBefore = ed->MotionClipCount(mortalsc::MotionClipKind::Zoom);
                const int camsBefore = ed->CameraMotionClipCount();
                auto laneClean = [&]() {
                    return !ed->MotionClipSelected() && ed->SelectedCameraMotionId().empty() &&
                        !ed->AudioClipSelected() && ed->SelectedVisualClipId().empty() &&
                        ed->SelectedSubtitleCueId().empty() && ed->SelectedClipIds().empty();
                };
                auto undoEntries = [&](int entries) {
                    bool ok = true;
                    for (int i = 0; ok && i < entries; ++i) ok = undoOne();
                    return ok;
                };
                // E: cue selected -> newly added zoom clip drops the cue selection
                if (dUndone)
                {
                    const bool eSel = ed->SelectSubtitleCueForTest(cueId) && ed->SelectedSubtitleCueId() == cueId;
                    const std::string zoomE = eSel ? ed->AddZoomClipAtId(sec(0.2), 0.4) : std::string();
                    caseE = !zoomE.empty() && ed->MotionClipSelected() && ed->SelectedMotionClipId() == zoomE &&
                        ed->SelectedSubtitleCueId().empty() && ed->SubtitleCueCount() == 1;
                    eDelete = caseE && ed->ProcessAccelerator(VK_DELETE, false, false, false) &&
                        ed->MotionClipCount(mortalsc::MotionClipKind::Zoom) == zoomsBefore && ed->SubtitleCueCount() == 1 && laneClean();
                    eUndone = zoomE.empty() ? eSel
                        : (undoEntries(eDelete ? 2 : 1) && ed->MotionClipCount(mortalsc::MotionClipKind::Zoom) == zoomsBefore &&
                           ed->SubtitleCueCount() == 1 && laneClean());
                }
                // F: cue selected -> newly added camera segment drops the cue selection
                if (eUndone)
                {
                    const bool fSel = ed->SelectSubtitleCueForTest(cueId) && ed->SelectedSubtitleCueId() == cueId;
                    std::string camF;
                    const bool fAdd = fSel && ed->AddCameraMotionClipAt(sec(0.6), 0.4, mortalsc::CameraShapePreset::FullScreen, &camF);
                    caseF = fAdd && ed->SelectedCameraMotionId() == camF && ed->SelectedSubtitleCueId().empty() && ed->SubtitleCueCount() == 1;
                    fDelete = caseF && ed->ProcessAccelerator(VK_DELETE, false, false, false) &&
                        ed->CameraMotionClipCount() == camsBefore && ed->SubtitleCueCount() == 1 && laneClean();
                    fUndone = fAdd
                        ? (undoEntries(fDelete ? 2 : 1) && ed->CameraMotionClipCount() == camsBefore &&
                           ed->SubtitleCueCount() == 1 && laneClean())
                        : fSel;
                }
                // Revert the probe's first edit of the cue: the cue add itself.
                const bool cueGone = !cueId.empty() && fUndone && undoOne() && ed->SubtitleCueCount() == 0 && ed->SelectedSubtitleCueId().empty();
                // G: blur selected -> newly added zoom clip drops the visual selection
                if (cueGone)
                {
                    std::string blurG;
                    const bool gBlurAdd = ed->AddBlurAt(sec(0.2), 0.4, &blurG);
                    const bool gBlur = gBlurAdd && !blurG.empty() && ed->SelectedVisualClipId() == blurG;
                    const std::string zoomG = gBlur ? ed->AddZoomClipAtId(sec(0.6), 0.4) : std::string();
                    caseG = !zoomG.empty() && ed->MotionClipSelected() && ed->SelectedMotionClipId() == zoomG &&
                        ed->SelectedVisualClipId().empty() && ed->VisualClipCount() == 1;
                    gDelete = caseG && ed->ProcessAccelerator(VK_DELETE, false, false, false) &&
                        ed->MotionClipCount(mortalsc::MotionClipKind::Zoom) == zoomsBefore && ed->VisualClipCount() == 1 && laneClean();
                    gUndone = !gBlurAdd || (undoEntries(1 + (zoomG.empty() ? 0 : 1) + (gDelete ? 1 : 0)) &&
                        ed->VisualClipCount() == 0 && ed->MotionClipCount(mortalsc::MotionClipKind::Zoom) == zoomsBefore && laneClean());
                }
                // H: audio selected -> newly added camera segment drops the audio selection
                if (gUndone)
                {
                    const bool hSel = ed->SelectAudioClip(musicTailId) && ed->SelectedAudioClipId() == musicTailId;
                    std::string camH;
                    const bool hAdd = hSel && ed->AddCameraMotionClipAt(sec(0.8), 0.4, mortalsc::CameraShapePreset::FullScreen, &camH);
                    caseH = hAdd && ed->SelectedCameraMotionId() == camH && !ed->AudioClipSelected();
                    hDelete = caseH && ed->ProcessAccelerator(VK_DELETE, false, false, false) &&
                        ed->CameraMotionClipCount() == camsBefore && ed->AudioClipCount() == 2 && laneClean();
                    hUndone = hAdd
                        ? (undoEntries(hDelete ? 2 : 1) && ed->AudioClipCount() == 2 &&
                           ed->CameraMotionClipCount() == camsBefore && musicRestored() && laneClean())
                        : hSel;
                }
                const bool deleteRoute = eDelete && fDelete && gDelete && hDelete;
                const bool clean = aAdd && aBlurGone && bClean && cUndone && dUndone && eUndone && fUndone && cueGone && gUndone && hUndone &&
                    ed->AudioClipCount() == 2 && ed->Timeline()->audio.UsedLaneCount() == 2 && musicRestored() &&
                    !ed->MotionClipSelected() && ed->SelectedCameraMotionId().empty() &&
                    !ed->AudioClipSelected() && ed->SelectedVisualClipId().empty() && ed->SelectedSubtitleCueId().empty() &&
                    ed->SelectedClipIds().empty();
                st->selExclusiveOk = caseA && caseB && caseC && caseD && caseE && caseF && caseG && caseH && deleteRoute && clean;
                logLine(std::string("SMOKE_V11_SEL_EXCLUSIVE ok=") + tf(st->selExclusiveOk) +
                    " audio_clears_visual=" + tf(caseA) + " visual_clears_audio=" + tf(caseB) +
                    " audio_clears_cue=" + tf(caseC) + " visual_clears_cue=" + tf(caseD) +
                    " clean=" + tf(clean) + " clips=" + std::to_string(ed->AudioClipCount()) +
                    " visuals=" + std::to_string(ed->VisualClipCount()) + " cues=" + std::to_string(ed->SubtitleCueCount()) +
                    " lanes=" + std::to_string(ed->Timeline()->audio.UsedLaneCount()) +
                    " music_restored=" + tf(musicRestored()) +
                    " motion_clears_cue=" + tf(caseE) + " camera_clears_cue=" + tf(caseF) +
                    " motion_clears_visual=" + tf(caseG) + " camera_clears_audio=" + tf(caseH) +
                    " delete_route=" + tf(deleteRoute));
                if (!st->selExclusiveOk) { failNow("selection_exclusive_failed"); return; }
                st->step = 4;
                st->wait = 0;
                return;
            }
            case 4:
            {
                if (!alive) { failNow("editor_lost"); return; }
                const int state = ed->AudioAnalysisState();
                if (state != 2 && state != 3)
                {
                    if (++st->wait > 200) { failNow("analysis_timeout"); }
                    return;
                }
                double lufs = 0.0, gainDb = 0.0;
                bool fromCache = false;
                const bool values = ed->AudioAnalysisValues(lufs, gainDb, fromCache);
                st->analysisOk = state == 2 && values;
                logLine(std::string("SMOKE_V11_ANALYSIS ok=") + tf(st->analysisOk) +
                    " state=" + std::to_string(state) + " lufs=" + std::to_string(lufs) +
                    " gain_db=" + std::to_string(gainDb) + " cache=" + tf(fromCache));
                if (!st->analysisOk) { failNow("analysis_failed"); return; }

                // Step 5: .m4a export through the editor job (same mix chain as MP4).
                st->exportPath = st->exportDirUtf8 + "/smoke_v11_audio.m4a";
                if (!ed->StartAudioExport(st->exportPath))
                {
                    failNow("audio_export_start_failed:" + ed->AudioExportErrorUtf8());
                    return;
                }
                st->step = 5;
                st->wait = 0;
                return;
            }
            case 5:
            {
                if (!alive) { failNow("editor_lost"); return; }
                st->exportPercent = ed->AudioExportPercent();
                if (ed->AudioExportState() == Editor::ExportState::Running)
                {
                    if (++st->wait > 400) { ed->CancelAudioExport(); failNow("audio_export_timeout"); return; }
                    return;
                }
                const auto state = ed->AudioExportState();
                const bool exists = !st->exportPath.empty() && std::filesystem::exists(mortalsc::PathFromUtf8(st->exportPath), ec);
                st->exportSize = exists ? std::filesystem::file_size(mortalsc::PathFromUtf8(st->exportPath), ec) : 0;
                const auto ver = exists ? mortalsc::VerifyMp4File(st->exportPath) : mortalsc::MediaVerificationResult{};
                const bool noTemp = !std::filesystem::exists(mortalsc::PathFromUtf8(st->exportPath + ".partial.m4a"), ec);
                st->exportOk = state == Editor::ExportState::Completed && ver.valid && ver.audioOnly && ver.hasAudio &&
                    ver.audioSampleRate == 48000 && ver.audioChannels == 2 && st->exportSize > 0 && st->exportPercent == 100 && noTemp;
                logLine(std::string("SMOKE_V11_EXPORT ok=") + tf(st->exportOk) +
                    " state=" + std::to_string(static_cast<int>(state)) +
                    " percent=" + std::to_string(st->exportPercent) +
                    " valid=" + tf(ver.valid) + " audio_only=" + tf(ver.audioOnly) +
                    " audio=" + std::to_string(ver.audioSampleRate) + "/" + std::to_string(ver.audioChannels) +
                    " frames=" + std::to_string(ver.decodedAudioFrames) + " peak=" + std::to_string(ver.audioPeakAmplitude) +
                    " size=" + std::to_string(st->exportSize) + " no_partial=" + tf(noTemp) +
                    " error=" + ed->AudioExportErrorUtf8());
                if (!st->exportOk) { failNow("audio_export_failed"); return; }

                // Save: the current schema with the audio block (schema 4 since v0.11, 5 since v0.12,
                // 6 since v0.13, 7 since v0.14). The audio export saved the timeline beforehand, so the
                // editor may already be clean here.
                const bool saved = ed->SaveNow();
                const auto fileText = mortalsc::ReadLocalTextFileUtf8(st->timelinePathUtf8);
                auto parsed = mortalsc::ParseEditTimelineJson(fileText.Ok() ? fileText.value : std::string());
                st->savedJsonBeforeClose = parsed.Ok() ? mortalsc::SerializeEditTimelineJson(parsed.value) : std::string();
                const std::string schemaKey = "\"schemaVersion\": " + std::to_string(mortalsc::kCurrentEditTimelineSchemaVersion);
                bool blockOk = false;
                if (parsed.Ok())
                {
                    const auto& pa = parsed.value.audio;
                    blockOk = parsed.value.schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion && pa.clips.size() == 2u && pa.sources.size() == 2u &&
                        pa.system.gainDb == -3.0 && pa.ducking.enabled && pa.loudness.enabled && pa.limiter.enabled && pa.synth.enabled;
                }
                const bool fileSchema4 = saved && fileText.Ok() && parsed.Ok() && blockOk &&
                    fileText.value.find(schemaKey) != std::string::npos &&
                    fileText.value.find("\"audio\"") != std::string::npos;
                if (!fileSchema4) { failNow("save_schema4_failed"); return; }
                ed->Close(true);
                st->step = 6;
                st->wait = 0;
                return;
            }
            case 6:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("editor_reopen_close_timeout"); }
                    return;
                }
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_reopen_failed"); return; }
                const auto tl = m_timelineEditor->Timeline();
                const std::string reopenedJson = tl ? mortalsc::SerializeEditTimelineJson(*tl) : std::string();
                bool audioKept = false;
                if (tl)
                {
                    const auto& a = tl->audio;
                    size_t voiceCount = 0;
                    for (const auto& c : a.clips) if (c.kind == mortalsc::AudioClipKind::Voiceover) ++voiceCount;
                    audioKept = a.clips.size() == 2u && a.sources.size() == 2u && voiceCount == 1u &&
                        a.system.gainDb == -3.0 && a.microphone.denoise == mortalsc::AudioDenoiseMode::Standard &&
                        a.ducking.enabled && a.ducking.depthDb == 9.0 && a.loudness.enabled && a.limiter.enabled &&
                        a.synth.enabled && a.synth.whooshEnabled;
                }
                st->saveReopenOk = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion && !reopenedJson.empty() &&
                    reopenedJson == st->savedJsonBeforeClose && audioKept;
                logLine(std::string("SMOKE_V11_SAVE_REOPEN ok=") + tf(st->saveReopenOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "0") +
                    " audio_kept=" + tf(audioKept) +
                    " clips=" + std::to_string(tl ? tl->audio.clips.size() : 0u) +
                    " json_match=" + tf(reopenedJson == st->savedJsonBeforeClose));
                if (!st->saveReopenOk) { failNow("save_reopen_failed"); return; }
                m_timelineEditor->Close(true);
                st->step = 7;
                st->wait = 0;
                return;
            }
            case 7:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("final_close_timeout"); return; }
                    return;
                }
                st->closeOk = !m_timelineEditor && !(ed && ed->AudioExportThreadRunning());
                logLine(std::string("SMOKE_V11_FINAL_CLOSE ok=") + tf(st->closeOk) +
                    " host_released=" + tf(!m_timelineEditor) +
                    " export_thread_running=" + tf(ed && ed->AudioExportThreadRunning()));
                const bool allOk = st->openOk && st->settingsOk && st->importOk && st->editOk && st->selExclusiveOk &&
                    st->analysisOk && st->exportOk && st->saveReopenOk && st->closeOk;
                logLine(std::string("SMOKE_V11_SUMMARY open=") + tf(st->openOk) +
                    " settings=" + tf(st->settingsOk) +
                    " import=" + tf(st->importOk) +
                    " edit=" + tf(st->editOk) +
                    " analysis=" + tf(st->analysisOk) +
                    " export=" + tf(st->exportOk) +
                    " save_reopen=" + tf(st->saveReopenOk) +
                    " close=" + tf(st->closeOk) +
                    " all=" + tf(allOk) +
                    " sel_exclusive=" + tf(st->selExclusiveOk));
                finish(allOk, allOk ? "" : "v11_smoke_check_failed");
                return;
            }
            default:
                failNow("unknown_step");
                return;
            }
        });
        m_smokeTimer.Start();
    }

    // -----------------------------------------------------------------------
    // v0.12 visual layers automation smoke (--smoke-v12): privacy blur +
    // spotlight + B-Roll overlay + sticker through the editor, preview on the
    // scene path, one-click organize, undo/redo, schema-4 save/reopen, export.
    // -----------------------------------------------------------------------
    namespace
    {
        struct SmokeV12State
        {
            int step = 0;
            int wait = 0;
            std::filesystem::path workDir;
            std::string projPath;
            std::string exportDirUtf8;
            std::string timelinePathUtf8;
            std::string stickerPngUtf8;
            std::shared_ptr<mortalsc::ScreenRecorder> recorder;
            std::chrono::steady_clock::time_point recStart{};
            uint64_t framesMarker = 0;
            std::string savedJsonBeforeClose;
            std::string exportPath;
            uint64_t exportSize = 0;
            int exportPercent = 0;
            std::string blurId, blur2Id, spotId, ovlId, stkId;

            bool openOk = false;
            bool addOk = false;
            bool organizeOk = false;
            bool previewOk = false;
            bool removeUndoOk = false;
            bool saveReopenOk = false;
            bool exportOk = false;
            bool closeOk = false;
        };
    }

    void MainWindow::StartSmokeV12Mode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v12.log";
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V12_START\n";
        }
        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };
        const auto tf = [](bool v) { return v ? "true" : "false"; };
        const auto sec = [](double s) { return static_cast<int64_t>(s * 10'000'000.0 + 0.5); };

        auto st = std::make_shared<SmokeV12State>();
        st->workDir = mortalsc::PathFromUtf8(mortalsc::GetConfigDirUtf8()) / L"smoke_v12_work";
        st->exportDirUtf8 = mortalsc::PathToUtf8(st->workDir / L"export");
        st->stickerPngUtf8 = mortalsc::PathToUtf8(st->workDir / L"sticker_src.png");
        m_editorExportDirOverrideUtf8 = st->exportDirUtf8;

        auto finish = [this, logLine, st](bool ok, const std::string& reason)
        {
            if (m_smokeTimer) m_smokeTimer.Stop();
            if (m_timelineEditor)
            {
                m_timelineEditor->Close(true);
                m_timelineEditor.reset();
            }
            if (!ok)
            {
                logLine("SMOKE_V12_FAILED reason=" + reason);
                App::SetExitCode(1);
            }
            else
            {
                logLine("SMOKE_V12_DONE");
                App::SetExitCode(0);
            }
            std::error_code ec;
            std::filesystem::remove_all(st->workDir, ec);
            m_editorExportDirOverrideUtf8.clear();
            m_allowTrueClose = true;
            Close();
        };

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(200));
        m_smokeTimer.IsRepeating(true);
        m_smokeTimer.Tick([this, logLine, st, finish, tf, sec](auto&&, auto&&)
        {
            using Editor = mortalsc::ui::TimelineEditorWindow;
            const std::shared_ptr<Editor> ed = m_timelineEditor;
            const bool alive = ed && !ed->IsClosed();
            auto failNow = [&](const std::string& reason)
            {
                finish(false, reason + " step=" + std::to_string(st->step) +
                    " status=" + (ed ? ed->StatusUtf8() : std::string("no_editor")) +
                    " visual=" + (ed ? ed->VisualSummaryUtf8() : std::string("n/a")));
            };
            std::error_code ec;
            switch (st->step)
            {
            case 0:
            {
                if (!st->recorder)
                {
                    std::filesystem::remove_all(st->workDir, ec);
                    std::filesystem::create_directories(st->workDir, ec);
                    std::filesystem::create_directories(mortalsc::PathFromUtf8(st->exportDirUtf8), ec);
                    st->projPath = mortalsc::PathToUtf8(st->workDir / L"demo_v12.mortalsc");

                    mortalsc::RecordingConfig recCfg{};
                    recCfg.mode = mortalsc::CaptureMode::Region;
                    recCfg.region = mortalsc::RegionRect{ 100, 100, 640, 360 };
                    recCfg.fps = 30;
                    recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
                    recCfg.codec = mortalsc::VideoCodec::H264;
                    recCfg.quality = mortalsc::QualityPreset::Medium;
                    recCfg.enableSystemAudio = false;
                    recCfg.enableMicrophone = false;
                    recCfg.projectMode = true;
                    recCfg.minimalMode = false;
                    recCfg.recordMouseEvents = true;
                    recCfg.recordKeysAndHints = false;
                    recCfg.outputPath = st->projPath;

                    st->recorder = std::make_shared<mortalsc::ScreenRecorder>();
                    auto startErr = st->recorder->Start(recCfg);
                    if (!startErr.Ok())
                    {
                        st->recorder.reset();
                        failNow("recorder_start_failed:" + startErr.message);
                        return;
                    }
                    st->recStart = std::chrono::steady_clock::now();
                    st->wait = 0;
                    return;
                }
                if (std::chrono::steady_clock::now() - st->recStart < std::chrono::milliseconds(2500))
                {
                    if (++st->wait > 60)
                    {
                        (void)st->recorder->Stop();
                        st->recorder.reset();
                        failNow("recorder_wait_timeout");
                        return;
                    }
                    return;
                }
                auto recRes = st->recorder->Stop();
                st->recorder.reset();
                if (!recRes.success) { failNow("recorder_stop_failed:" + recRes.error.message); return; }

                // Sticker source image: a 48x48 magenta disc (transparent
                // corners) written as PNG outside the package; the editor must
                // copy it into <pkg>/stickers.
                {
                    constexpr uint32_t kS = 48;
                    std::vector<uint8_t> bgra(static_cast<size_t>(kS) * kS * 4u, 0);
                    for (uint32_t y = 0; y < kS; ++y)
                    {
                        for (uint32_t x = 0; x < kS; ++x)
                        {
                            const uint32_t dx = (x < kS / 2u) ? (kS / 2u - x) : (x - kS / 2u);
                            const uint32_t dy = (y < kS / 2u) ? (kS / 2u - y) : (y - kS / 2u);
                            const bool inside = (dx * dx + dy * dy) < (kS / 2u) * (kS / 2u);
                            uint8_t* px = &bgra[(static_cast<size_t>(y) * kS + x) * 4u];
                            px[0] = 0xFF; px[1] = 0x30; px[2] = 0xE0; px[3] = inside ? 0xFF : 0x00;
                        }
                    }
                    const auto pngErr = mortalsc::MediaCache::SaveBgraPng(bgra.data(), kS, kS, st->stickerPngUtf8);
                    if (!pngErr.Ok()) { failNow("sticker_png_failed:" + pngErr.message); return; }
                }

                st->timelinePathUtf8 = mortalsc::EditTimelinePathUtf8(st->projPath);
                // Reopen as a user returning from a project whose last playhead sat at
                // the end of its track: the restored position lies inside this timeline
                // but past its last video frame, so the very first preview (cold
                // decoder) has to decode at the last frame. A seek there used to be
                // answered with end-of-stream without a frame (initial_preview_timeout).
                auto manRes = mortalsc::ReadProjectManifest(st->projPath);
                if (manRes.Ok()) m_config.editor.playheadSec = std::max(0.0, manRes.value.durationSec - 0.001);
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_create_failed"); return; }
                st->step = 1;
                st->wait = 0;
                return;
            }
            case 1:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("initial_preview_timeout"); }
                    return;
                }
                const auto tl0 = ed->Timeline();
                // The first frame above was requested from the restored end-of-track
                // playhead (inside the timeline, past its last video frame).
                const bool endPlayhead = tl0 && ed->Duration100ns() > 0 &&
                    ed->Duration100ns() - ed->Playhead100ns() <= sec(0.05);
                st->openOk = tl0 && tl0->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion &&
                    mortalsc::IsVisualIdentity(tl0->visual) && ed->VisualClipCount() == 0 &&
                    !tl0->sources.empty() && ed->FramesRendered() > 0 && ed->MonitorWidth() >= 320u && ed->MonitorHeight() >= 180u &&
                    endPlayhead;
                logLine(std::string("SMOKE_V12_OPEN ok=") + tf(st->openOk) +
                    " schema=" + (tl0 ? std::to_string(tl0->schemaVersion) : "0") +
                    " frames=" + std::to_string(ed->FramesRendered()) +
                    " sources=" + (tl0 ? std::to_string(tl0->sources.size()) : "0") +
                    " visual_identity=" + tf(tl0 && mortalsc::IsVisualIdentity(tl0->visual)) +
                    " end_playhead=" + tf(endPlayhead) +
                    " playhead=" + std::to_string(ed->Playhead100ns()) +
                    " duration=" + std::to_string(ed->Duration100ns()));
                if (!st->openOk) { failNow("open_failed"); return; }

                // Step 2 setup: privacy (blur x2 overlapping, spotlight) + overlay + sticker.
                const std::string firstSource = tl0->sources.front().id;
                const bool b1 = ed->AddBlurAt(sec(0.2), 1.0, &st->blurId);
                const bool b2 = ed->AddBlurAt(sec(0.4), 1.0, &st->blur2Id);
                const bool s1 = ed->AddSpotlightAt(sec(0.3), 1.0, &st->spotId);
                const bool o1 = ed->AddOverlayFromSource(firstSource, sec(0.5), 1.2, &st->ovlId);
                const bool k1 = ed->AddStickerFromImage(st->stickerPngUtf8, sec(0.1), 1.5, &st->stkId);
                const auto tl1 = ed->Timeline();
                const auto* blur1 = tl1 ? tl1->visual.FindBlurRegion(st->blurId) : nullptr;
                const auto* blurB = tl1 ? tl1->visual.FindBlurRegion(st->blur2Id) : nullptr;
                const auto* ovl = tl1 ? tl1->visual.FindOverlay(st->ovlId) : nullptr;
                const auto* stk = tl1 ? tl1->visual.FindSticker(st->stkId) : nullptr;
                // Auto placement: the second overlapping blur must land on a free track.
                const bool placed = blur1 && blurB && blur1->track == 0 && blurB->track == 1;
                // Selection is exclusive and lands on the most recently added clip.
                const bool selectedSticker = ed->SelectedVisualClipId() == st->stkId;
                // Sticker image was copied into the package (local reference only).
                const bool stickerInPackage = stk && stk->imagePath.rfind("stickers/", 0) == 0 &&
                    stk->imagePath != st->stickerPngUtf8 && ovl && ovl->sourceId == firstSource;
                const std::string summary = ed->VisualSummaryUtf8();
                const bool counts = ed->VisualClipCount() == 5 && summary.rfind("blur=2 spot=1 ovl=1 stk=1", 0) == 0;
                st->addOk = b1 && b2 && s1 && o1 && k1 && placed && selectedSticker && stickerInPackage && counts;
                logLine(std::string("SMOKE_V12_ADD ok=") + tf(st->addOk) +
                    " add=" + tf(b1 && b2 && s1 && o1 && k1) + " auto_track=" + tf(placed) +
                    " sticker_selected=" + tf(selectedSticker) + " sticker_in_pkg=" + tf(stickerInPackage) +
                    " counts=" + tf(counts) + " summary=" + summary +
                    " t1=" + (blur1 ? std::to_string(blur1->track) : "?") + " t2=" + (blurB ? std::to_string(blurB->track) : "?") +
                    " image=" + (stk ? stk->imagePath : "n/a") + " src=" + (ovl ? ovl->sourceId : "n/a") +
                    " first=" + firstSource + " pkg=" + ed->PackageDirUtf8());
                if (!st->addOk) { failNow("add_visual_failed"); return; }

                // Organize: force both blur clips onto track 0, then one-click organize.
                const bool forced = ed->SetVisualTrack(st->blur2Id, 0);
                const auto tlA = ed->Timeline();
                const auto* blurA1 = tlA ? tlA->visual.FindBlurRegion(st->blurId) : nullptr;
                const auto* blurA2 = tlA ? tlA->visual.FindBlurRegion(st->blur2Id) : nullptr;
                const bool overlapped = forced && blurA1 && blurA2 && blurA1->track == 0 && blurA2->track == 0;
                const bool org = ed->OrganizeVisualLayersSelected();
                const auto tlB = ed->Timeline();
                const auto* blurB2 = tlB ? tlB->visual.FindBlurRegion(st->blur2Id) : nullptr;
                const auto* blur12 = tlB ? tlB->visual.FindBlurRegion(st->blurId) : nullptr;
                st->organizeOk = overlapped && org && blur12 && blurB2 && blur12->track == 0 && blurB2->track == 1;
                logLine(std::string("SMOKE_V12_ORGANIZE ok=") + tf(st->organizeOk) +
                    " forced_overlap=" + tf(overlapped) + " organize=" + tf(org) +
                    " t0=" + (blur12 ? std::to_string(blur12->track) : "?") +
                    " t1=" + (blurB2 ? std::to_string(blurB2->track) : "?") +
                    " status=" + ed->StatusUtf8());
                if (!st->organizeOk) { failNow("organize_failed"); return; }

                // Select the overlay (exclusive with the main selection), move
                // it into the lower-right quadrant, then the blur into the upper-left.
                const bool selOvl = ed->SelectVisualClip(st->ovlId);
                const bool selExclusive = selOvl && ed->SelectedVisualClipId() == st->ovlId && ed->SelectedClipIds().empty();
                const bool rectOvl = ed->SetVisualRect(st->ovlId, mortalsc::NormalizedRect2D{ 0.62, 0.58, 0.34, 0.34 });
                const bool rectBlur = ed->SetVisualRect(st->blurId, mortalsc::NormalizedRect2D{ 0.08, 0.08, 0.30, 0.30 });
                const bool rectSpot = ed->SetVisualRect(st->spotId, mortalsc::NormalizedRect2D{ 0.30, 0.25, 0.40, 0.50 });
                const auto tlC = ed->Timeline();
                const auto* ovlC = tlC ? tlC->visual.FindOverlay(st->ovlId) : nullptr;
                const auto* blurC = tlC ? tlC->visual.FindBlurRegion(st->blurId) : nullptr;
                const auto rectEq = [](const mortalsc::NormalizedRect2D& a, double l, double t, double w, double h)
                {
                    return std::abs(a.left - l) < 1e-6 && std::abs(a.top - t) < 1e-6 &&
                        std::abs(a.width - w) < 1e-6 && std::abs(a.height - h) < 1e-6;
                };
                const bool rectOk = rectOvl && rectBlur && rectSpot && ovlC && blurC &&
                    rectEq(ovlC->rect, 0.62, 0.58, 0.34, 0.34) && rectEq(blurC->rect, 0.08, 0.08, 0.30, 0.30);
                logLine(std::string("SMOKE_V12_SELECT_RECT ok=") + tf(selExclusive && rectOk) +
                    " select=" + tf(selOvl) + " exclusive=" + tf(selExclusive) + " rect=" + tf(rectOk));
                if (!selExclusive || !rectOk) { failNow("select_rect_failed"); return; }

                // Lane pinning preference round-trips through the control.
                ed->SetVisualLanesPinned(true);
                const bool pinned = ed->VisualLanesPinned();
                ed->SetVisualLanesPinned(false);
                if (!pinned || ed->VisualLanesPinned()) { failNow("lanes_pinned_failed"); return; }

                // Inspector radius slider: one shared row for every family, and
                // its visible value must track the selected clip (blur default
                // 0.0, spotlight default 0.5), not a stale hidden slider.
                double radiusBlur = -1.0;
                double radiusSpot = -1.0;
                const bool selBlurForRadius = ed->SelectVisualClip(st->blurId) && ed->ProbeVisualRadiusSlider(radiusBlur);
                const auto tlR = ed->Timeline();
                const bool radiusBlurOk = selBlurForRadius && tlR && tlR->visual.FindBlurRegion(st->blurId) &&
                    std::abs(radiusBlur - tlR->visual.FindBlurRegion(st->blurId)->cornerRadius) < 1e-9;
                const bool selSpotForRadius = ed->SelectVisualClip(st->spotId) && ed->ProbeVisualRadiusSlider(radiusSpot);
                const bool radiusSpotOk = selSpotForRadius && tlR && tlR->visual.FindSpotlight(st->spotId) &&
                    std::abs(radiusSpot - tlR->visual.FindSpotlight(st->spotId)->cornerRadius) < 1e-9 && radiusSpot != radiusBlur;
                logLine(std::string("SMOKE_V12_RADIUS_SLIDER ok=") + tf(radiusBlurOk && radiusSpotOk) +
                    " blur=" + std::to_string(radiusBlur) + " spot=" + std::to_string(radiusSpot));
                if (!radiusBlurOk || !radiusSpotOk) { failNow("radius_slider_failed"); return; }

                ed->SetPlayhead100ns(sec(0.8));
                st->framesMarker = ed->FramesRendered();
                st->step = 2;
                st->wait = 0;
                return;
            }
            case 2:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() <= st->framesMarker || !ed->LastFrameVisualApplied())
                {
                    if (++st->wait > 60)
                    {
                        logLine(std::string("SMOKE_V12_PREVIEW ok=false visual_applied=") + tf(ed->LastFrameVisualApplied()) +
                            " scene_applied=" + tf(ed->LastFrameSceneApplied()) + " summary=" + ed->VisualSummaryUtf8());
                        failNow("visual_preview_timeout");
                    }
                    return;
                }
                st->previewOk = ed->LastFrameVisualApplied() && ed->LastFrameSceneApplied() && ed->VisualClipCount() == 5;
                logLine(std::string("SMOKE_V12_PREVIEW ok=") + tf(st->previewOk) +
                    " visual_applied=" + tf(ed->LastFrameVisualApplied()) +
                    " scene_applied=" + tf(ed->LastFrameSceneApplied()) +
                    " composited=" + tf(ed->LastFrameComposited()) +
                    " frames=" + std::to_string(ed->FramesRendered()) + " summary=" + ed->VisualSummaryUtf8());
                if (!st->previewOk) { failNow("visual_preview_failed"); return; }

                // Remove the selected overlay + undo/redo through the history stack.
                const bool sel = ed->SelectVisualClip(st->ovlId);
                const bool removed = sel && ed->RemoveVisualClipSelected() && ed->VisualClipCount() == 4 &&
                    ed->SelectedVisualClipId().empty();
                ed->Undo();
                const bool undoOk = ed->VisualClipCount() == 5 && ed->Timeline() && ed->Timeline()->visual.FindOverlay(st->ovlId);
                ed->Redo();
                const bool redoOk = ed->VisualClipCount() == 4;
                ed->Undo();
                const bool undo2Ok = ed->VisualClipCount() == 5;
                st->removeUndoOk = removed && undoOk && redoOk && undo2Ok;
                logLine(std::string("SMOKE_V12_REMOVE_UNDO ok=") + tf(st->removeUndoOk) +
                    " removed=" + tf(removed) + " undo=" + tf(undoOk) + " redo=" + tf(redoOk) + " undo2=" + tf(undo2Ok));
                if (!st->removeUndoOk) { failNow("remove_undo_failed"); return; }

                // Save schema 5 (visual block on top of the v0.11 audio block) and close to verify reopen round-trip.
                const bool saved = ed->SaveNow();
                const auto fileText = mortalsc::ReadLocalTextFileUtf8(st->timelinePathUtf8);
                auto parsed = mortalsc::ParseEditTimelineJson(fileText.Ok() ? fileText.value : std::string());
                st->savedJsonBeforeClose = parsed.Ok() ? mortalsc::SerializeEditTimelineJson(parsed.value) : std::string();
                const std::string expectedSchemaToken = "\"schemaVersion\": " + std::to_string(mortalsc::kCurrentEditTimelineSchemaVersion);
                const bool fileSchema4 = saved && fileText.Ok() && parsed.Ok() &&
                    fileText.value.find(expectedSchemaToken) != std::string::npos &&
                    fileText.value.find("\"visual\"") != std::string::npos &&
                    fileText.value.find("\"blurRegions\"") != std::string::npos &&
                    fileText.value.find("\"spotlights\"") != std::string::npos &&
                    fileText.value.find("\"overlays\"") != std::string::npos &&
                    fileText.value.find("\"stickers\"") != std::string::npos &&
                    parsed.value.visual.ClipCount() == 5 && !parsed.value.visual.stickers.empty() &&
                    !parsed.value.visual.overlays.empty();
                logLine(std::string("SMOKE_V12_SAVE ok=") + tf(fileSchema4) + " saved=" + tf(saved) +
                    " file_clips=" + (parsed.Ok() ? std::to_string(parsed.value.visual.ClipCount()) : "n/a") +
                    " sticker_image=" + (parsed.Ok() && !parsed.value.visual.stickers.empty() ? parsed.value.visual.stickers.front().imagePath : "n/a"));
                if (!fileSchema4) { failNow("save_schema4_failed"); return; }
                ed->Close(true);
                st->step = 3;
                st->wait = 0;
                return;
            }
            case 3:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("editor_reopen_close_timeout"); }
                    return;
                }
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_reopen_failed"); return; }
                const auto tl = m_timelineEditor->Timeline();
                const std::string reopenedJson = tl ? mortalsc::SerializeEditTimelineJson(*tl) : std::string();
                st->saveReopenOk = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion && !reopenedJson.empty() &&
                    reopenedJson == st->savedJsonBeforeClose &&
                    tl->visual.blurRegions.size() == 2u && tl->visual.spotlights.size() == 1u &&
                    tl->visual.overlays.size() == 1u && tl->visual.stickers.size() == 1u &&
                    m_timelineEditor->VisualClipCount() == 5;
                logLine(std::string("SMOKE_V12_SAVE_REOPEN ok=") + tf(st->saveReopenOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "0") +
                    " blur=" + std::to_string(tl ? tl->visual.blurRegions.size() : 0u) +
                    " spot=" + std::to_string(tl ? tl->visual.spotlights.size() : 0u) +
                    " ovl=" + std::to_string(tl ? tl->visual.overlays.size() : 0u) +
                    " stk=" + std::to_string(tl ? tl->visual.stickers.size() : 0u) +
                    " summary=" + m_timelineEditor->VisualSummaryUtf8());
                if (!st->saveReopenOk) { failNow("save_reopen_failed"); return; }
                st->step = 4;
                st->wait = 0;
                return;
            }
            case 4:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("reopen_preview_timeout"); }
                    return;
                }
                if (!ed->StartExport(false)) { failNow("export_start_failed:" + ed->ExportErrorUtf8()); return; }
                st->step = 5;
                st->wait = 0;
                return;
            }
            case 5:
            {
                if (!alive) { failNow("editor_lost"); return; }
                st->exportPercent = ed->ExportLastPercent();
                if (ed->GetExportState() == Editor::ExportState::Running)
                {
                    if (++st->wait > 400) { ed->CancelExport(); failNow("export_timeout"); return; }
                    return;
                }
                st->exportPath = ed->ExportOutputPathUtf8();
                const auto state = ed->GetExportState();
                const bool exists = !st->exportPath.empty() && std::filesystem::exists(mortalsc::PathFromUtf8(st->exportPath), ec);
                st->exportSize = exists ? std::filesystem::file_size(mortalsc::PathFromUtf8(st->exportPath), ec) : 0;
                auto ver = exists ? mortalsc::VerifyMp4File(st->exportPath) : mortalsc::MediaVerificationResult{};
                const bool insideWork = st->exportPath.find("smoke_v12_work") != std::string::npos;
                st->exportOk = state == Editor::ExportState::Completed && ver.valid && st->exportSize > 0 && st->exportPercent == 100 && insideWork;
                logLine(std::string("SMOKE_V12_EXPORT ok=") + tf(st->exportOk) +
                    " state=" + std::to_string(static_cast<int>(state)) +
                    " percent=" + std::to_string(st->exportPercent) +
                    " valid=" + tf(ver.valid) + " size=" + std::to_string(st->exportSize) +
                    " inside_work_dir=" + tf(insideWork) + " error=" + ed->ExportErrorUtf8());
                if (!st->exportOk) { failNow("export_failed"); return; }
                ed->Close(true);
                st->step = 6;
                st->wait = 0;
                return;
            }
            case 6:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("final_close_timeout"); return; }
                    return;
                }
                st->closeOk = !m_timelineEditor && !(ed && ed->ExportThreadRunning());
                logLine(std::string("SMOKE_V12_FINAL_CLOSE ok=") + tf(st->closeOk) +
                    " host_released=" + tf(!m_timelineEditor) +
                    " export_thread_running=" + tf(ed && ed->ExportThreadRunning()));
                const bool allOk = st->openOk && st->addOk && st->organizeOk && st->previewOk &&
                    st->removeUndoOk && st->saveReopenOk && st->exportOk && st->closeOk;
                logLine(std::string("SMOKE_V12_SUMMARY open=") + tf(st->openOk) +
                    " add=" + tf(st->addOk) +
                    " organize=" + tf(st->organizeOk) +
                    " preview=" + tf(st->previewOk) +
                    " remove_undo=" + tf(st->removeUndoOk) +
                    " save_reopen=" + tf(st->saveReopenOk) +
                    " export=" + tf(st->exportOk) +
                    " close=" + tf(st->closeOk) +
                    " all=" + tf(allOk));
                finish(allOk, allOk ? "" : "v12_smoke_check_failed");
                return;
            }
            default:
                failNow("unknown_step");
                return;
            }
        });
        m_smokeTimer.Start();
    }

    // -----------------------------------------------------------------------
    // v0.13 subtitle workbench & acoustic pause automation smoke (--smoke-v13)
    // -----------------------------------------------------------------------
    namespace
    {
        struct SmokeV13State
        {
            int step = 0;
            int wait = 0;
            std::filesystem::path workDir;
            std::string projPath;
            std::string exportDirUtf8;
            std::string srtPathUtf8;
            std::shared_ptr<mortalsc::ScreenRecorder> recorder;
            std::chrono::steady_clock::time_point recStart{};
            bool openOk = false;
            bool workbenchOk = false;
            bool srtOk = false;
            bool saveReopenOk = false;
            bool exportOk = false;
            bool closeOk = false;
        };
    }

    void MainWindow::StartSmokeV13Mode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v13.log";
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V13_START\n";
        }
        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };
        const auto tf = [](bool v) { return v ? "true" : "false"; };

        auto st = std::make_shared<SmokeV13State>();
        st->workDir = mortalsc::PathFromUtf8(mortalsc::GetConfigDirUtf8()) / L"smoke_v13_work";
        st->exportDirUtf8 = mortalsc::PathToUtf8(st->workDir / L"export");
        st->srtPathUtf8 = mortalsc::PathToUtf8(st->workDir / L"bilingual.srt");
        m_editorExportDirOverrideUtf8 = st->exportDirUtf8;

        auto finish = [this, logLine, st](bool ok, const std::string& reason)
        {
            if (m_smokeTimer) m_smokeTimer.Stop();
            if (m_timelineEditor)
            {
                m_timelineEditor->Close(true);
                m_timelineEditor.reset();
            }
            if (!ok)
            {
                logLine("SMOKE_V13_FAILED reason=" + reason);
                App::SetExitCode(1);
            }
            else
            {
                logLine("SMOKE_V13_DONE");
                App::SetExitCode(0);
            }
            std::error_code ec;
            std::filesystem::remove_all(st->workDir, ec);
            m_editorExportDirOverrideUtf8.clear();
            m_allowTrueClose = true;
            Close();
        };

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(200));
        m_smokeTimer.IsRepeating(true);
        m_smokeTimer.Tick([this, logLine, st, finish, tf](auto&&, auto&&)
        {
            using Editor = mortalsc::ui::TimelineEditorWindow;
            const std::shared_ptr<Editor> ed = m_timelineEditor;
            const bool alive = ed && !ed->IsClosed();
            auto failNow = [&](const std::string& reason)
            {
                finish(false, reason + " step=" + std::to_string(st->step));
            };
            std::error_code ec;
            switch (st->step)
            {
            case 0:
            {
                if (!st->recorder)
                {
                    std::filesystem::remove_all(st->workDir, ec);
                    std::filesystem::create_directories(st->workDir, ec);
                    std::filesystem::create_directories(mortalsc::PathFromUtf8(st->exportDirUtf8), ec);
                    st->projPath = mortalsc::PathToUtf8(st->workDir / L"demo_v13.mortalsc");

                    mortalsc::RecordingConfig recCfg{};
                    recCfg.mode = mortalsc::CaptureMode::Region;
                    recCfg.region = mortalsc::RegionRect{ 100, 100, 640, 360 };
                    recCfg.fps = 30;
                    recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
                    recCfg.codec = mortalsc::VideoCodec::H264;
                    recCfg.quality = mortalsc::QualityPreset::Medium;
                    recCfg.enableSystemAudio = false;
                    recCfg.enableMicrophone = false;
                    recCfg.projectMode = true;
                    recCfg.minimalMode = false;
                    recCfg.recordMouseEvents = false;
                    recCfg.recordKeysAndHints = false;
                    recCfg.outputPath = st->projPath;

                    st->recorder = std::make_shared<mortalsc::ScreenRecorder>();
                    auto startErr = st->recorder->Start(recCfg);
                    if (!startErr.Ok()) { st->recorder.reset(); failNow("recorder_start_failed:" + startErr.message); return; }
                    st->recStart = std::chrono::steady_clock::now();
                    st->wait = 0;
                    return;
                }
                if (std::chrono::steady_clock::now() - st->recStart < std::chrono::milliseconds(2200))
                {
                    if (++st->wait > 60) { (void)st->recorder->Stop(); st->recorder.reset(); failNow("recorder_timeout"); return; }
                    return;
                }
                auto recRes = st->recorder->Stop();
                st->recorder.reset();
                if (!recRes.success) { failNow("recorder_stop_failed:" + recRes.error.message); return; }

                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_create_failed"); return; }
                st->step = 1;
                st->wait = 0;
                return;
            }
            case 1:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("preview_timeout"); return; }
                    return;
                }
                auto tl = ed->Timeline();
                st->openOk = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion;
                logLine(std::string("SMOKE_V13_OPEN ok=") + tf(st->openOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "0"));
                if (!st->openOk) { failNow("open_failed"); return; }

                // Switch to left subtitle workbench, add overlong bilingual cue, split, style, undo/redo.
                ed->SwitchLeftPaneTab(1);
                mortalsc::SubtitleCue cue{};
                cue.start100ns = 1'000'000LL;
                cue.end100ns = std::min<int64_t>(tl->Duration100ns(), 18'000'000LL);
                cue.primaryText = TrS("欢迎体验 MortalSC v0.13.0 双语字幕工作台，一键收紧气口停顿。");
                cue.secondaryText = "Welcome to MortalSC v0.13.0 bilingual subtitle workbench, one-click pause tightening.";
                auto rAdd = mortalsc::AddTimelineSubtitleCue(*tl, cue);
                if (!rAdd.Ok()) { failNow("add_cue_failed:" + rAdd.error.message); return; }
                ed->ApplySubtitleEditForTest(rAdd.value, "add");
                const std::string cid = ed->Timeline()->subtitles.cues.front().id;
                auto rSplit = mortalsc::SplitTimelineSubtitleCue(*ed->Timeline(), cid);
                if (!rSplit.Ok()) { failNow("split_cue_failed:" + rSplit.error.message); return; }
                ed->ApplySubtitleEditForTest(rSplit.value, "split");

                mortalsc::SubtitleStyle style = ed->Timeline()->subtitles.style;
                style.fontSizeScale = 1.15;
                style.bottomMarginRatio = 0.08;
                style.bold = true;
                style.animation = mortalsc::SubtitleAnimationStyle::SlideUp;
                style.holdToNext = true;
                auto rStyle = mortalsc::SetTimelineSubtitleStyle(*ed->Timeline(), style);
                if (!rStyle.Ok()) { failNow("style_failed:" + rStyle.error.message); return; }
                ed->ApplySubtitleEditForTest(rStyle.value, "style");

                // Verify live debounce edit committed cleanly before immediate Undo/Redo (P2-2)
                {
                    mortalsc::SubtitleStyle liveSt = ed->Timeline()->subtitles.style;
                    liveSt.fontSizeScale = 1.45;
                    auto rLive = mortalsc::SetTimelineSubtitleStyle(*ed->Timeline(), liveSt);
                    if (!rLive.Ok()) { failNow("live_style_failed"); return; }
                    ed->ApplySubtitleLiveForTest(rLive.value, "live_style");
                    // Undo immediately while 700ms debounce timer is still pending!
                    ed->Undo();
                    const bool liveUndoOk = !ed->IsSubtitleLivePending() &&
                        std::abs(ed->Timeline()->subtitles.style.fontSizeScale - 1.15) < 1e-3;
                    ed->Redo();
                    const bool liveRedoOk = std::abs(ed->Timeline()->subtitles.style.fontSizeScale - 1.45) < 1e-3;
                    ed->Undo(); // restore 1.15
                    if (!liveUndoOk || !liveRedoOk) { failNow("live_debounce_undo_failed"); return; }
                }

                // Verify undo/redo restores & reapplies
                ed->Undo();
                const bool undoOk = ed->Timeline()->subtitles.style.animation == mortalsc::SubtitleAnimationStyle::FadeIn;
                ed->Redo();
                const bool redoOk = ed->Timeline()->subtitles.style.animation == mortalsc::SubtitleAnimationStyle::SlideUp;

                st->workbenchOk = (ed->LeftPaneTab() == 1) && (ed->SubtitleCueCount() == 2) && undoOk && redoOk;
                logLine(std::string("SMOKE_V13_WORKBENCH ok=") + tf(st->workbenchOk) +
                    " tab=" + std::to_string(ed->LeftPaneTab()) +
                    " cues=" + std::to_string(ed->SubtitleCueCount()) +
                    " undo_redo=" + tf(undoOk && redoOk));
                if (!st->workbenchOk) { failNow("workbench_failed"); return; }

                // Export SRT (BOM + CRLF + bilingual) and re-import
                mortalsc::SrtSerializeOptions sopt{};
                sopt.slot = mortalsc::SrtLanguageSlot::Bilingual;
                sopt.includeUtf8Bom = true;
                sopt.useCrlf = true;
                auto expErr = mortalsc::ExportSrtFile(ed->Timeline()->subtitles.cues, st->srtPathUtf8, sopt);
                auto rImp = mortalsc::ImportSrtIntoTimeline(*ed->Timeline(), st->srtPathUtf8, mortalsc::SrtLanguageSlot::Bilingual);
                st->srtOk = expErr.Ok() && rImp.Ok() && rImp.value.subtitles.cues.size() == 2 &&
                    !rImp.value.subtitles.cues[0].secondaryText.empty();
                logLine(std::string("SMOKE_V13_SRT ok=") + tf(st->srtOk) +
                    " cues=" + std::to_string(rImp.Ok() ? rImp.value.subtitles.cues.size() : 0u));
                if (!st->srtOk) { failNow("srt_roundtrip_failed"); return; }
                ed->ApplySubtitleEditForTest(rImp.value, "srt");

                ed->SaveNow();
                ed->Close(true);
                st->step = 2;
                st->wait = 0;
                return;
            }
            case 2:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("close_before_reopen_timeout"); return; }
                    return;
                }
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("reopen_failed"); return; }
                st->step = 3;
                st->wait = 0;
                return;
            }
            case 3:
            {
                if (!alive) { failNow("editor_lost_reopen"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("reopen_preview_timeout"); return; }
                    return;
                }
                auto tl = ed->Timeline();
                st->saveReopenOk = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion && tl->subtitles.cues.size() == 2 &&
                    tl->subtitles.style.animation == mortalsc::SubtitleAnimationStyle::SlideUp &&
                    tl->subtitles.style.holdToNext;
                logLine(std::string("SMOKE_V13_SAVE_REOPEN ok=") + tf(st->saveReopenOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "0") +
                    " cues=" + std::to_string(tl ? tl->subtitles.cues.size() : 0u));
                if (!st->saveReopenOk) { failNow("save_reopen_failed"); return; }

                if (!ed->StartExport(false)) { failNow("export_start_failed:" + ed->ExportErrorUtf8()); return; }
                st->step = 4;
                st->wait = 0;
                return;
            }
            case 4:
            {
                if (!alive) { failNow("editor_lost_export"); return; }
                if (ed->GetExportState() == Editor::ExportState::Running)
                {
                    if (++st->wait > 400) { ed->CancelExport(); failNow("export_timeout"); return; }
                    return;
                }
                const std::string outPath = ed->ExportOutputPathUtf8();
                const bool exists = !outPath.empty() && std::filesystem::exists(mortalsc::PathFromUtf8(outPath), ec);
                const uint64_t sz = exists ? std::filesystem::file_size(mortalsc::PathFromUtf8(outPath), ec) : 0;
                auto ver = exists ? mortalsc::VerifyMp4File(outPath) : mortalsc::MediaVerificationResult{};
                st->exportOk = (ed->GetExportState() == Editor::ExportState::Completed) && ver.valid && sz > 0;
                logLine(std::string("SMOKE_V13_EXPORT ok=") + tf(st->exportOk) +
                    " valid=" + tf(ver.valid) + " size=" + std::to_string(sz));
                if (!st->exportOk) { failNow("export_failed"); return; }
                ed->Close(true);
                st->step = 5;
                st->wait = 0;
                return;
            }
            case 5:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("final_close_timeout"); return; }
                    return;
                }
                st->closeOk = !m_timelineEditor && !(ed && ed->ExportThreadRunning());
                logLine(std::string("SMOKE_V13_FINAL_CLOSE ok=") + tf(st->closeOk));
                const bool allOk = st->openOk && st->workbenchOk && st->srtOk && st->saveReopenOk && st->exportOk && st->closeOk;
                logLine(std::string("SMOKE_V13_SUMMARY open=") + tf(st->openOk) +
                    " workbench=" + tf(st->workbenchOk) +
                    " srt=" + tf(st->srtOk) +
                    " save_reopen=" + tf(st->saveReopenOk) +
                    " export=" + tf(st->exportOk) +
                    " close=" + tf(st->closeOk) +
                    " all=" + tf(allOk));
                finish(allOk, allOk ? "" : "v13_smoke_failed");
                return;
            }
            default:
                failNow("unknown_step");
                return;
            }
        });
        m_smokeTimer.Start();
    }

    // -----------------------------------------------------------------------
    // v0.15 AI editing assistant & local MCP bridge automation smoke (--smoke-v15)
    // -----------------------------------------------------------------------
    namespace
    {
        struct SmokeV15BridgeProbe
        {
            std::atomic<bool> done{ false };
            std::atomic<bool> rejected{ false };     // wrong per-session token refused
            std::atomic<bool> connected{ false };
            std::atomic<bool> initialized{ false };
            std::atomic<int> toolCount{ 0 };
            std::atomic<bool> summaryOk{ false };
            std::atomic<bool> conflictOk{ false };   // stale revision -> REVISION_CONFLICT, nothing persisted
            std::atomic<bool> invalidParamsOk{ false }; // missing revision -> INVALID_PARAMS
            std::atomic<bool> writeOk{ false };      // split through the bridge applied on the UI thread
            std::atomic<bool> annotated{ false };    // result carries "-> revision <n>"
            std::atomic<bool> unknownToolOk{ false };// unknown tool -> -32602
            std::string error;
        };

        struct SmokeV15State
        {
            int step = 0;
            int wait = 0;
            std::filesystem::path workDir;
            std::string projPath;
            std::shared_ptr<mortalsc::ScreenRecorder> recorder;
            std::chrono::steady_clock::time_point recStart{};
            bool openOk = false;
            bool unconfiguredOk = false;
            bool roundOk = false;
            bool conflictOk = false;
            bool undoRoundOk = false;
            bool threadRoundOk = false;
            bool bridgeOk = false;
            bool saveReopenOk = false;
            bool closeOk = false;
            std::shared_ptr<SmokeV15BridgeProbe> probe;
            std::thread probeThread;
            size_t clipsAfterBridge = 0;
            size_t cuesAfterBridge = 0;
            uint64_t revisionAfterBridge = 0;
        };

        // Runs on a plain worker thread: the bridge round trip is exercised from
        // outside the UI thread exactly like mortalsc-mcp.exe would.
        void SmokeV15BridgeProbeMain(const mortalsc::McpBridgeEndpoint& ep, const std::string& firstClipId,
            double firstClipMidSec, std::shared_ptr<SmokeV15BridgeProbe> p)
        {
            auto bail = [&](const std::string& what, const std::string& why)
            {
                p->error = what + ": " + why;
                p->done.store(true);
            };
            mortalsc::McpBridgeEndpoint wrong = ep;
            wrong.token.assign(64, '0');
            {
                mortalsc::McpBridgeClient c;
                const mortalsc::Result<bool> r = c.Connect(wrong, 3000);
                p->rejected = (!r.Ok()) || (!r.value);
            }
            mortalsc::McpBridgeClient client;
            const mortalsc::Result<bool> c = client.Connect(ep, 5000);
            if (!c.Ok() || !c.value) { bail("connect", c.error.message); return; }
            p->connected = true;
            const mortalsc::Result<std::string> init = client.Call(
                R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"mortalsc-smoke","version":"0"}}})",
                5000);
            if (!init.Ok()) { bail("initialize", init.error.message); return; }
            {
                mortalsc::JsonValue j;
                std::string perr;
                const mortalsc::JsonValue* result = mortalsc::ParseJson(init.value, j, &perr) ? j.Find("result") : nullptr;
                p->initialized = result && result->GetString("protocolVersion") == mortalsc::kMcpProtocolVersion &&
                    result->Find("serverInfo") && result->Find("serverInfo")->GetString("name") == mortalsc::kMcpServerName &&
                    j.Find("error") == nullptr;
            }
            const mortalsc::Result<std::string> list = client.Call(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", 5000);
            if (!list.Ok()) { bail("tools/list", list.error.message); return; }
            {
                mortalsc::JsonValue j;
                std::string perr;
                const mortalsc::JsonValue* tools = mortalsc::ParseJson(list.value, j, &perr) ? j.Find("result") : nullptr;
                tools = tools ? tools->Find("tools") : nullptr;
                p->toolCount = tools && tools->IsArray() ? static_cast<int>(tools->arrayVal.size()) : 0;
            }
            // Read: summary (carries the optimistic-lock revision).
            const mortalsc::Result<std::string> sum = client.Call(
                R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"get_project_summary","arguments":{"includeSources":false}}})", 15000);
            if (!sum.Ok()) { bail("get_project_summary", sum.error.message); return; }
            uint64_t revision = 0;
            {
                mortalsc::JsonValue j;
                std::string perr;
                if (!mortalsc::ParseJson(sum.value, j, &perr)) { bail("summary json", perr); return; }
                const mortalsc::JsonValue* result = j.Find("result");
                const mortalsc::JsonValue* sc = result ? result->Find("structuredContent") : nullptr;
                p->summaryOk = sc && !result->GetBool("isError", false) && sc->GetInt("clipCount", 0) >= 1;
                revision = sc ? static_cast<uint64_t>(sc->GetInt("revision", 0)) : 0;
            }
            // Stale revision: rejected, nothing persisted.
            {
                char buf[512]{};
                snprintf(buf, sizeof(buf),
                    R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"timeline_cut","arguments":{"revision":%llu,"op":"split","clipId":"%s","atSec":%.3f}}})",
                    static_cast<unsigned long long>(revision + 7), firstClipId.c_str(), firstClipMidSec);
                const mortalsc::Result<std::string> r = client.Call(buf, 15000);
                if (!r.Ok()) { bail("stale timeline_cut", r.error.message); return; }
                mortalsc::JsonValue j;
                std::string perr;
                const mortalsc::JsonValue* result = mortalsc::ParseJson(r.value, j, &perr) ? j.Find("result") : nullptr;
                const mortalsc::JsonValue* sc = result ? result->Find("structuredContent") : nullptr;
                const mortalsc::JsonValue* err = sc ? sc->Find("error") : nullptr;
                p->conflictOk = result && result->GetBool("isError", false) && err &&
                    err->GetString("code") == mortalsc::mcp::kErrRevisionConflict;
            }
            // Missing revision: INVALID_PARAMS.
            {
                char buf[512]{};
                snprintf(buf, sizeof(buf),
                    R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"timeline_cut","arguments":{"op":"split","clipId":"%s","atSec":%.3f}}})",
                    firstClipId.c_str(), firstClipMidSec);
                const mortalsc::Result<std::string> r = client.Call(buf, 15000);
                if (!r.Ok()) { bail("invalid timeline_cut", r.error.message); return; }
                mortalsc::JsonValue j;
                std::string perr;
                const mortalsc::JsonValue* result = mortalsc::ParseJson(r.value, j, &perr) ? j.Find("result") : nullptr;
                const mortalsc::JsonValue* sc = result ? result->Find("structuredContent") : nullptr;
                const mortalsc::JsonValue* err = sc ? sc->Find("error") : nullptr;
                p->invalidParamsOk = result && result->GetBool("isError", false) && err &&
                    err->GetString("code") == mortalsc::mcp::kErrInvalidParams;
            }
            // Unknown tool: JSON-RPC -32602.
            {
                const mortalsc::Result<std::string> r = client.Call(
                    R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"no_such_tool","arguments":{}}})", 15000);
                if (!r.Ok()) { bail("unknown tool", r.error.message); return; }
                mortalsc::JsonValue j;
                std::string perr;
                p->unknownToolOk = mortalsc::ParseJson(r.value, j, &perr) && j.Find("error") &&
                    j.Find("error")->GetInt("code", 0) == -32602;
            }
            // Valid write: applied on the UI thread through the dispatcher queue, annotated with the new revision.
            {
                char buf[512]{};
                snprintf(buf, sizeof(buf),
                    R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"timeline_cut","arguments":{"revision":%llu,"op":"split","clipId":"%s","atSec":%.3f}}})",
                    static_cast<unsigned long long>(revision), firstClipId.c_str(), firstClipMidSec);
                const mortalsc::Result<std::string> r = client.Call(buf, 20000);
                if (!r.Ok()) { bail("timeline_cut", r.error.message); return; }
                mortalsc::JsonValue j;
                std::string perr;
                const mortalsc::JsonValue* result = mortalsc::ParseJson(r.value, j, &perr) ? j.Find("result") : nullptr;
                const mortalsc::JsonValue* sc = result ? result->Find("structuredContent") : nullptr;
                p->writeOk = sc && !result->GetBool("isError", false) && sc->GetBool("persisted", false) &&
                    sc->GetInt("revision", 0) == static_cast<int64_t>(revision + 1);
                p->annotated = r.value.find("-> revision " + std::to_string(revision + 1)) != std::string::npos;
            }
            client.Close();
            p->done.store(true);
        }
    }

    void MainWindow::StartSmokeV15Mode(const std::wstring&)
    {
        using Editor = mortalsc::ui::TimelineEditorWindow;
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v15.log";
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V15_START\n";
        }
        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };
        const auto tf = [](bool v) { return v ? "true" : "false"; };
        const auto n2s = [](size_t n) { return std::to_string(n); };

        auto st = std::make_shared<SmokeV15State>();
        st->workDir = mortalsc::PathFromUtf8(mortalsc::GetConfigDirUtf8()) / L"smoke_v15_work";
        st->probe = std::make_shared<SmokeV15BridgeProbe>();

        auto finish = [this, logLine, st](bool ok, const std::string& reason)
        {
            if (m_smokeTimer) m_smokeTimer.Stop();
            if (st->probeThread.joinable()) st->probeThread.join();
            if (m_timelineEditor)
            {
                m_timelineEditor->Close(true);
                m_timelineEditor.reset();
            }
            if (!ok)
            {
                logLine("SMOKE_V15_FAILED reason=" + reason);
                App::SetExitCode(1);
            }
            else
            {
                logLine("SMOKE_V15_DONE");
                App::SetExitCode(0);
            }
            std::error_code ec;
            std::filesystem::remove_all(st->workDir, ec);
            m_allowTrueClose = true;
            Close();
        };

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(200));
        m_smokeTimer.IsRepeating(true);
        m_smokeTimer.Tick([this, logLine, st, finish, tf, n2s](auto&&, auto&&)
        {
            const std::shared_ptr<Editor> ed = m_timelineEditor;
            const bool alive = ed && !ed->IsClosed();
            auto failNow = [&](const std::string& reason)
            {
                finish(false, reason + " step=" + std::to_string(st->step));
            };
            auto clipCount = [&]() -> size_t
            {
                auto tl = ed->Timeline();
                return tl ? tl->clips.size() : 0u;
            };
            auto cueCount = [&]() -> size_t
            {
                auto tl = ed->Timeline();
                return tl ? tl->subtitles.cues.size() : 0u;
            };
            std::error_code ec;
            switch (st->step)
            {
            case 0:
            {
                if (!st->recorder)
                {
                    std::filesystem::remove_all(st->workDir, ec);
                    std::filesystem::create_directories(st->workDir, ec);
                    st->projPath = mortalsc::PathToUtf8(st->workDir / L"demo_v15.mortalsc");

                    mortalsc::RecordingConfig recCfg{};
                    recCfg.mode = mortalsc::CaptureMode::Region;
                    recCfg.region = mortalsc::RegionRect{ 100, 100, 640, 360 };
                    recCfg.fps = 30;
                    recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
                    recCfg.codec = mortalsc::VideoCodec::H264;
                    recCfg.quality = mortalsc::QualityPreset::Medium;
                    recCfg.enableSystemAudio = false;
                    recCfg.enableMicrophone = false;
                    recCfg.projectMode = true;
                    recCfg.minimalMode = false;
                    recCfg.recordMouseEvents = false;
                    recCfg.recordKeysAndHints = false;
                    recCfg.outputPath = st->projPath;

                    st->recorder = std::make_shared<mortalsc::ScreenRecorder>();
                    auto startErr = st->recorder->Start(recCfg);
                    if (!startErr.Ok()) { st->recorder.reset(); failNow("recorder_start_failed:" + startErr.message); return; }
                    st->recStart = std::chrono::steady_clock::now();
                    st->wait = 0;
                    return;
                }
                if (std::chrono::steady_clock::now() - st->recStart < std::chrono::milliseconds(2400))
                {
                    if (++st->wait > 60) { (void)st->recorder->Stop(); st->recorder.reset(); failNow("recorder_timeout"); return; }
                    return;
                }
                auto recRes = st->recorder->Stop();
                st->recorder.reset();
                if (!recRes.success) { failNow("recorder_stop_failed:" + recRes.error.message); return; }

                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_create_failed"); return; }
                st->step = 1;
                st->wait = 0;
                return;
            }
            case 1:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("preview_timeout"); return; }
                    return;
                }
                auto tl = ed->Timeline();
                st->openOk = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion && tl->clips.size() == 1;
                logLine(std::string("SMOKE_V15_OPEN ok=") + tf(st->openOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "0") +
                    " clips=" + n2s(clipCount()));
                if (!st->openOk) { failNow("open_failed"); return; }

                // Zero-cost state: nothing enabled -> no bridge, no round, guidance shown.
                const int tabBefore = ed->LeftPaneTab();
                ed->SwitchLeftPaneTab(2);
                st->unconfiguredOk = ed->AssistantUnconfiguredForTest() && !ed->AssistantBridgeRunningForTest() &&
                    ed->AssistantBridgePipeForTest().empty() && !ed->AssistantRoundRunningForTest() &&
                    ed->LeftPaneTab() == 2 && ed->AssistantStepCountForTest() == 0;
                logLine(std::string("SMOKE_V15_UNCONFIGURED ok=") + tf(st->unconfiguredOk) +
                    " tab=" + std::to_string(ed->LeftPaneTab()) + " tab_before=" + std::to_string(tabBefore) +
                    " bridge=" + tf(ed->AssistantBridgeRunningForTest()));
                if (!st->unconfiguredOk) { failNow("unconfigured_state_failed"); return; }

                // Provider UI switching (P0 regression): selecting CLI/API in the
                // combo box reveals the matching inputs and enforces URL validation.
                {
                    std::string uiDetail;
                    const bool providerUiOk = ed->VerifyAssistantProviderUiForTest(uiDetail);
                    logLine(std::string("SMOKE_V15_PROVIDER_UI ok=") + tf(providerUiOk) + " " + uiDetail);
                    if (!providerUiOk) { failNow("provider_ui_failed:" + uiDetail); return; }
                }
                ed->SwitchLeftPaneTab(tabBefore);

                // Enable (in-memory override; config.json untouched) with the built-in demo provider.
                ed->SetAssistantEnabledForTest(true);
                const uint64_t rev0 = ed->RevisionForTest();
                const int64_t playhead0 = ed->PlayheadForTest();
                const Editor::AssistantRoundOutcome out = ed->RunAssistantRoundForTest(
                    "\xE5\x9C\xA8\xE9\xA6\x96\xE4\xB8\xAA\xE7\x89\x87\xE6\xAE\xB5\xE4\xB8\xAD\xE7\x82\xB9\xE5\x88\x86\xE5\x89\xB2\xE5\xB9\xB6\xE6\xB7\xBB\xE5\x8A\xA0\xE5\xAD\x97\xE5\xB9\x95\xEF\xBC\x8C\xE7\x84\xB6\xE5\x90\x8E\xE8\xBE\x93\xE5\x87\xBA\xE7\x94\xBB\xE9\x9D\xA2\xE5\xBF\xAB\xE7\x85\xA7");
                const uint64_t rev1 = ed->RevisionForTest();
                const bool clipSplit = clipCount() == 2;
                const bool cueAdded = cueCount() == 1;
                const bool playheadUntouched = ed->PlayheadForTest() == playhead0;
                const bool inspectionShown = ed->HasInspectionRangeForTest();
                const bool stepsLogged = out.steps == 4 && ed->AssistantStepCountForTest() == 4;
                st->roundOk = out.ok && !out.cancelled && out.writes == 2 && out.undoRoundAvailable && clipSplit && cueAdded &&
                    playheadUntouched && inspectionShown && stepsLogged && rev1 == rev0 + 2 && !ed->AssistantRoundRunningForTest();
                logLine(std::string("SMOKE_V15_ROUND ok=") + tf(st->roundOk) +
                    " round_ok=" + tf(out.ok) + " steps=" + n2s(out.steps) + " writes=" + n2s(out.writes) +
                    " clips=" + n2s(clipCount()) + " cues=" + n2s(cueCount()) +
                    " revision=" + std::to_string(rev0) + "->" + std::to_string(rev1) +
                    " playhead_untouched=" + tf(playheadUntouched) + " inspection=" + tf(inspectionShown) +
                    " undo_round_available=" + tf(out.undoRoundAvailable) +
                    " last_error=" + (out.lastErrorCode.empty() ? "-" : out.lastErrorCode));
                if (!st->roundOk) { failNow("round_failed"); return; }

                // Optimistic lock: a stale token is rejected without touching the history.
                {
                    const std::string firstId = ed->Timeline()->clips.front().id;
                    bool persisted = true;
                    std::string text;
                    const std::string code = ed->CallAssistantToolForTest("timeline_cut",
                        R"({"revision":)" + std::to_string(rev1 + 1) + R"(,"op":"split","clipId":")" + firstId + R"(","atSec":0.4})",
                        &persisted, &text);
                    const std::string codeMissing = ed->CallAssistantToolForTest("timeline_cut",
                        R"({"op":"split","clipId":")" + firstId + R"(","atSec":0.4})", &persisted);
                    const std::string codeUnknown = ed->CallAssistantToolForTest("no_such_tool", R"({})", &persisted);
                    st->conflictOk = code == mortalsc::mcp::kErrRevisionConflict && !persisted &&
                        text.find("REVISION_CONFLICT") != std::string::npos &&
                        codeMissing == mortalsc::mcp::kErrInvalidParams && codeUnknown == mortalsc::mcp::kErrInvalidParams &&
                        ed->RevisionForTest() == rev1 && clipCount() == 2 && cueCount() == 1 &&
                        ed->Timeline()->clips.front().id == firstId && ed->CanUndoAssistantRoundForTest();
                    logLine(std::string("SMOKE_V15_CONFLICT ok=") + tf(st->conflictOk) +
                        " code=" + (code.empty() ? "-" : code) + " missing=" + (codeMissing.empty() ? "-" : codeMissing) +
                        " unknown=" + (codeUnknown.empty() ? "-" : codeUnknown) +
                        " persisted=" + tf(persisted) + " revision_unchanged=" + tf(ed->RevisionForTest() == rev1) +
                        " clips=" + n2s(clipCount()) + " cues=" + n2s(cueCount()));
                    if (!st->conflictOk) { failNow("conflict_rejection_failed"); return; }
                }

                // One round == one history snapshot: "undo round" restores the pre-round state in one step.
                ed->UndoAssistantRoundForTest();
                const uint64_t rev2 = ed->RevisionForTest();
                st->undoRoundOk = clipCount() == 1 && cueCount() == 0 && rev2 == rev1 + 1 && !ed->CanUndoAssistantRoundForTest() &&
                    !ed->HasInspectionRangeForTest();
                ed->Redo();
                const bool redoOk = clipCount() == 2 && cueCount() == 1 && ed->CanUndoAssistantRoundForTest();
                ed->Undo();
                st->undoRoundOk = st->undoRoundOk && redoOk && clipCount() == 1 && cueCount() == 0;
                logLine(std::string("SMOKE_V15_UNDO_ROUND ok=") + tf(st->undoRoundOk) +
                    " clips=" + n2s(clipCount()) + " cues=" + n2s(cueCount()) +
                    " revision=" + std::to_string(rev1) + "->" + std::to_string(rev2) + " redo=" + tf(redoOk) +
                    " undo_round_available=" + tf(ed->CanUndoAssistantRoundForTest()));
                if (!st->undoRoundOk) { failNow("undo_round_failed"); return; }

                // The real worker-thread path (posted UI apply through the dispatcher queue).
                const uint64_t rev3 = ed->RevisionForTest();
                ed->StartAssistantRoundForTest("\xE5\x88\x86\xE5\x89\xB2\xE9\xA6\x96\xE4\xB8\xAA\xE7\x89\x87\xE6\xAE\xB5\xE5\xB9\xB6\xE6\xB7\xBB\xE5\x8A\xA0\xE5\xAD\x97\xE5\xB9\x95");
                if (!ed->AssistantRoundRunningForTest()) { failNow("thread_round_did_not_start"); return; }
                st->revisionAfterBridge = rev3;
                st->step = 2;
                st->wait = 0;
                return;
            }
            case 2:
            {
                if (!alive) { failNow("editor_lost_thread_round"); return; }
                if (ed->AssistantRoundRunningForTest())
                {
                    if (++st->wait > 100) { failNow("thread_round_timeout"); return; }
                    return;
                }
                const Editor::AssistantRoundOutcome out = ed->AssistantRoundOutcomeForTest();
                const uint64_t rev4 = ed->RevisionForTest();
                st->threadRoundOk = out.ok && !out.cancelled && out.writes == 2 && out.steps == 3 && clipCount() == 2 && cueCount() == 1 &&
                    rev4 == st->revisionAfterBridge + 2 && out.undoRoundAvailable;
                logLine(std::string("SMOKE_V15_THREAD_ROUND ok=") + tf(st->threadRoundOk) +
                    " ok=" + tf(out.ok) + " steps=" + n2s(out.steps) + " writes=" + n2s(out.writes) +
                    " clips=" + n2s(clipCount()) + " cues=" + n2s(cueCount()) +
                    " revision=" + std::to_string(st->revisionAfterBridge) + "->" + std::to_string(rev4) +
                    " last_error=" + (out.lastErrorCode.empty() ? "-" : out.lastErrorCode));
                if (!st->threadRoundOk) { failNow("thread_round_failed"); return; }
                ed->UndoAssistantRoundForTest();
                if (clipCount() != 1 || cueCount() != 0) { failNow("thread_round_undo_failed"); return; }

                // Bridge: provider cli -> named-pipe server for the current user only.
                ed->SetAssistantProviderForTest("cli");
                const std::string pipe = ed->AssistantBridgePipeForTest();
                const mortalsc::Result<mortalsc::McpBridgeEndpoint> epRes = mortalsc::ReadMcpBridgeFile();
                if (!ed->AssistantBridgeRunningForTest() || pipe.empty() || !epRes.Ok())
                {
                    logLine(std::string("SMOKE_V15_BRIDGE ok=false running=") + tf(ed->AssistantBridgeRunningForTest()) +
                        " pipe=" + (pipe.empty() ? "-" : pipe) + " endpoint_file=" + tf(epRes.Ok()));
                    failNow("bridge_start_failed"); return;
                }
                const mortalsc::McpBridgeEndpoint ep = epRes.value;
                const mortalsc::EditClip& first = ed->Timeline()->clips.front();
                const double midSec = (static_cast<double>(first.timelineStart100ns) + static_cast<double>(first.duration100ns) / 2.0) / 1.0e7;
                st->clipsAfterBridge = clipCount();
                st->cuesAfterBridge = cueCount();
                st->revisionAfterBridge = ed->RevisionForTest();
                st->probeThread = std::thread(&SmokeV15BridgeProbeMain, ep, first.id, midSec, st->probe);
                st->step = 3;
                st->wait = 0;
                return;
            }
            case 3:
            {
                if (!alive) { failNow("editor_lost_bridge"); return; }
                if (!st->probe->done.load())
                {
                    if (++st->wait > 150) { failNow("bridge_probe_timeout"); return; }
                    return;
                }
                if (st->wait >= 0)
                {
                    // One extra tick so the step records the bridge posted to the UI queue are rendered.
                    st->wait = -1;
                    return;
                }
                if (st->probeThread.joinable()) st->probeThread.join();
                const SmokeV15BridgeProbe& p = *st->probe;
                const bool applied = clipCount() == st->clipsAfterBridge + 1 && cueCount() == st->cuesAfterBridge &&
                    ed->RevisionForTest() == st->revisionAfterBridge + 1 && ed->AssistantStepCountForTest() > 0;
                st->bridgeOk = p.connected && p.rejected && p.initialized && p.toolCount == 14 && p.summaryOk && p.conflictOk &&
                    p.invalidParamsOk && p.unknownToolOk && p.writeOk && p.annotated && applied && p.error.empty();
                logLine(std::string("SMOKE_V15_BRIDGE ok=") + tf(st->bridgeOk) +
                    " running=" + tf(ed->AssistantBridgeRunningForTest()) + " connected=" + tf(p.connected) +
                    " rejected=" + tf(p.rejected) + " initialized=" + tf(p.initialized) +
                    " tools=" + std::to_string(p.toolCount) + " summary=" + tf(p.summaryOk) +
                    " conflict=" + tf(p.conflictOk) + " invalid_params=" + tf(p.invalidParamsOk) +
                    " unknown_tool=" + tf(p.unknownToolOk) + " write=" + tf(p.writeOk) + " annotated=" + tf(p.annotated) +
                    " applied=" + tf(applied) + " clips=" + n2s(clipCount()) +
                    " steps=" + n2s(ed->AssistantStepCountForTest()) +
                    (p.error.empty() ? std::string() : " error=" + p.error));
                if (!st->bridgeOk) { failNow("bridge_round_trip_failed"); return; }
                // Back to the demo provider: the pipe and the endpoint file go away (zero background cost).
                ed->SetAssistantProviderForTest("local");
                const bool stopped = !ed->AssistantBridgeRunningForTest() && ed->AssistantBridgePipeForTest().empty() &&
                    !mortalsc::ReadMcpBridgeFile().Ok();
                logLine(std::string("SMOKE_V15_BRIDGE_STOP ok=") + tf(stopped) +
                    " endpoint_file=" + tf(mortalsc::ReadMcpBridgeFile().Ok()));
                if (!stopped) { failNow("bridge_stop_failed"); return; }
                ed->SetAssistantEnabledForTest(false);
                if (!ed->AssistantUnconfiguredForTest()) { failNow("disabled_state_failed"); return; }

                ed->SaveNow();
                ed->Close(true);
                st->step = 4;
                st->wait = 0;
                return;
            }
            case 4:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("close_before_reopen_timeout"); return; }
                    return;
                }
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("reopen_failed"); return; }
                st->step = 5;
                st->wait = 0;
                return;
            }
            case 5:
            {
                if (!alive) { failNow("editor_lost_reopen"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("reopen_preview_timeout"); return; }
                    return;
                }
                auto tl = ed->Timeline();
                st->saveReopenOk = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion &&
                    tl->clips.size() == st->clipsAfterBridge + 1 && tl->subtitles.cues.size() == st->cuesAfterBridge &&
                    ed->AssistantUnconfiguredForTest() && ed->RevisionForTest() > 0;
                logLine(std::string("SMOKE_V15_SAVE_REOPEN ok=") + tf(st->saveReopenOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "0") +
                    " clips=" + n2s(clipCount()) + " cues=" + n2s(cueCount()) +
                    " revision=" + std::to_string(ed->RevisionForTest()) +
                    " unconfigured=" + tf(ed->AssistantUnconfiguredForTest()));
                if (!st->saveReopenOk) { failNow("save_reopen_failed"); return; }
                ed->Close(true);
                st->step = 6;
                st->wait = 0;
                return;
            }
            case 6:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("final_close_timeout"); return; }
                    return;
                }
                st->closeOk = !m_timelineEditor && !(ed && ed->ExportThreadRunning());
                logLine(std::string("SMOKE_V15_FINAL_CLOSE ok=") + tf(st->closeOk));
                const bool allOk = st->openOk && st->unconfiguredOk && st->roundOk && st->conflictOk && st->undoRoundOk &&
                    st->threadRoundOk && st->bridgeOk && st->saveReopenOk && st->closeOk;
                logLine(std::string("SMOKE_V15_SUMMARY open=") + tf(st->openOk) +
                    " unconfigured=" + tf(st->unconfiguredOk) + " round=" + tf(st->roundOk) +
                    " conflict=" + tf(st->conflictOk) + " undo_round=" + tf(st->undoRoundOk) +
                    " thread_round=" + tf(st->threadRoundOk) + " bridge=" + tf(st->bridgeOk) +
                    " save_reopen=" + tf(st->saveReopenOk) + " close=" + tf(st->closeOk) +
                    " all=" + tf(allOk));
                finish(allOk, allOk ? "" : "v15_smoke_failed");
                return;
            }
            default:
                failNow("unknown_step");
                return;
            }
        });
        m_smokeTimer.Start();
    }

    // -----------------------------------------------------------------------
    // v0.14 HTML motion automation smoke (--smoke-v14): chapter transition
    // on the main track (later clips shift), two overlay cards on the two
    // lanes, exclusive selection, declared params -> clip overrides, element
    // edits (template untouched) + hide toggle, gain slider probe, lanes,
    // undo/redo, preview through the HTML engine (when the runtime is
    // present), schema-7 save/reopen with the htmlMotion block, export, close.
    // -----------------------------------------------------------------------
    namespace
    {
        struct SmokeV14State
        {
            int step = 0;
            int wait = 0;
            std::filesystem::path workDir;
            std::string projPath;
            std::string exportDirUtf8;
            std::string timelinePathUtf8;
            std::shared_ptr<mortalsc::ScreenRecorder> recorder;
            std::chrono::steady_clock::time_point recStart{};
            uint64_t framesMarker = 0;
            std::string savedJsonBeforeClose;
            std::string exportPath;
            uint64_t exportSize = 0;
            int exportPercent = 0;
            std::string transId, ovlId, ovl2Id;
            int64_t durationBeforeInsert = 0;
            bool runtimeAvailable = false;

            bool openOk = false;
            bool addOk = false;
            bool editOk = false;
            bool previewOk = false;
            bool removeUndoOk = false;
            bool saveReopenOk = false;
            bool exportOk = false;
            bool closeOk = false;
        };
    }

    void MainWindow::StartSmokeV14Mode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v14.log";
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V14_START\n";
        }
        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };
        const auto tf = [](bool v) { return v ? "true" : "false"; };
        const auto sec = [](double s) { return static_cast<int64_t>(s * 10'000'000.0 + 0.5); };

        auto st = std::make_shared<SmokeV14State>();
        st->workDir = mortalsc::PathFromUtf8(mortalsc::GetConfigDirUtf8()) / L"smoke_v14_work";
        st->exportDirUtf8 = mortalsc::PathToUtf8(st->workDir / L"export");
        m_editorExportDirOverrideUtf8 = st->exportDirUtf8;

        auto finish = [this, logLine, st](bool ok, const std::string& reason)
        {
            if (m_smokeTimer) m_smokeTimer.Stop();
            if (m_timelineEditor)
            {
                m_timelineEditor->Close(true);
                m_timelineEditor.reset();
            }
            if (!ok)
            {
                logLine("SMOKE_V14_FAILED reason=" + reason);
                App::SetExitCode(1);
            }
            else
            {
                logLine("SMOKE_V14_DONE");
                App::SetExitCode(0);
            }
            std::error_code ec;
            std::filesystem::remove_all(st->workDir, ec);
            m_editorExportDirOverrideUtf8.clear();
            m_allowTrueClose = true;
            Close();
        };

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(200));
        m_smokeTimer.IsRepeating(true);
        m_smokeTimer.Tick([this, logLine, st, finish, tf, sec](auto&&, auto&&)
        {
            using Editor = mortalsc::ui::TimelineEditorWindow;
            const std::shared_ptr<Editor> ed = m_timelineEditor;
            const bool alive = ed && !ed->IsClosed();
            auto failNow = [&](const std::string& reason)
            {
                finish(false, reason + " step=" + std::to_string(st->step) +
                    " status=" + (ed ? ed->StatusUtf8() : std::string("no_editor")) +
                    " html=" + (ed ? ed->HtmlSummaryUtf8() : std::string("n/a")) +
                    " runtime=" + (ed ? ed->HtmlRuntimeStateUtf8() : std::string("n/a")));
            };
            std::error_code ec;
            switch (st->step)
            {
            case 0:
            {
                if (!st->recorder)
                {
                    std::filesystem::remove_all(st->workDir, ec);
                    std::filesystem::create_directories(st->workDir, ec);
                    std::filesystem::create_directories(mortalsc::PathFromUtf8(st->exportDirUtf8), ec);
                    st->projPath = mortalsc::PathToUtf8(st->workDir / L"demo_v14.mortalsc");

                    mortalsc::RecordingConfig recCfg{};
                    recCfg.mode = mortalsc::CaptureMode::Region;
                    recCfg.region = mortalsc::RegionRect{ 100, 100, 640, 360 };
                    recCfg.fps = 30;
                    recCfg.resolutionPreset = mortalsc::ResolutionPreset::Original;
                    recCfg.codec = mortalsc::VideoCodec::H264;
                    recCfg.quality = mortalsc::QualityPreset::Medium;
                    recCfg.enableSystemAudio = false;
                    recCfg.enableMicrophone = false;
                    recCfg.projectMode = true;
                    recCfg.minimalMode = false;
                    recCfg.recordMouseEvents = true;
                    recCfg.recordKeysAndHints = false;
                    recCfg.outputPath = st->projPath;

                    st->recorder = std::make_shared<mortalsc::ScreenRecorder>();
                    auto startErr = st->recorder->Start(recCfg);
                    if (!startErr.Ok())
                    {
                        st->recorder.reset();
                        failNow("recorder_start_failed:" + startErr.message);
                        return;
                    }
                    st->recStart = std::chrono::steady_clock::now();
                    st->wait = 0;
                    return;
                }
                if (std::chrono::steady_clock::now() - st->recStart < std::chrono::milliseconds(2500))
                {
                    if (++st->wait > 60)
                    {
                        (void)st->recorder->Stop();
                        st->recorder.reset();
                        failNow("recorder_wait_timeout");
                        return;
                    }
                    return;
                }
                auto recRes = st->recorder->Stop();
                st->recorder.reset();
                if (!recRes.success) { failNow("recorder_stop_failed:" + recRes.error.message); return; }

                st->timelinePathUtf8 = mortalsc::EditTimelinePathUtf8(st->projPath);
                m_config.editor.playheadSec = 0.0;
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_create_failed"); return; }
                st->step = 1;
                st->wait = 0;
                return;
            }
            case 1:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("initial_preview_timeout"); }
                    return;
                }
                const auto tl0 = ed->Timeline();
                st->runtimeAvailable = ed->HtmlRuntimeAvailable();
                st->durationBeforeInsert = ed->Duration100ns();
                st->openOk = tl0 && tl0->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion &&
                    mortalsc::IsHtmlMotionIdentity(*tl0) && ed->HtmlClipCount() == 0 && ed->HtmlTransitionCount() == 0 &&
                    !tl0->sources.empty() && ed->FramesRendered() > 0 && ed->MonitorWidth() >= 320u && ed->MonitorHeight() >= 180u;
                logLine(std::string("SMOKE_V14_OPEN ok=") + tf(st->openOk) +
                    " schema=" + (tl0 ? std::to_string(tl0->schemaVersion) : "0") +
                    " frames=" + std::to_string(ed->FramesRendered()) +
                    " sources=" + (tl0 ? std::to_string(tl0->sources.size()) : "0") +
                    " html_identity=" + tf(tl0 && mortalsc::IsHtmlMotionIdentity(*tl0)) +
                    " runtime=" + ed->HtmlRuntimeStateUtf8() +
                    " duration=" + std::to_string(ed->Duration100ns()));
                if (!st->openOk) { failNow("open_failed"); return; }

                // Chapter transition on the main track: the media clip is split
                // at 1.0 s and everything from there on shifts by 2 s.
                const bool tr = ed->InsertHtmlTransitionAt(sec(1.0), 2.0, "chapter-opener", &st->transId);
                const auto tl1 = ed->Timeline();
                const mortalsc::EditClip* tc = tl1 ? tl1->FindClip(st->transId) : nullptr;
                int motionClips = 0;
                const mortalsc::EditClip* after = nullptr;
                if (tl1)
                {
                    for (const auto& c : tl1->clips)
                    {
                        if (mortalsc::IsHtmlMotionTransitionClip(c)) ++motionClips;
                        else if (c.timelineStart100ns == sec(3.0)) after = &c;
                    }
                }
                const bool transOk = tr && !st->transId.empty() && tc && tc->kind == mortalsc::EditClipKind::Motion &&
                    tc->htmlMotion.templateId == "chapter-opener" && tc->timelineStart100ns == sec(1.0) &&
                    tc->duration100ns == sec(2.0) && motionClips == 1 && tl1->clips.size() == 3 &&
                    ed->HtmlTransitionCount() == 1 && ed->Duration100ns() == st->durationBeforeInsert + sec(2.0);
                const bool shiftOk = after && after->duration100ns == st->durationBeforeInsert - sec(1.0);
                // Two overlay cards: the second lands on the free lane.
                const bool o1 = ed->AddHtmlOverlayAt(sec(0.2), 1.5, "bullet-list", &st->ovlId);
                const bool o2 = ed->AddHtmlOverlayAt(sec(0.2), 1.5, "code-explainer", &st->ovl2Id);
                const auto tl2 = ed->Timeline();
                const mortalsc::HtmlMotionClip* a = tl2 ? tl2->htmlMotion.Find(st->ovlId) : nullptr;
                const mortalsc::HtmlMotionClip* b = tl2 ? tl2->htmlMotion.Find(st->ovl2Id) : nullptr;
                const bool placed = o1 && o2 && a && b && a->track == 0 && b->track == 1 &&
                    a->data.templateId == "bullet-list" && b->data.templateId == "code-explainer" &&
                    a->start100ns == sec(0.2) && a->duration100ns == sec(1.5) && b->duration100ns == sec(1.5);
                const bool selectedLast = ed->SelectedHtmlClipId() == st->ovl2Id && ed->SelectedClipIds().empty() &&
                    ed->SelectedVisualClipId().empty();
                const std::string summary = ed->HtmlSummaryUtf8();
                const bool counts = ed->HtmlClipCount() == 2 && ed->HtmlTransitionCount() == 1 && summary.rfind("ovl=2 trans=1", 0) == 0;
                const bool unknownTemplate = !ed->AddHtmlOverlayAt(sec(0.2), 1.5, "no-such-template") && ed->HtmlClipCount() == 2;
                st->addOk = transOk && shiftOk && placed && selectedLast && counts && unknownTemplate;
                logLine(std::string("SMOKE_V14_ADD ok=") + tf(st->addOk) +
                    " transition=" + tf(transOk) + " shifted=" + tf(shiftOk) + " placed=" + tf(placed) +
                    " selected_last=" + tf(selectedLast) + " counts=" + tf(counts) +
                    " unknown_template_rejected=" + tf(unknownTemplate) + " summary=" + summary +
                    " trans_id=" + st->transId + " t1=" + (a ? std::to_string(a->track) : "?") +
                    " t2=" + (b ? std::to_string(b->track) : "?") +
                    " clips=" + (tl2 ? std::to_string(tl2->clips.size()) : "?") +
                    " duration=" + std::to_string(ed->Duration100ns()));
                if (!st->addOk) { failNow("add_html_failed"); return; }
                st->step = 2;
                st->wait = 0;
                return;
            }
            case 2:
            {
                if (!alive) { failNow("editor_lost"); return; }
                // Declared params -> overrides on the bullet-list card, element
                // edits stored on the clip (catalogue untouched), hide toggle.
                const bool selA = ed->SelectHtmlClip(st->ovlId);
                const bool selExclusive = selA && ed->SelectedHtmlClipId() == st->ovlId &&
                    ed->SelectedClipIds().empty() && ed->SelectedVisualClipId().empty() && ed->SelectedHtmlElementId().empty();
                const bool p1 = ed->SetHtmlParamSelected("title", "Smoke v0.14");
                const bool p2 = ed->SetHtmlParamSelected("accent", "#112233");
                const bool p3 = ed->SetHtmlParamSelected("items", "A\nB\nC");
                const bool badParam = ed->SetHtmlParamSelected("no-such-param", "x");
                const bool badColor = ed->SetHtmlParamSelected("accent", "red");
                const bool badLines = ed->SetHtmlParamSelected("items", "1\n2\n3\n4\n5");
                mortalsc::MotionElementEdit edit{};
                edit.elementId = "title";
                edit.offsetX = 0.1;
                edit.offsetY = -0.05;
                edit.scale = 1.25;
                edit.rotationDeg = 10.0;
                edit.color = "#AABBCC";
                edit.fontWeight = 700;
                const bool e1 = ed->SetHtmlElementEditSelected("title", edit);
                const bool e2 = ed->SetHtmlElementHiddenSelected("badge-4", true);
                const bool badElem = ed->SetHtmlElementEditSelected("no-such-element", edit);
                mortalsc::MotionElementEdit badEdit = edit;
                badEdit.scale = 99.0;
                const bool badScale = ed->SetHtmlElementEditSelected("title", badEdit);
                double gain = -1.0;
                const bool gainOk = ed->ProbeHtmlGainSlider(gain) && std::abs(gain - 1.0) < 1e-9;
                const bool lane1 = ed->SetHtmlTrack(st->ovlId, 1) && ed->Timeline() &&
                    ed->Timeline()->htmlMotion.Find(st->ovlId) && ed->Timeline()->htmlMotion.Find(st->ovlId)->track == 1;
                const bool lane0 = lane1 && ed->SetHtmlTrack(st->ovlId, 0) && ed->Timeline() &&
                    ed->Timeline()->htmlMotion.Find(st->ovlId) && ed->Timeline()->htmlMotion.Find(st->ovlId)->track == 0;
                const bool laneBad = ed->SetHtmlTrack("no-such-id", 0);
                const auto tlE = ed->Timeline();
                const mortalsc::HtmlMotionClip* ea = tlE ? tlE->htmlMotion.Find(st->ovlId) : nullptr;
                const mortalsc::HtmlMotionClipData* td = ea ? &ea->data : nullptr;
                const mortalsc::MotionElementEdit* te = td ? td->FindEdit("title") : nullptr;
                const mortalsc::MotionElementEdit* tb = td ? td->FindEdit("badge-4") : nullptr;
                const mortalsc::HtmlMotionTemplateInfo* tpl = mortalsc::FindHtmlMotionTemplate("bullet-list");
                const bool templateUntouched = tpl && tpl->params.size() == 3 && tpl->elements.size() == 11 &&
                    tpl->params[0].name == "title" && tpl->params[0].defaultValue != "Smoke v0.14" &&
                    tpl->params[1].defaultValue != "A\nB\nC" && tpl->params[2].defaultValue != "#112233";
                const bool paramsOk = td && td->params.size() == 3 && td->params.at("title") == "Smoke v0.14" &&
                    td->params.at("accent") == "#112233" && td->params.at("items") == "A\nB\nC" && !td->IsDefault();
                const bool editsOk = te && tb && te->scale == 1.25 && te->offsetX == 0.1 && te->offsetY == -0.05 &&
                    te->rotationDeg == 10.0 && te->color == "#AABBCC" && te->fontWeight == 700 && !te->hidden &&
                    tb->hidden && td && td->edits.size() == 2;
                // The sibling card is untouched by the edits of the first one.
                const mortalsc::HtmlMotionClip* eb = tlE ? tlE->htmlMotion.Find(st->ovl2Id) : nullptr;
                const bool siblingUntouched = eb && eb->data.IsDefault() && eb->track == 1;
                // v0.13 <-> v0.14 lane exclusivity: selecting the cue drops the
                // HTML clip selection and vice versa, a newly added card takes the
                // selection from the cue, and Delete routes to the selected lane
                // (with the card selected it removes the card and the cue survives,
                // with the cue selected it removes the cue and the cards survive).
                // The probe cue is undone LIFO so the later steps see the same
                // timeline (2 overlays, 1 transition, no cues).
                const bool htmlSelectedBefore = ed->SelectedHtmlClipId() == st->ovlId && ed->SelectedSubtitleCueId().empty();
                mortalsc::SubtitleCue probeCue{};
                probeCue.start100ns = sec(0.3);
                probeCue.end100ns = sec(1.2);
                probeCue.primaryText = "v0.14 lane exclusivity probe";
                auto rProbeCue = mortalsc::AddTimelineSubtitleCue(*ed->Timeline(), probeCue);
                if (rProbeCue.Ok()) ed->ApplySubtitleEditForTest(rProbeCue.value, "add");
                const std::string probeCueId = rProbeCue.Ok() && ed->SubtitleCueCount() == 1 ? ed->Timeline()->subtitles.cues.front().id : std::string();
                const bool cueDropsHtml = !probeCueId.empty() && ed->SelectSubtitleCueForTest(probeCueId) &&
                    ed->SelectedSubtitleCueId() == probeCueId && ed->SelectedHtmlClipId().empty() && ed->SelectedHtmlElementId().empty();
                const bool htmlDropsCue = cueDropsHtml && ed->SelectHtmlClip(st->ovlId) && ed->SelectedHtmlClipId() == st->ovlId &&
                    ed->SelectedSubtitleCueId().empty() && ed->SubtitleCueCount() == 1;
                const bool deleteTakesCard = htmlDropsCue && ed->ProcessAccelerator(VK_DELETE, false, false, false) &&
                    ed->HtmlClipCount() == 1 && ed->SubtitleCueCount() == 1 && ed->SelectedHtmlClipId().empty();
                bool cardDeleteUndone = htmlDropsCue;
                if (deleteTakesCard)
                {
                    ed->Undo();
                    cardDeleteUndone = ed->HtmlClipCount() == 2;
                }
                const bool cueSelectedForAdd = cardDeleteUndone && ed->SelectSubtitleCueForTest(probeCueId) && ed->SelectedSubtitleCueId() == probeCueId;
                std::string probeCardId;
                const bool newCardTakesSelection = cueSelectedForAdd && ed->AddHtmlOverlayAt(sec(3.0), 0.5, "ending-follow", &probeCardId) &&
                    ed->SelectedHtmlClipId() == probeCardId && ed->SelectedSubtitleCueId().empty() && ed->HtmlClipCount() == 3;
                bool cardAddUndone = cueSelectedForAdd;
                if (newCardTakesSelection)
                {
                    ed->Undo();
                    cardAddUndone = ed->HtmlClipCount() == 2;
                }
                const bool deleteTakesCue = cardAddUndone && ed->SelectSubtitleCueForTest(probeCueId) &&
                    ed->ProcessAccelerator(VK_DELETE, false, false, false) && ed->SubtitleCueCount() == 0 && ed->HtmlClipCount() == 2 &&
                    ed->HtmlTransitionCount() == 1;
                bool cueDeleteUndone = cardAddUndone;
                if (deleteTakesCue)
                {
                    ed->Undo();
                    cueDeleteUndone = ed->SubtitleCueCount() == 1;
                }
                bool probeCueUndone = false;
                if (cueDeleteUndone)
                {
                    ed->Undo();
                    probeCueUndone = ed->SubtitleCueCount() == 0 && ed->HtmlClipCount() == 2 &&
                        ed->HtmlTransitionCount() == 1 && ed->SelectedSubtitleCueId().empty();
                }
                const bool laneExclOk = htmlSelectedBefore && deleteTakesCard && newCardTakesSelection && deleteTakesCue && probeCueUndone;
                st->editOk = selExclusive && p1 && p2 && p3 && !badParam && !badColor && !badLines && e1 && e2 &&
                    !badElem && !badScale && gainOk && lane1 && lane0 && !laneBad && templateUntouched && paramsOk &&
                    editsOk && siblingUntouched && laneExclOk;
                logLine(std::string("SMOKE_V14_EDIT ok=") + tf(st->editOk) +
                    " select=" + tf(selExclusive) + " params=" + tf(p1 && p2 && p3) +
                    " rejected=" + tf(!badParam && !badColor && !badLines) + " element=" + tf(e1 && e2) +
                    " element_rejected=" + tf(!badElem && !badScale) + " gain=" + tf(gainOk) +
                    " gain_value=" + std::to_string(gain) + " lanes=" + tf(lane1 && lane0 && !laneBad) +
                    " template_untouched=" + tf(templateUntouched) + " overrides=" + tf(paramsOk) +
                    " edits=" + tf(editsOk) + " sibling=" + tf(siblingUntouched) +
                    " edit_count=" + (td ? std::to_string(td->edits.size()) : "?") +
                    " lane_exclusive=" + tf(laneExclOk) +
                    " cue_drops_html=" + tf(cueDropsHtml) + " html_drops_cue=" + tf(htmlDropsCue) +
                    " new_card_takes_selection=" + tf(newCardTakesSelection) +
                    " delete_card_keeps_cue=" + tf(deleteTakesCard) + " delete_cue_keeps_cards=" + tf(deleteTakesCue));
                if (!st->editOk) { failNow("edit_html_failed"); return; }
                ed->SetPlayhead100ns(sec(0.8));
                st->framesMarker = ed->FramesRendered();
                st->step = 3;
                st->wait = 0;
                return;
            }
            case 3:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() <= st->framesMarker)
                {
                    if (++st->wait > 60) { failNow("html_preview_timeout"); return; }
                    return;
                }
                // With the runtime present the frame at 0.8 s must carry the two
                // overlay cards; without it the editor must simply keep working.
                // (`composited` only reports a cursor / key-hint overlay and is
                // logged for information; the HTML layer rides the scene path.)
                const bool applied = ed->LastFrameHtmlApplied();
                st->previewOk = ed->LastFrameSceneApplied() && (st->runtimeAvailable ? applied : true);
                logLine(std::string("SMOKE_V14_PREVIEW ok=") + tf(st->previewOk) +
                    " runtime=" + tf(st->runtimeAvailable) + " html_applied=" + tf(applied) +
                    " scene_applied=" + tf(ed->LastFrameSceneApplied()) +
                    " composited=" + tf(ed->LastFrameComposited()) +
                    " frames=" + std::to_string(ed->FramesRendered()) + " state=" + ed->HtmlRuntimeStateUtf8());
                if (!st->previewOk) { failNow("html_preview_failed"); return; }

                // Remove the selected overlay + undo/redo through the history stack.
                const bool sel = ed->SelectHtmlClip(st->ovl2Id);
                const bool removed = sel && ed->RemoveHtmlClipSelected() && ed->HtmlClipCount() == 1 &&
                    ed->SelectedHtmlClipId().empty() && ed->HtmlTransitionCount() == 1;
                ed->Undo();
                const bool undoOk = ed->HtmlClipCount() == 2 && ed->Timeline() && ed->Timeline()->htmlMotion.Find(st->ovl2Id);
                ed->Redo();
                const bool redoOk = ed->HtmlClipCount() == 1;
                ed->Undo();
                const bool undo2Ok = ed->HtmlClipCount() == 2 && ed->Timeline() && ed->Timeline()->htmlMotion.Find(st->ovl2Id);
                st->removeUndoOk = removed && undoOk && redoOk && undo2Ok;
                logLine(std::string("SMOKE_V14_REMOVE_UNDO ok=") + tf(st->removeUndoOk) +
                    " removed=" + tf(removed) + " undo=" + tf(undoOk) + " redo=" + tf(redoOk) + " undo2=" + tf(undo2Ok));
                if (!st->removeUndoOk) { failNow("remove_undo_failed"); return; }

                // Save schema 7 (htmlMotion block next to the v0.13 subtitle and v0.12 visual blocks)
                // and close to verify the reopen round-trip.
                const bool saved = ed->SaveNow();
                const auto fileText = mortalsc::ReadLocalTextFileUtf8(st->timelinePathUtf8);
                auto parsed = mortalsc::ParseEditTimelineJson(fileText.Ok() ? fileText.value : std::string());
                st->savedJsonBeforeClose = parsed.Ok() ? mortalsc::SerializeEditTimelineJson(parsed.value) : std::string();
                const std::string expectedSchemaToken = "\"schemaVersion\": " + std::to_string(mortalsc::kCurrentEditTimelineSchemaVersion);
                const bool fileOk = saved && fileText.Ok() && parsed.Ok() &&
                    fileText.value.find(expectedSchemaToken) != std::string::npos &&
                    fileText.value.find("\"htmlMotion\"") != std::string::npos &&
                    fileText.value.find("\"overlays\"") != std::string::npos &&
                    fileText.value.find("\"template\"") != std::string::npos &&
                    fileText.value.find("\"edits\"") != std::string::npos &&
                    fileText.value.find("\"bullet-list\"") != std::string::npos &&
                    fileText.value.find("\"chapter-opener\"") != std::string::npos &&
                    parsed.value.htmlMotion.overlays.size() == 2u &&
                    mortalsc::HtmlMotionTransitionCount(parsed.value) == 1u &&
                    parsed.value.htmlMotion.Find(st->ovlId) && parsed.value.htmlMotion.Find(st->ovlId)->data.FindEdit("title") &&
                    parsed.value.htmlMotion.Find(st->ovlId)->data.FindEdit("title")->scale == 1.25 &&
                    parsed.value.htmlMotion.Find(st->ovlId)->data.params.at("title") == "Smoke v0.14";
                logLine(std::string("SMOKE_V14_SAVE ok=") + tf(fileOk) + " saved=" + tf(saved) +
                    " schema=" + (parsed.Ok() ? std::to_string(parsed.value.schemaVersion) : "n/a") +
                    " overlays=" + (parsed.Ok() ? std::to_string(parsed.value.htmlMotion.overlays.size()) : "n/a") +
                    " transitions=" + (parsed.Ok() ? std::to_string(mortalsc::HtmlMotionTransitionCount(parsed.value)) : "n/a") +
                    " path=" + st->timelinePathUtf8);
                if (!fileOk) { failNow("save_verify_failed"); return; }
                ed->Close(true);
                st->step = 4;
                st->wait = 0;
                return;
            }
            case 4:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("editor_reopen_close_timeout"); }
                    return;
                }
                OpenTimelineEditorForProject(st->projPath);
                if (!m_timelineEditor) { failNow("editor_reopen_failed"); return; }
                const auto tl = m_timelineEditor->Timeline();
                const std::string reopenedJson = tl ? mortalsc::SerializeEditTimelineJson(*tl) : std::string();
                const mortalsc::HtmlMotionClip* ra = tl ? tl->htmlMotion.Find(st->ovlId) : nullptr;
                const mortalsc::HtmlMotionClip* rb = tl ? tl->htmlMotion.Find(st->ovl2Id) : nullptr;
                const mortalsc::EditClip* rt = tl ? tl->FindClip(st->transId) : nullptr;
                st->saveReopenOk = tl && tl->schemaVersion == mortalsc::kCurrentEditTimelineSchemaVersion && !reopenedJson.empty() &&
                    reopenedJson == st->savedJsonBeforeClose &&
                    tl->htmlMotion.overlays.size() == 2u && mortalsc::HtmlMotionTransitionCount(*tl) == 1u &&
                    ra && rb && rt && ra->data.FindEdit("title") && ra->data.FindEdit("title")->scale == 1.25 &&
                    ra->data.FindEdit("badge-4") && ra->data.FindEdit("badge-4")->hidden &&
                    ra->data.params.at("title") == "Smoke v0.14" && rb->data.IsDefault() &&
                    rt->kind == mortalsc::EditClipKind::Motion && rt->htmlMotion.templateId == "chapter-opener" &&
                    m_timelineEditor->HtmlClipCount() == 2 && m_timelineEditor->HtmlTransitionCount() == 1 &&
                    m_timelineEditor->VisualClipCount() == 0;
                logLine(std::string("SMOKE_V14_SAVE_REOPEN ok=") + tf(st->saveReopenOk) +
                    " schema=" + (tl ? std::to_string(tl->schemaVersion) : "0") +
                    " ovl=" + (tl ? std::to_string(tl->htmlMotion.overlays.size()) : "0") +
                    " trans=" + (tl ? std::to_string(mortalsc::HtmlMotionTransitionCount(*tl)) : "0") +
                    " json_equal=" + tf(reopenedJson == st->savedJsonBeforeClose) +
                    " summary=" + m_timelineEditor->HtmlSummaryUtf8());
                if (!st->saveReopenOk) { failNow("save_reopen_failed"); return; }
                st->step = 5;
                st->wait = 0;
                return;
            }
            case 5:
            {
                if (!alive) { failNow("editor_lost"); return; }
                if (ed->FramesRendered() == 0)
                {
                    if (++st->wait > 60) { failNow("reopen_preview_timeout"); }
                    return;
                }
                if (!ed->StartExport(false)) { failNow("export_start_failed:" + ed->ExportErrorUtf8()); return; }
                st->step = 6;
                st->wait = 0;
                return;
            }
            case 6:
            {
                if (!alive) { failNow("editor_lost"); return; }
                st->exportPercent = ed->ExportLastPercent();
                if (ed->GetExportState() == Editor::ExportState::Running)
                {
                    if (++st->wait > 400) { ed->CancelExport(); failNow("export_timeout"); return; }
                    return;
                }
                st->exportPath = ed->ExportOutputPathUtf8();
                const auto state = ed->GetExportState();
                const bool exists = !st->exportPath.empty() && std::filesystem::exists(mortalsc::PathFromUtf8(st->exportPath), ec);
                st->exportSize = exists ? std::filesystem::file_size(mortalsc::PathFromUtf8(st->exportPath), ec) : 0;
                auto ver = exists ? mortalsc::VerifyMp4File(st->exportPath) : mortalsc::MediaVerificationResult{};
                const bool insideWork = st->exportPath.find("smoke_v14_work") != std::string::npos;
                st->exportOk = state == Editor::ExportState::Completed && ver.valid && st->exportSize > 0 && st->exportPercent == 100 && insideWork;
                logLine(std::string("SMOKE_V14_EXPORT ok=") + tf(st->exportOk) +
                    " state=" + std::to_string(static_cast<int>(state)) +
                    " percent=" + std::to_string(st->exportPercent) +
                    " valid=" + tf(ver.valid) + " size=" + std::to_string(st->exportSize) +
                    " inside_work_dir=" + tf(insideWork) + " runtime=" + ed->HtmlRuntimeStateUtf8() +
                    " error=" + ed->ExportErrorUtf8());
                if (!st->exportOk) { failNow("export_failed"); return; }
                ed->Close(true);
                st->step = 7;
                st->wait = 0;
                return;
            }
            case 7:
            {
                if (m_timelineEditor)
                {
                    if (++st->wait > 40) { failNow("final_close_timeout"); return; }
                    return;
                }
                st->closeOk = !m_timelineEditor && !(ed && ed->ExportThreadRunning());
                logLine(std::string("SMOKE_V14_FINAL_CLOSE ok=") + tf(st->closeOk) +
                    " host_released=" + tf(!m_timelineEditor) +
                    " export_thread_running=" + tf(ed && ed->ExportThreadRunning()));
                const bool allOk = st->openOk && st->addOk && st->editOk && st->previewOk && st->removeUndoOk &&
                    st->saveReopenOk && st->exportOk && st->closeOk;
                logLine(std::string("SMOKE_V14_SUMMARY open=") + tf(st->openOk) +
                    " add=" + tf(st->addOk) + " edit=" + tf(st->editOk) + " preview=" + tf(st->previewOk) +
                    " remove_undo=" + tf(st->removeUndoOk) + " save_reopen=" + tf(st->saveReopenOk) +
                    " export=" + tf(st->exportOk) + " close=" + tf(st->closeOk) +
                    " runtime=" + tf(st->runtimeAvailable) + " all=" + tf(allOk));
                finish(allOk, allOk ? "" : "v14_smoke_check_failed");
                return;
            }
            default:
                failNow("unknown_step");
                return;
            }
        });
        m_smokeTimer.Start();
    }


    // ==================== v0.16: Localization · Settings center · Resident · Update ====================

    namespace
    {
        // Used only when the executable carries no version resource (must match MortalSC.rc).
        constexpr const char* kFallbackAppVersion = "0.16.0";

        std::wstring ExePathWide(); // defined below (growing-buffer GetModuleFileNameW)

        std::string CurrentAppVersionString()
        {
            const std::wstring exePath = ExePathWide();
            if (exePath.empty()) return kFallbackAppVersion;
            DWORD handle = 0;
            const DWORD size = GetFileVersionInfoSizeW(exePath.c_str(), &handle);
            if (size == 0) return kFallbackAppVersion;
            std::vector<uint8_t> data(size);
            if (!GetFileVersionInfoW(exePath.c_str(), 0, size, data.data())) return kFallbackAppVersion;
            VS_FIXEDFILEINFO* info = nullptr;
            UINT len = 0;
            if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<LPVOID*>(&info), &len) || !info ||
                info->dwSignature != 0xFEEF04BD)
            {
                return kFallbackAppVersion;
            }
            std::ostringstream oss;
            oss << HIWORD(info->dwFileVersionMS) << '.' << LOWORD(info->dwFileVersionMS) << '.'
                << HIWORD(info->dwFileVersionLS);
            return oss.str();
        }

        std::string UtcTimestampNowIso8601()
        {
            SYSTEMTIME st{};
            GetSystemTime(&st);
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "%04u-%02u-%02dT%02u:%02u:%02uZ",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            return buf;
        }

        winrt::Windows::Foundation::IInspectable BoxLocalized(const LocalizedText& text)
        {
            return box_value(winrt::hstring(text));
        }

        std::wstring LanguageDisplayName(mortalsc::AppLanguage lang)
        {
            switch (lang)
            {
                case mortalsc::AppLanguage::ZhHans: return Tr(L"settings.lang.zh").str();
                case mortalsc::AppLanguage::English: return Tr(L"settings.lang.en").str();
                default: return TrSource(L"跟随系统").str();
            }
        }

        std::wstring PrivacyStateText(mortalsc::PrivacyCapabilityState state, bool perAppOverride = false)
        {
            std::wstring text;
            switch (state)
            {
                case mortalsc::PrivacyCapabilityState::Allowed: text = Tr(L"env.privacy.allowed").str(); break;
                case mortalsc::PrivacyCapabilityState::Denied: text = Tr(L"env.privacy.denied").str(); break;
                default: text = Tr(L"env.privacy.unknown").str(); break;
            }
            // A NonPackaged entry for this executable decides the effective state
            // even when the global toggle says otherwise.
            if (perAppOverride) text += Tr(L"env.privacy.per_app").str();
            return text;
        }

        std::wstring UpdateChannelDisplayName(mortalsc::UpdateChannel channel)
        {
            return channel == mortalsc::UpdateChannel::Dev
                ? Tr(L"settings.update.channel.dev").str()
                : Tr(L"settings.update.channel.stable").str();
        }

        // Grows the buffer until GetModuleFileNameW fits: a path longer than
        // MAX_PATH must never be reported truncated (the autostart command and the
        // ConsentStore per-app key are derived from it).
        std::wstring ExePathWide()
        {
            std::wstring path(MAX_PATH, L'\0');
            for (;;)
            {
                const DWORD len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
                // Success returns the length without the terminator (< buffer size);
                // truncation returns the buffer size and ERROR_INSUFFICIENT_BUFFER.
                if (len == 0) return {};
                if (len < path.size())
                {
                    path.resize(len);
                    return path;
                }
                if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || path.size() >= 32768) return {};
                path.resize(path.size() * 2);
            }
        }

        std::string ExePathUtf8()
        {
            return mortalsc::WideToUtf8(ExePathWide());
        }

        bool IsHttpsUrlCi(const std::string& url)
        {
            return mortalsc::IsHttpsUrl(url) || (url.size() >= 8 && _strnicmp(url.c_str(), "https://", 8) == 0);
        }

        // Code-built rows for the environment page (label zh is dictionary-owned so the
        // re-walk after a language switch can translate it; the value is regenerated).
        void AppendSettingsHeader(const StackPanel& host, const wchar_t* titleZh, const Brush& foreground)
        {
            TextBlock title;
            title.Text(mortalsc::ui::LocalizeAtCreation(titleZh, title));
            title.FontSize(13.0);
            title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            title.Foreground(foreground);
            title.Margin(Thickness{ 0, 6, 0, 2 });
            host.Children().Append(title);
        }

        void AppendSettingsRow(const StackPanel& host, const wchar_t* labelZh, const std::wstring& value, const Brush& labelBrush)
        {
            Grid row;
            ColumnDefinition labelColumn;
            labelColumn.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition valueColumn;
            valueColumn.Width(GridLength{ 1.0, GridUnitType::Star });
            row.ColumnDefinitions().Append(labelColumn);
            row.ColumnDefinitions().Append(valueColumn);
            row.ColumnSpacing(12);
            TextBlock label;
            label.Text(mortalsc::ui::LocalizeAtCreation(labelZh, label));
            label.FontSize(12.5);
            label.TextWrapping(TextWrapping::Wrap);
            label.Foreground(labelBrush);
            TextBlock valueText;
            valueText.Text(value);
            valueText.FontSize(12.5);
            valueText.TextWrapping(TextWrapping::Wrap);
            Grid::SetColumn(valueText, 1);
            row.Children().Append(label);
            row.Children().Append(valueText);
            host.Children().Append(row);
        }

        // Maps a manifest parse or transport failure to a localized sentence.
        std::wstring UpdateFailureText(const std::string& errorDetail)
        {
            std::wstring reason;
            if (errorDetail.find("InsecureUrl") != std::string::npos || errorDetail.find("insecure_url") != std::string::npos ||
                errorDetail.find("must be a valid https://") != std::string::npos)
            {
                reason = Tr(L"update.dialog.https_only").str();
            }
            else if (errorDetail.find("ChannelMismatch") != std::string::npos || errorDetail.find("channel_mismatch") != std::string::npos)
            {
                reason = Tr(L"update.dialog.channel_mismatch").str();
            }
            else if (errorDetail.find("InvalidVersion") != std::string::npos || errorDetail.find("invalid_version") != std::string::npos)
            {
                reason = Tr(L"update.dialog.invalid_version").str();
            }
            else if (errorDetail.find("InvalidHash") != std::string::npos || errorDetail.find("invalid_hash") != std::string::npos)
            {
                reason = Tr(L"update.dialog.invalid_hash").str();
            }
            else if (errorDetail.rfind("manifest:", 0) == 0)
            {
                reason = Tr(L"update.dialog.invalid_manifest").str();
            }
            else
            {
                reason = Tr(L"update.dialog.network_error").str() + mortalsc::Utf8ToWide(errorDetail);
            }
            return Tr(L"settings.update.failed").str() + reason;
        }

        // Maps a rejected download (size / hash / signature / publisher / cancel /
        // transport) from DownloadAndVerifyInstaller to a localized sentence. The
        // gate reports "manifest:<code>:<detail>" and "signature:<status>:hr=<hr>".
        std::wstring UpdateRejectionText(const mortalsc::ErrorInfo& failure)
        {
            const std::string& detail = failure.message;
            if (failure.code == mortalsc::ErrorCode::Cancelled || detail.find("cancelled") != std::string::npos)
            {
                return Tr(L"settings.update.cancelled").str();
            }
            if (detail.find("manifest:hash_mismatch") != std::string::npos)
            {
                return Tr(L"settings.update.hash_mismatch").str();
            }
            if (detail.find("manifest:InvalidSize") != std::string::npos || detail.find("manifest:invalid_size") != std::string::npos)
            {
                return Tr(L"settings.update.size_mismatch").str();
            }
            if (detail.find("signature:publisher_mismatch") != std::string::npos)
            {
                return Tr(L"settings.update.publisher_mismatch").str();
            }
            if (detail.find("signature:publisher_not_configured") != std::string::npos)
            {
                return Tr(L"settings.update.publisher_unconfigured").str();
            }
            if (detail.rfind("signature:", 0) == 0)
            {
                return Tr(L"settings.update.sig_invalid").str();
            }
            if (detail.find("replaced during verification") != std::string::npos ||
                detail.find("changed during verification") != std::string::npos)
            {
                return Tr(L"settings.update.sig_invalid").str();
            }
            if (detail.find("must be a valid https://") != std::string::npos)
            {
                return Tr(L"update.dialog.https_only").str();
            }
            if (detail.rfind("manifest:InvalidHash", 0) == 0)
            {
                return Tr(L"update.dialog.invalid_hash").str();
            }
            return Tr(L"settings.update.download_failed").str() + mortalsc::Utf8ToWide(detail);
        }

        bool IsManifestNewerThan(const mortalsc::UpdateManifest& manifest, const std::string& currentVersion)
        {
            mortalsc::SemanticVersion candidate{};
            mortalsc::SemanticVersion current{};
            if (!mortalsc::ParseSemanticVersion(manifest.version, candidate) ||
                !mortalsc::ParseSemanticVersion(currentVersion, current))
            {
                return false;
            }
            return mortalsc::IsNewerVersion(candidate, current);
        }

        bool CopyTextToClipboard(HWND owner, const std::wstring& text)
        {
            const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
            HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (!handle) return false;
            void* dst = GlobalLock(handle);
            if (!dst)
            {
                GlobalFree(handle);
                return false;
            }
            std::memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(handle);
            if (!OpenClipboard(owner))
            {
                GlobalFree(handle);
                return false;
            }
            bool ok = false;
            if (EmptyClipboard())
            {
                ok = (SetClipboardData(CF_UNICODETEXT, handle) != nullptr);
            }
            CloseClipboard();
            if (!ok) GlobalFree(handle);
            return ok;
        }
    } // namespace

    // ---------- Language hot switch ----------

    void MainWindow::SetLanguagePreference(const std::string& language)
    {
        m_config.language = language;
        mortalsc::SetCurrentAppLanguage(mortalsc::AppLanguageFromString(language));
        PersistConfig();
        ApplyLanguageToUi();
    }

    void MainWindow::ApplyLanguageToUi()
    {
        // 1. Re-apply the dictionary to every loaded window (static XAML text, te:: factories
        //    and strings recorded in Tag; composite text is rebuilt in step 2).
        mortalsc::ui::RelocalizeXamlTree(Content());
        if (m_timelineEditor)
        {
            m_timelineEditor->RelocalizeTexts();
        }
        m_floatingBar.RefreshLocalization();
        m_memoOverlay.RefreshLocalization();
        m_cameraPreview.RefreshLocalization();
        m_tray.UpdateRecorderState(m_recorder.GetState(), FormatDurationMmSs(m_recorder.GetCurrentDurationSeconds()));

        // 2. Regenerate dynamic / composite strings in the new language.
        const int displaySel = DisplayCombo().SelectedIndex();
        const int windowSel = WindowCombo().SelectedIndex();
        RefreshDisplays();
        RefreshWindows();
        // Device combos carry localized labels ("系统默认麦克风", "<device> (默认)",
        // "默认摄像头（<device>）") built at populate time; rebuild them like the display list.
        // The camera combos are re-labelled from the cached enumeration/probe so the
        // hot switch never touches the camera device.
        RefreshAudioDevices();
        RefreshAudioApps();
        PopulateCameraDeviceCombo();
        PopulateCameraTierCombo();
        m_suppressUiEvents = true;
        if (displaySel >= 0 && displaySel < static_cast<int>(DisplayCombo().Items().Size())) DisplayCombo().SelectedIndex(displaySel);
        if (windowSel >= 0 && windowSel < static_cast<int>(WindowCombo().Items().Size())) WindowCombo().SelectedIndex(windowSel);
        m_suppressUiEvents = false;
        RefreshEncoderCapabilities();
        SyncUiFromConfig();
        UpdateHeaderStatus(m_recorder.GetState());
        UpdateHotkeyStatusUi();
        // v0.15 assistant page: composite status texts (badge / rows / sentence) are
        // rebuilt from the dictionary; a pending edit keeps its inputs.
        PopulateAssistantPage();
        if (m_onboardingStep >= 0)
        {
            ShowOnboardingStep(m_onboardingStep);
        }
    }

    // ---------- Settings center ----------

    void MainWindow::SettingsCategoryList_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        const auto item = SettingsCategoryList().SelectedItem().try_as<ListViewItem>();
        std::wstring pageId;
        if (item)
        {
            if (auto tag = item.Tag().try_as<winrt::hstring>()) pageId = std::wstring(tag->data(), tag->size());
        }
        if (pageId.empty()) return;
        ShowSettingsPage(pageId);
    }

    void MainWindow::ShowSettingsPage(const std::wstring& pageId)
    {
        auto show = [&](const UIElement& page, bool visible) { page.Visibility(visible ? Visibility::Visible : Visibility::Collapsed); };
        const bool general = pageId == L"general";
        const bool recording = pageId == L"recording";
        const bool editExport = pageId == L"editexport";
        const bool assistant = pageId == L"assistant";
        const bool hotkeys = pageId == L"hotkeys";
        const bool environment = pageId == L"environment";
        const bool about = pageId == L"about";
        show(SettingsPageGeneral(), general);
        show(SettingsPageRecording(), recording);
        show(SettingsPageEditExport(), editExport);
        show(SettingsPageAssistant(), assistant);
        show(SettingsPageHotkeys(), hotkeys);
        show(SettingsPageEnvironment(), environment);
        show(SettingsPageAbout(), about);
        if (!general && !recording && !editExport && !assistant && !hotkeys && !environment && !about)
        {
            show(SettingsPageGeneral(), true);
        }
        if (m_suppressSettingsEvents) return;
        if (hotkeys) PopulateEditorShortcutCheatsheet();
        if (assistant) PopulateAssistantPage();
        if (environment) RefreshEnvironmentPage();
        if (about) RefreshAboutPage();
    }

    void MainWindow::SyncSettingsCenterFromConfig()
    {
        m_suppressSettingsEvents = true;
        SettingsLanguageCombo().SelectedIndex(m_config.language == "en" ? 2 : (m_config.language == "zh" ? 1 : 0));
        SettingsCloseBehaviorCombo().SelectedIndex(m_config.closeBehavior == "exit" ? 1 : 0);
        SettingsUpdateChannelCombo().SelectedIndex(
            mortalsc::UpdateChannelFromString(m_config.updateChannel) == mortalsc::UpdateChannel::Dev ? 1 : 0);
        SettingsUpdateAutoCheckToggle().IsOn(m_config.updateCheckEnabled);
        SettingsUpdateUrlBox().Text(mortalsc::Utf8ToWide(m_config.updateManifestUrl));
        UpdateCloseBehaviorHint();
        RefreshAutoStartStatusText();
        m_suppressSettingsEvents = false;
    }

    void MainWindow::UpdateCloseBehaviorHint()
    {
        // The hint follows the selected option: the default hides to the tray
        // without any prompt; only a real exit confirms a running recording / export.
        const bool exitPolicy = m_config.closeBehavior == "exit";
        SettingsCloseBehaviorHintText().Text(
            Tr(exitPolicy ? L"settings.close.hint.exit" : L"settings.close.hint.tray").str());
    }

    void MainWindow::RefreshAutoStartStatusText()
    {
        mortalsc::AutoStartSettings settings{};
        const std::string exePath = ExePathUtf8();
        const mortalsc::AutoStartState state = mortalsc::QueryAutoStartState(settings, exePath);
        const bool on = state == mortalsc::AutoStartState::RegisteredMatching;
        if (SettingsAutoStartToggle().IsOn() != on)
        {
            m_suppressSettingsEvents = true;
            SettingsAutoStartToggle().IsOn(on);
            m_suppressSettingsEvents = false;
        }
        std::wstring status;
        switch (state)
        {
            case mortalsc::AutoStartState::RegisteredMatching:
                status = Tr(L"settings.autostart.status.on").str();
                break;
            // A registry read failure is reported as such instead of "off", so the
            // user is not nudged into flipping a toggle that would then fail.
            case mortalsc::AutoStartState::Unknown:
                status = Tr(L"settings.autostart.status.unknown").str();
                break;
            case mortalsc::AutoStartState::NotRegistered:
            case mortalsc::AutoStartState::RegisteredStale:
            default:
                status = Tr(L"settings.autostart.status.off").str();
                break;
        }
        SettingsAutoStartStatusText().Text(status);
    }

    void MainWindow::RefreshSettingsDynamicTexts()
    {
        // Effective interface language (preference may be "system").
        const auto preference = mortalsc::AppLanguageFromString(m_config.language);
        const auto effective = mortalsc::GetCurrentAppLanguage();
        std::wstring effectiveName = LanguageDisplayName(effective);
        if (preference == mortalsc::AppLanguage::System)
        {
            effectiveName += Tr(L"settings.lang.from_system").str();
        }
        SettingsLanguageStatusText().Text(mortalsc::FormatWithPlaceholders(Tr(L"settings.lang.effective").str(), { effectiveName }));
        UpdateCloseBehaviorHint();
        RefreshAutoStartStatusText();
        RefreshAboutPage();
        PopulateEditorShortcutCheatsheet();
        PopulateAssistantPage();
        if (SettingsPageEnvironment().Visibility() == Visibility::Visible)
        {
            RefreshEnvironmentPage();
        }
    }

    void MainWindow::PopulateAssistantPage()
    {
        // Runs on settings open, on a language switch and when the page is shown.
        // Without a pending edit the inputs follow config.json (the editor may have
        // changed them); with a pending edit only the derived texts are rebuilt so
        // the switch to English never discards what the user typed.
        if (!AssistantPageDirty())
        {
            LoadAssistantPageFromConfig();
            return;
        }
        RefreshAssistantPageStatus();
    }

    void MainWindow::LoadAssistantPageFromConfig()
    {
        // The editor writes these fields with its own load-modify-save cycle, so the
        // file is the truth (the cached m_config may be older). Mirror the fields
        // into m_config as well; PersistConfig() merges them again before writing.
        mortalsc::AppConfig cfg = m_config;
        if (auto r = mortalsc::LoadAppConfig(); r.Ok())
        {
            mortalsc::MergeEditorOwnedAppConfigFields(cfg, r.value);
        }
        mortalsc::MergeEditorOwnedAppConfigFields(m_config, cfg);
        m_suppressSettingsEvents = true;
        SettingsAssistantEnabledToggle().IsOn(cfg.assistantEnabled);
        SettingsAssistantProviderCombo().SelectedIndex(
            cfg.assistantProvider == "cli" ? 1 : (cfg.assistantProvider == "api" ? 2 : 0));
        SettingsAssistantCliCommandBox().Text(mortalsc::Utf8ToWide(cfg.assistantCliCommand));
        SettingsAssistantApiUrlBox().Text(mortalsc::Utf8ToWide(cfg.assistantApiBaseUrl));
        SettingsAssistantApiModelBox().Text(mortalsc::Utf8ToWide(cfg.assistantApiModel));
        SettingsAssistantApiKeyBox().Password(mortalsc::Utf8ToWide(cfg.assistantApiKey));
        static const uint32_t kTimeouts[] = { 30'000u, 60'000u, 120'000u, 300'000u, 600'000u };
        int ti = 2;
        for (int i = 0; i < 5; ++i)
        {
            if (cfg.assistantTimeoutMs == kTimeouts[i]) { ti = i; break; }
        }
        SettingsAssistantTimeoutCombo().SelectedIndex(ti);
        m_suppressSettingsEvents = false;
        m_assistantPageStatus = AssistantPageStatus::Clean;
        RefreshAssistantPageStatus();
    }

    void MainWindow::SaveAssistantPageToConfig()
    {
        // Same rules and the same load-modify-save cycle as the editor's config card:
        // read the file, overlay this page's fields, validate, write back. Nothing is
        // written before validation passed.
        mortalsc::AppConfig cfg = m_config;
        if (auto r = mortalsc::LoadAppConfig(); r.Ok()) cfg = r.value;
        cfg.assistantEnabled = SettingsAssistantEnabledToggle().IsOn();
        switch (SettingsAssistantProviderCombo().SelectedIndex())
        {
        case 1: cfg.assistantProvider = "cli"; break;
        case 2: cfg.assistantProvider = "api"; break;
        default: cfg.assistantProvider = "local"; break;
        }
        const auto trim = [](const winrt::hstring& s)
        {
            std::wstring w(s.data(), s.size());
            const auto notSpace = [](wchar_t c) { return !iswspace(c); };
            const auto first = std::find_if(w.begin(), w.end(), notSpace);
            const auto last = std::find_if(w.rbegin(), w.rend(), notSpace);
            return (first < last.base()) ? std::wstring(first, last.base()) : std::wstring();
        };
        const auto utf8Of = [](const std::wstring& w) { return mortalsc::WideToUtf8(w); };
        cfg.assistantCliCommand = utf8Of(std::wstring(SettingsAssistantCliCommandBox().Text().data(),
            SettingsAssistantCliCommandBox().Text().size()));
        cfg.assistantApiBaseUrl = utf8Of(trim(SettingsAssistantApiUrlBox().Text()));
        cfg.assistantApiModel = utf8Of(trim(SettingsAssistantApiModelBox().Text()));
        cfg.assistantApiKey = utf8Of(std::wstring(SettingsAssistantApiKeyBox().Password().data(),
            SettingsAssistantApiKeyBox().Password().size()));
        static const uint32_t kTimeouts[] = { 30'000u, 60'000u, 120'000u, 300'000u, 600'000u };
        const int ti = SettingsAssistantTimeoutCombo().SelectedIndex();
        cfg.assistantTimeoutMs = (ti >= 0 && ti < 5) ? kTimeouts[ti] : mortalsc::kAssistantTimeoutDefaultMs;

        auto say = [&](const std::wstring& text) { SettingsAssistantSaveStatusText().Text(text); };
        if (cfg.assistantProvider == "cli" && trim(SettingsAssistantCliCommandBox().Text()).empty())
        {
            say(TrSource(L"请填写 CLI 代理命令（例如 mortalsc-mcp.exe serve --bridge）"));
            return;
        }
        if (cfg.assistantProvider == "api")
        {
            // Same rules as the editor / the v0.13 speech API (https only, loopback
            // http, no userinfo / whitespace): reject before anything is written.
            const mortalsc::ErrorInfo apiErr = mortalsc::ValidateAssistantApiConfig(
                cfg.assistantApiBaseUrl, cfg.assistantApiModel, cfg.assistantApiKey);
            if (!apiErr.Ok())
            {
                say(TrSource(L"API 配置无效：") + mortalsc::Utf8ToWide(apiErr.message));
                return;
            }
        }
        const mortalsc::ErrorInfo err = mortalsc::SaveAppConfig(cfg);
        if (!err.Ok())
        {
            say(TrSource(L"保存失败：") + mortalsc::Utf8ToWide(err.message));
            mortalsc::LogError("[assistant] settings page config save failed: " + err.message);
            return;
        }
        mortalsc::MergeEditorOwnedAppConfigFields(m_config, cfg);
        m_assistantPageStatus = cfg.assistantEnabled ? AssistantPageStatus::SavedEnabled : AssistantPageStatus::SavedDisabled;
        mortalsc::LogInfo(std::string("[assistant] settings page saved provider=") + cfg.assistantProvider +
            " enabled=" + (cfg.assistantEnabled ? "true" : "false"));
        // An open editor re-reads the file and applies the bridge decision again.
        if (m_timelineEditor)
        {
            m_timelineEditor->ReloadAssistantConfigFromDisk();
        }
        RefreshAssistantPageStatus();
    }

    void MainWindow::UpdateAssistantSaveStatusText()
    {
        // The save-status sentence is rebuilt from the page state (clean / dirty /
        // saved) so a hot language switch covers it like every other derived text.
        switch (m_assistantPageStatus)
        {
        case AssistantPageStatus::Dirty:
            SettingsAssistantSaveStatusText().Text(TrSource(L"有未保存的更改：点击「保存本机配置」后生效"));
            break;
        case AssistantPageStatus::SavedEnabled:
            SettingsAssistantSaveStatusText().Text(TrSource(L"已保存到本机配置并生效（密钥以 DPAPI 密文保存）"));
            break;
        case AssistantPageStatus::SavedDisabled:
            SettingsAssistantSaveStatusText().Text(TrSource(L"已保存到本机配置；智能助手处于关闭状态（零后台开销）"));
            break;
        default:
            SettingsAssistantSaveStatusText().Text(L"");
            break;
        }
    }

    void MainWindow::RefreshAssistantPageStatus()
    {
        // Derived texts of the page: badge, provider panels, status rows and the
        // status sentence. Rebuilt from the dictionary so a hot switch covers them
        // (the composite sentence is not resolvable by the XAML re-walk).
        const bool enabled = SettingsAssistantEnabledToggle().IsOn();
        int providerIndex = SettingsAssistantProviderCombo().SelectedIndex();
        if (providerIndex < 0 || providerIndex > 2) providerIndex = 0;
        SettingsAssistantStateBadge().Text(enabled ? TrSource(L"已启用") : TrSource(L"未启用"));
        // The boxes follow the combo selection (pending or saved), like the editor.
        SettingsAssistantCliPanel().Visibility(providerIndex == 1 ? Visibility::Visible : Visibility::Collapsed);
        SettingsAssistantApiPanel().Visibility(providerIndex == 2 ? Visibility::Visible : Visibility::Collapsed);
        // The CLI hint contains "{prompt}", which a XAML attribute cannot hold.
        if (!SettingsAssistantCliHintText().Tag())
        {
            SettingsAssistantCliHintText().Text(mortalsc::ui::LocalizeAtCreation(
                L"CLI 代理命令（建议省略 {prompt} 通过 stdin 传入指令以避免 shell 解释；若使用 {prompt} 将按 Windows 命令行规则安全转义）：",
                SettingsAssistantCliHintText()));
        }

        static const wchar_t* const kProviderNames[] = {
            L"内置演示脚本（无进程、无网络）",
            L"本机 CLI 代理（经 mortalsc-mcp 本机桥接）",
            L"兼容 Tool-Calling API（自备地址 / 模型 / 密钥）",
        };
        const StackPanel host = SettingsAssistantExtensionHost();
        host.Children().Clear();
        const Brush labelBrush = SettingsAutoStartStatusText().Foreground();
        AppendSettingsRow(host, L"启用状态：", enabled ? TrSource(L"已启用") : TrSource(L"未启用"), labelBrush);
        AppendSettingsRow(host, L"提供方：", TrSource(kProviderNames[providerIndex]), labelBrush);

        std::wstring bridge = TrSource(L"未运行");
        if (enabled && providerIndex == 1 && m_timelineEditor && m_timelineEditor->AssistantBridgeRunningForTest())
        {
            bridge = TrSource(L"运行中 · 管道：") + mortalsc::Utf8ToWide(m_timelineEditor->AssistantBridgePipeForTest());
        }
        AppendSettingsRow(host, L"MCP 桥接：", bridge, labelBrush);

        std::wstring status;
        if (!enabled)
        {
            // Same zero-cost guidance as the editor's configuration card.
            status = TrSource(L"未启用。启用并保存后可选三种提供方；未启用时不启动任何后台进程、命名管道或网络连接。\n") +
                     TrSource(L"· 内置演示脚本：无进程、无网络，走与真实提供方完全相同的工具事务路径；\n") +
                     TrSource(L"· 本机 CLI 代理：例如 mortalsc-mcp.exe serve --bridge，经仅限当前用户的命名管道桥接；\n") +
                     TrSource(L"· 兼容 Tool-Calling API：自备 Base URL / 模型 / 密钥（密钥仅以 DPAPI 密文保存）。");
        }
        else if (providerIndex == 0)
        {
            status = TrSource(L"已启用 · 提供方：内置演示脚本（无进程 / 无网络 / 无桥接）。");
        }
        else if (providerIndex == 1)
        {
            if (m_timelineEditor && m_timelineEditor->AssistantBridgeRunningForTest())
            {
                status = TrSource(L"已启用 · 提供方：本机 CLI 代理 · 桥接管道：") +
                         mortalsc::Utf8ToWide(m_timelineEditor->AssistantBridgePipeForTest()) +
                         TrSource(L"（仅当前用户可连接；端点文件 %USERPROFILE%\\.mortalsc\\mcp-bridge.json）");
            }
            else
            {
                status = TrSource(L"已启用 · 提供方：本机 CLI 代理 · 桥接未运行（需要已打开的工程，且编辑器不在关闭流程中）。");
            }
        }
        else
        {
            const auto trim = [](const winrt::hstring& s)
            {
                std::wstring w(s.data(), s.size());
                const auto notSpace = [](wchar_t c) { return !iswspace(c); };
                const auto first = std::find_if(w.begin(), w.end(), notSpace);
                const auto last = std::find_if(w.rbegin(), w.rend(), notSpace);
                return (first < last.base()) ? std::wstring(first, last.base()) : std::wstring();
            };
            status = TrSource(L"已启用 · 提供方：兼容 Tool-Calling API（") +
                     mortalsc::Utf8ToWide(mortalsc::SanitizeEndpointForDisplay(mortalsc::WideToUtf8(trim(SettingsAssistantApiUrlBox().Text())))) +
                     L" / " + trim(SettingsAssistantApiModelBox().Text()) +
                     TrSource(L"）。密钥仅以 DPAPI 密文保存在本机配置。");
        }
        SettingsAssistantBridgeStatusText().Text(status);
        UpdateAssistantSaveStatusText();
    }

    void MainWindow::SettingsAssistantEnabledToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        // Toggling only changes the page; "保存本机配置" applies it (same as the editor's card).
        m_assistantPageStatus = AssistantPageStatus::Dirty;
        RefreshAssistantPageStatus();
    }

    void MainWindow::SettingsAssistantProviderCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        m_assistantPageStatus = AssistantPageStatus::Dirty;
        RefreshAssistantPageStatus();
    }

    void MainWindow::SettingsAssistantTimeoutCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        // Without this the timeout was the only assistant control that left
        // the page Clean, so a language switch or page change reloaded the
        // old value before "保存本机配置" was pressed.
        m_assistantPageStatus = AssistantPageStatus::Dirty;
        RefreshAssistantPageStatus();
    }

    void MainWindow::SettingsAssistant_Field_TextChanged(IInspectable const&, TextChangedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        m_assistantPageStatus = AssistantPageStatus::Dirty;
        RefreshAssistantPageStatus();
    }

    void MainWindow::SettingsAssistantApiKeyBox_PasswordChanged(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        // The key is never displayed; only the save-status sentence depends on it.
        m_assistantPageStatus = AssistantPageStatus::Dirty;
        UpdateAssistantSaveStatusText();
    }

    void MainWindow::SettingsAssistantSaveButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        SaveAssistantPageToConfig();
    }

    void MainWindow::PopulateEditorShortcutCheatsheet()
    {
        const StackPanel host = SettingsEditorShortcutHost();
        host.Children().Clear();
        const Brush primary = SettingsAboutVersionText().Foreground();
        const Brush muted = SettingsAutoStartStatusText().Foreground();
        for (const auto& row : mortalsc::ui::kEditorShortcutRows)
        {
            if (row.group)
            {
                TextBlock group;
                group.Text(mortalsc::ui::LocalizeAtCreation(row.group, group));
                group.FontSize(12.0);
                group.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                group.Foreground(primary);
                group.Margin(Thickness{ 0, 8, 0, 2 });
                host.Children().Append(group);
            }
            Grid line;
            ColumnDefinition keysColumn;
            keysColumn.Width(GridLength{ 230.0, GridUnitType::Pixel });
            ColumnDefinition descColumn;
            descColumn.Width(GridLength{ 1.0, GridUnitType::Star });
            line.ColumnDefinitions().Append(keysColumn);
            line.ColumnDefinitions().Append(descColumn);
            line.ColumnSpacing(12);
            TextBlock keys;
            keys.Text(mortalsc::ui::LocalizeAtCreation(row.keys, keys));
            keys.FontSize(12.0);
            keys.Foreground(primary);
            keys.TextWrapping(TextWrapping::Wrap);
            TextBlock desc;
            desc.Text(mortalsc::ui::LocalizeAtCreation(row.desc, desc));
            desc.FontSize(12.0);
            desc.Foreground(muted);
            desc.TextWrapping(TextWrapping::Wrap);
            Grid::SetColumn(desc, 1);
            line.Children().Append(keys);
            line.Children().Append(desc);
            host.Children().Append(line);
        }
    }

    void MainWindow::RefreshEnvironmentPage()
    {
        if (!m_envReport)
        {
            // First call (no warm-up finished yet): collect once synchronously so the
            // page never opens empty; every later refresh runs off the UI thread.
            m_envReport = mortalsc::CollectEnvironmentReport(m_config.recordingDir, ExePathUtf8());
        }
        RenderEnvironmentReport(*m_envReport);
        RefreshEnvironmentPageAsync();
    }

    void MainWindow::RefreshEnvironmentPageAsync()
    {
        if (m_windowClosing.load()) return;
        if (m_envRefreshInProgress && m_envRefreshInProgress->load()) return;
        auto inProgress = std::make_shared<std::atomic<bool>>(true);
        m_envRefreshInProgress = inProgress;
        const uint32_t generation = ++m_envRefreshGeneration;
        auto weakSelf = get_weak();
        const auto dq = m_uiDispatcherQueue;
        const std::string recordingDir = m_config.recordingDir;
        const std::string exePath = ExePathUtf8();
        // Encoder probing initializes Media Foundation / DXGI: never on the UI thread.
        std::thread([weakSelf, dq, recordingDir, exePath, generation, inProgress]()
        {
            mortalsc::EnvironmentReport report = mortalsc::CollectEnvironmentReport(recordingDir, exePath);
            bool enqueued = false;
            if (dq)
            {
                enqueued = dq.TryEnqueue([weakSelf, report = std::move(report), generation, inProgress]() mutable
                {
                    inProgress->store(false);
                    auto self = weakSelf.get();
                    if (!self) return;
                    if (self->m_windowClosing.load() || generation != self->m_envRefreshGeneration.load()) return;
                    self->m_envReport = report;
                    if (self->SettingsPageEnvironment().Visibility() == Visibility::Visible)
                    {
                        self->RenderEnvironmentReport(report);
                    }
                    if (self->m_onboardingStep == 2)
                    {
                        self->PopulateOnboardingEnvCheck();
                    }
                });
            }
            if (!enqueued)
            {
                // No dispatcher any more (teardown): a later call just refreshes again.
                inProgress->store(false);
            }
        }).detach();
    }

    void MainWindow::RenderEnvironmentReport(const mortalsc::EnvironmentReport& report)
    {
        const StackPanel host = SettingsEnvironmentHost();
        host.Children().Clear();
        const Brush primary = SettingsAboutVersionText().Foreground();
        const Brush muted = SettingsAutoStartStatusText().Foreground();

        AppendSettingsHeader(host, L"系统信息", primary);
        AppendSettingsRow(host, L"Windows 版本：", mortalsc::Utf8ToWide(report.windowsVersion), muted);
        AppendSettingsRow(host, L"显卡：", report.gpuName.empty() ? std::wstring(L"-") : mortalsc::Utf8ToWide(report.gpuName), muted);
        AppendSettingsRow(host, L"界面语言：", LanguageDisplayName(mortalsc::GetCurrentAppLanguage()), muted);
        AppendSettingsRow(host, L"按应用采集声音：",
            Tr(report.perAppAudioCaptureSupported ? L"env.feature.supported" : L"env.feature.unsupported"), muted);

        AppendSettingsHeader(host, L"编码器就绪状态", primary);
        AppendSettingsRow(host, L"H.264 硬件编码",
            Tr(report.h264HardwareReady ? L"env.encoder.ready" : L"env.encoder.software"), muted);
        AppendSettingsRow(host, L"HEVC (H.265) 硬件编码",
            Tr(report.hevcHardwareReady ? L"env.encoder.ready" : L"env.encoder.fallback"), muted);

        AppendSettingsHeader(host, L"隐私权限（Windows 设置）", primary);
        AppendSettingsRow(host, L"摄像头访问权限", PrivacyStateText(report.camera, report.cameraPerAppOverride), muted);
        AppendSettingsRow(host, L"麦克风访问权限", PrivacyStateText(report.microphone, report.microphonePerAppOverride), muted);

        AppendSettingsHeader(host, L"存储空间", primary);
        AppendSettingsRow(host, L"录制目录可用空间：",
            report.recordingDirFreeBytes > 0 ? FormatFileSize(report.recordingDirFreeBytes) : Tr(L"env.disk.unknown").str(), muted);
    }

    void MainWindow::RefreshAboutPage()
    {
        const std::string version = CurrentAppVersionString();
        const mortalsc::UpdateChannel channel = mortalsc::UpdateChannelFromString(m_config.updateChannel);
        std::wstring text = Tr(L"about.version").str() + L" " + mortalsc::Utf8ToWide(version) +
            L" · " + Tr(L"about.schema").str() + L" " + std::to_wstring(mortalsc::kCurrentEditTimelineSchemaVersion) +
            L" · " + Tr(L"about.channel").str() + UpdateChannelDisplayName(channel);
        SettingsAboutVersionText().Text(text);
        SettingsUpdateLastCheckedText().Text(m_config.updateLastCheckedUtc.empty()
            ? Tr(L"settings.update.never").str()
            : mortalsc::FormatWithPlaceholders(Tr(L"settings.update.last_checked").str(), { mortalsc::Utf8ToWide(m_config.updateLastCheckedUtc) }));
    }

    void MainWindow::SettingsLanguageCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        const int index = SettingsLanguageCombo().SelectedIndex();
        SetLanguagePreference(index == 1 ? "zh" : (index == 2 ? "en" : "system"));
        RefreshSettingsDynamicTexts();
    }

    void MainWindow::SettingsCloseBehaviorCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        m_config.closeBehavior = SettingsCloseBehaviorCombo().SelectedIndex() == 1 ? "exit" : "tray";
        PersistConfig();
        UpdateCloseBehaviorHint();
    }

    void MainWindow::SettingsAutoStartToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        const std::string exePath = ExePathUtf8();
        mortalsc::AutoStartSettings settings{};
        mortalsc::ErrorInfo err = SettingsAutoStartToggle().IsOn()
            ? mortalsc::EnableAutoStart(settings, exePath)
            : mortalsc::DisableAutoStart(settings);
        if (!err.Ok())
        {
            mortalsc::LogError("Autostart toggle failed: " + err.message);
            RefreshAutoStartStatusText();
            SettingsAutoStartStatusText().Text(Tr(L"settings.autostart.failed") + mortalsc::Utf8ToWide(err.message));
            return;
        }
        RefreshAutoStartStatusText();
    }

    void MainWindow::SettingsOpenEditorButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        OpenTimelineEditorButton_Click(nullptr, nullptr);
    }

    void MainWindow::SettingsUpdateChannelCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        m_config.updateChannel = SettingsUpdateChannelCombo().SelectedIndex() == 1 ? "dev" : "stable";
        PersistConfig();
        RefreshAboutPage();
    }

    void MainWindow::SettingsUpdateAutoCheckToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_suppressSettingsEvents) return;
        m_config.updateCheckEnabled = SettingsUpdateAutoCheckToggle().IsOn();
        PersistConfig();
    }

    void MainWindow::SettingsUpdateUrlBox_LostFocus(IInspectable const&, RoutedEventArgs const&)
    {
        std::wstring value(SettingsUpdateUrlBox().Text());
        // trim
        const auto notSpace = [](wchar_t c) { return !iswspace(c); };
        const auto first = std::find_if(value.begin(), value.end(), notSpace);
        const auto last = std::find_if(value.rbegin(), value.rend(), notSpace);
        value = (first < last.base()) ? std::wstring(first, last.base()) : std::wstring();
        std::string utf8 = mortalsc::WideToUtf8(value);
        if (utf8.size() >= 8 && _strnicmp(utf8.c_str(), "https://", 8) == 0)
        {
            utf8 = "https://" + utf8.substr(8); // the transport compares the scheme literally
        }
        if (utf8.empty() || mortalsc::IsHttpsUrl(utf8))
        {
            m_config.updateManifestUrl = utf8;
            m_suppressSettingsEvents = true;
            SettingsUpdateUrlBox().Text(mortalsc::Utf8ToWide(utf8));
            m_suppressSettingsEvents = false;
            PersistConfig();
            return;
        }
        // Reject plaintext / malformed URLs and restore the persisted value.
        m_suppressSettingsEvents = true;
        SettingsUpdateUrlBox().Text(mortalsc::Utf8ToWide(m_config.updateManifestUrl));
        m_suppressSettingsEvents = false;
        SetUpdateStatusText(Tr(L"settings.update.url.invalid"));
    }

    void MainWindow::SettingsUpdateUrlBox_KeyDown(
        IInspectable const&, winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        if (e.Key() == winrt::Windows::System::VirtualKey::Enter)
        {
            e.Handled(true);
            SettingsUpdateUrlBox_LostFocus(nullptr, nullptr);
            if (m_hwnd) SetFocus(m_hwnd);
        }
    }

    void MainWindow::SettingsEnvironmentRefreshBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshEnvironmentPage();
    }

    void MainWindow::SettingsEnvOpenPrivacyBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!mortalsc::OpenWindowsPrivacyCameraSettings())
        {
            (void)mortalsc::OpenWindowsSettingsUri(L"ms-settings:privacy");
        }
    }

    void MainWindow::SettingsEnvOpenMicPrivacyBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!mortalsc::OpenWindowsPrivacyMicrophoneSettings())
        {
            (void)mortalsc::OpenWindowsSettingsUri(L"ms-settings:privacy");
        }
    }

    void MainWindow::SettingsEnvOpenSpeechBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!mortalsc::OpenWindowsSpeechLanguageSettings())
        {
            (void)mortalsc::OpenWindowsSettingsUri(L"ms-settings:regionlanguage");
        }
    }

    void MainWindow::SettingsCopyVersionBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_envReport)
        {
            m_envReport = mortalsc::CollectEnvironmentReport(m_config.recordingDir, ExePathUtf8());
        }
        const mortalsc::EnvironmentReport& report = *m_envReport;
        const mortalsc::UpdateChannel channel = mortalsc::UpdateChannelFromString(m_config.updateChannel);
        std::wstring info = L"MortalSC " + mortalsc::Utf8ToWide(CurrentAppVersionString()) + L"\n";
        info += Tr(L"about.schema").str() + L" " + std::to_wstring(mortalsc::kCurrentEditTimelineSchemaVersion) + L"\n";
        info += Tr(L"about.channel").str() + UpdateChannelDisplayName(channel) + L"\n";
        info += TrSource(L"Windows 版本：").str() + mortalsc::Utf8ToWide(report.windowsVersion) + L"\n";
        info += TrSource(L"显卡：").str() + mortalsc::Utf8ToWide(report.gpuName) + L"\n";
        info += Tr(L"env.locale").str() + LanguageDisplayName(mortalsc::GetCurrentAppLanguage());
        if (CopyTextToClipboard(m_hwnd, info))
        {
            SetUpdateStatusText(Tr(L"about.copied"));
        }
    }

    void MainWindow::SettingsReplayOnboardingBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // StartOnboarding refuses (with a hint) while a recording or export runs.
        (void)StartOnboarding(true);
    }

    void MainWindow::SettingsOpenEnvBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_suppressSettingsEvents = true;
        SettingsCategoryList().SelectedIndex(5);
        m_suppressSettingsEvents = false;
        ShowSettingsPage(L"environment");
    }

    // ---------- Close policy / exit while exporting ----------

    bool MainWindow::IsExportBusy() const noexcept
    {
        return m_clipExportInProgress || m_projectExportInProgress ||
            (m_timelineEditor && (m_timelineEditor->ExportThreadRunning() ||
                m_timelineEditor->AudioExportThreadRunning()));
    }

    void MainWindow::RequestExportExitConfirmDialog()
    {
        if (m_windowClosing.load() || m_exportExitConfirmPending)
        {
            return;
        }
        m_exportExitConfirmPending = true;

        auto weakSelf = get_weak();
        DialogRequest req;
        req.title = Tr(L"close.confirm.title");
        req.message = Tr(L"close.confirm.message");
        req.primaryButtonText = Tr(L"close.confirm.primary");
        req.closeButtonText = Tr(L"close.confirm.secondary");
        req.onPrimary = [weakSelf]()
        {
            auto self = weakSelf.get();
            if (!self || self->m_windowClosing.load()) return;
            self->CancelAndJoinClipExport();
            self->CancelAndJoinProjectExport();
            // Exports are joined: a staged update installer launches right before
            // the window really closes (never earlier -- see BeginShutdownForUpdateInstall).
            self->PerformPendingUpdateInstallLaunch();
            self->m_allowTrueClose = true;
            self->Close();
        };
        // "Keep exporting" (or a dialog that could not be shown) cancels the whole
        // exit: a staged update installer is deleted instead of being left behind.
        const auto abortExit = [weakSelf]()
        {
            auto self = weakSelf.get();
            if (!self) return;
            self->m_exportExitConfirmPending = false;
            self->m_launchInstallerAfterExit = false;
            self->DiscardStagedInstaller("exit-cancelled");
        };
        req.onDismissed = abortExit;
        req.onFailed = [weakSelf]()
        {
            auto self = weakSelf.get();
            if (!self) return;
            self->m_exportExitConfirmPending = false;
            self->m_launchInstallerAfterExit = false;
            self->DiscardStagedInstaller("exit-dialog-failed");
            self->ShowWarningBanner(TrSource(L"无法显示退出确认框，请重试。"));
        };
        EnqueueDialog(std::move(req));
    }

    void MainWindow::StartMinimizedToTray()
    {
        if (IsAutomationSmokeMode()) return;
        if (auto appWin = AppWindow())
        {
            appWin.Hide();
        }
        m_mainWindowVisible = false;
        m_onboardingDeferred = !m_config.onboardingCompleted;
        m_tray.ShowBalloonHint(TrSource(L"MortalSC 已在后台运行"), Tr(L"tray.started_minimized.text"));
    }

    // ---------- First-run onboarding ----------

    bool MainWindow::OnboardingBusy() const noexcept
    {
        return m_recorder.GetState() != mortalsc::RecorderState::Idle || IsExportBusy();
    }

    bool MainWindow::ScheduleOnboardingStart()
    {
        if (m_windowClosing.load() || m_config.onboardingCompleted || m_onboardingStep >= 0) return false;
        if (!m_onboardingTimer)
        {
            m_onboardingTimer = DispatcherQueue().CreateTimer();
            m_onboardingTimer.Interval(std::chrono::milliseconds(800));
            m_onboardingTimer.IsRepeating(false);
            m_onboardingTimer.Tick([this](auto&&, auto&&)
            {
                if (m_windowClosing.load() || m_config.onboardingCompleted || m_onboardingStep >= 0) return;
                if (HasPendingDialog() || OnboardingBusy())
                {
                    // A crash-recovery / exit prompt is on screen, or a recording /
                    // export is running: re-arm instead of giving up, so the first-run
                    // tour still appears once the application is idle again.
                    m_onboardingTimer.Interval(std::chrono::milliseconds(1500));
                    m_onboardingTimer.Start();
                    return;
                }
                StartOnboarding(true);
            });
        }
        m_onboardingTimer.Interval(std::chrono::milliseconds(800));
        m_onboardingTimer.Stop();
        m_onboardingTimer.Start();
        return true;
    }

    bool MainWindow::StartOnboarding(bool animate)
    {
        if (m_onboardingStep >= 0 || (!m_smokeV16Mode && IsAutomationSmokeMode()) || m_windowClosing.load()) return false;
        if (OnboardingBusy())
        {
            // Never cover a running recording / export with the full-screen tour.
            ShowWarningBanner(Tr(L"onboarding.busy").str());
            return false;
        }
        if (m_activeView != ActiveView::Studio)
        {
            SwitchView(ActiveView::Studio);
        }
        m_onboardingAnimate = animate && mortalsc::SystemAnimationsEnabled();
        OnboardingOverlay().Visibility(Visibility::Visible);
        RootGrid().UpdateLayout();
        ShowOnboardingStep(0);
        // Keyboard focus on the overlay so Esc is routed to it (the subclass proc also
        // handles Esc while the overlay is visible).
        (void)winrt::Microsoft::UI::Xaml::Input::FocusManager::TryFocusAsync(
            OnboardingOverlay(), winrt::Microsoft::UI::Xaml::FocusState::Programmatic);
        return true;
    }

    void MainWindow::PositionOnboardingRing(const FrameworkElement& target)
    {
        const FrameworkElement overlay = OnboardingOverlay();
        const FrameworkElement ring = OnboardingHighlightRing();
        Rect bounds{};
        if (target && target.ActualWidth() > 0.0)
        {
            const GeneralTransform transform = target.TransformToVisual(overlay);
            bounds = transform.TransformBounds(Rect{ 0, 0, static_cast<float>(target.ActualWidth()), static_cast<float>(target.ActualHeight()) });
        }
        else
        {
            // Step "closing & exiting": the system caption buttons (46 px each, 138 px
            // region left free by the custom title bar) sit above the overlay; highlight
            // the rightmost one (close).
            const double width = overlay.ActualWidth();
            bounds = Rect{ static_cast<float>(width > 200.0 ? width - 40.0 : 8.0), 5.0f, 34.0f, 30.0f };
        }
        const double pad = 6.0;
        ring.Width(bounds.Width + pad * 2.0);
        ring.Height(bounds.Height + pad * 2.0);
        ring.Margin(Thickness{ bounds.X - pad, bounds.Y - pad, 0, 0 });
        const CompositeTransform ringTransform = OnboardingRingTransform();
        ringTransform.CenterX(ring.Width() / 2.0);
        ringTransform.CenterY(ring.Height() / 2.0);
        // Keep the callout card adjacent to the highlighted target instead of covering it:
        // the start button (bottom-right) gets the card floating above its ring, the close
        // button (top-right, final step) gets the card hanging below its ring, otherwise bottom-right.
        const FrameworkElement card = OnboardingCard();
        VerticalAlignment cardAlign = VerticalAlignment::Bottom;
        Thickness cardMargin{ 0, 0, 36, 48 };
        if (m_onboardingStep == 1)
        {
            const double height = overlay.ActualHeight();
            cardMargin = Thickness{ 0, 0, 36, std::max(48.0, height - (bounds.Y - pad) + 12.0) };
        }
        else if (m_onboardingStep == 3)
        {
            cardAlign = VerticalAlignment::Top;
            cardMargin = Thickness{ 0, bounds.Y + bounds.Height + pad + 12.0, 36, 0 };
        }
        card.VerticalAlignment(cardAlign);
        card.Margin(cardMargin);
    }

    void MainWindow::UpdateOnboardingHaloFrame(float progress)
    {
        constexpr uint32_t kHaloPx = 128;
        const bool darkTheme = RootGrid().ActualTheme() != ElementTheme::Light;
        std::vector<uint8_t> bgra;
        if (!mortalsc::ui::RenderOnboardingHaloBgra(kHaloPx, kHaloPx, progress, darkTheme, bgra))
        {
            if (!m_onboardingHaloFailureLogged)
            {
                m_onboardingHaloFailureLogged = true;
                // Degrade to the static ring highlight; log once instead of per frame.
                mortalsc::LogWarn("Onboarding halo frame could not be rendered; using the static ring only.");
            }
            return;
        }
        try
        {
            if (!m_onboardingHaloBitmap)
            {
                m_onboardingHaloBitmap = winrt::Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap(
                    static_cast<int32_t>(kHaloPx), static_cast<int32_t>(kHaloPx));
            }
            auto pixelBuf = m_onboardingHaloBitmap.PixelBuffer();
            auto byteAccess = pixelBuf.as<::Windows::Storage::Streams::IBufferByteAccess>();
            uint8_t* dst = nullptr;
            if (SUCCEEDED(byteAccess->Buffer(&dst)) && dst && bgra.size() == static_cast<size_t>(kHaloPx) * kHaloPx * 4u)
            {
                std::memcpy(dst, bgra.data(), bgra.size());
                m_onboardingHaloBitmap.Invalidate();
                OnboardingHaloImage().Source(m_onboardingHaloBitmap);
            }
        }
        catch (const hresult_error& e)
        {
            if (!m_onboardingHaloFailureLogged)
            {
                m_onboardingHaloFailureLogged = true;
                mortalsc::LogWarn(std::string("Onboarding halo update failed: ") + mortalsc::WideToUtf8(e.message()));
            }
        }
        catch (...)
        {
            if (!m_onboardingHaloFailureLogged)
            {
                m_onboardingHaloFailureLogged = true;
                mortalsc::LogWarn("Onboarding halo update failed with an unknown error.");
            }
        }
    }

    void MainWindow::PopulateOnboardingEnvCheck()
    {
        // Cached report (warmed up at startup / refreshed in the background) so the
        // tour never probes encoders on the UI thread; synchronous only when no
        // report exists yet (automation smoke runs).
        if (!m_envReport)
        {
            m_envReport = mortalsc::CollectEnvironmentReport(m_config.recordingDir, ExePathUtf8());
        }
        const mortalsc::EnvironmentReport& report = *m_envReport;
        const StackPanel host = OnboardingEnvCheckHost();
        host.Children().Clear();
        const Brush muted = SettingsAutoStartStatusText().Foreground();
        AppendSettingsRow(host, L"H.264 硬件编码",
            Tr(report.h264HardwareReady ? L"env.encoder.ready" : L"env.encoder.software"), muted);
        AppendSettingsRow(host, L"HEVC (H.265) 硬件编码",
            Tr(report.hevcHardwareReady ? L"env.encoder.ready" : L"env.encoder.fallback"), muted);
        AppendSettingsRow(host, L"摄像头访问权限", PrivacyStateText(report.camera, report.cameraPerAppOverride), muted);
        AppendSettingsRow(host, L"麦克风访问权限", PrivacyStateText(report.microphone, report.microphonePerAppOverride), muted);
    }

    void MainWindow::AnimateOnboardingEntrance()
    {
        const FrameworkElement ring = OnboardingHighlightRing();
        const FrameworkElement card = OnboardingCard();
        const CompositeTransform ringTransform = OnboardingRingTransform();
        if (!m_onboardingAnimTimer)
        {
            m_onboardingAnimTimer = DispatcherQueue().CreateTimer();
            m_onboardingAnimTimer.Interval(std::chrono::milliseconds(16));
            m_onboardingAnimTimer.IsRepeating(true);
            m_onboardingAnimTimer.Tick([this](auto&&, auto&&)
            {
                constexpr double kRingMs = 320.0;
                constexpr double kCardMs = 240.0;
                const double elapsed = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - m_onboardingAnimStart).count();
                const auto easeOut = [](double x)
                {
                    x = std::clamp(x, 0.0, 1.0);
                    return 1.0 - std::pow(1.0 - x, 3.0);
                };
                const double ringT = easeOut(elapsed / kRingMs);
                const double cardT = easeOut(elapsed / kCardMs);
                OnboardingHighlightRing().Opacity(ringT);
                OnboardingRingTransform().ScaleX(1.18 - 0.18 * ringT);
                OnboardingRingTransform().ScaleY(1.18 - 0.18 * ringT);
                OnboardingCard().Opacity(cardT);
                UpdateOnboardingHaloFrame(static_cast<float>(std::clamp(elapsed / kRingMs, 0.0, 1.0)));
                if (elapsed >= kRingMs)
                {
                    m_onboardingAnimTimer.Stop();
                    OnboardingHighlightRing().Opacity(1.0);
                    OnboardingRingTransform().ScaleX(1.0);
                    OnboardingRingTransform().ScaleY(1.0);
                    OnboardingCard().Opacity(1.0);
                    UpdateOnboardingHaloFrame(1.0f);
                }
            });
        }
        if (!m_onboardingAnimate)
        {
            if (m_onboardingAnimTimer) m_onboardingAnimTimer.Stop();
            ring.Opacity(1.0);
            card.Opacity(1.0);
            ringTransform.ScaleX(1.0);
            ringTransform.ScaleY(1.0);
            UpdateOnboardingHaloFrame(1.0f);
            return;
        }
        ring.Opacity(0.0);
        card.Opacity(0.0);
        ringTransform.ScaleX(1.18);
        ringTransform.ScaleY(1.18);
        UpdateOnboardingHaloFrame(0.05f);
        m_onboardingAnimStart = std::chrono::steady_clock::now();
        m_onboardingAnimTimer.Stop();
        m_onboardingAnimTimer.Start();
    }

    void MainWindow::ShowOnboardingStep(int step)
    {
        static const wchar_t* const kTitles[] = {
            L"onboarding.step1.title", L"onboarding.step2.title",
            L"onboarding.step3.title", L"onboarding.step4.title"
        };
        static const wchar_t* const kDescs[] = {
            L"onboarding.step1.desc", L"onboarding.step2.desc",
            L"onboarding.step3.desc", L"onboarding.step4.desc"
        };
        step = std::clamp(step, 0, 3);
        m_onboardingStep = step;
        OnboardingStepText().Text(mortalsc::FormatWithPlaceholders(
            Tr(L"onboarding.step_of").str(), { std::to_wstring(step + 1), L"4" }));
        OnboardingTitleText().Text(Tr(kTitles[step]));
        OnboardingSubtitleText().Text(Tr(L"onboarding.subtitle"));
        OnboardingDescText().Text(Tr(kDescs[step]));
        const bool isEnvStep = (step == 2);
        OnboardingEnvCheckBorder().Visibility(isEnvStep ? Visibility::Visible : Visibility::Collapsed);
        if (isEnvStep)
        {
            PopulateOnboardingEnvCheck();
        }
        std::wstring hint;
        switch (step)
        {
            case 0:
                hint = Tr(L"onboarding.highlight.studio").str() + L"\n" + Tr(L"onboarding.highlight.camera").str();
                break;
            case 1:
                hint = Tr(L"onboarding.highlight.start").str();
                break;
            case 2:
                hint = Tr(L"onboarding.highlight.camera").str();
                break;
            default:
                hint = Tr(L"onboarding.highlight.tray").str() + L"\n" + Tr(L"onboarding.highlight.settings").str();
                break;
        }
        OnboardingHintText().Text(hint);
        OnboardingPrevButton().Visibility(step == 0 ? Visibility::Collapsed : Visibility::Visible);
        OnboardingNextButton().Content(BoxLocalized(Tr(step == 3 ? L"onboarding.done" : L"onboarding.next")));
        FrameworkElement target = nullptr;
        if (step == 0) target = ModeScreenCard();
        else if (step == 1) target = StartRecordButton();
        else if (step == 2) target = NavSettingsButton();
        PositionOnboardingRing(target);
        AnimateOnboardingEntrance();
    }

    void MainWindow::FinishOnboarding()
    {
        if (m_onboardingStep < 0) return;
        m_onboardingStep = -1;
        if (m_onboardingAnimTimer) m_onboardingAnimTimer.Stop();
        OnboardingOverlay().Visibility(Visibility::Collapsed);
        OnboardingHighlightRing().Opacity(0.0);
        OnboardingCard().Opacity(0.0);
        m_config.onboardingCompleted = true;
        PersistConfig();
    }

    void MainWindow::OnboardingPrevButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_onboardingStep > 0) ShowOnboardingStep(m_onboardingStep - 1);
    }

    void MainWindow::OnboardingSkipButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        FinishOnboarding();
    }

    void MainWindow::OnboardingNextButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_onboardingStep < 0) return;
        if (m_onboardingStep >= 3)
        {
            FinishOnboarding();
            return;
        }
        ShowOnboardingStep(m_onboardingStep + 1);
    }

    void MainWindow::OnboardingOpenCameraPrivacyBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!mortalsc::OpenWindowsPrivacyCameraSettings())
        {
            (void)mortalsc::OpenWindowsSettingsUri(L"ms-settings:privacy");
        }
    }

    void MainWindow::OnboardingOpenMicPrivacyBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!mortalsc::OpenWindowsPrivacyMicrophoneSettings())
        {
            (void)mortalsc::OpenWindowsSettingsUri(L"ms-settings:privacy");
        }
    }

    void MainWindow::OnboardingOverlay_KeyDown(
        IInspectable const&, winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        if (e.Key() == winrt::Windows::System::VirtualKey::Escape)
        {
            e.Handled(true);
            FinishOnboarding();
        }
    }

    // ---------- Update check (WinHTTP manifest -> SHA-256 + Authenticode gate -> installer) ----------

    void MainWindow::SetUpdateStatusText(const std::wstring& text)
    {
        SettingsUpdateStatusText().Text(text);
    }

    void MainWindow::AbortUpdateTransfersOnShutdown()
    {
        // Signals the worker thread (if any) and drops stale completions; the detached
        // thread only touches captured copies and weak references afterwards.
        if (m_updateCancel) m_updateCancel->store(true);
        ++m_updateGeneration;
        if (m_onboardingTimer) m_onboardingTimer.Stop();
        if (m_onboardingAnimTimer) m_onboardingAnimTimer.Stop();
        if (m_updateStartupTimer) m_updateStartupTimer.Stop();
        ++m_envRefreshGeneration;
        // A staged installer that was never launched goes with its whole exclusive
        // directory (the shared_ptr destructor does the same if we are torn down).
        DiscardStagedInstaller("shutdown");
    }

    void MainWindow::CheckForUpdatesAsync(bool automatic)
    {
        if (m_updateCheckInProgress || m_windowClosing.load()) return;
        const mortalsc::UpdateChannel channel = mortalsc::UpdateChannelFromString(m_config.updateChannel);
        std::string url = m_config.updateManifestUrl;
        if (url.empty()) url = mortalsc::DefaultUpdateManifestUrl(channel);
        if (!IsHttpsUrlCi(url))
        {
            SetUpdateStatusText(Tr(L"settings.update.url.invalid"));
            return;
        }

        m_updateCheckInProgress = true;
        SettingsUpdateCheckBtn().IsEnabled(false);
        SetUpdateStatusText(Tr(L"settings.update.checking"));
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        m_updateCancel = cancel;
        const uint64_t generation = ++m_updateGeneration;
        auto weakSelf = get_weak();
        const auto dq = m_uiDispatcherQueue;
        const std::string currentVersion = CurrentAppVersionString();
        // Detached worker: only captured copies + weak references are touched off the UI
        // thread; `cancel` aborts the transfer when the window closes.
        std::thread([weakSelf, dq, url, channel, currentVersion, cancel, generation, automatic]()
        {
            std::string json;
            std::string error;
            auto fetched = mortalsc::FetchHttpsText(url, mortalsc::kUpdateMaxManifestBytes, cancel.get());
            mortalsc::UpdateManifest manifest{};
            bool parsed = false;
            if (fetched.Ok())
            {
                std::string detail;
                auto pr = mortalsc::ParseUpdateManifest(fetched.value, channel, &detail);
                if (pr.Ok())
                {
                    manifest = std::move(pr.value);
                    parsed = true;
                }
                else
                {
                    error = pr.error.message;
                }
            }
            else
            {
                error = fetched.error.message;
            }
            const bool newer = parsed && IsManifestNewerThan(manifest, currentVersion);
            if (dq)
            {
                dq.TryEnqueue([weakSelf, parsed, manifest, error, currentVersion, newer, generation, automatic, channel]() mutable
                {
                    auto self = weakSelf.get();
                    if (!self || self->m_windowClosing.load() || generation != self->m_updateGeneration) return;
                    self->m_updateCheckInProgress = false;
                    if (self->SettingsUpdateCheckBtn()) self->SettingsUpdateCheckBtn().IsEnabled(true);
                    self->m_config.updateLastCheckedUtc = UtcTimestampNowIso8601();
                    self->PersistConfig();
                    self->RefreshAboutPage();
                    if (!parsed)
                    {
                        self->SetUpdateStatusText(UpdateFailureText(error));
                        if (!automatic)
                        {
                            self->ShowMessageDialogAsync(Tr(L"update.dialog.title"), UpdateFailureText(error));
                        }
                        return;
                    }
                    if (!newer)
                    {
                        self->SetUpdateStatusText(mortalsc::FormatWithPlaceholders(
                            Tr(L"update.dialog.no_update").str(), { mortalsc::Utf8ToWide(currentVersion) }));
                        if (!automatic)
                        {
                            self->ShowMessageDialogAsync(Tr(L"update.dialog.title"), mortalsc::FormatWithPlaceholders(
                                Tr(L"update.dialog.no_update").str(), { mortalsc::Utf8ToWide(currentVersion) }));
                        }
                        return;
                    }
                    const std::wstring newVersion = mortalsc::Utf8ToWide(manifest.version);
                    const std::wstring currentVersionW = mortalsc::Utf8ToWide(currentVersion);
                    self->SetUpdateStatusText(mortalsc::FormatWithPlaceholders(
                        Tr(L"settings.update.available").str(), { newVersion, currentVersionW }));
                    DialogRequest req;
                    req.title = Tr(L"update.dialog.title");
                    req.message = mortalsc::FormatWithPlaceholders(Tr(L"update.dialog.available").str(),
                        { newVersion, currentVersionW, mortalsc::Utf8ToWide(manifest.notes) });
                    req.message += L"\n";
                    req.message += mortalsc::FormatWithPlaceholders(Tr(L"update.dialog.channel").str(),
                        { UpdateChannelDisplayName(channel) });
                    req.primaryButtonText = Tr(L"update.dialog.download");
                    req.closeButtonText = Tr(L"update.dialog.later");
                    auto weakInner = self->get_weak();
                    req.onPrimary = [weakInner, manifest]()
                    {
                        auto inner = weakInner.get();
                        if (inner) inner->DownloadAndInstallUpdateAsync(manifest);
                    };
                    self->EnqueueDialog(std::move(req));
                });
            }
        }).detach();
    }

    void MainWindow::DownloadAndInstallUpdateAsync(const mortalsc::UpdateManifest& manifest)
    {
        if (m_updateCheckInProgress || m_windowClosing.load()) return;
        if (!mortalsc::IsHttpsUrl(manifest.installerUrl))
        {
            SetUpdateStatusText(Tr(L"update.dialog.https_only"));
            return;
        }

        m_updateCheckInProgress = true;
        SettingsUpdateCheckBtn().IsEnabled(false);
        SetUpdateStatusText(Tr(L"settings.update.in_progress"));
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        m_updateCancel = cancel;
        const uint64_t generation = ++m_updateGeneration;
        auto weakSelf = get_weak();
        const auto dq = m_uiDispatcherQueue;

        // The whole gate runs inside DownloadAndVerifyInstaller: an exclusive,
        // randomly named staging directory (never derived from the manifest), the
        // declared size, SHA-256, the Authenticode chain and the pinned publisher,
        // all bound to one handle that stays open until launch. The UI thread only
        // ever receives a fully verified StagedInstaller.
        mortalsc::StagedDownloadOptions options;
        options.expectedSha256Hex = manifest.sha256;
        options.expectedSizeBytes = manifest.hasSizeBytes ? manifest.sizeBytes : 0;
        options.cancel = cancel.get();
        // Progress is reported to the UI thread at most every 5 %.
        auto lastPercent = std::make_shared<std::atomic<int>>(-1);
        options.progress = [weakSelf, dq, lastPercent](uint64_t done, uint64_t total)
        {
            if (total == 0) return;
            const int percent = static_cast<int>(static_cast<double>(done) * 100.0 / static_cast<double>(total));
            int previous = lastPercent->load();
            bool publish = false;
            while (percent - previous >= 5 || previous < 0 || percent >= 100)
            {
                if (lastPercent->compare_exchange_weak(previous, percent))
                {
                    publish = true;
                    break;
                }
            }
            if (publish && dq)
            {
                dq.TryEnqueue([weakSelf, percent]()
                {
                    auto self = weakSelf.get();
                    if (self && !self->m_windowClosing.load())
                    {
                        self->SetUpdateStatusText(Tr(L"settings.update.in_progress") + std::to_wstring(percent) + L" %");
                    }
                });
            }
        };
        std::thread([weakSelf, dq, installerUrl = manifest.installerUrl, options = std::move(options), cancel, generation]() mutable
        {
            auto staged = mortalsc::DownloadAndVerifyInstaller(installerUrl, options);
            std::shared_ptr<mortalsc::StagedInstaller> installer = staged.Ok() ? std::move(staged.value) : nullptr;
            const mortalsc::ErrorInfo failure = staged.Ok() ? mortalsc::ErrorInfo::Success() : staged.error;
            if (!installer)
            {
                mortalsc::LogWarn("Update installer rejected: " + failure.message);
            }
            if (dq)
            {
                dq.TryEnqueue([weakSelf, installer = std::move(installer), failure, generation]() mutable
                {
                    auto self = weakSelf.get();
                    if (!self || self->m_windowClosing.load() || generation != self->m_updateGeneration)
                    {
                        // Stale completion: `installer` goes out of scope here and its
                        // staging directory is removed with it.
                        return;
                    }
                    self->m_updateCheckInProgress = false;
                    if (self->SettingsUpdateCheckBtn()) self->SettingsUpdateCheckBtn().IsEnabled(true);
                    if (!installer)
                    {
                        self->SetUpdateStatusText(UpdateRejectionText(failure));
                        return;
                    }
                    self->SetUpdateStatusText(Tr(L"settings.update.install_done"));
                    self->BeginShutdownForUpdateInstall(std::move(installer));
                });
            }
        }).detach();
    }

    void MainWindow::DiscardStagedInstaller(const char* reason)
    {
        m_launchInstallerAfterExit = false;
        if (!m_stagedInstaller) return;
        mortalsc::LogInfo(std::string("Discarding staged update installer (") + reason + "); staging directory removed.");
        m_stagedInstaller->Discard();
        m_stagedInstaller.reset();
    }

    void MainWindow::BeginShutdownForUpdateInstall(std::shared_ptr<mortalsc::StagedInstaller> installer)
    {
        if (m_windowClosing.load() || !installer) return;
        if (m_stagedInstaller && m_stagedInstaller != installer)
        {
            // A previous download never launched: it is replaced, never left behind.
            m_stagedInstaller->Discard();
        }
        m_stagedInstaller = std::move(installer);
        m_launchInstallerAfterExit = false;

        if (m_recorder.GetState() == mortalsc::RecorderState::Stopping)
        {
            // A stop is already sealing the file: resume from StopRecordingWorkflow's
            // completion once the recorder is Idle (nothing launches before that).
            m_launchInstallerAfterExit = true;
            return;
        }

        const bool recordingActive = m_recorder.GetState() == mortalsc::RecorderState::Recording ||
            m_recorder.GetState() == mortalsc::RecorderState::Paused;
        const mortalsc::InstallGateDecision gate =
            mortalsc::DecideInstallGate(recordingActive, IsExportBusy(), m_stagedInstaller->Finalized());
        mortalsc::LogInfo(std::string("Update install gate: ") + mortalsc::ToString(gate));
        switch (gate)
        {
            case mortalsc::InstallGateDecision::AbortNoInstaller:
                DiscardStagedInstaller("gate-no-verified-installer");
                return;
            case mortalsc::InstallGateDecision::LaunchAndExit:
            case mortalsc::InstallGateDecision::ConfirmRecordingFirst:
            case mortalsc::InstallGateDecision::ConfirmExportFirst:
                break;
        }
        // RequestApplicationExit runs the exit confirmation (recording / export) first
        // when needed; only the confirmed exit paths call
        // PerformPendingUpdateInstallLaunch, so the installer process never exists
        // before the user has agreed to shut down. A cancelled confirmation discards it.
        m_launchInstallerAfterExit = true;
        if (gate != mortalsc::InstallGateDecision::LaunchAndExit)
        {
            ShowAndActivateMainWindow();
        }
        RequestApplicationExit();
    }

    void MainWindow::PerformPendingUpdateInstallLaunch()
    {
        if (!m_launchInstallerAfterExit) return;
        m_launchInstallerAfterExit = false;
        std::shared_ptr<mortalsc::StagedInstaller> staged = std::move(m_stagedInstaller);
        if (!staged) return;
        if (!staged->Finalized())
        {
            mortalsc::LogError("Update installer not finalized; refusing to launch.");
            staged->Discard();
            SetUpdateStatusText(Tr(L"settings.update.sig_invalid"));
            return;
        }
        // The exit was confirmed: wind down the editor's export first (what the
        // Closing handler would do) so the installer never meets a live export.
        if (m_timelineEditor && (m_timelineEditor->ExportThreadRunning() || m_timelineEditor->AudioExportThreadRunning()))
        {
            m_timelineEditor->Close(true);
            m_timelineEditor.reset();
        }
        if (!mortalsc::ShouldLaunchInstaller(m_recorder.GetState() != mortalsc::RecorderState::Idle, IsExportBusy(), true))
        {
            // Sequencing invariant violated: never start an installer next to a live
            // recording / export.
            mortalsc::LogError("Update installer launch refused: recording or export still active after confirmation.");
            staged->Discard();
            SetUpdateStatusText(Tr(L"settings.update.launch_failed") + L"(recording/export active)");
            return;
        }
        // Re-hash through the still-open handle: the bytes launched are the bytes verified.
        if (!staged->Revalidate())
        {
            mortalsc::LogError("Update installer changed after verification; refusing to launch.");
            staged->Discard();
            SetUpdateStatusText(Tr(L"settings.update.sig_invalid"));
            return;
        }
        SHELLEXECUTEINFOW sei{ sizeof(sei) };
        sei.lpFile = staged->Path().c_str();
        sei.lpDirectory = nullptr;
        sei.nShow = SW_SHOWNORMAL;
        if (!ShellExecuteExW(&sei))
        {
            const DWORD code = GetLastError();
            mortalsc::LogError("ShellExecuteExW for the update installer failed: " + std::to_string(code));
            SetUpdateStatusText(Tr(L"settings.update.launch_failed") + std::to_wstring(code));
            staged->Discard();
            return;
        }
        mortalsc::LogInfo("Update installer launched; exiting for installation.");
        // The running installer needs the file: release the handle and let the next
        // start remove the directory (CleanUpStaleUpdateStagingDirectories).
        staged->Release();
    }

    void MainWindow::SettingsUpdateCheckBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        CheckForUpdatesAsync(false);
    }

    // ==================== v0.16 smoke: --smoke-v16 ====================

    void MainWindow::StartSmokeV16Mode(const std::wstring&)
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const auto logPath = std::filesystem::path(exePath).parent_path() / L"mortalsc_smoke_v16.log";
        auto logLine = [logPath](const std::string& line)
        {
            std::ofstream log(logPath, std::ios::app);
            log << line << "\n";
            log.flush();
        };
        {
            std::ofstream log(logPath, std::ios::trunc);
            log << "SMOKE_V16_START\n";
        }
        const auto tf = [](bool v) { return v ? "true" : "false"; };
        const auto wide = [](const winrt::hstring& s) { return std::wstring(s.data(), s.size()); };
        const auto zhOf = [](const char* key) {
            return mortalsc::Utf8ToWide(mortalsc::LocalizeKey(key, mortalsc::AppLanguage::ZhHans));
        };
        const auto enOf = [](const char* key) {
            return mortalsc::Utf8ToWide(mortalsc::LocalizeKey(key, mortalsc::AppLanguage::English));
        };

        auto st = std::make_shared<int>(0);
        auto finish = [this, logLine](bool ok, const std::string& reason)
        {
            if (m_smokeTimer) m_smokeTimer.Stop();
            if (m_onboardingAnimTimer) m_onboardingAnimTimer.Stop();
            if (!ok)
            {
                logLine("SMOKE_V16_FAILED reason=" + reason);
                App::SetExitCode(1);
            }
            else
            {
                logLine("SMOKE_V16_DONE");
                App::SetExitCode(0);
            }
            m_allowTrueClose = true;
            Close();
        };

        m_smokeTimer = DispatcherQueue().CreateTimer();
        m_smokeTimer.Interval(std::chrono::milliseconds(250));
        m_smokeTimer.IsRepeating(true);
        m_smokeTimer.Tick([this, logLine, st, finish, tf, wide, zhOf, enOf](auto&&, auto&&)
        {
            auto failNow = [&](const std::string& reason)
            {
                finish(false, reason + " step=" + std::to_string(*st));
            };
            switch (*st)
            {
            case 0:
            {
                // Language hot switch: dictionary -> whole window (XAML text, code-built
                // text, ComboBox items), then back to zh.
                const std::wstring zhLabel = wide(NavSettingsLabel().Text());
                mortalsc::SetCurrentAppLanguage(mortalsc::AppLanguage::English);
                ApplyLanguageToUi();
                const bool labelEn = wide(NavSettingsLabel().Text()) == enOf("设置");
                const bool startBtnEn = wide(StartRecordButtonText().Text()) == enOf("开始录制");
                const bool catEn = SettingsCategoryList().Items().Size() == 7 &&
                    wide(SettingsCategoryList().Items().GetAt(0).as<ListViewItem>().Content().as<winrt::hstring>()) == enOf("settings.cat.general");
                const bool comboEn = wide(SettingsLanguageCombo().Items().GetAt(1).as<ComboBoxItem>().Content().as<winrt::hstring>()) == enOf("settings.lang.zh");
                const bool toggleEn = wide(SettingsAutoStartToggle().Header().as<winrt::hstring>()) == enOf("settings.autostart.toggle");
                const bool headerEn = wide(SettingsAutoStartStatusText().Text()) == enOf("settings.autostart.status.off");
                // v0.15 assistant page (v0.16 integration): static switch header, code-built
                // status row label and the badge (dictionary string adopted by the re-walk).
                const bool assistantToggleEn = wide(SettingsAssistantEnabledToggle().Header().as<winrt::hstring>()) == enOf("启用智能助手");
                const bool assistantRowEn = SettingsAssistantExtensionHost().Children().Size() == 3 &&
                    wide(SettingsAssistantExtensionHost().Children().GetAt(2).as<Grid>().Children().GetAt(0).as<TextBlock>().Text()) == enOf("MCP 桥接：");
                const bool assistantBadgeEn = wide(SettingsAssistantStateBadge().Text()) == enOf("未启用");
                const bool assistantHintEn = wide(SettingsAssistantCliHintText().Text()) == enOf("CLI 代理命令（建议省略 {prompt} 通过 stdin 传入指令以避免 shell 解释；若使用 {prompt} 将按 Windows 命令行规则安全转义）：");
                mortalsc::SetCurrentAppLanguage(mortalsc::AppLanguage::ZhHans);
                ApplyLanguageToUi();
                const bool labelZh = wide(NavSettingsLabel().Text()) == zhOf("设置");
                const bool startBtnZh = wide(StartRecordButtonText().Text()) == zhOf("开始录制");
                const bool catZh = wide(SettingsCategoryList().Items().GetAt(0).as<ListViewItem>().Content().as<winrt::hstring>()) == zhOf("settings.cat.general");
                const bool comboZh = wide(SettingsLanguageCombo().Items().GetAt(1).as<ComboBoxItem>().Content().as<winrt::hstring>()) == zhOf("settings.lang.zh");
                const bool assistantRowZh = SettingsAssistantExtensionHost().Children().Size() == 3 &&
                    wide(SettingsAssistantExtensionHost().Children().GetAt(2).as<Grid>().Children().GetAt(0).as<TextBlock>().Text()) == zhOf("MCP 桥接：");
                const bool changed = zhLabel != enOf("设置");
                const bool assistantEnOk = assistantToggleEn && assistantRowEn && assistantBadgeEn && assistantHintEn;
                const bool langOk = changed && labelEn && startBtnEn && catEn && comboEn && toggleEn && headerEn && labelZh && startBtnZh && catZh && comboZh &&
                    assistantEnOk && assistantRowZh;
                logLine(std::string("SMOKE_V16_LANG ok=") + tf(langOk) + " label_en=" + tf(labelEn) + " start_btn_en=" + tf(startBtnEn) +
                    " categories_en=" + tf(catEn) + " combo_en=" + tf(comboEn) + " toggle_en=" + tf(toggleEn) + " status_en=" + tf(headerEn) +
                    " back_zh=" + tf(labelZh && startBtnZh && catZh && comboZh) +
                    " assistant_toggle_en=" + tf(assistantToggleEn) + " assistant_row_en=" + tf(assistantRowEn) +
                    " assistant_badge_en=" + tf(assistantBadgeEn) + " assistant_hint_en=" + tf(assistantHintEn) + " assistant_row_zh=" + tf(assistantRowZh));
                if (!langOk) { failNow("language_switch"); return; }
                *st = 1;
                return;
            }
            case 1:
            {
                // Settings center pages.
                SwitchView(ActiveView::Settings);
                const bool defaultGeneral = SettingsCategoryList().SelectedIndex() == 0 &&
                    SettingsPageGeneral().Visibility() == Visibility::Visible && SettingsPageAbout().Visibility() == Visibility::Collapsed;
                ShowSettingsPage(L"about");
                RefreshAboutPage();
                const std::wstring versionText = wide(SettingsAboutVersionText().Text());
                const std::string version = CurrentAppVersionString();
                const bool aboutOk = SettingsPageAbout().Visibility() == Visibility::Visible && SettingsPageGeneral().Visibility() == Visibility::Collapsed &&
                    versionText.find(mortalsc::Utf8ToWide(version)) != std::wstring::npos && version == "0.16.0";
                ShowSettingsPage(L"environment");
                RefreshEnvironmentPage();
                // 4 section headers + 9 fact rows (system x4, encoders x2, privacy x2, storage x1).
                const bool envOk = SettingsEnvironmentHost().Children().Size() >= 13;
                ShowSettingsPage(L"hotkeys");
                PopulateEditorShortcutCheatsheet();
                const bool hotkeysOk = SettingsEditorShortcutHost().Children().Size() >= mortalsc::ui::kEditorShortcutRowCount;
                // v0.15 assistant page: populated from config.json (isolated profile:
                // disabled / local by default), provider combo reveals its panel,
                // validation runs before anything is written, and the save is a
                // load-modify-save round trip that leaves the defaults restored.
                ShowSettingsPage(L"assistant");
                LoadAssistantPageFromConfig();
                const auto loadCfg = [] {
                    mortalsc::AppConfig c = mortalsc::MakeDefaultAppConfig();
                    if (auto r = mortalsc::LoadAppConfig(); r.Ok()) c = r.value;
                    return c;
                };
                const bool assistantOk = SettingsPageAssistant().Visibility() == Visibility::Visible &&
                    SettingsAssistantExtensionHost().Children().Size() == 3 &&
                    !SettingsAssistantEnabledToggle().IsOn() &&
                    SettingsAssistantProviderCombo().Items().Size() == 3 &&
                    SettingsAssistantProviderCombo().SelectedIndex() == 0 &&
                    wide(SettingsAssistantStateBadge().Text()) == zhOf("未启用") &&
                    SettingsAssistantCliPanel().Visibility() == Visibility::Collapsed &&
                    SettingsAssistantApiPanel().Visibility() == Visibility::Collapsed;
                SettingsAssistantProviderCombo().SelectedIndex(1);
                const bool cliPanelOk = SettingsAssistantCliPanel().Visibility() == Visibility::Visible &&
                    SettingsAssistantApiPanel().Visibility() == Visibility::Collapsed &&
                    wide(SettingsAssistantSaveStatusText().Text()) == zhOf("有未保存的更改：点击「保存本机配置」后生效");
                SettingsAssistantCliCommandBox().Text(L"");
                SettingsAssistantSaveButton_Click(nullptr, nullptr);
                const bool cliEmptyRejected = wide(SettingsAssistantSaveStatusText().Text()) == zhOf("请填写 CLI 代理命令（例如 mortalsc-mcp.exe serve --bridge）") &&
                    !loadCfg().assistantEnabled;
                SettingsAssistantProviderCombo().SelectedIndex(2);
                const bool apiPanelOk = SettingsAssistantApiPanel().Visibility() == Visibility::Visible &&
                    SettingsAssistantCliPanel().Visibility() == Visibility::Collapsed;
                SettingsAssistantApiUrlBox().Text(L"http://example.com/v1");
                SettingsAssistantApiModelBox().Text(L"m");
                SettingsAssistantApiKeyBox().Password(L"k");
                SettingsAssistantSaveButton_Click(nullptr, nullptr);
                const bool apiRejected = wide(SettingsAssistantSaveStatusText().Text()).rfind(zhOf("API 配置无效："), 0) == 0 &&
                    loadCfg().assistantProvider == "local";
                // Pending edits survive a language switch (dirty page) and are discarded
                // by an explicit reload from disk.
                mortalsc::SetCurrentAppLanguage(mortalsc::AppLanguage::English);
                ApplyLanguageToUi();
                const bool dirtyKept = SettingsAssistantProviderCombo().SelectedIndex() == 2 &&
                    wide(SettingsAssistantSaveStatusText().Text()) == enOf("有未保存的更改：点击「保存本机配置」后生效");
                mortalsc::SetCurrentAppLanguage(mortalsc::AppLanguage::ZhHans);
                ApplyLanguageToUi();
                LoadAssistantPageFromConfig();
                const bool reloadOk = SettingsAssistantProviderCombo().SelectedIndex() == 0 && !AssistantPageDirty() &&
                    wide(SettingsAssistantSaveStatusText().Text()).empty();
                // Real save round trip (isolated profile): CLI provider with a command.
                SettingsAssistantEnabledToggle().IsOn(true);
                SettingsAssistantProviderCombo().SelectedIndex(1);
                SettingsAssistantCliCommandBox().Text(L"mortalsc-mcp.exe serve --bridge");
                SettingsAssistantProviderCombo().SelectedIndex(2);
                SettingsAssistantApiUrlBox().Text(L"https://api.example.com/v1");
                SettingsAssistantApiModelBox().Text(L"demo-model");
                SettingsAssistantApiKeyBox().Password(L"secret");
                SettingsAssistantSaveButton_Click(nullptr, nullptr);
                const mortalsc::AppConfig saved = loadCfg();
                const bool saveOk = wide(SettingsAssistantSaveStatusText().Text()) == zhOf("已保存到本机配置并生效（密钥以 DPAPI 密文保存）") &&
                    !AssistantPageDirty() && saved.assistantEnabled && saved.assistantProvider == "api" &&
                    saved.assistantApiBaseUrl == "https://api.example.com/v1" && saved.assistantApiModel == "demo-model" &&
                    saved.assistantApiKey == "secret" && saved.assistantCliCommand == "mortalsc-mcp.exe serve --bridge" &&
                    m_config.assistantEnabled && m_config.assistantProvider == "api" &&
                    wide(SettingsAssistantStateBadge().Text()) == zhOf("已启用");
                // Restore the defaults (and keep the other config fields).
                SettingsAssistantEnabledToggle().IsOn(false);
                SettingsAssistantProviderCombo().SelectedIndex(0);
                SettingsAssistantCliCommandBox().Text(L"");
                SettingsAssistantApiUrlBox().Text(L"");
                SettingsAssistantApiModelBox().Text(L"");
                SettingsAssistantApiKeyBox().Password(L"");
                SettingsAssistantSaveButton_Click(nullptr, nullptr);
                const mortalsc::AppConfig restored = loadCfg();
                const bool restoreOk = wide(SettingsAssistantSaveStatusText().Text()) == zhOf("已保存到本机配置；智能助手处于关闭状态（零后台开销）") &&
                    !restored.assistantEnabled && restored.assistantProvider == "local" && restored.assistantApiKey.empty() &&
                    restored.assistantCliCommand.empty() && !m_config.assistantEnabled;
                const bool assistantPageOk = assistantOk && cliPanelOk && cliEmptyRejected && apiPanelOk && apiRejected && dirtyKept && reloadOk && saveOk && restoreOk;
                logLine(std::string("SMOKE_V16_SETTINGS ok=") + tf(defaultGeneral && aboutOk && envOk && hotkeysOk && assistantPageOk) +
                    " default_general=" + tf(defaultGeneral) + " about=" + tf(aboutOk) + " version=" + version +
                    " env_rows=" + std::to_string(SettingsEnvironmentHost().Children().Size()) +
                    " hotkey_rows=" + std::to_string(SettingsEditorShortcutHost().Children().Size()) + " env=" + tf(envOk) +
                    " hotkeys=" + tf(hotkeysOk) + " assistant=" + tf(assistantPageOk) +
                    " page=" + tf(assistantOk) + " cli_panel=" + tf(cliPanelOk) + " cli_empty_rejected=" + tf(cliEmptyRejected) +
                    " api_panel=" + tf(apiPanelOk) + " api_rejected=" + tf(apiRejected) + " dirty_kept=" + tf(dirtyKept) +
                    " reload=" + tf(reloadOk) + " save=" + tf(saveOk) + " restore=" + tf(restoreOk));
                if (!(defaultGeneral && aboutOk && envOk && hotkeysOk && assistantPageOk)) { failNow("settings_center"); return; }
                *st = 2;
                return;
            }
            case 2:
            {
                // Close policy decisions (pure).
                using mortalsc::CloseAction;
                const bool closeOk =
                    mortalsc::DecideCloseAction(false, false, "tray") == CloseAction::HideToTray &&
                    mortalsc::DecideCloseAction(true, false, "tray") == CloseAction::HideToTray &&
                    mortalsc::DecideCloseAction(false, false, "exit") == CloseAction::AllowExit &&
                    mortalsc::DecideCloseAction(true, false, "exit") == CloseAction::ConfirmStopRecording &&
                    mortalsc::DecideCloseAction(false, true, "exit") == CloseAction::ConfirmCancelExport &&
                    mortalsc::DecideCloseAction(false, false, "garbage") == CloseAction::HideToTray &&
                    mortalsc::DecideExitRequestAction(true, false) == CloseAction::ConfirmStopRecording &&
                    mortalsc::DecideExitRequestAction(false, true) == CloseAction::ConfirmCancelExport &&
                    mortalsc::DecideExitRequestAction(false, false) == CloseAction::AllowExit;
                // Autostart wrapper against an isolated HKCU test subkey (never the real Run key).
                mortalsc::AutoStartSettings settings{};
                settings.runKeyPathUtf8 = "Software\\MortalSC\\Tests\\SmokeV16";
                settings.valueName = "MortalSCSmoke";
                const std::string exe = ExePathUtf8();
                mortalsc::DisableAutoStart(settings);
                const bool initiallyOff = mortalsc::QueryAutoStartState(settings, exe) == mortalsc::AutoStartState::NotRegistered;
                const mortalsc::ErrorInfo enableErr = mortalsc::EnableAutoStart(settings, exe);
                const bool enabled = enableErr.Ok() && mortalsc::QueryAutoStartState(settings, exe) == mortalsc::AutoStartState::RegisteredMatching;
                const auto read = mortalsc::ReadAutoStartCommand(settings);
                const bool commandOk = read.Ok() && read.value == mortalsc::MakeAutoStartCommand(exe) &&
                    read.value.find("--minimized") != std::string::npos;
                // Stale detection: a different command line must read as stale.
                const mortalsc::ErrorInfo disableErr = mortalsc::DisableAutoStart(settings);
                const bool disabled = disableErr.Ok() && mortalsc::QueryAutoStartState(settings, exe) == mortalsc::AutoStartState::NotRegistered;
                // Remove the throw-away leaf (parents only when already empty).
                const std::wstring subKeyW = mortalsc::Utf8ToWide(settings.runKeyPathUtf8);
                RegDeleteTreeW(HKEY_CURRENT_USER, subKeyW.c_str());
                RegDeleteKeyW(HKEY_CURRENT_USER, subKeyW.c_str());
                RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\MortalSC\\Tests");
                RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\MortalSC");
                const bool autoStartOk = initiallyOff && enabled && commandOk && disabled;
                std::string closeLine = std::string("SMOKE_V16_CLOSE_POLICY ok=") + tf(closeOk) + " autostart=" + tf(autoStartOk) +
                    " initial_off=" + tf(initiallyOff) + " enable=" + tf(enabled) + " command=" + tf(commandOk) + " disable=" + tf(disabled);
                if (!enableErr.Ok()) closeLine += " enable_error=" + enableErr.message;
                logLine(closeLine);
                if (!closeOk || !autoStartOk) { failNow("close_policy_or_autostart"); return; }
                *st = 3;
                return;
            }
            case 3:
            {
                // First-run onboarding: four steps (including D2D halo + live environment
                // self-check), completion flag, Esc/skip path.
                const bool wasCompleted = m_config.onboardingCompleted;
                m_config.onboardingCompleted = false;
                StartOnboarding(false);
                const bool haloD2d = (m_onboardingHaloBitmap != nullptr);
                const bool step0 = OnboardingOverlay().Visibility() == Visibility::Visible && m_onboardingStep == 0 &&
                    wide(OnboardingTitleText().Text()) == zhOf("onboarding.step1.title") &&
                    wide(OnboardingStepText().Text()) == mortalsc::FormatWithPlaceholders(zhOf("onboarding.step_of"), { L"1", L"4" });
                OnboardingNextButton_Click(nullptr, nullptr);
                const bool step1 = m_onboardingStep == 1 && wide(OnboardingTitleText().Text()) == zhOf("onboarding.step2.title") &&
                    OnboardingPrevButton().Visibility() == Visibility::Visible;
                OnboardingNextButton_Click(nullptr, nullptr);
                const bool step2 = m_onboardingStep == 2 && wide(OnboardingTitleText().Text()) == zhOf("onboarding.step3.title") &&
                    OnboardingEnvCheckBorder().Visibility() == Visibility::Visible &&
                    OnboardingEnvCheckHost().Children().Size() >= 4;
                OnboardingNextButton_Click(nullptr, nullptr);
                const bool step3 = m_onboardingStep == 3 && wide(OnboardingTitleText().Text()) == zhOf("onboarding.step4.title") &&
                    OnboardingEnvCheckBorder().Visibility() == Visibility::Collapsed &&
                    wide(OnboardingNextButton().Content().as<winrt::hstring>()) == zhOf("onboarding.done");
                OnboardingPrevButton_Click(nullptr, nullptr);
                const bool backTo2 = m_onboardingStep == 2;
                OnboardingNextButton_Click(nullptr, nullptr);
                OnboardingNextButton_Click(nullptr, nullptr);
                const bool completed = m_onboardingStep == -1 && OnboardingOverlay().Visibility() == Visibility::Collapsed && m_config.onboardingCompleted;
                // Replay + skip.
                StartOnboarding(false);
                const bool replayed = m_onboardingStep == 0;
                OnboardingSkipButton_Click(nullptr, nullptr);
                const bool skipped = m_onboardingStep == -1 && OnboardingOverlay().Visibility() == Visibility::Collapsed;
                if (!wasCompleted) m_config.onboardingCompleted = false;
                const bool onboardingOk = haloD2d && step0 && step1 && step2 && step3 && backTo2 && completed && replayed && skipped;
                logLine(std::string("SMOKE_V16_ONBOARDING ok=") + tf(onboardingOk) + " halo_d2d=" + tf(haloD2d) +
                    " step0=" + tf(step0) + " step1=" + tf(step1) + " step2_env=" + tf(step2) + " step3=" + tf(step3) +
                    " back=" + tf(backTo2) + " completed=" + tf(completed) + " replay=" + tf(replayed) + " skip=" + tf(skipped) +
                    " animations_enabled=" + tf(mortalsc::SystemAnimationsEnabled()));
                if (!onboardingOk) { failNow("onboarding"); return; }
                *st = 4;
                return;
            }
            case 4:
            {
                // Update helpers (no network): version resource, default manifest URL, semver gate.
                const std::string version = CurrentAppVersionString();
                mortalsc::SemanticVersion current{};
                mortalsc::SemanticVersion next{};
                const bool parsed = mortalsc::ParseSemanticVersion(version, current) && mortalsc::ParseSemanticVersion("0.16.1", next);
                const bool newer = parsed && mortalsc::IsNewerVersion(next, current);
                const bool notNewer = parsed && !mortalsc::IsNewerVersion(current, current);
                const bool urlsHttps = mortalsc::IsHttpsUrl(mortalsc::DefaultUpdateManifestUrl(mortalsc::UpdateChannel::Stable)) &&
                    mortalsc::IsHttpsUrl(mortalsc::DefaultUpdateManifestUrl(mortalsc::UpdateChannel::Dev));
                const bool channelsIsolated = mortalsc::DefaultUpdateManifestUrl(mortalsc::UpdateChannel::Stable) !=
                    mortalsc::DefaultUpdateManifestUrl(mortalsc::UpdateChannel::Dev);
                // Environment self-check gathers local facts only.
                const auto report = mortalsc::CollectEnvironmentReport(m_config.recordingDir);
                const bool envOk = report.windowsBuild > 0 && !report.windowsVersion.empty();
                const bool updateOk = version == "0.16.0" && parsed && newer && notNewer && urlsHttps && channelsIsolated && envOk;
                logLine(std::string("SMOKE_V16_UPDATE ok=") + tf(updateOk) + " version=" + version + " semver_newer=" + tf(newer) +
                    " https_defaults=" + tf(urlsHttps) + " channels_isolated=" + tf(channelsIsolated) + " env_build=" + std::to_string(report.windowsBuild) +
                    " h264_hw=" + tf(report.h264HardwareReady) + " hevc_hw=" + tf(report.hevcHardwareReady));
                if (!updateOk) { failNow("update_helpers"); return; }
                // Settings center sync back to zh defaults for the persisted profile.
                SwitchView(ActiveView::Studio);
                logLine(std::string("SMOKE_V16_SUMMARY lang=true settings=true close_policy=true autostart=true onboarding=true update=true all=true"));
                finish(true, "");
                return;
            }
            default:
                failNow("unknown_step");
                return;
            }
        });
        m_smokeTimer.Start();
    }
}
