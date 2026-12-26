#pragma once
#include "MainWindow.g.h"

#include "CountdownOverlay.h"
#include "FloatingRecordingBar.h"
#include "RegionSelectorOverlay.h"
#include "TrayIconManager.h"

#include "mortalsc/app_config.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/markers.h"
#include "mortalsc/recorder.h"
#include "mortalsc/recording_library.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace winrt::MortalSC::implementation
{
    struct MainWindow : MainWindowT<MainWindow>
    {
        MainWindow();
        ~MainWindow();

        // Header & Navigation
        void ThemeToggleButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void NavLibraryButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void NavSettingsButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void BackToStudioButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompleteBackButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void DismissWarningButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void DismissLibraryWarningButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Library View Actions
        void LibraryRefreshButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void LibraryOpenFolderButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Source Mode & Refresh
        void ModeScreenCard_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ModeWindowCard_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ModeRegionCard_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void DisplayCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void WindowCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void RefreshDisplaysButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void RefreshWindowsButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SelectRegionButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Resolution Preset
        void ResOrigBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void Res1080Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void Res1440Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void Res4kBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Audio
        void SystemAudioToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void MicAudioToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void MicDeviceCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void RefreshAudioButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Camera Picture-in-Picture
        void CameraToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CameraDeviceCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void RefreshCamerasButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CameraMirrorToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CamPosBrBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CamPosBlBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CamPosTrBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CamPosTlBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CamSizeSmallBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CamSizeMedBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CamSizeLargeBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Video & Countdown Options
        void Fps30Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void Fps60Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void QualLowBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void QualMedBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void QualHighBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CodecH264Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CodecHevcBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CountdownOffBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void Countdown3Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Recording & Folder Controls
        void StartRecordButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ChangeRecordingDirButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OpenRecordingDirButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ChangeExportDirButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OpenExportDirButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OpenConfigFolderButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OpenLogsFolderButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Settings
        void SettingsCursorToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsMicCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void ThemeDarkBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ThemeLightBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ThemeSystemBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Complete View Actions
        void OpenCompletedVideoButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ExportCompletedVideoButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OpenExportedFolderButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void RevealCompletedVideoButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void StartNewRecordingButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void DeleteCompletedVideoButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Lightweight Clip Trimming & Marker Export Actions
        void SetClipStartFromPlayerButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SetClipEndFromPlayerButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ResetClipRangeButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ClipStartMinusBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ClipStartPlusBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ClipEndMinusBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ClipEndPlusBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ClipStartSlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void ClipEndSlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void ExportClipButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CancelClipExportButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OpenClipExportedFolderButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

    private:
        enum class ActiveView { Studio, Library, Settings, Complete };
        enum class CompleteSource { Recording, Library };

        void ConfigureWindowChrome();
        void ApplyTheme(const std::string& themeKey);
        void SyncTitleBarCaptionColors(bool darkTheme);
        void SwitchView(ActiveView view);

        void RefreshDisplays();
        void RefreshWindows();
        void RefreshAudioDevices();
        void RefreshCameraDevices();
        void RefreshEncoderCapabilities();

        void SyncUiFromConfig();
        void PersistConfig();
        void UpdateSourceModeVisuals();
        void UpdateRegionSummaryUi();
        void UpdateOptionButtonsVisuals();
        void UpdateCameraControlsVisuals();
        void UpdateHeaderStatus(mortalsc::RecorderState state, const std::wstring& customText = L"");

        void ShowWarningBanner(const std::wstring& message);
        void ShowLibraryWarningBanner(const std::wstring& message);
        void ShowMessageDialogAsync(std::wstring title, std::wstring message);

        // Exclusive dialog scheduling (one ContentDialog at a time, lifetime-safe callbacks)
        struct DialogRequest {
            std::wstring title;
            std::wstring message;
            std::wstring primaryButtonText;
            std::wstring closeButtonText;
            std::function<void()> onPrimary;
            std::function<void()> onDismissed;
            std::function<void()> onFailed;
        };
        void EnqueueDialog(DialogRequest request);
        void ShowNextQueuedDialog();
        void OnDialogCompleted(
            uint64_t dialogId,
            winrt::Microsoft::UI::Xaml::Controls::ContentDialogResult result,
            bool succeeded,
            const std::wstring& error,
            DialogRequest request);
        void CancelActiveDialogForShutdown();
        bool HasPendingDialog() const { return m_dialogOpen || !m_dialogQueue.empty() || m_exitConfirmPending; }
        void ApplyClipExportBannerTheme();
        mortalsc::RecordingDeleteOutcome DeleteRecordingFilesToRecycleBin(const std::string& mp4Path);

        // Recording library workflow
        void StartLibraryScan(bool force = false);
        void CancelLibraryScan();
        void RebuildLibraryListUi();
        void OpenLibraryEntryInCompleteView(const mortalsc::RecordingLibraryEntry& entry);
        void ConfirmDeleteLibraryEntry(std::string mp4Path, std::string fileName);

        // Recording lifecycle
        void BeginRecordingWorkflow();
        void LaunchActualRecording();
        void TogglePauseResume();
        void AddTimelineMarker();
        void StopRecordingWorkflow(bool exitAfterStop = false);
        void PopulateCompleteView(const mortalsc::RecordingResult& result, size_t markerCount, const std::string& markersPath);
        void PopulateCompleteViewFromFile(
            const std::string& mp4Path,
            CompleteSource source,
            double fallbackDurationSec = 0.0,
            uint64_t fallbackSizeBytes = 0,
            uint32_t fallbackWidth = 0,
            uint32_t fallbackHeight = 0,
            double fallbackFps = 0.0,
            const std::string& fallbackCodec = {});
        void ReleasePreviewMedia();

        // Lightweight clip trimming helpers
        void InitializeClipEditorState(
            const std::string& mp4Path,
            double fallbackDurationSec,
            const mortalsc::MediaProbeInfo* existingProbe = nullptr);
        void RebuildClipMarkersListUi();
        void UpdateClipRangeUi();
        void SetClipControlsEnabled(bool enabled);
        double GetCurrentPreviewPositionSeconds();
        void SeekPreviewToSeconds(double seconds);
        void CancelAndJoinClipExport();

        // Window / Tray lifecycle
        void ShowAndActivateMainWindow();
        void HideMainWindowToTray();
        void RequestApplicationExit();
        void HandleSystemEndSession();
        void RequestExitConfirmDialog();

        // Automation smoke modes
        void StartSmokeTestMode(const std::wstring& cmdLine);
        void StartSmokeRecordMode(const std::wstring& cmdLine);
        void StartSmokeLibraryMode(const std::wstring& cmdLine);
        void CompleteSmokeLibraryVerification();

        static LRESULT CALLBACK WindowSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR subclassId, DWORD_PTR refData);

        HWND m_hwnd{ nullptr };
        HICON m_windowIconBig{ nullptr };
        HICON m_windowIconSmall{ nullptr };
        bool m_suppressUiEvents{ false };
        bool m_allowTrueClose{ false };
        bool m_smokeMode{ false };
        bool m_smokeRecordMode{ false };
        bool m_smokeLibraryMode{ false };
        bool m_stoppingInProgress{ false };
        ActiveView m_activeView{ ActiveView::Studio };
        CompleteSource m_completeSource{ CompleteSource::Recording };

        mortalsc::AppConfig m_config{};
        mortalsc::CaptureMode m_captureMode{ mortalsc::CaptureMode::Screen };
        mortalsc::RegionRect m_selectedRegion{};
        bool m_hasSelectedRegion{ false };

        std::vector<mortalsc::DisplayInfo> m_displays;
        std::vector<mortalsc::WindowInfo> m_windows;
        std::vector<mortalsc::AudioDeviceInfo> m_micDevices;
        std::vector<mortalsc::CameraDeviceInfo> m_cameras;
        mortalsc::EncoderCapabilities m_encoderCaps{};

        mortalsc::ScreenRecorder m_recorder;
        mortalsc::MarkerSession m_markers;
        std::string m_currentOutputPath;
        std::string m_lastCompletedMp4Path;
        std::string m_lastCompletedMarkersPath;
        std::string m_lastExportedMp4Path;
        std::string m_lastClipExportedMp4Path;
        std::thread m_stopRecordThread;

        // Recording library state
        std::string m_libraryOverrideDir;
        std::filesystem::path m_smokeLibraryLogPath;
        std::vector<mortalsc::RecordingLibraryEntry> m_libraryEntries;
        uint64_t m_libraryTotalBytes{ 0 };
        bool m_libraryScanInProgress{ false };
        bool m_libraryDirty{ true };
        bool m_libraryHasScanned{ false };
        bool m_libraryDirectoryMissing{ false };
        std::atomic<uint64_t> m_libraryScanGeneration{ 0 };
        std::shared_ptr<std::atomic<bool>> m_activeLibraryScanCancel;

        // Clip export result banner state (recolored on theme changes)
        enum class ClipExportBannerVisual { Hidden, Success, Cancelled };
        ClipExportBannerVisual m_clipExportBannerVisual{ ClipExportBannerVisual::Hidden };

        // Exclusive ContentDialog state (UI thread only)
        bool m_dialogOpen{ false };
        uint64_t m_dialogSequence{ 0 };
        winrt::Microsoft::UI::Xaml::Controls::ContentDialog m_activeDialog{ nullptr };
        std::deque<DialogRequest> m_dialogQueue;
        bool m_exitConfirmPending{ false };

        // Lightweight clip trimming state
        double m_clipSourceDurationSec{ 0.0 };
        double m_clipStartSec{ 0.0 };
        double m_clipEndSec{ 0.0 };
        bool m_suppressClipEvents{ true };
        bool m_clipExportInProgress{ false };
        std::atomic<uint64_t> m_clipExportGeneration{ 0 };
        std::atomic<bool> m_clipExportCancel{ false };
        std::atomic<bool> m_windowClosing{ false };
        std::atomic<bool> m_endSessionHandled{ false };
        std::thread m_clipExportThread;
        std::vector<mortalsc::RecordingMarker> m_completedMarkers;

        mortalsc::ui::TrayIconManager m_tray;
        mortalsc::ui::RegionSelectorOverlay m_regionOverlay;
        mortalsc::ui::CountdownOverlay m_countdownOverlay;
        mortalsc::ui::FloatingRecordingBar m_floatingBar;

        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_telemetryTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_previewPosTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_smokeTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_smokeMarkTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_smokeStopTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_smokeExitTimer{ nullptr };
    };
}

namespace winrt::MortalSC::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow>
    {
    };
}
