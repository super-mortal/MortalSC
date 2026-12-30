#pragma once
#include "MainWindow.g.h"

#include "CameraPreviewWindow.h"
#include "CountdownOverlay.h"
#include "FloatingRecordingBar.h"
#include "MemoPrompterOverlay.h"
#include "RegionSelectorOverlay.h"
#include "TrayIconManager.h"

#include "mortalsc/app_config.h"
#include "mortalsc/auto_start.h"
#include "mortalsc/camera_tiers.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/close_policy.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/desktop_guard.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/environment_check.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/hotkeys.h"
#include "mortalsc/markers.h"
#include "mortalsc/recorder.h"
#include "mortalsc/recording_events.h"
#include "mortalsc/recording_library.h"
#include "mortalsc/recovery.h"
#include "mortalsc/project.h"
#include "mortalsc/space_estimate.h"
#include "mortalsc/types.h"
#include "mortalsc/update_check.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mortalsc::ui
{
    // v0.8 timeline editor window (header-only; defined in TimelineEditorWindow.h,
    // compiled from MainWindow.xaml.cpp).
    class TimelineEditorWindow;
}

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
        void ModeCameraCard_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CameraTierCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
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
        void AudioSourceSystemBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void AudioSourceAppBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void AudioAppCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void RefreshAudioAppsButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void MicGainSlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);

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

        // Camera live preview floating window & compact HEVC
        void CameraPreviewToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CameraPreviewRecordToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void PreviewShapeCircleBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void PreviewShapeRoundedBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void PreviewShapeNativeBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompactHevcToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Global hotkey settings
        void HotkeyStartStopButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void HotkeyPauseResumeButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void HotkeyAddMarkerButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void HotkeyToggleMainWindowButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ResetHotkeysButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Video & Countdown Options
        void Fps30Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void Fps60Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void QualLowBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void QualMedBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void QualHighBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void QualMasterBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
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
        void SettingsClearPrerenderCacheButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

        // Settings
        void SettingsCursorToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsMinimalModeToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsRecordKeysToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ExportProjectMp4Button_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OpenProjectFolderButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        // v0.8 Timeline editor
        void OpenTimelineEditorButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OpenTimelineEditorForProject(const std::string& packageDirUtf8);
        void OnEditorLayoutChanged(const mortalsc::EditorLayoutConfig& layout);
        void FlushPendingEditorLayoutPersist();
        // v0.7 Post-Production Compositor Controls
        void PreviewCompositorModeToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ProjectPreviewScrubSlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void ResetCompositorButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompCursorEnabledToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompCursorShapeCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void CompSmoothRawBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompSmoothFastBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompSmoothModBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompSmoothSmoothBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompCursorScaleSlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void CompIdleTimeoutSlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void CompIdleHideToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompMotionTiltToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompClickBounceToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompClickEffectCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void CompClickColorOrangeBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompClickColorBlueBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompClickColorGreenBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompClickColorPurpleBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompClickColorWhiteBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompClickOpacitySlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void CompClickSizeSlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void CompKeyHintsVisibleToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void CompKeyHintPosCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void CompKeyHintSizeSlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void CompKeyHintOpacitySlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void LibraryUndoDeleteButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsMicCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void ThemeDarkBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ThemeLightBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void ThemeSystemBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsHideDesktopIconsToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsHideTaskbarToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OpenMemoOverlayButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsOpenMemoOverlayButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void PrompterFontSizeSlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void PrompterOpacitySlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void PrompterScrollSpeedSlider_ValueChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const&);
        void PrompterSpeechFollowToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void PrompterLines1Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void PrompterLines2Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void PrompterLines3Btn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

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

        // v0.16 settings center / localization / resident / update / onboarding
        void SettingsCategoryList_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void SettingsLanguageCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void SettingsCloseBehaviorCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void SettingsAutoStartToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsOpenEditorButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        // v0.15 assistant page (v0.16 settings center)
        void SettingsAssistantEnabledToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsAssistantProviderCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void SettingsAssistantTimeoutCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void SettingsAssistant_Field_TextChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::TextChangedEventArgs const&);
        void SettingsAssistantApiKeyBox_PasswordChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsAssistantSaveButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsUpdateChannelCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void SettingsUpdateAutoCheckToggle_Toggled(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsUpdateUrlBox_LostFocus(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsUpdateUrlBox_KeyDown(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        void SettingsUpdateCheckBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsEnvironmentRefreshBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsEnvOpenPrivacyBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsEnvOpenMicPrivacyBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsEnvOpenSpeechBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsCopyVersionBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsReplayOnboardingBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void SettingsOpenEnvBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnboardingPrevButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnboardingSkipButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnboardingNextButton_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnboardingOpenCameraPrivacyBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnboardingOpenMicPrivacyBtn_Click(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnboardingOverlay_KeyDown(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        // v0.16 `--minimized`: after Activate() the launcher hides the window and
        // shows a single tray balloon instead of popping up on sign-in.
        void StartMinimizedToTray();
        bool StartMinimizedRequested() const noexcept { return m_startMinimized; }
        // Starts (or re-arms) the one-shot timer that opens the first-run tour once the
        // window is idle; waits while another dialog is on screen or a recording /
        // export is running. Returns false (and shows nothing) while busy.
        bool ScheduleOnboardingStart();
        bool OnboardingBusy() const noexcept;
        // Window teardown: aborts an in-flight update transfer, stops v0.16 timers and
        // discards a staged installer that was never launched.
        void AbortUpdateTransfersOnShutdown();
        // `--minimized`: the recovery prompt and the startup update check wait for
        // the first reveal of the main window instead of targeting a hidden XamlRoot.
        void ScheduleStartupPrompts();
        void RunDeferredStartupPrompts();
        // Environmental self-check off the UI thread (encoder probing initializes
        // Media Foundation / DXGI); the UI is re-rendered from the cached report.
        void RefreshEnvironmentPageAsync();
        void RenderEnvironmentReport(const mortalsc::EnvironmentReport& report);

    private:
        enum class ActiveView { Studio, Library, Settings, Complete };
        enum class CompleteSource { Recording, Library };

        void ConfigureWindowChrome();
        void ApplyTheme(const std::string& themeKey);
        void SyncTitleBarCaptionColors(bool darkTheme);
        void SwitchView(ActiveView view);

        struct AudioAppEntry {
            uint32_t pid = 0;
            std::string title;
        };

        void RefreshDisplays();
        void RefreshWindows();
        void RefreshAudioApps();
        void RefreshAudioDevices();
        void RefreshCameraDevices();
        void RefreshEncoderCapabilities();

        void SyncUiFromConfig();
        void PersistConfig();
        void UpdateSourceModeVisuals();
        void UpdateRegionSummaryUi();
        void UpdateOptionButtonsVisuals();
        void UpdateCameraControlsVisuals();
        void UpdateAudioControlsVisuals();
        void UpdateDesktopGuardVisuals();
        void UpdatePrompterControlsVisuals();
        mortalsc::ui::MemoOverlayOptions BuildMemoOverlayOptions() const;
        void ShowMemoOverlay();
        void RestoreDesktopGuard(const char* reason);
        void UpdateHeaderStatus(mortalsc::RecorderState state, const std::wstring& customText = L"");

        // v0.4.0 features
        void UpdateSpaceEstimateUi();
        void RefreshCameraTiers();
        // Label-only rebuilds from cached enumeration/probe (language hot switch).
        void PopulateCameraDeviceCombo();
        void PopulateCameraTierCombo();
        void UpdateCameraModeSummaryUi();
        void ApplyPreviewShapeVisuals();
        void RegisterGlobalHotkeys();
        void UnregisterGlobalHotkeys();
        void UpdateHotkeyStatusUi();
        // v0.14: settings page "idle pre-render cache" size label.
        void UpdatePrerenderCacheUi();
        void BeginHotkeyCapture(mortalsc::HotkeyAction action);
        void CancelHotkeyCapture();
        void HandleHotkeyCaptureKey(WPARAM vk);
        void HandleHotkeyCaptureBinding(mortalsc::HotkeyBinding binding);
        void ResetHotkeysToDefaults();
        void LogSmokeHotkeyExitCleanup();
        void HandleGlobalHotkey(int hotkeyId);
        void TriggerGlobalHotkeyAction(mortalsc::HotkeyAction action);
        bool IsMainWindowShown() const;
        void ToggleMainWindowVisibility();
        void SyncCameraPreviewState();
        void StartPreviewCameraCapture();
        void StopPreviewCameraCapture();
        void OnCameraPreviewTick();
        void HandleCameraPreviewHideRequest();

        void ShowWarningBanner(const std::wstring& message);
        void ShowLibraryWarningBanner(const std::wstring& message);
        void ShowMessageDialogAsync(std::wstring title, std::wstring message);

        // Exclusive dialog scheduling (one ContentDialog at a time, lifetime-safe callbacks)
        struct DialogRequest {
            std::wstring title;
            std::wstring message;
            std::wstring primaryButtonText;
            std::wstring closeButtonText;
            bool showTextInput{ false };
            std::wstring initialInput;
            std::wstring inputPlaceholder;
            std::wstring inputResult;
            std::function<void()> onPrimary;
            std::function<void(const std::wstring&)> onPrimaryInput;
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
        bool HasPendingDialog() const { return m_dialogOpen || !m_dialogQueue.empty() || m_exitConfirmPending || m_exportExitConfirmPending; }
        void ApplyClipExportBannerTheme();
        mortalsc::RecordingDeleteOutcome DeleteRecordingFilesToRecycleBin(const std::string& mp4Path);

        // Recording library workflow
        void StartLibraryScan(bool force = false);
        void CancelLibraryScan();
        void RebuildLibraryListUi();
        void OpenLibraryEntryInCompleteView(const mortalsc::RecordingLibraryEntry& entry);
        void ConfirmDeleteLibraryEntry(std::string mp4Path, std::string fileName);
        void RenameLibraryEntry(const mortalsc::RecordingLibraryEntry& entry);
        void FinalizeStagedLibraryDelete();
        void UndoStagedLibraryDelete();
        bool CleanupStagedLibraryDeleteOnShutdown();

        // v0.6 crash recovery / project helpers
        std::string BuildUniqueProjectOutputPath(const std::string& dirUtf8) const;
        void PopulateCompleteProjectView(const std::string& projectPath, CompleteSource source, bool recovered);
        void PromptRecoverUnfinishedSessions();
        void ExportCurrentProjectToMp4();

        // v0.7 Shared GPU Frame Compositor preview & project settings helpers
        void SyncCompositorUiFromState();
        void ApplyCompositorSmoothButtonStyles();
        void ApplyCompositorClickColorButtonStyles();
        void OnProjectCompositorSettingChanged(bool persistToManifest, bool fromSlider = false);
        void PersistProjectCompositorSettings();
        void ScheduleCompositorPersist(bool immediate);
        void FlushPendingCompositorPersist();
        void ScheduleCompositedPreviewRender(bool immediate);
        // `cancelInFlight` = true: abort the render currently executing on the
        // worker (immediate parameter/project changes); false: only replace the
        // pending slot so a slow in-flight frame still completes (throttled drags).
        void RequestCompositedPreviewRender(bool cancelInFlight);
        void CancelCompositedPreview();
        void StopPreviewWorker();
        // Runs on the dedicated preview worker thread. `uiDq` is the UI thread's
        // DispatcherQueue captured on the UI thread and passed in by value; the
        // loop must never touch the non-agile WinUI Window (e.g. DispatcherQueue())
        // or any non-thread-safe UI member from the background thread.
        void PreviewWorkerLoop(winrt::Microsoft::UI::Dispatching::DispatcherQueue uiDq);
        void UpdatePreviewModeVisibility();
        void StartSmokeV07Mode(const std::wstring& cmdLine);
        bool IsAutomationSmokeMode() const noexcept
        {
            return m_smokeMode || m_smokeRecordMode || m_smokeLibraryMode ||
                   m_smokeOverlayMode || m_smokeV06Mode || m_smokeV07Mode || m_smokeV08Mode ||
                   m_smokeV09Mode || m_smokeV10Mode || m_smokeV11Mode ||
                   m_smokeV12Mode || m_smokeV13Mode || m_smokeV14Mode || m_smokeV15Mode || m_smokeV16Mode;
        }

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
        void CancelAndJoinProjectExport();

        // Window / Tray lifecycle
        void ShowAndActivateMainWindow();
        void HideMainWindowToTray();
        void RequestApplicationExit();
        void HandleSystemEndSession();
        void RequestExitConfirmDialog();
        void RequestExportExitConfirmDialog();
        bool IsExportBusy() const noexcept;

        // v0.16 settings center / localization
        void ShowSettingsPage(const std::wstring& pageId);
        void SyncSettingsCenterFromConfig();
        void RefreshSettingsDynamicTexts();
        void RefreshAutoStartStatusText();
        // v0.15 editing assistant configuration mounted into the settings center
        // (v0.16 integration). Same config.json fields as the editor's config card;
        // the page edits a copy and writes it with the editor's load-modify-save
        // cycle, so an open editor is told to re-read the file afterwards.
        void PopulateAssistantPage();
        void LoadAssistantPageFromConfig();
        void SaveAssistantPageToConfig();
        // v0.16: the sentence under "保存本机配置" is rebuilt from the page state on a
        // language switch (it is a composite text the XAML re-walk cannot resolve).
        // Validation / save errors are one-shot overlays; the next rebuild falls back
        // to the unsaved-changes hint because the page is still dirty.
        enum class AssistantPageStatus : uint8_t { Clean, Dirty, SavedEnabled, SavedDisabled };
        void UpdateAssistantSaveStatusText();
        void RefreshAssistantPageStatus();
        void PopulateEditorShortcutCheatsheet();
        void RefreshEnvironmentPage();
        void RefreshAboutPage();
        void SetLanguagePreference(const std::string& language);
        void ApplyLanguageToUi();
        // v0.16 first-run onboarding
        // Opens the tour; returns false (and shows a hint) while a recording or export runs.
        bool StartOnboarding(bool animate);
        void ShowOnboardingStep(int step);
        void FinishOnboarding();
        void PositionOnboardingRing(const winrt::Microsoft::UI::Xaml::FrameworkElement& target);
        void AnimateOnboardingEntrance();
        void UpdateOnboardingHaloFrame(float progress);
        void PopulateOnboardingEnvCheck();
        // v0.16 update check (worker thread -> UI thread)
        void CheckForUpdatesAsync(bool automatic);
        void DownloadAndInstallUpdateAsync(const mortalsc::UpdateManifest& manifest);
        void SetUpdateStatusText(const std::wstring& text);
        // Gate for launching a verified installer: decides whether the exit
        // confirmation (recording / export) must run first. The installer process
        // is only created by PerformPendingUpdateInstallLaunch() after the
        // confirmation completed; a cancelled confirmation discards the file.
        void BeginShutdownForUpdateInstall(std::shared_ptr<mortalsc::StagedInstaller> installer);
        void PerformPendingUpdateInstallLaunch();
        void DiscardStagedInstaller(const char* reason);
        void UpdateCloseBehaviorHint();

        // Automation smoke modes
        void StartSmokeTestMode(const std::wstring& cmdLine);
        void StartSmokeRecordMode(const std::wstring& cmdLine);
        void StartSmokeLibraryMode(const std::wstring& cmdLine);
        void StartSmokeOverlayMode(const std::wstring& cmdLine);
        void StartSmokeV06Mode(const std::wstring& cmdLine);
        void StartSmokeV08Mode(const std::wstring& cmdLine);
        void StartSmokeV09Mode(const std::wstring& cmdLine);
        void StartSmokeV10Mode(const std::wstring& cmdLine);
        void StartSmokeV11Mode(const std::wstring& cmdLine);
        void StartSmokeV12Mode(const std::wstring& cmdLine);
        void StartSmokeV13Mode(const std::wstring& cmdLine);
        void StartSmokeV14Mode(const std::wstring& cmdLine);
        void StartSmokeV15Mode(const std::wstring& cmdLine);
        void StartSmokeV16Mode(const std::wstring& cmdLine);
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
        bool m_smokeOverlayMode{ false };
        bool m_smokeV06Mode{ false };
        bool m_smokeV07Mode{ false };
        bool m_smokeV08Mode{ false };
        bool m_smokeV09Mode{ false };
        bool m_smokeV10Mode{ false };
        bool m_smokeV11Mode{ false };
        bool m_smokeV12Mode{ false };
        bool m_smokeV13Mode{ false };
        bool m_smokeV14Mode{ false };
        bool m_smokeV15Mode{ false };
        bool m_smokeV16Mode{ false };
        bool m_startMinimized{ false };
        bool m_smokeHotkeyExitCleanupLogged{ false };
        bool m_stoppingInProgress{ false };
        ActiveView m_activeView{ ActiveView::Studio };
        CompleteSource m_completeSource{ CompleteSource::Recording };
        bool m_completeIsProject{ false };

        mortalsc::AppConfig m_config{};
        // v0.8 timeline editor (one editor window at a time; owned by a shared_ptr)
        std::shared_ptr<mortalsc::ui::TimelineEditorWindow> m_timelineEditor;
        bool m_editorLayoutDirty{ false };
        std::string m_editorExportDirOverrideUtf8;   // smoke runs: keep outputs inside the work dir
        mortalsc::CaptureMode m_captureMode{ mortalsc::CaptureMode::Screen };
        mortalsc::RegionRect m_selectedRegion{};
        bool m_hasSelectedRegion{ false };

        std::vector<mortalsc::DisplayInfo> m_displays;
        std::vector<mortalsc::WindowInfo> m_windows;
        std::vector<AudioAppEntry> m_audioApps;
        bool m_audioAppIdentityMismatch{ false };
        std::string m_memoPathOverride;
        std::string m_prompterPathOverride;
        std::vector<mortalsc::AudioDeviceInfo> m_micDevices;
        std::vector<mortalsc::CameraDeviceInfo> m_cameras;
        mortalsc::EncoderCapabilities m_encoderCaps{};

        mortalsc::ScreenRecorder m_recorder;
        mortalsc::MarkerSession m_markers;
        std::string m_currentOutputPath;
        std::string m_lastCompletedMp4Path;
        std::string m_lastCompletedProjectPath;
        std::string m_lastCompletedMarkersPath;
        std::string m_lastExportedMp4Path;
        std::string m_lastClipExportedMp4Path;
        std::thread m_stopRecordThread;
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_startupRecoveryTimer{ nullptr };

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
        winrt::Microsoft::UI::Xaml::Controls::TextBox m_dialogTextBox{ nullptr };
        std::deque<DialogRequest> m_dialogQueue;
        bool m_exitConfirmPending{ false };
        bool m_exportExitConfirmPending{ false };

        // v0.16 settings center / onboarding / update state (UI thread only unless noted)
        bool m_suppressSettingsEvents{ false };
        // v0.15 assistant page: the user changed a field but did not press
        // "保存本机配置" yet; a language switch must then keep the inputs.
        AssistantPageStatus m_assistantPageStatus{ AssistantPageStatus::Clean };
        bool AssistantPageDirty() const noexcept { return m_assistantPageStatus == AssistantPageStatus::Dirty; }
        int m_onboardingStep{ -1 };          // -1 = not running, 0..3 = steps
        bool m_onboardingAnimate{ true };
        winrt::Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap m_onboardingHaloBitmap{ nullptr };
        bool m_onboardingHaloFailureLogged{ false };
        bool m_updateCheckInProgress{ false };
        // Verified installer waiting for the exit confirmation (handle kept open);
        // the process is launched only once the gate confirmed the shutdown.
        std::shared_ptr<mortalsc::StagedInstaller> m_stagedInstaller;
        bool m_launchInstallerAfterExit{ false };
        std::shared_ptr<std::atomic<bool>> m_updateCancel;   // read on the worker thread
        uint64_t m_updateGeneration{ 0 };        // stale worker completions are dropped
        bool m_onboardingDeferred{ false };      // started minimized: show onboarding on first reveal
        bool m_mainWindowVisible{ false };       // false after --minimized until first reveal
        bool m_startupPromptsDeferred{ false };  // recovery / update prompt waiting for the reveal
        std::optional<mortalsc::EnvironmentReport> m_envReport; // cache for the env page / onboarding
        std::shared_ptr<std::atomic<bool>> m_envRefreshInProgress; // shared with the background thread (reset off-thread on failure)
        std::atomic<uint32_t> m_envRefreshGeneration{ 0 };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_onboardingTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_onboardingAnimTimer{ nullptr };
        std::chrono::steady_clock::time_point m_onboardingAnimStart{};
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_updateStartupTimer{ nullptr };

        // v0.6 library 5s undo-delete staging state
        mortalsc::StagedLibraryDelete m_stagedLibraryDelete{};
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_libraryUndoTimer{ nullptr };

        // Lightweight clip trimming state
        double m_clipSourceDurationSec{ 0.0 };
        double m_clipStartSec{ 0.0 };
        double m_clipEndSec{ 0.0 };
        bool m_suppressClipEvents{ true };
        bool m_clipExportInProgress{ false };
        std::atomic<uint64_t> m_clipExportGeneration{ 0 };
        std::atomic<bool> m_clipExportCancel{ false };
        // v0.6 background one-click project -> MP4 export state
        struct ProjectExportUiToken
        {
            std::atomic<bool> alive{ true };
        };
        struct ProjectExportJob
        {
            std::atomic<bool> cancel{ false };
            std::atomic<bool> finished{ false };
            std::atomic<int> lastPercent{ -1 };
            uint64_t generation{ 0 };
            std::string outputPath;
            std::string tempFileTag;
            std::string tempPath;
            bool existedBefore{ false };
            std::weak_ptr<ProjectExportUiToken> uiToken;
        };
        bool m_projectExportInProgress{ false };
        std::atomic<uint64_t> m_projectExportGeneration{ 0 };
        std::shared_ptr<ProjectExportUiToken> m_uiToken{ std::make_shared<ProjectExportUiToken>() };
        std::shared_ptr<ProjectExportJob> m_projectExportJob;
        std::thread m_projectExportThread;
        std::atomic<bool> m_windowClosing{ false };
        std::atomic<bool> m_endSessionHandled{ false };
        std::thread m_clipExportThread;
        std::vector<mortalsc::RecordingMarker> m_completedMarkers;

        // v0.7 Shared GPU Frame Compositor preview state (bounded & cancellable, single worker)
        struct PendingPreviewRequest {
            uint64_t epoch{ 0 };
            std::string projectPath;
            double timeSec{ 0.0 };
            mortalsc::CompositorSettings settings{};
            std::shared_ptr<std::atomic<bool>> cancelFlag;
            bool closeSessionOnly{ false };
        };
        mortalsc::CompositorSettings m_projectCompositor{};
        bool m_suppressCompositorEvents{ true };
        bool m_compositedPreviewActive{ true };
        double m_previewScrubTimeSec{ 0.0 };
        bool m_compositorPersistDirty{ false };
        bool m_compositorConfigDirty{ false };
        // Epoch (not per-request sequence): bumped only when the preview target is
        // cancelled/replaced wholesale (project switch, plain-MP4 result, shutdown).
        // Frames produced inside the same epoch are delivered in request order by
        // the single FIFO worker, so every completed frame is at least as new as
        // what is on screen and is displayed; only frames from a stale epoch drop.
        std::atomic<uint64_t> m_previewRenderEpoch{ 0 };
        // One cancel flag shared by the in-flight render and the newest pending
        // request. Throttled scrub/parameter requests keep it (they never abort an
        // in-flight frame); immediate requests and CancelCompositedPreview set it
        // and hand out a fresh one.
        std::shared_ptr<std::atomic<bool>> m_activePreviewCancel;
        std::mutex m_previewReqMutex;
        std::condition_variable m_previewReqCv;
        bool m_previewWorkerStop{ false };
        bool m_hasPendingPreviewReq{ false };
        PendingPreviewRequest m_pendingPreviewReq{};
        std::thread m_previewWorkerThread;
        // Throttle state (UI thread only): `pending` marks a coalesced event that
        // still has to be rendered; the repeating timer issues at most one request
        // per interval and stops itself once nothing is pending, so the next event
        // is a leading edge again (first event of a drag renders immediately).
        bool m_previewThrottlePending{ false };
        // Cached on the UI thread in the constructor; handed to the preview worker
        // by value so the worker never calls Window::DispatcherQueue() itself (B2).
        winrt::Microsoft::UI::Dispatching::DispatcherQueue m_uiDispatcherQueue{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_previewThrottleTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_compositorPersistTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_editorLayoutTimer{ nullptr };
        winrt::Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap m_previewBitmap{ nullptr };
        uint32_t m_previewBitmapW{ 0 };
        uint32_t m_previewBitmapH{ 0 };

        mortalsc::ui::TrayIconManager m_tray;
        mortalsc::ui::RegionSelectorOverlay m_regionOverlay;
        mortalsc::ui::CountdownOverlay m_countdownOverlay;
        mortalsc::ui::FloatingRecordingBar m_floatingBar;
        mortalsc::ui::CameraPreviewWindow m_cameraPreview;
        mortalsc::ui::MemoPrompterOverlay m_memoOverlay;
        mortalsc::DesktopIconGuard m_desktopGuard;

        // Global hotkeys (registered centrally on the main window)
        mortalsc::HotkeySettings m_hotkeys{};
        std::array<bool, mortalsc::kHotkeyActionCount> m_hotkeyRegistered{};
        std::array<bool, mortalsc::kHotkeyActionCount> m_hotkeyOsFailed{};
        int m_hotkeyCaptureAction{ -1 };
        std::wstring m_hotkeyCaptureMessage;

        // Live camera preview session (owned capture outside recording; shared frames during recording)
        mortalsc::CameraCapture m_previewCamera;
        uint64_t m_previewFrameSeq{ 0 };
        bool m_previewCameraRunning{ false };
        bool m_previewUsingRecorder{ false };
        std::vector<mortalsc::CameraResolutionTier> m_supportedCameraTiers;
        std::vector<mortalsc::CameraResolutionTier> m_cameraTierOptions;
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_cameraPreviewTimer{ nullptr };

        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_telemetryTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_previewPosTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_smokeTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_smokeMarkTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_smokeStopTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_smokeExitTimer{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_smokePollTimer{ nullptr };
    };
}

namespace winrt::MortalSC::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow>
    {
    };
}
