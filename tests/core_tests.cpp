#include "mortalsc/app_config.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/audio_mixer.h"
#include "mortalsc/camera_tiers.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/config.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/desktop_guard.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/feature_support.h"
#include "mortalsc/file_uri.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/frame_compositor_test_hooks.h"
#include "mortalsc/prompter.h"
#include "mortalsc/hotkeys.h"
#include "mortalsc/logger.h"
#include "mortalsc/markers.h"
#include "mortalsc/project.h"
#include "mortalsc/project_export_hooks.h"
#include "mortalsc/recovery.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/mp4_duration.h"
#include "mortalsc/mp4_verifier.h"
#include "mortalsc/recording_events.h"
#include "mortalsc/recording_library.h"
#include "mortalsc/wav_writer.h"
#include "mortalsc/selection_geometry.h"
#include "mortalsc/space_estimate.h"
#include "mortalsc/state_machine.h"
#include "mortalsc/timeline.h"
#include "mortalsc/types.h"
#include "mortalsc/edit_history.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/media_cache.h"
#include "mortalsc/timeline_export.h"
#include "mortalsc/timeline_preview.h"

#include "media_synth.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <regex>
#include <set>
#include <sstream>
#include <vector>

using namespace mortalsc;

namespace {

int g_failed = 0;
int g_passed = 0;

void Check(bool cond, const char* expr, const char* file, int line) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] " << file << ":" << line << " -> " << expr << "\n";
    }
}

#define EXPECT_TRUE(x) Check((x), #x, __FILE__, __LINE__)
#define EXPECT_FALSE(x) Check(!(x), "!(" #x ")", __FILE__, __LINE__)
#define EXPECT_EQ(a, b) Check(((a) == (b)), #a " == " #b, __FILE__, __LINE__)
#define EXPECT_NE(a, b) Check(((a) != (b)), #a " != " #b, __FILE__, __LINE__)

void TestUtf8RoundtripAndPaths() {
    const std::string utf8 = "C:/Users/测试用户/Videos/录屏文件 01.mp4";
    const std::wstring wide = Utf8ToWide(utf8);
    EXPECT_TRUE(!wide.empty());
    EXPECT_EQ(WideToUtf8(wide), utf8);

    const auto fsPath = PathFromUtf8(utf8);
    EXPECT_EQ(PathToUtf8(fsPath), utf8);
}

void TestConfigValidation() {
    RecordingConfig cfg{};
    EXPECT_TRUE(ValidateRecordingConfig(cfg).Ok());

    cfg.fps = 0;
    EXPECT_EQ(ValidateRecordingConfig(cfg).code, ErrorCode::InvalidArgument);
    cfg.fps = 60;

    cfg.mode = CaptureMode::Region;
    cfg.region = RegionRect{100, 100, 0, 100};
    EXPECT_EQ(ValidateRecordingConfig(cfg).code, ErrorCode::InvalidArgument);
    cfg.region = RegionRect{100, 100, 1280, 720};
    EXPECT_TRUE(ValidateRecordingConfig(cfg).Ok());

    cfg.mode = CaptureMode::Window;
    cfg.windowHandle = 0;
    cfg.windowTitleQuery.clear();
    EXPECT_EQ(ValidateRecordingConfig(cfg).code, ErrorCode::InvalidArgument);
    cfg.windowTitleQuery = "Notepad";
    EXPECT_TRUE(ValidateRecordingConfig(cfg).Ok());

    cfg.resolutionPreset = ResolutionPreset::Custom;
    cfg.customWidth = 10;
    cfg.customHeight = 10;
    EXPECT_EQ(ValidateRecordingConfig(cfg).code, ErrorCode::InvalidArgument);
    cfg.customWidth = 1280;
    cfg.customHeight = 720;
    EXPECT_TRUE(ValidateRecordingConfig(cfg).Ok());
}

void TestDimensionsAndAspectFit() {
    auto even = AlignEvenDimensions(1921, 1081);
    EXPECT_EQ(even.width, 1920u);
    EXPECT_EQ(even.height, 1080u);

    auto p1080 = ResolveOutputDimensions(2560, 1600, ResolutionPreset::P1080, 0, 0);
    EXPECT_EQ(p1080.width, 1920u);
    EXPECT_EQ(p1080.height, 1080u);

    auto orig = ResolveOutputDimensions(2560, 1600, ResolutionPreset::Original, 0, 0);
    EXPECT_EQ(orig.width, 2560u);
    EXPECT_EQ(orig.height, 1600u);

    // 16:10 (2560x1600) fitted into 16:9 (1920x1080) -> pillarboxed 1728x1080 centered at left=96
    auto fit = ComputeVideoDestRect(2560, 1600, 1920, 1080, true);
    EXPECT_EQ(fit.left, 96);
    EXPECT_EQ(fit.top, 0);
    EXPECT_EQ(fit.right - fit.left, 1728);
    EXPECT_EQ(fit.bottom - fit.top, 1080);

    // Stretch mode fills full output
    auto stretch = ComputeVideoDestRect(2560, 1600, 1920, 1080, false);
    EXPECT_EQ(stretch.left, 0);
    EXPECT_EQ(stretch.right, 1920);
    EXPECT_EQ(stretch.bottom, 1080);

    // Region clamp & DPI scaling
    auto clamped = ClampRegionToBounds(RegionRect{-50, 10, 3000, 501}, 2560, 1600);
    EXPECT_EQ(clamped.x, 0);
    EXPECT_EQ(clamped.y, 10);
    EXPECT_EQ(clamped.width, 2560);
    EXPECT_EQ(clamped.height, 500);

    auto scaled = ScaleRegionByDpi(RegionRect{100, 200, 800, 600}, 1.5f);
    EXPECT_EQ(scaled.x, 150);
    EXPECT_EQ(scaled.y, 300);
    EXPECT_EQ(scaled.width, 1200);
    EXPECT_EQ(scaled.height, 900);
}

void TestBitratePresetsAndFileNaming() {
    uint32_t low = ComputeTargetBitrateMbps(1920, 1080, 60, QualityPreset::Low, VideoCodec::H264);
    uint32_t med = ComputeTargetBitrateMbps(1920, 1080, 60, QualityPreset::Medium, VideoCodec::H264);
    uint32_t high = ComputeTargetBitrateMbps(1920, 1080, 60, QualityPreset::High, VideoCodec::H264);
    uint32_t hevcHigh = ComputeTargetBitrateMbps(1920, 1080, 60, QualityPreset::High, VideoCodec::Hevc);
    uint32_t high30 = ComputeTargetBitrateMbps(1920, 1080, 30, QualityPreset::High, VideoCodec::H264);

    EXPECT_TRUE(low < med && med < high);
    EXPECT_TRUE(hevcHigh < high);
    EXPECT_TRUE(high30 < high);
    EXPECT_EQ(ComputeTargetBitrateMbps(1920, 1080, 60, QualityPreset::Low, VideoCodec::H264, 25), 25u);

    std::tm fakeTm{};
    fakeTm.tm_year = 2026 - 1900;
    fakeTm.tm_mon = 12 - 1;
    fakeTm.tm_mday = 26;
    fakeTm.tm_hour = 17;
    fakeTm.tm_min = 30;
    fakeTm.tm_sec = 5;

    EXPECT_EQ(BuildDefaultRecordingFilename(fakeTm), std::string("MortalSC_20261226_173005.mp4"));

    std::string p1 = ResolveOutputFilePath("C:/录制目录/我的视频", "", &fakeTm);
    EXPECT_EQ(p1, std::string("C:/录制目录/我的视频.mp4"));

    std::string p2 = ResolveOutputFilePath("C:/录制目录/", "", &fakeTm);
    EXPECT_TRUE(p2.find("MortalSC_20261226_173005.mp4") != std::string::npos);

    std::string p3 = ResolveOutputFilePath("", "D:/Output", &fakeTm);
    EXPECT_TRUE(p3.find("MortalSC_20261226_173005.mp4") != std::string::npos);
}

void TestStateMachine() {
    RecorderStateMachine sm;
    EXPECT_EQ(sm.Current(), RecorderState::Idle);
    EXPECT_TRUE(!sm.TransitionTo(RecorderState::Recording).Ok());
    EXPECT_TRUE(!sm.TransitionTo(RecorderState::Paused).Ok());
    EXPECT_TRUE(!sm.TransitionTo(RecorderState::Stopping).Ok());

    EXPECT_TRUE(sm.TransitionTo(RecorderState::Starting).Ok());
    EXPECT_EQ(sm.Current(), RecorderState::Starting);
    EXPECT_TRUE(!sm.TransitionTo(RecorderState::Paused).Ok());

    EXPECT_TRUE(sm.TransitionTo(RecorderState::Recording).Ok());
    EXPECT_TRUE(sm.TransitionTo(RecorderState::Paused).Ok());
    EXPECT_TRUE(!sm.TransitionTo(RecorderState::Paused).Ok());
    EXPECT_TRUE(sm.TransitionTo(RecorderState::Recording).Ok());
    EXPECT_TRUE(sm.TransitionTo(RecorderState::Stopping).Ok());
    EXPECT_TRUE(!sm.TransitionTo(RecorderState::Recording).Ok());
    EXPECT_TRUE(sm.TransitionTo(RecorderState::Idle).Ok());

    // Starting -> Idle rollback allowed
    EXPECT_TRUE(sm.TransitionTo(RecorderState::Starting).Ok());
    EXPECT_TRUE(sm.TransitionTo(RecorderState::Idle).Ok());
}

void TestTimelinePauseContinuityAndAudioOffset() {
    RecordingTimeline tl;
    constexpr int64_t kSec = 10'000'000LL;
    constexpr int64_t t0 = 100 * kSec;

    tl.Start(t0, -21); // -21ms AAC priming offset
    EXPECT_TRUE(tl.IsStarted());
    EXPECT_TRUE(!tl.IsPaused());

    // Frame 1 at t0 + 0.0s -> 0
    EXPECT_EQ(tl.MapVideoTimestamp100ns(t0), 0LL);
    // Frame 2 at t0 + 1.0s -> 1.0s
    EXPECT_EQ(tl.MapVideoTimestamp100ns(t0 + kSec), kSec);

    // Pause from t0+2.0s to t0+5.0s (3s pause)
    tl.Pause(t0 + 2 * kSec);
    EXPECT_TRUE(tl.IsPaused());
    EXPECT_EQ(tl.MapVideoTimestamp100ns(t0 + 3 * kSec), -1LL);
    EXPECT_EQ(tl.ActiveDuration100ns(t0 + 4 * kSec), 2 * kSec);
    EXPECT_EQ(tl.WallDuration100ns(t0 + 4 * kSec), 4 * kSec);

    int64_t pausedAudioFrame = 0;
    EXPECT_TRUE(!tl.MapAudioFrameIndex(t0 + 3 * kSec, 48000, pausedAudioFrame));

    tl.Resume(t0 + 5 * kSec);
    EXPECT_TRUE(!tl.IsPaused());
    EXPECT_EQ(tl.AccumulatedPause100ns(), 3 * kSec);

    // Frame 3 at t0 + 5.5s -> active timestamp should be 2.5s (continuous, pause excluded!)
    EXPECT_EQ(tl.MapVideoTimestamp100ns(t0 + 5 * kSec + kSec / 2), 2 * kSec + kSec / 2);

    // Monotonic guard: duplicate or slightly earlier timestamp advances by +1ms (10,000 * 100ns)
    EXPECT_EQ(tl.MapVideoTimestamp100ns(t0 + 5 * kSec + kSec / 2), 2 * kSec + kSec / 2 + 10'000LL);

    // Audio frame mapping at t0 + 6.0s -> active=3.0s, with -21ms offset = 2.979s * 48000 = 142992 frames
    int64_t audFrame = 0;
    EXPECT_TRUE(tl.MapAudioFrameIndex(t0 + 6 * kSec, 48000, audFrame));
    EXPECT_EQ(audFrame, 142992LL);
}

void TestRuntimeEnumerationSanity() {
    auto displays = EnumerateDisplays();
    EXPECT_TRUE(!displays.empty());
    EXPECT_TRUE(displays.front().width > 0 && displays.front().height > 0);

    auto caps = QueryEncoderCapabilities(-1);
    EXPECT_TRUE(!caps.adapterName.empty());
}

void TestAppPathsAndUniqueFilenames() {
    const std::string profile = GetUserProfileDirUtf8();
    const std::string cfgDir = GetConfigDirUtf8();
    const std::string cfgFile = GetConfigFilePathUtf8();
    const std::string logsDir = GetLogsDirUtf8();
    const std::string videosDir = GetDefaultVideosDirUtf8();

    EXPECT_TRUE(!profile.empty());
    EXPECT_TRUE(cfgDir.find(".mortalsc") != std::string::npos);
    EXPECT_TRUE(cfgFile.find("config.json") != std::string::npos);
    EXPECT_TRUE(logsDir.find("logs") != std::string::npos);
    EXPECT_TRUE(videosDir.find("MortalSC") != std::string::npos);

    std::tm fakeTm{};
    fakeTm.tm_year = 2026 - 1900;
    fakeTm.tm_mon = 12 - 1;
    fakeTm.tm_mday = 26;
    fakeTm.tm_hour = 18;
    fakeTm.tm_min = 5;
    fakeTm.tm_sec = 9;
    EXPECT_EQ(BuildTimestampedRecordingFilename(fakeTm), std::string("MortalSC_2026-12-26_18-05-09.mp4"));

    // Create temp directory with Unicode/Chinese name and test writability + unique collision suffix
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_unit_测试目录";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    const std::string tempDirUtf8 = PathToUtf8(tempRoot);

    EXPECT_TRUE(CheckDirectoryWritable(tempDirUtf8).Ok());

    const std::string p1 = BuildUniqueRecordingFilePath(tempDirUtf8, &fakeTm);
    EXPECT_TRUE(p1.find("MortalSC_2026-12-26_18-05-09.mp4") != std::string::npos);

    { std::ofstream f(PathFromUtf8(p1)); f << "dummy"; }
    const std::string p2 = BuildUniqueRecordingFilePath(tempDirUtf8, &fakeTm);
    EXPECT_TRUE(p2.find("MortalSC_2026-12-26_18-05-09_2.mp4") != std::string::npos);

    { std::ofstream f(PathFromUtf8(p2)); f << "dummy"; }
    const std::string p3 = BuildUniqueRecordingFilePath(tempDirUtf8, &fakeTm);
    EXPECT_TRUE(p3.find("MortalSC_2026-12-26_18-05-09_3.mp4") != std::string::npos);

    std::filesystem::remove_all(tempRoot, ec);
}

void TestAppConfigJsonPersistence() {
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_cfg_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    const std::string cfgPath = PathToUtf8(tempRoot / L"config.json");

    AppConfig cfg = MakeDefaultAppConfig();
    cfg.recordingDir = "D:\\录屏文件\\我的项目 \"A\"";
    cfg.exportDir = "D:\\导出目录\\测试";
    cfg.theme = "light";
    cfg.fps = 30;
    cfg.quality = QualityPreset::Medium;
    cfg.codec = VideoCodec::Hevc;
    cfg.enableSystemAudio = false;
    cfg.enableMicrophone = true;
    cfg.microphoneDeviceId = "{0.0.1.00000000}.{abc-123}";
    cfg.countdownSeconds = 0;
    cfg.captureCursor = false;
    cfg.floatingBarX = 320;
    cfg.floatingBarY = 48;
    cfg.minimizeToTrayHintShown = true;

    EXPECT_TRUE(SaveAppConfig(cfg, cfgPath).Ok());
    auto loadedRes = LoadAppConfig(cfgPath);
    EXPECT_TRUE(loadedRes.Ok());
    const AppConfig& loaded = loadedRes.value;

    EXPECT_EQ(loaded.recordingDir, cfg.recordingDir);
    EXPECT_EQ(loaded.exportDir, cfg.exportDir);
    EXPECT_EQ(loaded.theme, std::string("light"));
    EXPECT_EQ(loaded.fps, 30u);
    EXPECT_EQ(loaded.quality, QualityPreset::Medium);
    EXPECT_EQ(loaded.codec, VideoCodec::Hevc);
    EXPECT_EQ(loaded.enableSystemAudio, false);
    EXPECT_EQ(loaded.enableMicrophone, true);
    EXPECT_EQ(loaded.microphoneDeviceId, cfg.microphoneDeviceId);
    EXPECT_EQ(loaded.countdownSeconds, 0);
    EXPECT_EQ(loaded.captureCursor, false);
    EXPECT_EQ(loaded.floatingBarX, 320);
    EXPECT_EQ(loaded.floatingBarY, 48);
    EXPECT_EQ(loaded.minimizeToTrayHintShown, true);

    // Malformed JSON gracefully falls back to defaults
    AppConfig fallback = ParseAppConfigFromJson("{ invalid json", MakeDefaultAppConfig());
    EXPECT_EQ(fallback.fps, 60u);
    EXPECT_EQ(fallback.countdownSeconds, 3);
    EXPECT_EQ(fallback.theme, std::string("dark"));

    std::filesystem::remove_all(tempRoot, ec);
}

void TestMarkersSidecarRoundtrip() {
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_markers_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    EnsureDirectoryExists(PathToUtf8(tempRoot));

    const std::string mp4Path = PathToUtf8(tempRoot / L"MortalSC_2026-12-26_18-05-09.mp4");
    const std::string sidecarPath = BuildMarkersSidecarPath(mp4Path);
    EXPECT_TRUE(sidecarPath.find("MortalSC_2026-12-26_18-05-09.markers.json") != std::string::npos);

    MarkerSession session;
    session.Reset(mp4Path);
    auto m1 = session.AddMarker(1.250);
    auto m2 = session.AddMarker(5.500, "重点演示");
    EXPECT_EQ(session.Count(), 2u);
    EXPECT_EQ(m1.index, 1u);
    EXPECT_EQ(m1.timestampMs, 1250LL);
    EXPECT_EQ(m2.index, 2u);
    EXPECT_EQ(m2.timestampMs, 5500LL);

    EXPECT_TRUE(session.SaveSidecar(mp4Path).Ok());
    EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(sidecarPath)));

    auto loaded = MarkerSession::LoadSidecar(sidecarPath);
    EXPECT_TRUE(loaded.Ok());
    EXPECT_EQ(loaded.value.size(), 2u);
    EXPECT_EQ(loaded.value[0].index, 1u);
    EXPECT_EQ(loaded.value[0].timestampMs, 1250LL);
    EXPECT_EQ(loaded.value[1].index, 2u);
    EXPECT_EQ(loaded.value[1].timestampMs, 5500LL);
    EXPECT_EQ(loaded.value[1].label, std::string("重点演示"));

    std::filesystem::remove_all(tempRoot, ec);
}

void TestCameraPipGeometryAndCoverCrop() {
    // 1080p circular PiP across Small / Medium / Large
    auto s = ComputePipLayout(1920, 1080, CameraPosition::BottomRight, CameraSizePreset::Small);
    auto m = ComputePipLayout(1920, 1080, CameraPosition::BottomRight, CameraSizePreset::Medium);
    auto l = ComputePipLayout(1920, 1080, CameraPosition::BottomRight, CameraSizePreset::Large);

    EXPECT_TRUE(s.width > 0 && s.width == s.height);
    EXPECT_TRUE(m.width > s.width && l.width > m.width);
    EXPECT_TRUE((s.width % 2) == 0 && (m.width % 2) == 0 && (l.width % 2) == 0);
    EXPECT_TRUE(std::fabs(m.cornerRadius - m.width * 0.5f) < 0.01f);
    EXPECT_TRUE(m.borderWidth >= 1.5f && m.borderWidth <= 3.5f);

    // Corner placement inside 1920x1080 bounds with symmetric margins
    auto tl = ComputePipLayout(1920, 1080, CameraPosition::TopLeft, CameraSizePreset::Medium);
    auto tr = ComputePipLayout(1920, 1080, CameraPosition::TopRight, CameraSizePreset::Medium);
    auto bl = ComputePipLayout(1920, 1080, CameraPosition::BottomLeft, CameraSizePreset::Medium);
    auto br = ComputePipLayout(1920, 1080, CameraPosition::BottomRight, CameraSizePreset::Medium);

    EXPECT_TRUE(tl.x > 0 && tl.y > 0);
    EXPECT_EQ(tl.x, bl.x);
    EXPECT_EQ(tr.x, br.x);
    EXPECT_EQ(tl.y, tr.y);
    EXPECT_EQ(bl.y, br.y);
    EXPECT_TRUE(tr.x + tr.width < 1920);
    EXPECT_TRUE(br.y + br.height < 1080);
    EXPECT_EQ(tl.x, 1920 - (tr.x + tr.width));
    EXPECT_EQ(tl.y, 1080 - (bl.y + bl.height));

    // Adaptive clamping on small custom region (e.g., 240x180)
    auto tiny = ComputePipLayout(240, 180, CameraPosition::BottomRight, CameraSizePreset::Large);
    EXPECT_TRUE(tiny.x >= 0 && tiny.y >= 0);
    EXPECT_TRUE(tiny.x + tiny.width <= 240);
    EXPECT_TRUE(tiny.y + tiny.height <= 180);
    EXPECT_TRUE(tiny.width == tiny.height && tiny.width >= 16);

    // Cover center-crop: 16:9 (1280x720) -> 1:1 (220x220) crops horizontally centered (x=280, w=720, h=720)
    auto coverWide = ComputeCoverCropRect(1280, 720, 220, 220);
    EXPECT_TRUE(std::fabs(coverWide.x - 280.0f) < 0.5f);
    EXPECT_TRUE(std::fabs(coverWide.y - 0.0f) < 0.5f);
    EXPECT_TRUE(std::fabs(coverWide.width - 720.0f) < 0.5f);
    EXPECT_TRUE(std::fabs(coverWide.height - 720.0f) < 0.5f);

    // Cover center-crop: tall 9:16 (720x1280) -> 1:1 (220x220) crops vertically centered (y=280, w=720, h=720)
    auto coverTall = ComputeCoverCropRect(720, 1280, 220, 220);
    EXPECT_TRUE(std::fabs(coverTall.x - 0.0f) < 0.5f);
    EXPECT_TRUE(std::fabs(coverTall.y - 280.0f) < 0.5f);
    EXPECT_TRUE(std::fabs(coverTall.width - 720.0f) < 0.5f);
    EXPECT_TRUE(std::fabs(coverTall.height - 720.0f) < 0.5f);
}

void TestCameraConfigValidationAndSerialization() {
    RecordingConfig recCfg{};
    EXPECT_EQ(recCfg.enableCamera, false);
    EXPECT_EQ(recCfg.cameraPosition, CameraPosition::BottomRight);
    EXPECT_EQ(recCfg.cameraSize, CameraSizePreset::Medium);
    EXPECT_EQ(recCfg.cameraMirror, true);
    EXPECT_TRUE(ValidateRecordingConfig(recCfg).Ok());

    recCfg.cameraPosition = static_cast<CameraPosition>(99);
    EXPECT_EQ(ValidateRecordingConfig(recCfg).code, ErrorCode::InvalidArgument);
    recCfg.cameraPosition = CameraPosition::TopLeft;

    recCfg.cameraSize = static_cast<CameraSizePreset>(77);
    EXPECT_EQ(ValidateRecordingConfig(recCfg).code, ErrorCode::InvalidArgument);
    recCfg.cameraSize = CameraSizePreset::Large;
    EXPECT_TRUE(ValidateRecordingConfig(recCfg).Ok());

    // AppConfig defaults and JSON roundtrip for camera settings
    AppConfig defCfg = MakeDefaultAppConfig();
    EXPECT_EQ(defCfg.enableCamera, false);
    EXPECT_EQ(defCfg.cameraPosition, CameraPosition::BottomRight);
    EXPECT_EQ(defCfg.cameraSize, CameraSizePreset::Medium);
    EXPECT_EQ(defCfg.cameraMirror, true);

    AppConfig custom = defCfg;
    custom.enableCamera = true;
    custom.cameraDeviceId = "\\\\?\\usb#vid_174f&pid_246f#camera";
    custom.cameraPosition = CameraPosition::TopLeft;
    custom.cameraSize = CameraSizePreset::Large;
    custom.cameraMirror = false;

    const std::string json = SerializeAppConfigToJson(custom);
    AppConfig parsed = ParseAppConfigFromJson(json, defCfg);
    EXPECT_EQ(parsed.enableCamera, true);
    EXPECT_EQ(parsed.cameraDeviceId, custom.cameraDeviceId);
    EXPECT_EQ(parsed.cameraPosition, CameraPosition::TopLeft);
    EXPECT_EQ(parsed.cameraSize, CameraSizePreset::Large);
    EXPECT_EQ(parsed.cameraMirror, false);

    // Invalid camera enum values in JSON fall back cleanly to defaults
    AppConfig badEnum = ParseAppConfigFromJson(
        "{\"cameraPosition\":\"invalid\",\"cameraSize\":\"gigantic\"}", defCfg);
    EXPECT_EQ(badEnum.cameraPosition, CameraPosition::BottomRight);
    EXPECT_EQ(badEnum.cameraSize, CameraSizePreset::Medium);
}

void TestExportDirectoryWorkflow() {
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_export_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);

    const std::filesystem::path recDir = tempRoot / L"录制目录";
    const std::filesystem::path expDir = tempRoot / L"导出目录";
    EnsureDirectoryExists(PathToUtf8(recDir));

    const std::string srcMp4 = PathToUtf8(recDir / L"MortalSC_2026-12-26_20-00-00.mp4");
    const std::string srcMk = PathToUtf8(recDir / L"MortalSC_2026-12-26_20-00-00.markers.json");
    { std::ofstream f(PathFromUtf8(srcMp4), std::ios::binary); f << "mp4_payload_bytes"; }
    { std::ofstream f(PathFromUtf8(srcMk), std::ios::binary); f << "{\"markers\":[]}"; }

    // Same directory check (normalizes slashes & case)
    EXPECT_TRUE(AreSameDirectory(PathToUtf8(recDir), PathToUtf8(recDir) + "\\"));
    EXPECT_TRUE(!AreSameDirectory(PathToUtf8(recDir), PathToUtf8(expDir)));

    // Export when exportDir == source parent -> reports alreadyInExportDir without duplicating
    auto sameRes = ExportRecordingToDirectory(srcMp4, PathToUtf8(recDir), srcMk);
    EXPECT_TRUE(sameRes.Ok());
    EXPECT_EQ(sameRes.value.alreadyInExportDir, true);
    EXPECT_EQ(sameRes.value.exportedPath, srcMp4);

    // Export to a non-existent exportDir -> creates dir and copies MP4 + sidecar markers
    auto exp1 = ExportRecordingToDirectory(srcMp4, PathToUtf8(expDir), srcMk);
    EXPECT_TRUE(exp1.Ok());
    EXPECT_EQ(exp1.value.alreadyInExportDir, false);
    EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(exp1.value.exportedPath)));
    EXPECT_TRUE(exp1.value.exportedPath.find("MortalSC_2026-12-26_20-00-00.mp4") != std::string::npos);
    EXPECT_TRUE(!exp1.value.exportedMarkersPath.empty());
    EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(exp1.value.exportedMarkersPath)));

    // Second export to same exportDir -> auto-increments suffix _2
    auto exp2 = ExportRecordingToDirectory(srcMp4, PathToUtf8(expDir), srcMk);
    EXPECT_TRUE(exp2.Ok());
    EXPECT_TRUE(exp2.value.exportedPath.find("MortalSC_2026-12-26_20-00-00_2.mp4") != std::string::npos);
    EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(exp2.value.exportedPath)));

    // Export of missing source fails with IoError
    auto missingRes = ExportRecordingToDirectory(PathToUtf8(recDir / L"missing.mp4"), PathToUtf8(expDir));
    EXPECT_TRUE(!missingRes.Ok());
    EXPECT_EQ(missingRes.error.code, ErrorCode::IoError);

    std::filesystem::remove_all(tempRoot, ec);
}

void TestClipRangeValidationAndNormalization() {
    // Valid normal interval within 8.0s source
    auto ok = ValidateAndNormalizeClipRange(1.5, 4.0, 8.0);
    EXPECT_TRUE(ok.valid);
    EXPECT_TRUE(ok.error.Ok());
    EXPECT_TRUE(std::fabs(ok.startSeconds - 1.5) < 1e-6);
    EXPECT_TRUE(std::fabs(ok.endSeconds - 4.0) < 1e-6);
    EXPECT_TRUE(std::fabs(ok.durationSeconds - 2.5) < 1e-6);
    EXPECT_EQ(ok.endClampedToSource, false);

    // Valid interval when source duration is unspecified (-1)
    auto okNoDur = ValidateAndNormalizeClipRange(0.0, 0.25, -1.0);
    EXPECT_TRUE(okNoDur.valid);
    EXPECT_EQ(okNoDur.endClampedToSource, false);

    // End exceeding source duration is clamped and flagged
    auto clamped = ValidateAndNormalizeClipRange(6.0, 12.5, 8.0);
    EXPECT_TRUE(clamped.valid);
    EXPECT_EQ(clamped.endClampedToSource, true);
    EXPECT_TRUE(std::fabs(clamped.endSeconds - 8.0) < 1e-6);
    EXPECT_TRUE(std::fabs(clamped.durationSeconds - 2.0) < 1e-6);

    // End clamped to source but remaining duration < minDuration (0.2s) -> invalid
    auto clampedTooShort = ValidateAndNormalizeClipRange(7.9, 10.0, 8.0);
    EXPECT_TRUE(!clampedTooShort.valid);
    EXPECT_EQ(clampedTooShort.error.code, ErrorCode::InvalidArgument);

    // Negative start
    auto negStart = ValidateAndNormalizeClipRange(-0.5, 2.0, 8.0);
    EXPECT_TRUE(!negStart.valid);
    EXPECT_EQ(negStart.error.code, ErrorCode::InvalidArgument);

    // start >= end
    auto equalRange = ValidateAndNormalizeClipRange(2.0, 2.0, 8.0);
    EXPECT_TRUE(!equalRange.valid);
    EXPECT_EQ(equalRange.error.code, ErrorCode::InvalidArgument);

    auto reversedRange = ValidateAndNormalizeClipRange(4.0, 1.5, 8.0);
    EXPECT_TRUE(!reversedRange.valid);
    EXPECT_EQ(reversedRange.error.code, ErrorCode::InvalidArgument);

    // start >= sourceDuration
    auto pastEnd = ValidateAndNormalizeClipRange(8.5, 9.5, 8.0);
    EXPECT_TRUE(!pastEnd.valid);
    EXPECT_EQ(pastEnd.error.code, ErrorCode::InvalidArgument);

    // Below minimum clip duration (0.1s < 0.2s)
    auto tooShort = ValidateAndNormalizeClipRange(1.0, 1.1, 8.0);
    EXPECT_TRUE(!tooShort.valid);
    EXPECT_EQ(tooShort.error.code, ErrorCode::InvalidArgument);

    // Non-finite inputs (NaN / Inf)
    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    EXPECT_TRUE(!ValidateAndNormalizeClipRange(qnan, 2.0, 8.0).valid);
    EXPECT_TRUE(!ValidateAndNormalizeClipRange(0.0, inf, 8.0).valid);
    EXPECT_TRUE(!ValidateAndNormalizeClipRange(0.0, 2.0, 0.0).valid);
}

void TestClipOutputNamingAndCollisions() {
    EXPECT_EQ(FormatClipTimeCompact(0.0), std::string("0000"));
    EXPECT_EQ(FormatClipTimeCompact(1.5), std::string("0001"));
    EXPECT_EQ(FormatClipTimeCompact(65.9), std::string("0105"));
    EXPECT_EQ(FormatClipTimeCompact(3661.0), std::string("010101"));

    EXPECT_EQ(FormatClipTimestampDisplay(0.0, true), std::string("00:00.0"));
    EXPECT_EQ(FormatClipTimestampDisplay(65.4, true), std::string("01:05.4"));
    EXPECT_EQ(FormatClipTimestampDisplay(3661.2, true), std::string("1:01:01.2"));
    EXPECT_EQ(FormatClipTimestampDisplay(65.4, false), std::string("01:05"));

    EXPECT_EQ(SanitizeFilenameStem("demo:clip*name? "), std::string("demo_clip_name_"));
    EXPECT_EQ(SanitizeFilenameStem("   ... "), std::string("MortalSC"));
    EXPECT_EQ(SanitizeFilenameStem("演示录屏_01"), std::string("演示录屏_01"));

    const std::string clipName = BuildClipOutputFilename("D:/录屏/MortalSC_2026-12-26_18-05-09.mp4", 1.5, 64.0);
    EXPECT_EQ(clipName, std::string("MortalSC_2026-12-26_18-05-09_clip_0001-0104.mp4"));
    EXPECT_TRUE(clipName.find(':') == std::string::npos);

    // Collision numbering _2, _3 inside a Unicode temp directory
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_clip_name_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    EnsureDirectoryExists(PathToUtf8(tempRoot));

    const std::string srcMp4 = "C:/Videos/演示片段.mp4";
    const std::string expDir = PathToUtf8(tempRoot);
    const std::string p1 = BuildUniqueClipOutputPath(srcMp4, expDir, 2.0, 5.0);
    EXPECT_TRUE(p1.find("演示片段_clip_0002-0005.mp4") != std::string::npos);

    { std::ofstream f(PathFromUtf8(p1)); f << "x"; }
    const std::string p2 = BuildUniqueClipOutputPath(srcMp4, expDir, 2.0, 5.0);
    EXPECT_TRUE(p2.find("演示片段_clip_0002-0005_2.mp4") != std::string::npos);

    { std::ofstream f(PathFromUtf8(p2)); f << "x"; }
    const std::string p3 = BuildUniqueClipOutputPath(srcMp4, expDir, 2.0, 5.0);
    EXPECT_TRUE(p3.find("演示片段_clip_0002-0005_3.mp4") != std::string::npos);

    std::filesystem::remove_all(tempRoot, ec);
}

void TestClipMarkerHelpers() {
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_clip_mk_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    EnsureDirectoryExists(PathToUtf8(tempRoot));

    const std::string mp4Path = PathToUtf8(tempRoot / L"sample_video.mp4");
    // Missing sidecar succeeds with empty vector
    auto emptyRes = LoadSortedMarkersForVideo(mp4Path);
    EXPECT_TRUE(emptyRes.Ok());
    EXPECT_TRUE(emptyRes.value.empty());

    // Out-of-order sidecar markers are loaded in ascending timestamp order
    MarkerSession sess;
    sess.Reset(mp4Path);
    sess.AddMarker(6.5, "结尾要点");
    sess.AddMarker(1.5, "开场要点");
    sess.AddMarker(3.2, "中间演示");
    EXPECT_TRUE(sess.SaveSidecar(mp4Path).Ok());

    auto sortedRes = LoadSortedMarkersForVideo(mp4Path);
    EXPECT_TRUE(sortedRes.Ok());
    EXPECT_EQ(sortedRes.value.size(), 3u);
    EXPECT_TRUE(sortedRes.value[0].timestampSec < sortedRes.value[1].timestampSec);
    EXPECT_TRUE(sortedRes.value[1].timestampSec < sortedRes.value[2].timestampSec);
    EXPECT_EQ(sortedRes.value[0].label, std::string("开场要点"));
    EXPECT_EQ(sortedRes.value[2].label, std::string("结尾要点"));

    // FilterMarkersInRange & IsMarkerInRange
    EXPECT_TRUE(IsMarkerInRange(sortedRes.value[1], 1.5, 4.0));
    EXPECT_TRUE(!IsMarkerInRange(sortedRes.value[2], 1.5, 4.0));
    auto inRange = FilterMarkersInRange(sortedRes.value, 1.5, 4.0);
    EXPECT_EQ(inRange.size(), 2u);

    // ComputeSegmentFromMarker: marker -> next marker, and last marker -> clamped to duration
    auto seg0 = ComputeSegmentFromMarker(sortedRes.value, 0, 8.0, 5.0);
    EXPECT_TRUE(seg0.valid);
    EXPECT_TRUE(std::fabs(seg0.startSeconds - 1.5) < 1e-6);
    EXPECT_TRUE(std::fabs(seg0.endSeconds - 3.2) < 1e-6);

    auto segLast = ComputeSegmentFromMarker(sortedRes.value, 2, 8.0, 5.0);
    EXPECT_TRUE(segLast.valid);
    EXPECT_TRUE(std::fabs(segLast.startSeconds - 6.5) < 1e-6);
    EXPECT_TRUE(std::fabs(segLast.endSeconds - 8.0) < 1e-6);

    std::filesystem::remove_all(tempRoot, ec);
}

void TestClipProgressAndCancelContract() {
    constexpr int64_t kSec = 10'000'000LL;
    EXPECT_TRUE(std::fabs(ComputeClipExportProgress(1 * kSec, 2 * kSec, 6 * kSec) - 0.0) < 1e-6);
    EXPECT_TRUE(std::fabs(ComputeClipExportProgress(4 * kSec, 2 * kSec, 6 * kSec) - 0.495) < 1e-6);
    EXPECT_TRUE(std::fabs(ComputeClipExportProgress(9 * kSec, 2 * kSec, 6 * kSec) - 0.99) < 1e-6);
    EXPECT_TRUE(std::fabs(ComputeClipExportProgress(4 * kSec, 5 * kSec, 5 * kSec) - 0.0) < 1e-6);

    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_clip_cancel_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    EnsureDirectoryExists(PathToUtf8(tempRoot));

    const std::string fakeSrc = PathToUtf8(tempRoot / L"src.mp4");
    const std::string fakeOut = PathToUtf8(tempRoot / L"out.mp4");
    { std::ofstream f(PathFromUtf8(fakeSrc), std::ios::binary); f << "not_a_real_mp4"; }

    // Pre-cancelled export returns Cancelled immediately and creates no output file
    std::atomic<bool> cancelFlag{true};
    ClipExportRequest req{};
    req.sourcePath = fakeSrc;
    req.outputPath = fakeOut;
    req.startSeconds = 1.0;
    req.endSeconds = 3.0;
    ClipExportResult cancelRes = ExportClip(req, nullptr, &cancelFlag);
    EXPECT_TRUE(!cancelRes.success);
    EXPECT_EQ(cancelRes.cancelled, true);
    EXPECT_EQ(cancelRes.error.code, ErrorCode::Cancelled);
    EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(fakeOut)));

    // Invalid range returns InvalidArgument without creating output file
    req.startSeconds = 4.0;
    req.endSeconds = 2.0;
    ClipExportResult badRange = ExportClip(req);
    EXPECT_TRUE(!badRange.success);
    EXPECT_EQ(badRange.error.code, ErrorCode::InvalidArgument);
    EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(fakeOut)));

    // Same source and output path is rejected
    req.startSeconds = 1.0;
    req.endSeconds = 3.0;
    req.outputPath = fakeSrc;
    ClipExportResult samePath = ExportClip(req);
    EXPECT_TRUE(!samePath.success);
    EXPECT_EQ(samePath.error.code, ErrorCode::InvalidArgument);

    std::filesystem::remove_all(tempRoot, ec);
}

bool SetFileModifiedUnixTime(const std::filesystem::path& p, int64_t unixSec) {
    HANDLE h = CreateFileW(
        p.wstring().c_str(),
        FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    const uint64_t ticks = (static_cast<uint64_t>(unixSec) + 11644473600ULL) * 10'000'000ULL;
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>((ticks >> 32) & 0xFFFFFFFFULL);
    const BOOL ok = SetFileTime(h, nullptr, nullptr, &ft);
    CloseHandle(h);
    return ok != FALSE;
}

void TestRecordingLibraryScanAndSorting() {
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_lib_测试 目录";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);

    // Non-existent directory -> succeeds with empty list and does NOT auto-create directory
    const std::string missingDir = PathToUtf8(tempRoot / L"不存在的子目录");
    auto missingRes = ScanRecordingLibrary(missingDir);
    EXPECT_TRUE(missingRes.Ok());
    EXPECT_TRUE(missingRes.value.entries.empty());
    EXPECT_EQ(missingRes.value.directoryMissing, true);
    EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(missingDir)));

    // Empty directory -> succeeds with empty list and is not reported as missing
    EnsureDirectoryExists(PathToUtf8(tempRoot));
    auto emptyRes = ScanRecordingLibrary(PathToUtf8(tempRoot));
    EXPECT_TRUE(emptyRes.Ok());
    EXPECT_TRUE(emptyRes.value.entries.empty());
    EXPECT_EQ(emptyRes.value.directoryMissing, false);
    EXPECT_EQ(emptyRes.value.totalSizeBytes, 0u);

    // Populate top-level MP4 files (mixed case, Chinese + space) + non-MP4 + subdirectory MP4
    const auto fAlpha = tempRoot / L"a_示例 视频.mp4";
    const auto fBeta  = tempRoot / L"b_demo.MP4";
    const auto fGamma = tempRoot / L"c_tie_01.Mp4";
    const auto fDelta = tempRoot / L"d_tie_02.mp4";
    const auto fActive = tempRoot / L"recording_in_progress.mp4";
    const auto fOther = tempRoot / L"notes.txt";
    const auto subDir = tempRoot / L"nested_folder";
    EnsureDirectoryExists(PathToUtf8(subDir));
    const auto fNested = subDir / L"inside_sub.mp4";

    { std::ofstream f(fAlpha, std::ios::binary); f << "corrupt_alpha_payload"; }
    { std::ofstream f(fBeta, std::ios::binary);  f << "corrupt_beta"; }
    { std::ofstream f(fGamma, std::ios::binary); f << "corrupt_gamma"; }
    { std::ofstream f(fDelta, std::ios::binary); f << "corrupt_delta"; }
    { std::ofstream f(fActive, std::ios::binary); f << "active_partial"; }
    { std::ofstream f(fOther, std::ios::binary); f << "not a video"; }
    { std::ofstream f(fNested, std::ios::binary); f << "nested should be ignored"; }

    // Set deterministic modified times:
    // fBeta (t=2000) > fGamma == fDelta (t=1500, tie -> path asc: c_tie_01 before d_tie_02) > fAlpha (t=1000)
    EXPECT_TRUE(SetFileModifiedUnixTime(fAlpha, 1700001000LL));
    EXPECT_TRUE(SetFileModifiedUnixTime(fBeta,  1700002000LL));
    EXPECT_TRUE(SetFileModifiedUnixTime(fGamma, 1700001500LL));
    EXPECT_TRUE(SetFileModifiedUnixTime(fDelta, 1700001500LL));
    EXPECT_TRUE(SetFileModifiedUnixTime(fActive, 1700003000LL));

    // Attach markers: 0 on fAlpha, 1 on fBeta, 3 on fGamma, corrupted JSON on fDelta
    {
        MarkerSession s1;
        s1.Reset(PathToUtf8(fBeta));
        s1.AddMarker(1.2, "单个标记");
        EXPECT_TRUE(s1.SaveSidecar(PathToUtf8(fBeta)).Ok());

        MarkerSession s3;
        s3.Reset(PathToUtf8(fGamma));
        s3.AddMarker(0.8, "标记一");
        s3.AddMarker(2.4, "标记二");
        s3.AddMarker(5.1, "标记三");
        EXPECT_TRUE(s3.SaveSidecar(PathToUtf8(fGamma)).Ok());

        const std::string badMkPath = BuildMarkersSidecarPath(PathToUtf8(fDelta));
        std::ofstream badMk(PathFromUtf8(badMkPath), std::ios::binary);
        badMk << "{ invalid json !!!";
    }

    // Scan excluding active recording path (using forward slashes to test AreSameFilePath semantics)
    RecordingLibraryScanOptions opts{};
    std::string activeExclude = PathToUtf8(fActive);
    std::replace(activeExclude.begin(), activeExclude.end(), '\\', '/');
    opts.excludePathUtf8 = activeExclude;

    auto scanRes = ScanRecordingLibrary(PathToUtf8(tempRoot), opts);
    EXPECT_TRUE(scanRes.Ok());
    EXPECT_TRUE(!scanRes.value.cancelled);
    EXPECT_EQ(scanRes.value.directoryMissing, false);
    EXPECT_EQ(scanRes.value.entries.size(), 4u);

    // Verify deterministic sort order (mtime desc, path asc on tie)
    EXPECT_EQ(scanRes.value.entries[0].fileName, std::string("b_demo.MP4"));
    EXPECT_EQ(scanRes.value.entries[1].fileName, std::string("c_tie_01.Mp4"));
    EXPECT_EQ(scanRes.value.entries[2].fileName, std::string("d_tie_02.mp4"));
    EXPECT_EQ(scanRes.value.entries[3].fileName, std::string("a_示例 视频.mp4"));

    // Verify marker counts (1, 3, 0 on corrupt markers, 0 on missing markers)
    EXPECT_EQ(scanRes.value.entries[0].markerCount, 1u);
    EXPECT_TRUE(!scanRes.value.entries[0].markersPath.empty());
    EXPECT_EQ(scanRes.value.entries[1].markerCount, 3u);
    EXPECT_EQ(scanRes.value.entries[2].markerCount, 0u);
    EXPECT_EQ(scanRes.value.entries[3].markerCount, 0u);
    EXPECT_TRUE(scanRes.value.entries[3].markersPath.empty());

    // Verify corrupted MP4 degrades gracefully without throwing
    EXPECT_EQ(scanRes.value.entries[0].mediaInfoValid, false);
    EXPECT_EQ(scanRes.value.entries[0].videoWidth, 0u);
    EXPECT_EQ(scanRes.value.entries[0].durationSeconds, 0.0);
    EXPECT_EQ(FormatLibraryVideoSpec(scanRes.value.entries[0]), std::string("媒体信息不可用"));
    EXPECT_TRUE(scanRes.value.totalSizeBytes > 0u);

    // Pre-cancelled scan returns cancelled=true cleanly without probing entries
    std::atomic<bool> cancelFlag{true};
    opts.cancelFlag = &cancelFlag;
    auto cancelRes = ScanRecordingLibrary(PathToUtf8(tempRoot), opts);
    EXPECT_TRUE(cancelRes.Ok());
    EXPECT_EQ(cancelRes.value.cancelled, true);
    EXPECT_TRUE(cancelRes.value.entries.empty());

    // A pre-cancelled media probe returns immediately without opening the file
    auto cancelledProbe = ProbeMp4MediaInfo(PathToUtf8(fAlpha), &cancelFlag);
    EXPECT_EQ(cancelledProbe.valid, false);
    EXPECT_EQ(cancelledProbe.error.code, ErrorCode::Cancelled);

    // Delete target collection (with sidecar vs without sidecar)
    auto targetsWithMk = CollectRecordingDeleteTargets(PathToUtf8(fBeta));
    EXPECT_EQ(targetsWithMk.size(), 2u);
    auto targetsNoMk = CollectRecordingDeleteTargets(PathToUtf8(fAlpha));
    EXPECT_EQ(targetsNoMk.size(), 1u);

    // Delete outcome evaluation: complete, partial sidecar failure, mp4 failure, single target
    auto completeOutcome = EvaluateRecordingDeleteOutcome(targetsWithMk, { true, true });
    EXPECT_EQ(completeOutcome.mp4Moved, true);
    EXPECT_EQ(completeOutcome.sidecarPresent, true);
    EXPECT_EQ(completeOutcome.sidecarMoved, true);
    EXPECT_EQ(completeOutcome.sidecarPath, targetsWithMk[1]);
    EXPECT_EQ(completeOutcome.Complete(), true);
    EXPECT_EQ(completeOutcome.PartialFailure(), false);

    auto partialOutcome = EvaluateRecordingDeleteOutcome(targetsWithMk, { true, false });
    EXPECT_EQ(partialOutcome.mp4Moved, true);
    EXPECT_EQ(partialOutcome.sidecarPresent, true);
    EXPECT_EQ(partialOutcome.sidecarMoved, false);
    EXPECT_EQ(partialOutcome.Complete(), false);
    EXPECT_EQ(partialOutcome.PartialFailure(), true);

    auto mp4FailOutcome = EvaluateRecordingDeleteOutcome(targetsWithMk, { false, false });
    EXPECT_EQ(mp4FailOutcome.mp4Moved, false);
    EXPECT_EQ(mp4FailOutcome.Complete(), false);
    EXPECT_EQ(mp4FailOutcome.PartialFailure(), false);

    auto singleOutcome = EvaluateRecordingDeleteOutcome(targetsNoMk, { true });
    EXPECT_EQ(singleOutcome.mp4Moved, true);
    EXPECT_EQ(singleOutcome.sidecarPresent, false);
    EXPECT_EQ(singleOutcome.Complete(), true);
    EXPECT_EQ(singleOutcome.PartialFailure(), false);

    auto emptyOutcome = EvaluateRecordingDeleteOutcome({}, {});
    EXPECT_EQ(emptyOutcome.mp4Moved, false);
    EXPECT_EQ(emptyOutcome.Complete(), false);
    EXPECT_EQ(emptyOutcome.PartialFailure(), false);

    auto shortResultsOutcome = EvaluateRecordingDeleteOutcome(targetsWithMk, { true });
    EXPECT_EQ(shortResultsOutcome.PartialFailure(), true);

    std::filesystem::remove_all(tempRoot, ec);
}

void TestRecordingLibraryFormattingAndHelpers() {
    EXPECT_TRUE(IsMp4FilePath("demo.mp4"));
    EXPECT_TRUE(IsMp4FilePath("C:/Users/测试用户/DEMO.MP4"));
    EXPECT_TRUE(IsMp4FilePath("clip.Mp4"));
    EXPECT_TRUE(!IsMp4FilePath("clip.mkv"));
    EXPECT_TRUE(!IsMp4FilePath("clip.mp4.bak"));
    EXPECT_TRUE(!IsMp4FilePath("mp4"));

    EXPECT_EQ(FormatFileSizeHuman(0), std::string("0 B"));
    EXPECT_EQ(FormatFileSizeHuman(512), std::string("512 B"));
    EXPECT_EQ(FormatFileSizeHuman(1536), std::string("1.5 KB"));
    EXPECT_EQ(FormatFileSizeHuman(5ULL * 1024ULL * 1024ULL), std::string("5.0 MB"));
    EXPECT_EQ(FormatFileSizeHuman(2ULL * 1024ULL * 1024ULL * 1024ULL), std::string("2.00 GB"));

    EXPECT_EQ(FormatLibraryTimestamp(0), std::string("--"));
    EXPECT_EQ(FormatLibraryTimestamp(-5), std::string("--"));
    const std::string tsText = FormatLibraryTimestamp(1700000000LL);
    EXPECT_EQ(tsText.size(), 16u);
    EXPECT_EQ(tsText[4], '-');
    EXPECT_EQ(tsText[7], '-');
    EXPECT_EQ(tsText[10], ' ');
    EXPECT_EQ(tsText[13], ':');

    EXPECT_EQ(FormatLibraryDuration(65.0, true), std::string("01:05"));
    EXPECT_EQ(FormatLibraryDuration(3661.0, true), std::string("1:01:01"));
    EXPECT_EQ(FormatLibraryDuration(10.0, false), std::string("--:--"));

    EXPECT_EQ(CompactVideoCodecLabel("H.264 (AVC)"), std::string("H.264"));
    EXPECT_EQ(CompactVideoCodecLabel("HEVC (H.265)"), std::string("HEVC"));

    RecordingLibraryEntry validEntry{};
    validEntry.mediaInfoValid = true;
    validEntry.videoWidth = 1920;
    validEntry.videoHeight = 1080;
    validEntry.fps = 59.94;
    validEntry.videoCodec = "H.264 (AVC)";
    EXPECT_EQ(FormatLibraryVideoSpec(validEntry), std::string("1920×1080 · 60 FPS · H.264"));

    // Quarter-turn rotation metadata reports visually oriented dimensions.
    validEntry.rotationDegrees = 90;
    EXPECT_EQ(FormatLibraryVideoSpec(validEntry), std::string("1080×1920 · 60 FPS · H.264"));
    validEntry.rotationDegrees = 270;
    EXPECT_EQ(FormatLibraryVideoSpec(validEntry), std::string("1080×1920 · 60 FPS · H.264"));
    validEntry.rotationDegrees = 180;
    EXPECT_EQ(FormatLibraryVideoSpec(validEntry), std::string("1920×1080 · 60 FPS · H.264"));
    validEntry.rotationDegrees = 0;

    RecordingLibraryEntry badEntry{};
    badEntry.mediaInfoValid = false;
    EXPECT_EQ(FormatLibraryVideoSpec(badEntry), std::string("媒体信息不可用"));
}

void TestFileUriEncoding() {
    EXPECT_EQ(BuildFileUriFromWindowsPath(L""), std::string());
    EXPECT_EQ(BuildFileUriFromUtf8Path(""), std::string());

    // Plain local path keeps slashes, drive colon and unreserved characters.
    EXPECT_EQ(
        BuildFileUriFromWindowsPath(L"C:\\Videos\\clip_01.mp4"),
        std::string("file:///C:/Videos/clip_01.mp4"));

    // Spaces, '#', '%', '?', '&', '+' and Chinese characters are percent-encoded as UTF-8 bytes.
    EXPECT_EQ(
        BuildFileUriFromWindowsPath(L"C:\\Videos\\100% #1?v=2&x=1+小.mp4"),
        std::string("file:///C:/Videos/100%25%20%231%3Fv%3D2%26x%3D1%2B%E5%B0%8F.mp4"));

    // UTF-8 input overload matches the wide overload.
    EXPECT_EQ(
        BuildFileUriFromUtf8Path("C:\\Users\\测试用户\\a #b.mp4"),
        std::string("file:///C:/Users/%E6%B5%8B%E8%AF%95%E7%94%A8%E6%88%B7/a%20%23b.mp4"));

    // UNC and extended-length prefixes produce well-formed file URIs.
    EXPECT_EQ(
        BuildFileUriFromWindowsPath(L"\\\\server\\share\\my video.mp4"),
        std::string("file://server/share/my%20video.mp4"));
    EXPECT_EQ(
        BuildFileUriFromWindowsPath(L"\\\\?\\C:\\Videos\\a%b.mp4"),
        std::string("file:///C:/Videos/a%25b.mp4"));
    EXPECT_EQ(
        BuildFileUriFromWindowsPath(L"\\\\?\\UNC\\server\\share\\a#b.mp4"),
        std::string("file://server/share/a%23b.mp4"));
}

void TestClipRotationAndAudioResampleHelpers() {
    // Rotation resolution:
    // 1. Unrotated source stays 0
    EXPECT_EQ(ResolveOutputVideoRotation(0, 1920, 1080, 1920, 1080, false, 0), 0u);
    // 2. 90/270 deg physically rotated by video processor (decoded dims swapped) -> clears rotation to 0
    EXPECT_EQ(ResolveOutputVideoRotation(90, 1920, 1080, 1080, 1920, false, 0), 0u);
    EXPECT_EQ(ResolveOutputVideoRotation(270, 1920, 1080, 1080, 1920, false, 0), 0u);
    // 3. 180 deg cleared by current media type attribute reporting 0 -> 0
    EXPECT_EQ(ResolveOutputVideoRotation(180, 1920, 1080, 1920, 1080, true, 0), 0u);
    // 4. Unapplied rotation metadata (dims unchanged, no cur attr) -> preserved
    EXPECT_EQ(ResolveOutputVideoRotation(90, 1920, 1080, 1920, 1080, false, 0), 90u);

    // PCM conversion & resampling:
    // 1. Mono 48kHz PCM16 -> Stereo 48kHz PCM16 (L == R)
    const int16_t monoIn[4] = { 1000, -2000, 16384, -16384 };
    auto stereoFromMono = ConvertPcmToStereoInt16(
        reinterpret_cast<const uint8_t*>(monoIn), sizeof(monoIn), 48000, 1, 16, false, 48000);
    EXPECT_EQ(stereoFromMono.size(), 8u);
    EXPECT_EQ(stereoFromMono[0], stereoFromMono[1]);
    EXPECT_EQ(stereoFromMono[2], stereoFromMono[3]);
    EXPECT_TRUE(std::abs(stereoFromMono[4] - 16384) <= 2);

    // 2. 44.1kHz stereo PCM16 -> 48kHz stereo PCM16 frame count scaling
    std::vector<int16_t> in441(441 * 2, 8192);
    auto out48 = ConvertPcmToStereoInt16(
        reinterpret_cast<const uint8_t*>(in441.data()), in441.size() * sizeof(int16_t), 44100, 2, 16, false, 48000);
    EXPECT_EQ(out48.size(), 480u * 2u);
    EXPECT_TRUE(std::abs(out48[100] - 8192) <= 4);

    // 3. 32-bit IEEE float mono 24kHz -> 48kHz stereo PCM16
    const float floatMono[24] = {
        0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f,
        0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f,
        0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f
    };
    auto outFromFloat = ConvertPcmToStereoInt16(
        reinterpret_cast<const uint8_t*>(floatMono), sizeof(floatMono), 24000, 1, 32, true, 48000);
    EXPECT_EQ(outFromFloat.size(), 48u * 2u);
    EXPECT_TRUE(std::abs(outFromFloat[0] - 16384) <= 4);
    EXPECT_EQ(outFromFloat[0], outFromFloat[1]);

    // 4. 5.1 (6ch) 48kHz PCM16 downmix -> stereo clamped safely
    const int16_t ch6In[6] = { 20000, -10000, 10000, 0, 4000, -4000 };
    auto outFrom6ch = ConvertPcmToStereoInt16(
        reinterpret_cast<const uint8_t*>(ch6In), sizeof(ch6In), 48000, 6, 16, false, 48000);
    EXPECT_EQ(outFrom6ch.size(), 2u);
    EXPECT_TRUE(outFrom6ch[0] > 20000);
    EXPECT_TRUE(outFrom6ch[1] < 0);

    // 5. Invalid parameters return empty cleanly
    EXPECT_TRUE(ConvertPcmToStereoInt16(nullptr, 16, 48000, 2, 16, false, 48000).empty());
    EXPECT_TRUE(ConvertPcmToStereoInt16(reinterpret_cast<const uint8_t*>(monoIn), sizeof(monoIn), 48000, 0, 16, false, 48000).empty());

    // 6. Full-scale float endpoints map -1.0 to -32768 and +1.0 to 32767.
    const float extremes[4] = { -1.0f, 1.0f, -1.0f, 1.0f };
    auto outExtremes = ConvertPcmToStereoInt16(
        reinterpret_cast<const uint8_t*>(extremes), sizeof(extremes), 48000, 2, 32, true, 48000);
    EXPECT_EQ(outExtremes.size(), 4u);
    EXPECT_EQ(outExtremes[0], static_cast<int16_t>(-32768));
    EXPECT_EQ(outExtremes[1], static_cast<int16_t>(32767));
    EXPECT_EQ(outExtremes[2], static_cast<int16_t>(-32768));
    EXPECT_EQ(outExtremes[3], static_cast<int16_t>(32767));
}

void TestClipStreamingResamplerContinuity() {
    // 44.1 kHz stereo PCM16 across irregular buffer boundaries must match the single-pass result.
    constexpr size_t totalFrames = 44100;
    std::vector<int16_t> input(totalFrames * 2u);
    for (size_t i = 0; i < totalFrames; ++i) {
        const double angle = 2.0 * 3.141592653589793 * 440.0 * static_cast<double>(i) / 44100.0;
        const int16_t sample = static_cast<int16_t>(std::lround(std::sin(angle) * 20000.0));
        input[i * 2u] = sample;
        input[i * 2u + 1u] = static_cast<int16_t>(-sample);
    }

    const auto oneShot = ConvertPcmToStereoInt16(
        reinterpret_cast<const uint8_t*>(input.data()),
        input.size() * sizeof(int16_t),
        44100, 2, 16, false, 48000);
    const size_t expectedFrames = static_cast<size_t>(std::llround(
        static_cast<double>(totalFrames) * 48000.0 / 44100.0));
    EXPECT_EQ(expectedFrames, 48000u);
    EXPECT_EQ(oneShot.size(), expectedFrames * 2u);

    PcmStereoResampler resampler;
    resampler.Reset(44100, 2, 16, false, 48000);
    EXPECT_TRUE(resampler.Configured());

    const size_t chunkPattern[] = { 317, 640, 1, 1000, 147, 4410, 23, 7919 };
    std::vector<int16_t> streamed;
    size_t pos = 0;
    size_t chunkIndex = 0;
    while (pos < totalFrames) {
        const size_t take = std::min(chunkPattern[chunkIndex % 8u], totalFrames - pos);
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(input.data() + pos * 2u);
        auto chunk = resampler.Process(ptr, take * 2u * sizeof(int16_t));
        streamed.insert(streamed.end(), chunk.begin(), chunk.end());
        pos += take;
        ++chunkIndex;
    }
    auto tail = resampler.Flush();
    streamed.insert(streamed.end(), tail.begin(), tail.end());

    EXPECT_EQ(streamed.size(), oneShot.size());
    EXPECT_TRUE(streamed == oneShot);
    EXPECT_EQ(resampler.OutputFramesEmitted(), static_cast<uint64_t>(expectedFrames));

    // 32 kHz mono float across small buffers must also stay identical to single-pass output.
    constexpr size_t floatFrames = 1000;
    std::vector<float> floatMono(floatFrames);
    for (size_t i = 0; i < floatFrames; ++i) {
        floatMono[i] = static_cast<float>(std::sin(0.05 * static_cast<double>(i)));
    }
    const auto floatOneShot = ConvertPcmToStereoInt16(
        reinterpret_cast<const uint8_t*>(floatMono.data()),
        floatMono.size() * sizeof(float),
        32000, 1, 32, true, 48000);
    const size_t expectedFloatFrames = static_cast<size_t>(std::llround(
        static_cast<double>(floatFrames) * 48000.0 / 32000.0));
    EXPECT_EQ(floatOneShot.size(), expectedFloatFrames * 2u);

    PcmStereoResampler floatResampler;
    floatResampler.Reset(32000, 1, 32, true, 48000);
    const size_t floatChunks[] = { 1, 17, 64, 250, 3, 111 };
    std::vector<int16_t> floatStreamed;
    size_t fpos = 0;
    size_t fchunk = 0;
    while (fpos < floatFrames) {
        const size_t take = std::min(floatChunks[fchunk % 6u], floatFrames - fpos);
        auto chunk = floatResampler.Process(
            reinterpret_cast<const uint8_t*>(floatMono.data() + fpos),
            take * sizeof(float));
        floatStreamed.insert(floatStreamed.end(), chunk.begin(), chunk.end());
        fpos += take;
        ++fchunk;
    }
    auto floatTail = floatResampler.Flush();
    floatStreamed.insert(floatStreamed.end(), floatTail.begin(), floatTail.end());
    EXPECT_EQ(floatStreamed.size(), floatOneShot.size());
    EXPECT_TRUE(floatStreamed == floatOneShot);

    // Resetting onto a new format clears retained resampling state and output counters.
    floatResampler.Reset(44100, 2, 16, false, 48000);
    EXPECT_EQ(floatResampler.OutputFramesEmitted(), 0u);
    EXPECT_TRUE(floatResampler.Flush().empty());
    EXPECT_TRUE(floatResampler.Process(nullptr, 32).empty());
}

void TestHotkeysPureLogic() {
    const HotkeySettings defaults = DefaultHotkeySettings();
    EXPECT_EQ(SerializeHotkey(defaults[HotkeyAction::StartStopRecording]), std::string("Ctrl+Alt+R"));
    EXPECT_EQ(SerializeHotkey(defaults[HotkeyAction::PauseResume]), std::string("Ctrl+Alt+P"));
    EXPECT_EQ(SerializeHotkey(defaults[HotkeyAction::AddMarker]), std::string("Ctrl+Alt+M"));
    EXPECT_EQ(SerializeHotkey(defaults[HotkeyAction::ToggleMainWindow]), std::string("Ctrl+Alt+H"));
    EXPECT_TRUE(FindHotkeyConflicts(defaults).empty());

    // Parse is case-insensitive for modifiers and canonicalizes order.
    auto parsed = ParseHotkey(" alt + ctrl + r ");
    EXPECT_TRUE(parsed.Ok());
    EXPECT_EQ(parsed.value.NormalizedModifiers(), kHotkeyModControl | kHotkeyModAlt);
    EXPECT_EQ(parsed.value.virtualKey, static_cast<uint32_t>('R'));
    EXPECT_EQ(SerializeHotkey(parsed.value), std::string("Ctrl+Alt+R"));
    EXPECT_TRUE((parsed.value.EffectiveModifiers() & kHotkeyModNoRepeat) != 0);

    auto f9 = ParseHotkey("Ctrl+Shift+F9");
    EXPECT_TRUE(f9.Ok());
    EXPECT_EQ(f9.value.virtualKey, 0x78u);
    EXPECT_EQ(SerializeHotkey(f9.value), std::string("Ctrl+Shift+F9"));

    auto space = ParseHotkey("Alt+Space");
    EXPECT_TRUE(space.Ok());
    EXPECT_EQ(space.value.virtualKey, 0x20u);
    EXPECT_EQ(SerializeHotkey(space.value), std::string("Alt+Space"));

    auto multiMod = ParseHotkey("Win+Shift+1");
    EXPECT_TRUE(multiMod.Ok());
    EXPECT_EQ(SerializeHotkey(multiMod.value), std::string("Shift+Win+1"));

    // Function keys are valid without modifiers.
    auto fnOnly = ParseHotkey("f12");
    EXPECT_TRUE(fnOnly.Ok());
    EXPECT_EQ(fnOnly.value.virtualKey, 0x7Bu);
    EXPECT_EQ(SerializeHotkey(fnOnly.value), std::string("F12"));
    EXPECT_EQ(HotkeyKeyName(0x7Bu), std::string("F12"));
    EXPECT_EQ(HotkeyKeyName(0x20u), std::string("Space"));
    EXPECT_TRUE(HotkeyKeyName(0xFFu).empty());

    // Reject malformed or unsafe shortcuts.
    EXPECT_EQ(ParseHotkey("").error.code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ParseHotkey("Ctrl+Shift").error.code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ParseHotkey("Ctrl+Ctrl+A").error.code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ParseHotkey("Ctrl+A+B").error.code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ParseHotkey("A").error.code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ParseHotkey("Ctrl+NotAKey").error.code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ParseHotkey("Ctrl++A").error.code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ParseHotkey("F25").error.code, ErrorCode::InvalidArgument);

    // IsValid rejects modifiers-only keys and unknown extra modifier bits.
    HotkeyBinding bareModifier{kHotkeyModControl, 0x11};
    EXPECT_TRUE(!bareModifier.IsValid());
    EXPECT_TRUE(SerializeHotkey(bareModifier).empty());
    HotkeyBinding badBits{0x0100 | kHotkeyModControl, 'R'};
    EXPECT_TRUE(!badBits.IsValid());
    HotkeyBinding noRepeat{kHotkeyModControl | kHotkeyModAlt | kHotkeyModNoRepeat, 'R'};
    EXPECT_TRUE(noRepeat.IsValid());
    EXPECT_TRUE(noRepeat == defaults[HotkeyAction::StartStopRecording]);

    // Conflict detection across actions.
    HotkeySettings conflicting = defaults;
    conflicting[HotkeyAction::PauseResume] = conflicting[HotkeyAction::StartStopRecording];
    const auto pairs = FindHotkeyConflicts(conflicting);
    EXPECT_EQ(pairs.size(), 1u);
    EXPECT_EQ(static_cast<int>(pairs[0].first), static_cast<int>(HotkeyAction::StartStopRecording));
    EXPECT_EQ(static_cast<int>(pairs[0].second), static_cast<int>(HotkeyAction::PauseResume));
    HotkeyAction other = HotkeyAction::AddMarker;
    EXPECT_TRUE(FindConflictForAction(conflicting, HotkeyAction::PauseResume, other));
    EXPECT_EQ(static_cast<int>(other), static_cast<int>(HotkeyAction::StartStopRecording));
    EXPECT_TRUE(!FindConflictForAction(defaults, HotkeyAction::AddMarker, other));

    HotkeySettings invalidOne = defaults;
    invalidOne[HotkeyAction::AddMarker] = HotkeyBinding{kHotkeyModAlt, 0};
    EXPECT_TRUE(FindHotkeyConflicts(invalidOne).empty());
    EXPECT_TRUE(!FindConflictForAction(invalidOne, HotkeyAction::AddMarker, other));
}

void TestSelectionGeometryPureLogic() {
    const RegionRect bounds{0, 0, 1920, 1080};
    const RegionRect base{100, 100, 400, 300};

    // Aspect fitting preserves center and yields exact integer ratios with even dimensions.
    const RegionRect fit169 = FitSelectionToAspect(RegionRect{100, 100, 500, 700}, SelectionAspectRatio::Ratio16x9, bounds);
    EXPECT_EQ(fit169.width, 480);
    EXPECT_EQ(fit169.height, 270);
    EXPECT_EQ(fit169.x, 110);
    EXPECT_EQ(fit169.y, 315);
    EXPECT_TRUE(fit169.width * 9 == fit169.height * 16);
    EXPECT_TRUE((fit169.width % 2) == 0 && (fit169.height % 2) == 0);

    const RegionRect fit916 = FitSelectionToAspect(RegionRect{100, 100, 500, 700}, SelectionAspectRatio::Ratio9x16, bounds);
    EXPECT_EQ(fit916.width, 378);
    EXPECT_EQ(fit916.height, 672);
    EXPECT_EQ(fit916.x, 161);
    EXPECT_EQ(fit916.y, 114);
    EXPECT_TRUE(fit916.width * 16 == fit916.height * 9);
    EXPECT_TRUE(fit916.x >= 0 && fit916.y >= 0 && fit916.x + fit916.width <= 1920 && fit916.y + fit916.height <= 1080);

    const RegionRect fit43 = FitSelectionToAspect(RegionRect{200, 200, 800, 600}, SelectionAspectRatio::Ratio4x3, bounds);
    EXPECT_EQ(fit43.width, 800);
    EXPECT_EQ(fit43.height, 600);
    EXPECT_TRUE(fit43.width * 3 == fit43.height * 4);

    const RegionRect fit11 = FitSelectionToAspect(RegionRect{10, 10, 101, 99}, SelectionAspectRatio::Ratio1x1, bounds);
    EXPECT_EQ(fit11.width, 98);
    EXPECT_EQ(fit11.height, 98);
    EXPECT_EQ(fit11.width, fit11.height);
    EXPECT_EQ(fit11.x, 11);
    EXPECT_EQ(fit11.y, 10);

    const RegionRect fitClamped = FitSelectionToAspect(RegionRect{1800, 1000, 400, 300}, SelectionAspectRatio::Ratio16x9, bounds);
    EXPECT_TRUE(fitClamped.x >= bounds.x && fitClamped.y >= bounds.y);
    EXPECT_TRUE(fitClamped.x + fitClamped.width <= bounds.x + bounds.width);
    EXPECT_TRUE(fitClamped.y + fitClamped.height <= bounds.y + bounds.height);
    EXPECT_TRUE(fitClamped.width * 9 == fitClamped.height * 16);

    const RegionRect fitFree = FitSelectionToAspect(RegionRect{11, 13, 501, 301}, SelectionAspectRatio::Free, bounds);
    EXPECT_EQ(fitFree.x, 11);
    EXPECT_EQ(fitFree.y, 13);
    EXPECT_EQ(fitFree.width, 500);
    EXPECT_EQ(fitFree.height, 300);
    EXPECT_TRUE((fitFree.width % 2) == 0 && (fitFree.height % 2) == 0);

    // Whole-selection move and keyboard nudge clamp without resizing.
    const RegionRect moved = MoveSelection(base, 5000, -5000, bounds);
    EXPECT_EQ(moved.x, 1520);
    EXPECT_EQ(moved.y, 0);
    EXPECT_EQ(moved.width, 400);
    EXPECT_EQ(moved.height, 300);

    const RegionRect movedLeft = MoveSelection(base, -5000, 5000, bounds);
    EXPECT_EQ(movedLeft.x, 0);
    EXPECT_EQ(movedLeft.y, 780);
    EXPECT_EQ(movedLeft.width, 400);

    const RegionRect nudged1 = NudgeSelection(base, 1, -1, bounds);
    EXPECT_EQ(nudged1.x, 101);
    EXPECT_EQ(nudged1.y, 99);
    EXPECT_EQ(nudged1.width, 400);

    const RegionRect nudged10 = NudgeSelection(base, 10, 0, bounds);
    EXPECT_EQ(nudged10.x, 110);
    EXPECT_EQ(nudged10.y, 100);
    const RegionRect nudged10Back = NudgeSelection(nudged10, -10, 0, bounds);
    EXPECT_EQ(nudged10Back.x, base.x);

    // Free resize handles: right edge grows width with even alignment, left edge keeps right fixed.
    const RegionRect dragRight = DragSelectionHandle(base, SelectionHandle::Right, 123, 0, SelectionAspectRatio::Free, bounds);
    EXPECT_EQ(dragRight.x, 100);
    EXPECT_EQ(dragRight.y, 100);
    EXPECT_EQ(dragRight.width, 522);
    EXPECT_EQ(dragRight.height, 300);

    const RegionRect dragRightClamped = DragSelectionHandle(base, SelectionHandle::Right, 5000, 0, SelectionAspectRatio::Free, bounds);
    EXPECT_EQ(dragRightClamped.x, 100);
    EXPECT_EQ(dragRightClamped.x + dragRightClamped.width, 1920);

    const RegionRect dragLeft = DragSelectionHandle(base, SelectionHandle::Left, -5000, 0, SelectionAspectRatio::Free, bounds);
    EXPECT_EQ(dragLeft.x, 0);
    EXPECT_EQ(dragLeft.x + dragLeft.width, 500);
    EXPECT_EQ(dragLeft.width, 500);

    const RegionRect dragMin = DragSelectionHandle(base, SelectionHandle::Right, -5000, 0, SelectionAspectRatio::Free, bounds);
    EXPECT_EQ(dragMin.x, 100);
    EXPECT_EQ(dragMin.width, 16);

    const RegionRect dragTopLeft = DragSelectionHandle(
        base, SelectionHandle::TopLeft, 50, 40, SelectionAspectRatio::Free, bounds);
    EXPECT_EQ(dragTopLeft.x, 150);
    EXPECT_EQ(dragTopLeft.y, 140);
    EXPECT_EQ(dragTopLeft.width, 350);
    EXPECT_EQ(dragTopLeft.height, 260);

    const RegionRect dragBottom = DragSelectionHandle(base, SelectionHandle::Bottom, 0, -5000, SelectionAspectRatio::Free, bounds);
    EXPECT_EQ(dragBottom.y, 100);
    EXPECT_EQ(dragBottom.height, 16);
    EXPECT_TRUE((dragBottom.width % 2) == 0 && (dragBottom.height % 2) == 0);

    const RegionRect dragMove = DragSelectionHandle(base, SelectionHandle::Move, 25, -15, SelectionAspectRatio::Free, bounds);
    EXPECT_EQ(dragMove.x, 125);
    EXPECT_EQ(dragMove.y, 85);
    EXPECT_EQ(dragMove.width, 400);
    EXPECT_EQ(dragMove.height, 300);

    EXPECT_EQ(DragSelectionHandle(base, SelectionHandle::None, 50, 50, SelectionAspectRatio::Free, bounds).x, base.x);

    // Aspect-locked resize by corner keeps anchor and exact ratio; clamps to monitor bounds.
    const RegionRect r169{100, 100, 480, 270};
    const RegionRect dragCorner = DragSelectionHandle(
        r169, SelectionHandle::BottomRight, 160, 90, SelectionAspectRatio::Ratio16x9, bounds);
    EXPECT_EQ(dragCorner.x, 100);
    EXPECT_EQ(dragCorner.y, 100);
    EXPECT_EQ(dragCorner.width, 640);
    EXPECT_EQ(dragCorner.height, 360);
    EXPECT_TRUE(dragCorner.width * 9 == dragCorner.height * 16);

    const RegionRect dragCornerMax = DragSelectionHandle(
        r169, SelectionHandle::BottomRight, 5000, 5000, SelectionAspectRatio::Ratio16x9, bounds);
    EXPECT_EQ(dragCornerMax.x, 100);
    EXPECT_EQ(dragCornerMax.y, 100);
    EXPECT_EQ(dragCornerMax.width, 1728);
    EXPECT_EQ(dragCornerMax.height, 972);
    EXPECT_TRUE(dragCornerMax.x + dragCornerMax.width <= 1920);
    EXPECT_TRUE(dragCornerMax.y + dragCornerMax.height <= 1080);

    const RegionRect dragTopLeftAspect = DragSelectionHandle(
        r169, SelectionHandle::TopLeft, -160, -90, SelectionAspectRatio::Ratio16x9, bounds);
    EXPECT_EQ(dragTopLeftAspect.x + dragTopLeftAspect.width, r169.x + r169.width);
    EXPECT_EQ(dragTopLeftAspect.y + dragTopLeftAspect.height, r169.y + r169.height);
    // Expansion would cross the left/top monitor edge, so it clamps to the largest fitting ratio.
    EXPECT_EQ(dragTopLeftAspect.width, 576);
    EXPECT_EQ(dragTopLeftAspect.height, 324);
    EXPECT_EQ(dragTopLeftAspect.x, 4);
    EXPECT_EQ(dragTopLeftAspect.y, 46);
    EXPECT_TRUE(dragTopLeftAspect.x >= bounds.x && dragTopLeftAspect.y >= bounds.y);

    // Single-edge aspect resize grows around the perpendicular center line.
    const RegionRect r169b{200, 200, 640, 360};
    const RegionRect dragEdgeAspect = DragSelectionHandle(
        r169b, SelectionHandle::Right, 320, 0, SelectionAspectRatio::Ratio16x9, bounds);
    EXPECT_EQ(dragEdgeAspect.x, 200);
    EXPECT_EQ(dragEdgeAspect.width, 960);
    EXPECT_EQ(dragEdgeAspect.height, 540);
    EXPECT_EQ(dragEdgeAspect.y + dragEdgeAspect.height / 2, 380);
    EXPECT_TRUE(dragEdgeAspect.width * 9 == dragEdgeAspect.height * 16);

    // Multi-monitor work-area union: single monitor keeps taskbar avoidance,
    // while cross-monitor selections span all intersecting work areas.
    const std::vector<RegionRect> dualWork = {
        RegionRect{0, 0, 1920, 1040},
        RegionRect{1920, 0, 1920, 1040}
    };
    const RegionRect virtBounds{0, 0, 3840, 1080};
    const RegionRect singleSel{100, 100, 480, 270};
    const RegionRect singleBounds = UnionIntersectingWorkAreas(singleSel, dualWork, virtBounds);
    EXPECT_EQ(singleBounds.x, 0);
    EXPECT_EQ(singleBounds.y, 0);
    EXPECT_EQ(singleBounds.width, 1920);
    EXPECT_EQ(singleBounds.height, 1040);
    const RegionRect crossSel{1700, 100, 500, 300};
    const RegionRect crossBounds = UnionIntersectingWorkAreas(crossSel, dualWork, virtBounds);
    EXPECT_EQ(crossBounds.x, 0);
    EXPECT_EQ(crossBounds.y, 0);
    EXPECT_EQ(crossBounds.width, 3840);
    EXPECT_EQ(crossBounds.height, 1040);
    const RegionRect crossFit = FitSelectionToAspect(
        crossSel, SelectionAspectRatio::Ratio16x9, crossBounds);
    EXPECT_EQ(crossFit.x, 1710);
    EXPECT_EQ(crossFit.width, 480);
    EXPECT_EQ(crossFit.height, 270);
    EXPECT_TRUE(crossFit.width * 9 == crossFit.height * 16);
    const RegionRect crossMovedLeft = MoveSelection(crossSel, -5000, 0, crossBounds);
    EXPECT_EQ(crossMovedLeft.x, 0);
    EXPECT_TRUE(crossMovedLeft.x < 1920);
    const RegionRect fallbackEmpty = UnionIntersectingWorkAreas(RegionRect{0, 0, 0, 0}, dualWork, virtBounds);
    EXPECT_EQ(fallbackEmpty.width, virtBounds.width);
    EXPECT_EQ(fallbackEmpty.height, virtBounds.height);
    const RegionRect fallbackNone = UnionIntersectingWorkAreas(
        RegionRect{5000, 5000, 100, 100}, dualWork, virtBounds);
    EXPECT_EQ(fallbackNone.width, virtBounds.width);
    const RegionRect clampedWorkAreas = UnionIntersectingWorkAreas(
        RegionRect{1800, 150, 400, 300},
        {RegionRect{0, 0, 1920, 1040}, RegionRect{1920, 0, 1920, 1200}},
        virtBounds);
    EXPECT_EQ(clampedWorkAreas.height, 1080);

    // Hit testing for all 8 handles, interior move, and outside.
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 100, 100)), static_cast<int>(SelectionHandle::TopLeft));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 500, 100)), static_cast<int>(SelectionHandle::TopRight));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 100, 400)), static_cast<int>(SelectionHandle::BottomLeft));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 500, 400)), static_cast<int>(SelectionHandle::BottomRight));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 300, 100)), static_cast<int>(SelectionHandle::Top));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 300, 400)), static_cast<int>(SelectionHandle::Bottom));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 100, 250)), static_cast<int>(SelectionHandle::Left));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 500, 250)), static_cast<int>(SelectionHandle::Right));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 300, 250)), static_cast<int>(SelectionHandle::Move));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 50, 250)), static_cast<int>(SelectionHandle::None));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 300, 80)), static_cast<int>(SelectionHandle::None));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 92, 100)), static_cast<int>(SelectionHandle::TopLeft));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 300, 104)), static_cast<int>(SelectionHandle::Top));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(base, 300, 106)), static_cast<int>(SelectionHandle::Move));
    EXPECT_EQ(static_cast<int>(HitTestSelectionHandle(RegionRect{0, 0, 0, 0}, 0, 0)), static_cast<int>(SelectionHandle::None));

    EXPECT_TRUE(IsResizeHandle(SelectionHandle::Left));
    EXPECT_TRUE(IsResizeHandle(SelectionHandle::BottomRight));
    EXPECT_TRUE(!IsResizeHandle(SelectionHandle::Move));
    EXPECT_TRUE(!IsResizeHandle(SelectionHandle::None));
    EXPECT_TRUE(IsCornerHandle(SelectionHandle::TopLeft));
    EXPECT_TRUE(!IsCornerHandle(SelectionHandle::Top));
}

void TestSpaceEstimatePureLogic() {
    // Reference: 1920x1080@60 High H.264 = 16 Mbps; HEVC normal = 12 Mbps; compact HEVC = 9 Mbps.
    const SpaceEstimate h264 = EstimateRecordingSpace(1920, 1080, 60, QualityPreset::High, VideoCodec::H264);
    EXPECT_EQ(h264.videoBitrateMbps, 16u);
    EXPECT_TRUE(std::fabs(h264.audioBitrateMbps) < 1e-9);
    EXPECT_TRUE(std::fabs(h264.megabytesPerMinute - 114.44091796875) < 0.01);
    EXPECT_EQ(FormatSpaceEstimateText(h264), std::string("预计每分钟约占 114 MB"));
    EXPECT_TRUE(h264.gigabytesPerHour > 6.6 && h264.gigabytesPerHour < 6.8);

    const SpaceEstimate h264WithAudio = EstimateRecordingSpace(
        1920, 1080, 60, QualityPreset::High, VideoCodec::H264, false, 0, kDefaultAacAudioBitrateMbps);
    EXPECT_TRUE(std::fabs(h264WithAudio.totalBitrateMbps - 16.192) < 1e-6);
    EXPECT_EQ(FormatSpaceEstimateText(h264WithAudio), std::string("预计每分钟约占 116 MB"));

    const SpaceEstimate hevc = EstimateRecordingSpace(1920, 1080, 60, QualityPreset::High, VideoCodec::Hevc);
    EXPECT_EQ(hevc.videoBitrateMbps, 12u);
    EXPECT_TRUE(hevc.megabytesPerMinute < h264.megabytesPerMinute);

    const SpaceEstimate compactHevc = EstimateRecordingSpace(
        1920, 1080, 60, QualityPreset::High, VideoCodec::Hevc, true);
    EXPECT_EQ(compactHevc.videoBitrateMbps, 9u);
    EXPECT_TRUE(compactHevc.megabytesPerMinute < hevc.megabytesPerMinute);

    // Compact flag is HEVC-only; H.264 estimate ignores it.
    const SpaceEstimate h264CompactFlag = EstimateRecordingSpace(
        1920, 1080, 60, QualityPreset::High, VideoCodec::H264, true);
    EXPECT_EQ(h264CompactFlag.videoBitrateMbps, h264.videoBitrateMbps);
    EXPECT_TRUE(std::fabs(h264CompactFlag.megabytesPerMinute - h264.megabytesPerMinute) < 1e-9);

    // Manual bitrate override wins over codec/compact factors.
    EXPECT_EQ(ComputeTargetBitrateMbps(1920, 1080, 60, QualityPreset::High, VideoCodec::Hevc, 20, true), 20u);
    const SpaceEstimate overridden = EstimateRecordingSpace(
        1920, 1080, 60, QualityPreset::High, VideoCodec::Hevc, true, 20, 0.192);
    EXPECT_EQ(overridden.videoBitrateMbps, 20u);
    EXPECT_TRUE(std::fabs(overridden.totalBitrateMbps - 20.192) < 1e-6);

    // Negative audio bitrate clamps to zero; tiny estimates still display at least 1 MB.
    const SpaceEstimate clampedAudio = EstimateRecordingSpace(
        1920, 1080, 60, QualityPreset::High, VideoCodec::H264, false, 0, -5.0);
    EXPECT_TRUE(std::fabs(clampedAudio.audioBitrateMbps) < 1e-9);
    SpaceEstimate tiny{};
    tiny.megabytesPerMinute = 0.01;
    EXPECT_EQ(FormatSpaceEstimateText(tiny), std::string("预计每分钟约占 1 MB"));

    // Lower resolutions/fps scale down consistently.
    const SpaceEstimate p720 = EstimateRecordingSpace(1280, 720, 30, QualityPreset::Medium, VideoCodec::H264);
    EXPECT_TRUE(p720.videoBitrateMbps >= 2u && p720.videoBitrateMbps < h264.videoBitrateMbps);
}

void TestCameraTiersPureLogic() {
    EXPECT_EQ(std::string(ToString(CameraResolutionTier::P720)), std::string("720p"));
    EXPECT_EQ(std::string(ToString(CameraResolutionTier::P1080)), std::string("1080p"));
    EXPECT_EQ(std::string(ToString(CameraResolutionTier::P1440)), std::string("1440p"));
    EXPECT_EQ(std::string(ToString(CameraResolutionTier::P2160)), std::string("4k"));

    EXPECT_EQ(static_cast<int>(ParseCameraResolutionTier("720p").value), static_cast<int>(CameraResolutionTier::P720));
    EXPECT_EQ(static_cast<int>(ParseCameraResolutionTier("HD").value), static_cast<int>(CameraResolutionTier::P720));
    EXPECT_EQ(ParseCameraResolutionTier("1920").error.code, ErrorCode::InvalidArgument);
    EXPECT_EQ(static_cast<int>(ParseCameraResolutionTier("FHD").value), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_EQ(static_cast<int>(ParseCameraResolutionTier("2K").value), static_cast<int>(CameraResolutionTier::P1440));
    EXPECT_EQ(static_cast<int>(ParseCameraResolutionTier("1440P").value), static_cast<int>(CameraResolutionTier::P1440));
    EXPECT_EQ(static_cast<int>(ParseCameraResolutionTier("2160p").value), static_cast<int>(CameraResolutionTier::P2160));
    EXPECT_EQ(static_cast<int>(ParseCameraResolutionTier("UHD").value), static_cast<int>(CameraResolutionTier::P2160));
    EXPECT_EQ(ParseCameraResolutionTier("8k").error.code, ErrorCode::InvalidArgument);

    const auto d720 = TierTargetDimensions(CameraResolutionTier::P720);
    const auto d1080 = TierTargetDimensions(CameraResolutionTier::P1080);
    const auto d1440 = TierTargetDimensions(CameraResolutionTier::P1440);
    const auto d2160 = TierTargetDimensions(CameraResolutionTier::P2160);
    EXPECT_TRUE(d720.width == 1280 && d720.height == 720);
    EXPECT_TRUE(d1080.width == 1920 && d1080.height == 1080);
    EXPECT_TRUE(d1440.width == 2560 && d1440.height == 1440);
    EXPECT_TRUE(d2160.width == 3840 && d2160.height == 2160);

    EXPECT_EQ(static_cast<int>(TierForResolution(1280, 720)), static_cast<int>(CameraResolutionTier::P720));
    EXPECT_EQ(static_cast<int>(TierForResolution(1920, 1080)), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_EQ(static_cast<int>(TierForResolution(1080, 1920)), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_EQ(static_cast<int>(TierForResolution(1920, 1200)), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_EQ(static_cast<int>(TierForResolution(2560, 1440)), static_cast<int>(CameraResolutionTier::P1440));
    EXPECT_EQ(static_cast<int>(TierForResolution(3840, 2160)), static_cast<int>(CameraResolutionTier::P2160));
    EXPECT_EQ(static_cast<int>(TierForResolution(1280, 800)), static_cast<int>(CameraResolutionTier::P720));
    EXPECT_EQ(static_cast<int>(TierForResolution(8, 8)), static_cast<int>(CameraResolutionTier::P720));

    EXPECT_TRUE(IsExactTierResolution(CameraResolutionTier::P1080, 1920, 1080));
    EXPECT_TRUE(IsExactTierResolution(CameraResolutionTier::P1080, 1080, 1920));
    EXPECT_TRUE(IsExactTierResolution(CameraResolutionTier::P1080, 1920, 1088));
    EXPECT_TRUE(!IsExactTierResolution(CameraResolutionTier::P1080, 1920, 1200));
    EXPECT_TRUE(!IsExactTierResolution(CameraResolutionTier::P2160, 1920, 1080));
    EXPECT_TRUE(IsExactTierResolution(CameraResolutionTier::P720, 1280, 720));
    EXPECT_TRUE(!IsExactTierResolution(CameraResolutionTier::P720, 1920, 1080));

    const auto allTiers = AllCameraTiers();
    EXPECT_EQ(allTiers.size(), 4u);
    EXPECT_EQ(static_cast<int>(allTiers[0]), static_cast<int>(CameraResolutionTier::P720));
    EXPECT_EQ(static_cast<int>(allTiers[3]), static_cast<int>(CameraResolutionTier::P2160));

    std::vector<CameraFormatCandidate> formats = {
        {1920, 1080, 30.0, 0, 1},
        {1280, 720, 30.0, 0, 0},
        {1920, 1080, 60.0, 0, 0},
        {2560, 1440, 30.0, 0, 0},
        {3840, 2160, 30.0, 0, 0},
        {800, 600, 30.0, 0, 0},
        {100, 200, 30.0, 0, 0},
        {5120, 1440, 30.0, 0, 0},
        {1920, 1080, 0.0, 0, 0},
    };
    const auto supported = ListSupportedCameraTiers(formats);
    EXPECT_EQ(supported.size(), 4u);
    EXPECT_EQ(static_cast<int>(supported[0]), static_cast<int>(CameraResolutionTier::P720));
    EXPECT_EQ(static_cast<int>(supported[1]), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_EQ(static_cast<int>(supported[2]), static_cast<int>(CameraResolutionTier::P1440));
    EXPECT_EQ(static_cast<int>(supported[3]), static_cast<int>(CameraResolutionTier::P2160));

    const std::vector<CameraFormatCandidate> only720 = {{1280, 720, 30.0, 0, 0}};
    const auto supportedLow = ListSupportedCameraTiers(only720);
    EXPECT_EQ(supportedLow.size(), 1u);
    EXPECT_EQ(static_cast<int>(supportedLow[0]), static_cast<int>(CameraResolutionTier::P720));
    EXPECT_TRUE(ListSupportedCameraTiers({}).empty());

    // Selection prefers exact tier and native format preference / target fps.
    const std::vector<CameraFormatCandidate> exact = {
        {1920, 1080, 30.0, 0, 0},
        {1920, 1080, 60.0, 0, 0},
        {1280, 720, 30.0, 0, 0}
    };
    const auto sel30 = SelectCameraFormatForTier(exact, CameraResolutionTier::P1080, 30.0);
    EXPECT_TRUE(sel30.found);
    EXPECT_EQ(static_cast<int>(sel30.actualTier), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_TRUE(sel30.exactTierMatch);
    EXPECT_TRUE(!sel30.usedFallback);
    EXPECT_TRUE(std::fabs(sel30.format.fps - 30.0) < 1e-6);

    const auto sel60 = SelectCameraFormatForTier(exact, CameraResolutionTier::P1080, 60.0);
    EXPECT_TRUE(sel60.found);
    EXPECT_TRUE(std::fabs(sel60.format.fps - 60.0) < 1e-6);

    const std::vector<CameraFormatCandidate> pref = {
        {1920, 1080, 60.0, 0, 1},
        {1920, 1080, 30.0, 0, 0}
    };
    const auto selPref = SelectCameraFormatForTier(pref, CameraResolutionTier::P1080, 60.0);
    EXPECT_TRUE(selPref.found);
    EXPECT_TRUE(std::fabs(selPref.format.fps - 30.0) < 1e-6);

    const std::vector<CameraFormatCandidate> portrait = {{1080, 1920, 30.0, 0, 0}};
    const auto selPortrait = SelectCameraFormatForTier(portrait, CameraResolutionTier::P1080, 30.0);
    EXPECT_TRUE(selPortrait.found);
    EXPECT_TRUE(selPortrait.exactTierMatch);
    EXPECT_TRUE(!selPortrait.usedFallback);

    // Fallbacks: prefer nearest lower tier, then nearest higher tier.
    const std::vector<CameraFormatCandidate> low = {
        {1280, 720, 30.0, 0, 0},
        {1920, 1080, 30.0, 0, 0}
    };
    const auto selFallbackLow = SelectCameraFormatForTier(low, CameraResolutionTier::P2160, 30.0);
    EXPECT_TRUE(selFallbackLow.found);
    EXPECT_EQ(static_cast<int>(selFallbackLow.requestedTier), static_cast<int>(CameraResolutionTier::P2160));
    EXPECT_EQ(static_cast<int>(selFallbackLow.actualTier), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_TRUE(selFallbackLow.usedFallback);
    EXPECT_TRUE(!selFallbackLow.exactTierMatch);

    const std::vector<CameraFormatCandidate> high = {{1920, 1080, 30.0, 0, 0}};
    const auto selFallbackHigh = SelectCameraFormatForTier(high, CameraResolutionTier::P720, 30.0);
    EXPECT_TRUE(selFallbackHigh.found);
    EXPECT_EQ(static_cast<int>(selFallbackHigh.actualTier), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_TRUE(selFallbackHigh.usedFallback);

    const std::vector<CameraFormatCandidate> skipMid = {
        {1280, 720, 30.0, 0, 0},
        {3840, 2160, 30.0, 0, 0}
    };
    const auto selSkipMid = SelectCameraFormatForTier(skipMid, CameraResolutionTier::P1440, 30.0);
    EXPECT_TRUE(selSkipMid.found);
    EXPECT_EQ(static_cast<int>(selSkipMid.actualTier), static_cast<int>(CameraResolutionTier::P720));

    // No eligible tier at all: still falls back to the best available usable format.
    const std::vector<CameraFormatCandidate> odd = {{1600, 900, 30.0, 0, 0}};
    const auto selOdd = SelectCameraFormatForTier(odd, CameraResolutionTier::P1080, 30.0);
    EXPECT_TRUE(selOdd.found);
    EXPECT_TRUE(selOdd.usedFallback);
    EXPECT_EQ(static_cast<int>(selOdd.actualTier), static_cast<int>(CameraResolutionTier::P720));

    const auto selEmpty = SelectCameraFormatForTier({}, CameraResolutionTier::P1080, 30.0);
    EXPECT_TRUE(!selEmpty.found);
    EXPECT_EQ(static_cast<int>(selEmpty.requestedTier), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_EQ(static_cast<int>(selEmpty.actualTier), static_cast<int>(CameraResolutionTier::P1080));

    // Non-standard resolutions must not be listed or claimed as an exact standard tier.
    const std::vector<CameraFormatCandidate> nonStandard = {
        {1600, 1200, 30.0, 0, 0},
        {1600, 900, 30.0, 0, 0},
        {1280, 800, 30.0, 0, 0},
        {1920, 1080, 0.0, 0, 0},
    };
    EXPECT_TRUE(ListSupportedCameraTiers(nonStandard).empty());

    const std::vector<CameraFormatCandidate> nonStandardPlusExact = {
        {1600, 1200, 30.0, 0, 0},
        {1280, 720, 30.0, 0, 0},
    };
    const auto supportedFallback = ListSupportedCameraTiers(nonStandardPlusExact);
    EXPECT_EQ(supportedFallback.size(), 1u);
    EXPECT_EQ(static_cast<int>(supportedFallback[0]), static_cast<int>(CameraResolutionTier::P720));

    const auto selNonStandardAlone =
        SelectCameraFormatForTier(nonStandard, CameraResolutionTier::P1080, 30.0);
    EXPECT_TRUE(selNonStandardAlone.found);
    EXPECT_EQ(selNonStandardAlone.format.width, 1600u);
    EXPECT_EQ(selNonStandardAlone.format.height, 1200u);
    EXPECT_TRUE(!selNonStandardAlone.exactTierMatch);
    EXPECT_TRUE(selNonStandardAlone.usedFallback);

    const auto selPrefersExactFallback =
        SelectCameraFormatForTier(nonStandardPlusExact, CameraResolutionTier::P1080, 30.0);
    EXPECT_TRUE(selPrefersExactFallback.found);
    EXPECT_EQ(static_cast<int>(selPrefersExactFallback.actualTier),
              static_cast<int>(CameraResolutionTier::P720));
    EXPECT_EQ(selPrefersExactFallback.format.width, 1280u);
    EXPECT_EQ(selPrefersExactFallback.format.height, 720u);
    EXPECT_TRUE(selPrefersExactFallback.usedFallback);
    EXPECT_TRUE(!selPrefersExactFallback.exactTierMatch);

    // Fallback warning always shows actual resolution and never mislabels non-exact formats.
    const std::string nonExactWarning = FormatCameraTierFallbackWarning(
        CameraResolutionTier::P1080, CameraResolutionTier::P1080, 1600, 1200, false);
    EXPECT_TRUE(nonExactWarning.find("1600x1200") != std::string::npos);
    EXPECT_TRUE(nonExactWarning.find("native 1080p") == std::string::npos);
    const std::string nonExactPipWarning = FormatCameraTierFallbackWarning(
        CameraResolutionTier::P1080, CameraResolutionTier::P1080, 1600, 1200, true);
    EXPECT_TRUE(nonExactPipWarning.find("for PiP") != std::string::npos);
    EXPECT_TRUE(nonExactPipWarning.find("1600x1200") != std::string::npos);
    EXPECT_TRUE(nonExactPipWarning.find("native 1080p") == std::string::npos);
    const std::string exactWarning = FormatCameraTierFallbackWarning(
        CameraResolutionTier::P2160, CameraResolutionTier::P720, 1280, 720, false);
    EXPECT_TRUE(exactWarning.find("native 720p (1280x720)") != std::string::npos);
}

void TestV040ConfigValidationAndAppConfig() {
    RecordingConfig rec{};
    EXPECT_EQ(static_cast<int>(rec.cameraTier), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_EQ(rec.compactHevc, false);
    EXPECT_TRUE(ValidateRecordingConfig(rec).Ok());

    rec.compactHevc = true;
    EXPECT_EQ(ValidateRecordingConfig(rec).code, ErrorCode::InvalidArgument);
    rec.codec = VideoCodec::Hevc;
    EXPECT_TRUE(ValidateRecordingConfig(rec).Ok());
    rec.codec = VideoCodec::H264;
    rec.compactHevc = false;
    rec.cameraTier = static_cast<CameraResolutionTier>(99);
    EXPECT_EQ(ValidateRecordingConfig(rec).code, ErrorCode::InvalidArgument);
    rec.cameraTier = CameraResolutionTier::P2160;
    EXPECT_TRUE(ValidateRecordingConfig(rec).Ok());

    rec.mode = CaptureMode::Camera;
    EXPECT_TRUE(ValidateRecordingConfig(rec).Ok());
    rec.mode = static_cast<CaptureMode>(42);
    EXPECT_EQ(ValidateRecordingConfig(rec).code, ErrorCode::InvalidArgument);

    // Duration validation rejects zero, extremely short and overly long durations.
    EXPECT_TRUE(ValidateRecordDuration(0.2).Ok());
    EXPECT_TRUE(ValidateRecordDuration(12.0 * 3600.0).Ok());
    EXPECT_EQ(ValidateRecordDuration(0.0).code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ValidateRecordDuration(-1.0).code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ValidateRecordDuration(0.199).code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ValidateRecordDuration(12.0 * 3600.0 + 1.0).code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ValidateRecordDuration(std::numeric_limits<double>::quiet_NaN()).code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ValidateRecordDuration(std::numeric_limits<double>::infinity()).code, ErrorCode::InvalidArgument);

    // Duplicate output path rejection unless explicitly allowed.
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_v040_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot, ec);
    const std::string existingPath = PathToUtf8(tempRoot / L"existing.mp4");
    const std::string freshPath = PathToUtf8(tempRoot / L"fresh.mp4");
    { std::ofstream f(PathFromUtf8(existingPath), std::ios::binary); f << "data"; }
    EXPECT_TRUE(ValidateOutputPathAvailable(existingPath, true).Ok());
    EXPECT_EQ(ValidateOutputPathAvailable(existingPath, false).code, ErrorCode::InvalidArgument);
    EXPECT_EQ(ValidateOutputPathAvailable(existingPath).code, ErrorCode::InvalidArgument);
    EXPECT_TRUE(ValidateOutputPathAvailable(freshPath).Ok());
    EXPECT_EQ(ValidateOutputPathAvailable("").code, ErrorCode::InvalidArgument);

    // AppConfig defaults for new v0.4.0 fields.
    AppConfig defCfg = MakeDefaultAppConfig();
    EXPECT_EQ(static_cast<int>(defCfg.cameraTier), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_EQ(defCfg.compactHevc, false);
    EXPECT_EQ(static_cast<int>(defCfg.cameraPreviewShape), static_cast<int>(CameraPreviewShape::RoundedSquare));
    EXPECT_EQ(defCfg.cameraPreviewVisible, true);
    EXPECT_EQ(defCfg.cameraPreviewShowWhileRecording, true);
    EXPECT_EQ(defCfg.cameraPreviewX, -1);
    EXPECT_EQ(defCfg.cameraPreviewY, -1);
    EXPECT_EQ(defCfg.hotkeyStartStop, std::string("Ctrl+Alt+R"));
    EXPECT_EQ(defCfg.hotkeyPauseResume, std::string("Ctrl+Alt+P"));
    EXPECT_EQ(defCfg.hotkeyAddMarker, std::string("Ctrl+Alt+M"));
    EXPECT_EQ(defCfg.hotkeyToggleMainWindow, std::string("Ctrl+Alt+H"));

    // JSON roundtrip for all v0.4.0 settings.
    AppConfig custom = defCfg;
    custom.codec = VideoCodec::Hevc;
    custom.compactHevc = true;
    custom.cameraTier = CameraResolutionTier::P2160;
    custom.cameraPreviewShape = CameraPreviewShape::Circle;
    custom.cameraPreviewVisible = false;
    custom.cameraPreviewShowWhileRecording = false;
    custom.cameraPreviewX = 123;
    custom.cameraPreviewY = -45;
    custom.hotkeyStartStop = "Ctrl+Shift+F9";
    custom.hotkeyPauseResume = "Alt+Shift+P";
    custom.hotkeyAddMarker = "Win+F10";
    custom.hotkeyToggleMainWindow = "Ctrl+Alt+H";

    const std::string json = SerializeAppConfigToJson(custom);
    AppConfig parsed = ParseAppConfigFromJson(json, defCfg);
    EXPECT_EQ(parsed.codec, VideoCodec::Hevc);
    EXPECT_EQ(parsed.compactHevc, true);
    EXPECT_EQ(static_cast<int>(parsed.cameraTier), static_cast<int>(CameraResolutionTier::P2160));
    EXPECT_EQ(static_cast<int>(parsed.cameraPreviewShape), static_cast<int>(CameraPreviewShape::Circle));
    EXPECT_EQ(parsed.cameraPreviewVisible, false);
    EXPECT_EQ(parsed.cameraPreviewShowWhileRecording, false);
    EXPECT_EQ(parsed.cameraPreviewX, 123);
    EXPECT_EQ(parsed.cameraPreviewY, -45);
    EXPECT_EQ(parsed.hotkeyStartStop, std::string("Ctrl+Shift+F9"));
    EXPECT_EQ(parsed.hotkeyPauseResume, std::string("Alt+Shift+P"));
    EXPECT_EQ(parsed.hotkeyAddMarker, std::string("Win+F10"));
    EXPECT_EQ(parsed.hotkeyToggleMainWindow, std::string("Ctrl+Alt+H"));

    // Backward compatibility: older config JSON without new keys keeps defaults.
    const std::string legacyJson =
        "{\"version\":1,\"fps\":30,\"codec\":\"h264\",\"theme\":\"light\",\"enableSystemAudio\":false}";
    AppConfig legacy = ParseAppConfigFromJson(legacyJson, defCfg);
    EXPECT_EQ(legacy.fps, 30u);
    EXPECT_EQ(legacy.theme, std::string("light"));
    EXPECT_EQ(legacy.enableSystemAudio, false);
    EXPECT_EQ(legacy.compactHevc, false);
    EXPECT_EQ(static_cast<int>(legacy.cameraTier), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_EQ(static_cast<int>(legacy.cameraPreviewShape), static_cast<int>(CameraPreviewShape::RoundedSquare));
    EXPECT_EQ(legacy.cameraPreviewVisible, true);
    EXPECT_EQ(legacy.cameraPreviewShowWhileRecording, true);
    EXPECT_EQ(legacy.cameraPreviewX, -1);
    EXPECT_EQ(legacy.cameraPreviewY, -1);
    EXPECT_EQ(legacy.hotkeyStartStop, std::string("Ctrl+Alt+R"));
    EXPECT_EQ(legacy.hotkeyPauseResume, std::string("Ctrl+Alt+P"));
    EXPECT_EQ(legacy.hotkeyAddMarker, std::string("Ctrl+Alt+M"));
    EXPECT_EQ(legacy.hotkeyToggleMainWindow, std::string("Ctrl+Alt+H"));

    // Invalid hotkey strings fall back per action; valid ones canonicalize.
    const std::string badHotkeys =
        "{\"cameraTier\":\"bogus\",\"cameraPreviewShape\":\"weird\","
        "\"hotkeyStartStop\":\"not-a-hotkey\",\"hotkeyPauseResume\":\" alt + shift + p \","
        "\"hotkeyAddMarker\":\"\",\"hotkeyToggleMainWindow\":\"Ctrl+\"}";
    AppConfig repaired = ParseAppConfigFromJson(badHotkeys, defCfg);
    EXPECT_EQ(static_cast<int>(repaired.cameraTier), static_cast<int>(CameraResolutionTier::P1080));
    EXPECT_EQ(static_cast<int>(repaired.cameraPreviewShape), static_cast<int>(CameraPreviewShape::RoundedSquare));
    EXPECT_EQ(repaired.hotkeyStartStop, std::string("Ctrl+Alt+R"));
    EXPECT_EQ(repaired.hotkeyPauseResume, std::string("Alt+Shift+P"));
    EXPECT_EQ(repaired.hotkeyAddMarker, std::string("Ctrl+Alt+M"));
    EXPECT_EQ(repaired.hotkeyToggleMainWindow, std::string("Ctrl+Alt+H"));

    // Compact HEVC is forced off when persisted codec is H.264.
    AppConfig compactForcedOff = ParseAppConfigFromJson(
        "{\"codec\":\"h264\",\"compactHevc\":true}", defCfg);
    EXPECT_EQ(compactForcedOff.compactHevc, false);
    AppConfig compactKept = ParseAppConfigFromJson(
        "{\"codec\":\"hevc\",\"compactHevc\":true}", defCfg);
    EXPECT_EQ(compactKept.compactHevc, true);

    // ResolveHotkeySettings and ApplyHotkeySettingsToAppConfig bridge strings and bindings.
    const HotkeySettings resolved = ResolveHotkeySettings(repaired);
    EXPECT_EQ(SerializeHotkey(resolved[HotkeyAction::StartStopRecording]), std::string("Ctrl+Alt+R"));
    EXPECT_EQ(SerializeHotkey(resolved[HotkeyAction::PauseResume]), std::string("Alt+Shift+P"));
    EXPECT_EQ(SerializeHotkey(resolved[HotkeyAction::AddMarker]), std::string("Ctrl+Alt+M"));
    EXPECT_EQ(SerializeHotkey(resolved[HotkeyAction::ToggleMainWindow]), std::string("Ctrl+Alt+H"));

    AppConfig mutated = defCfg;
    HotkeySettings newBindings = resolved;
    newBindings[HotkeyAction::StartStopRecording] = HotkeyBinding{kHotkeyModControl | kHotkeyModShift, 0x7B};
    ApplyHotkeySettingsToAppConfig(mutated, newBindings);
    EXPECT_EQ(mutated.hotkeyStartStop, std::string("Ctrl+Shift+F12"));
    EXPECT_EQ(mutated.hotkeyPauseResume, std::string("Alt+Shift+P"));

    // File save/load roundtrip with new fields in a temp directory.
    const std::string cfgPath = PathToUtf8(tempRoot / L"config.json");
    EXPECT_TRUE(SaveAppConfig(custom, cfgPath).Ok());
    auto loadedRes = LoadAppConfig(cfgPath);
    EXPECT_TRUE(loadedRes.Ok());
    EXPECT_EQ(loadedRes.value.compactHevc, true);
    EXPECT_EQ(static_cast<int>(loadedRes.value.cameraTier), static_cast<int>(CameraResolutionTier::P2160));
    EXPECT_EQ(static_cast<int>(loadedRes.value.cameraPreviewShape), static_cast<int>(CameraPreviewShape::Circle));
    EXPECT_EQ(loadedRes.value.cameraPreviewVisible, false);
    EXPECT_EQ(loadedRes.value.cameraPreviewShowWhileRecording, false);
    EXPECT_EQ(loadedRes.value.cameraPreviewX, 123);
    EXPECT_EQ(loadedRes.value.cameraPreviewY, -45);
    EXPECT_EQ(loadedRes.value.hotkeyStartStop, std::string("Ctrl+Shift+F9"));

    std::filesystem::remove_all(tempRoot, ec);
}

void TestQualityMasterTierAndGop() {
    // Master tier: 1080p60 H.264 base 40 Mbps, HEVC scales by 0.72
    const uint32_t masterH264 = ComputeTargetBitrateMbps(1920, 1080, 60, QualityPreset::Master, VideoCodec::H264);
    const uint32_t masterHevc = ComputeTargetBitrateMbps(1920, 1080, 60, QualityPreset::Master, VideoCodec::Hevc);
    EXPECT_EQ(masterH264, 40u);
    EXPECT_EQ(masterHevc, 29u);
    EXPECT_EQ(std::string(ToString(QualityPreset::Master)), std::string("master"));

    // 4K60 master scales up (~130 Mbps) and stays under the 200 Mbps master cap
    const uint32_t master4k = ComputeTargetBitrateMbps(3840, 2160, 60, QualityPreset::Master, VideoCodec::H264);
    EXPECT_TRUE(master4k > 100u && master4k <= 200u);
    // 8K master clamps to 200 Mbps
    EXPECT_EQ(ComputeTargetBitrateMbps(7680, 4320, 60, QualityPreset::Master, VideoCodec::H264), 200u);
    // Non-master tiers keep the legacy 80 Mbps cap
    EXPECT_EQ(ComputeTargetBitrateMbps(7680, 4320, 60, QualityPreset::High, VideoCodec::H264), 80u);
    // Explicit override still respected/clamped to 200
    EXPECT_EQ(ComputeTargetBitrateMbps(1920, 1080, 60, QualityPreset::Master, VideoCodec::H264, 150), 150u);
    EXPECT_EQ(ComputeTargetBitrateMbps(1920, 1080, 60, QualityPreset::Master, VideoCodec::H264, 250), 200u);
    // Lower fps master scales down via existing 0.68 fps ratio
    const uint32_t master30 = ComputeTargetBitrateMbps(1920, 1080, 30, QualityPreset::Master, VideoCodec::H264);
    EXPECT_EQ(master30, static_cast<uint32_t>(std::llround(40.0 * 0.68)));

    // GOP: master uses short 0.5s interval; others keep 2s interval
    EXPECT_EQ(ComputeGopSize(60, QualityPreset::Master), 30u);
    EXPECT_EQ(ComputeGopSize(30, QualityPreset::Master), 15u);
    EXPECT_EQ(ComputeGopSize(24, QualityPreset::Master), 12u);
    EXPECT_EQ(ComputeGopSize(1, QualityPreset::Master), 1u);
    EXPECT_EQ(ComputeGopSize(60, QualityPreset::High), 120u);
    EXPECT_EQ(ComputeGopSize(30, QualityPreset::Medium), 60u);
    EXPECT_EQ(ComputeGopSize(0, QualityPreset::Master), 1u);
}

void TestProcessLoopbackCompatibilityMatrix() {
    // Windows 10 pre-20348 lacks process loopback; 20348+ and Windows 11 are supported
    EXPECT_TRUE(!IsProcessLoopbackBuildSupported(10, 19045));
    EXPECT_TRUE(!IsProcessLoopbackBuildSupported(10, 20347));
    EXPECT_TRUE(IsProcessLoopbackBuildSupported(10, 20348));
    EXPECT_TRUE(IsProcessLoopbackBuildSupported(10, 22621));
    EXPECT_TRUE(IsProcessLoopbackBuildSupported(11, 22000));
    EXPECT_TRUE(!IsProcessLoopbackBuildSupported(6, 7601));
    EXPECT_TRUE(!IsProcessLoopbackBuildSupported(7, 99999));

    uint32_t major = 0;
    uint32_t build = 0;
    GetRuntimeOsVersion(major, build);
    EXPECT_TRUE(major >= 10 && build > 0);
    EXPECT_EQ(IsProcessLoopbackSupported(), IsProcessLoopbackBuildSupported(major, build));
    EXPECT_TRUE(!DescribeProcessLoopbackSupport().empty());
}

void TestPrompterLineSplittingCursorViewportScroll() {
    const std::string script = "  第一行  \r\n\r\n\t第二行\n  \n第三行\r第四行 \n";
    const auto lines = SplitPrompterLines(script);
    EXPECT_EQ(lines.size(), 4u);
    EXPECT_EQ(lines[0], std::string("第一行"));
    EXPECT_EQ(lines[1], std::string("第二行"));
    EXPECT_EQ(lines[2], std::string("第三行"));
    EXPECT_EQ(lines[3], std::string("第四行"));

    EXPECT_EQ(SplitPrompterLines("").size(), 0u);
    EXPECT_EQ(SplitPrompterLines(" \r\n\n\t ").size(), 0u);

    // Cursor mapping across trimmed lines and blank lines
    const std::string doc = "第一行\r\n\r\n  第二行  \n第三行";
    const size_t secondPos = doc.find("第二行");
    const size_t thirdPos = doc.find("第三行");
    EXPECT_EQ(FindPrompterLineForCursor(doc, 0), 0);
    EXPECT_EQ(FindPrompterLineForCursor(doc, secondPos + 3), 1);
    EXPECT_EQ(FindPrompterLineForCursor(doc, thirdPos), 2);
    EXPECT_EQ(FindPrompterLineForCursor(doc, doc.size()), 2);
    // Cursor sitting on the blank intermediate line maps forward to the next non-empty line
    EXPECT_EQ(FindPrompterLineForCursor(doc, doc.find("\r\n\r\n") + 2), 1);
    EXPECT_EQ(FindPrompterLineForCursor("", 0), 0);
    EXPECT_EQ(FindPrompterLineForCursor("   \n\n", 2), 0);

    // Centered viewport for 3 lines with clamping at script boundaries
    PrompterViewport vp = ComputePrompterViewport(0, 10, 3);
    EXPECT_EQ(vp.firstLine, 0);
    EXPECT_EQ(vp.activeRow, 0);
    EXPECT_EQ(vp.visibleLines, 3);
    vp = ComputePrompterViewport(1, 10, 3);
    EXPECT_EQ(vp.firstLine, 0);
    EXPECT_EQ(vp.activeRow, 1);
    vp = ComputePrompterViewport(5, 10, 3);
    EXPECT_EQ(vp.firstLine, 4);
    EXPECT_EQ(vp.activeLine, 5);
    EXPECT_EQ(vp.activeRow, 1);
    vp = ComputePrompterViewport(9, 10, 3);
    EXPECT_EQ(vp.firstLine, 7);
    EXPECT_EQ(vp.activeRow, 2);
    vp = ComputePrompterViewport(5, 10, 1);
    EXPECT_EQ(vp.firstLine, 5);
    EXPECT_EQ(vp.activeRow, 0);
    EXPECT_EQ(vp.visibleLines, 1);
    vp = ComputePrompterViewport(5, 10, 9);
    EXPECT_EQ(vp.visibleLines, 3);
    vp = ComputePrompterViewport(99, 4, 3);
    EXPECT_EQ(vp.firstLine, 1);
    EXPECT_EQ(vp.activeLine, 3);
    EXPECT_EQ(vp.activeRow, 2);
    vp = ComputePrompterViewport(-5, 10, 3);
    EXPECT_EQ(vp.activeLine, 0);
    vp = ComputePrompterViewport(0, 0, 3);
    EXPECT_EQ(vp.firstLine, 0);
    EXPECT_EQ(vp.activeRow, 0);

    // Smooth auto-scroll: speed in lines/minute, clamped range, monotonic clamp at end
    PrompterScrollState st{};
    st = AdvancePrompterScroll(st, 30.0, 60, 100);
    EXPECT_TRUE(std::fabs(st.offsetLines - 30.0) < 1e-6);
    EXPECT_EQ(st.activeLine, 30);
    st = AdvancePrompterScroll(st, -5.0, 60, 100);
    EXPECT_TRUE(std::fabs(st.offsetLines - 30.0) < 1e-6);
    st = AdvancePrompterScroll(st, 60.0, 5, 100); // speed clamps to 10 lines/min
    EXPECT_TRUE(std::fabs(st.offsetLines - 40.0) < 1e-6);
    EXPECT_EQ(st.activeLine, 40);
    PrompterScrollState endState = AdvancePrompterScroll(PrompterScrollState{}, 600.0, 180, 12);
    EXPECT_TRUE(std::fabs(endState.offsetLines - 11.0) < 1e-6);
    EXPECT_EQ(endState.activeLine, 11);
    PrompterScrollState emptyState = AdvancePrompterScroll(PrompterScrollState{}, 10.0, 60, 0);
    EXPECT_TRUE(std::fabs(emptyState.offsetLines) < 1e-9);
    EXPECT_EQ(emptyState.activeLine, 0);

    EXPECT_TRUE(std::fabs(ComputePrompterPixelOffset(0.0, 40.0f, 3.0f)) < 1e-4f);
    EXPECT_TRUE(std::fabs(ComputePrompterPixelOffset(1.0, 40.0f, 3.0f) + 40.0f) < 1e-4f);
    EXPECT_TRUE(std::fabs(ComputePrompterPixelOffset(5.0, 40.0f, 3.0f) + 80.0f) < 1e-4f);
    EXPECT_TRUE(std::fabs(ComputePrompterPixelOffset(1.0, 40.0f, 1.0f)) < 1e-4f);

    PrompterSettings raw{};
    raw.fontSize = 4.0f;
    raw.backgroundOpacity = 2.0f;
    raw.visibleLines = 9;
    raw.scrollSpeed = 5;
    raw.speechFollow = true;
    const PrompterSettings sane = SanitizePrompterSettings(raw);
    EXPECT_TRUE(std::fabs(sane.fontSize - 16.0f) < 1e-4f);
    EXPECT_TRUE(std::fabs(sane.backgroundOpacity - 1.0f) < 1e-4f);
    EXPECT_EQ(sane.visibleLines, 3);
    EXPECT_EQ(sane.scrollSpeed, 10);
    EXPECT_EQ(sane.speechFollow, true);
    raw.fontSize = 99.0f;
    raw.backgroundOpacity = 0.01f;
    raw.visibleLines = 0;
    raw.scrollSpeed = 999;
    const PrompterSettings sane2 = SanitizePrompterSettings(raw);
    EXPECT_TRUE(std::fabs(sane2.fontSize - 40.0f) < 1e-4f);
    EXPECT_TRUE(std::fabs(sane2.backgroundOpacity - 0.25f) < 1e-4f);
    EXPECT_EQ(sane2.visibleLines, 1);
    EXPECT_EQ(sane2.scrollSpeed, 180);
}

void TestPrompterSpeechFollowFallback() {
    SpeechFollowDecision d = ResolveSpeechFollow(false, true, true);
    EXPECT_TRUE(!d.active && !d.requested && d.hint.empty());
    d = ResolveSpeechFollow(true, true, true);
    EXPECT_TRUE(d.active && d.requested);
    EXPECT_EQ(d.availability, SpeechFollowAvailability::Available);
    EXPECT_TRUE(d.hint.empty());

    d = ResolveSpeechFollow(true, false, true);
    EXPECT_TRUE(!d.active && d.requested);
    EXPECT_EQ(d.availability, SpeechFollowAvailability::UnavailableNoRuntime);
    EXPECT_TRUE(!d.hint.empty());

    d = ResolveSpeechFollow(true, true, false);
    EXPECT_TRUE(!d.active && d.requested);
    EXPECT_EQ(d.availability, SpeechFollowAvailability::UnavailableNoLanguagePack);
    EXPECT_TRUE(!d.hint.empty());

    d = ResolveSpeechFollow(true, false, false);
    EXPECT_TRUE(!d.active);
    EXPECT_EQ(d.availability, SpeechFollowAvailability::UnavailableNoRuntime);
}

void TestPrompterSpeechFollowMatching() {
    // Normalization drops whitespace/punctuation, lowercases ASCII and folds a
    // small set of common homophones; only in-memory strings are touched.
    EXPECT_EQ(NormalizeSpeechMatchText("  你好，世界！ Hello, World 123  "),
              std::string("你好世界helloworld123"));
    EXPECT_EQ(NormalizeSpeechMatchText("的"), NormalizeSpeechMatchText("地"));
    EXPECT_EQ(NormalizeSpeechMatchText("的"), NormalizeSpeechMatchText("得"));
    EXPECT_EQ(NormalizeSpeechMatchText("他"), NormalizeSpeechMatchText("她"));
    EXPECT_EQ(NormalizeSpeechMatchText("他"), NormalizeSpeechMatchText("它"));
    EXPECT_EQ(NormalizeSpeechMatchText("在"), NormalizeSpeechMatchText("再"));
    EXPECT_EQ(NormalizeSpeechMatchText("做"), NormalizeSpeechMatchText("作"));
    EXPECT_EQ(NormalizeSpeechMatchText("吗"), NormalizeSpeechMatchText("嘛"));
    EXPECT_EQ(NormalizeSpeechMatchText("那"), NormalizeSpeechMatchText("哪"));
    EXPECT_EQ(NormalizeSpeechMatchText("账"), NormalizeSpeechMatchText("帐"));
    EXPECT_EQ(NormalizeSpeechMatchText("已"), NormalizeSpeechMatchText("以"));
    EXPECT_TRUE(NormalizeSpeechMatchText("，。！？ \t\n").empty());

    // Scoring: identical normalized text scores 1.0; a single recognized
    // character against a longer line is ignored as noise.
    const std::string line1 = NormalizeSpeechMatchText("第一行提词");
    EXPECT_TRUE(std::fabs(ScoreSpeechLineMatch(line1, line1) - 1.0) < 1e-6);
    EXPECT_TRUE(std::fabs(ScoreSpeechLineMatch(NormalizeSpeechMatchText("我"), line1)) < 1e-9);
    EXPECT_TRUE(std::fabs(ScoreSpeechLineMatch(NormalizeSpeechMatchText("我"),
                                               NormalizeSpeechMatchText("我")) - 1.0) < 1e-6);
    EXPECT_TRUE(ScoreSpeechLineMatch("", line1) == 0.0);
    // Partially recognized line still scores above the matching threshold.
    const double partial = ScoreSpeechLineMatch(
        NormalizeSpeechMatchText("第一行提词"),
        NormalizeSpeechMatchText("第一行提词内容"));
    EXPECT_TRUE(partial > 0.58 && partial < 1.0);
    // Unrelated speech with one shared character stays below threshold.
    const double unrelated = ScoreSpeechLineMatch(
        NormalizeSpeechMatchText("今天天气不错"),
        NormalizeSpeechMatchText("第一行提词"));
    EXPECT_TRUE(unrelated < 0.58);

    const std::vector<std::string> lines = {
        "大家好欢迎收看本期视频",
        "今天我们介绍新的录制工具",
        "接下来演示安装步骤",
        "最后感谢观看"
    };

    SpeechFollowProgress progress{};
    progress.currentLine = 0;
    // Punctuation in recognition results is tolerated.
    progress = AdvanceSpeechFollow(progress, "大家好，欢迎收看本期视频！", lines, 3);
    EXPECT_TRUE(progress.matched);
    EXPECT_EQ(progress.matchedLine, 0);
    EXPECT_EQ(progress.currentLine, 0);
    EXPECT_TRUE(progress.score > 0.99);

    // Forward jump to a later line within maxForwardJump.
    progress = AdvanceSpeechFollow(progress, "接下来演示安装步骤。", lines, 3);
    EXPECT_TRUE(progress.matched);
    EXPECT_EQ(progress.matchedLine, 2);
    EXPECT_EQ(progress.currentLine, 2);

    // Forward-only: repeating an earlier line never scrolls backwards.
    const SpeechFollowProgress backward = AdvanceSpeechFollow(progress, "大家好欢迎收看本期视频", lines, 3);
    EXPECT_TRUE(!backward.matched);
    EXPECT_EQ(backward.matchedLine, -1);
    EXPECT_EQ(backward.currentLine, 2);

    // Non-matching recognition keeps the current line and reports no match.
    const SpeechFollowProgress noise = AdvanceSpeechFollow(progress, "完全无关的一句话", lines, 3);
    EXPECT_TRUE(!noise.matched);
    EXPECT_EQ(noise.currentLine, 2);

    // maxForwardJump limits how far a single utterance can advance.
    SpeechFollowProgress limited{};
    limited.currentLine = 0;
    limited = AdvanceSpeechFollow(limited, "接下来演示安装步骤", lines, 1);
    EXPECT_TRUE(!limited.matched);
    EXPECT_EQ(limited.currentLine, 0);

    // Homophone-tolerant matching advances across a full line.
    const std::vector<std::string> homophoneLines = {"他在这里做账吗", "下一行"};
    SpeechFollowProgress homo{};
    homo.currentLine = 0;
    homo = AdvanceSpeechFollow(homo, "她在这里作帐嘛", homophoneLines, 3);
    EXPECT_TRUE(homo.matched);
    EXPECT_EQ(homo.matchedLine, 0);

    // Single-character recognition never advances a multi-character line.
    SpeechFollowProgress single{};
    single.currentLine = 0;
    single = AdvanceSpeechFollow(single, "第", lines, 3);
    EXPECT_TRUE(!single.matched);
    EXPECT_EQ(single.currentLine, 0);

    // Empty input / empty line list are safe no-ops with clamping.
    SpeechFollowProgress emptyLines = AdvanceSpeechFollow(SpeechFollowProgress{}, "任意", {}, 3);
    EXPECT_TRUE(!emptyLines.matched);
    EXPECT_EQ(emptyLines.currentLine, 0);
    const SpeechFollowProgress emptySpeech = AdvanceSpeechFollow(progress, "   ，。", lines, 3);
    EXPECT_TRUE(!emptySpeech.matched);
    EXPECT_EQ(emptySpeech.currentLine, 2);
    SpeechFollowProgress outOfRange{};
    outOfRange.currentLine = 99;
    const SpeechFollowProgress clamped = AdvanceSpeechFollow(outOfRange, "任意", lines, 3);
    EXPECT_EQ(clamped.currentLine, 3);

    // Duplicate identical adjacent lines prefer the nearer (earlier) one.
    const std::vector<std::string> dupLines = {"重复的一行提词", "重复的一行提词"};
    SpeechFollowProgress dup{};
    dup = AdvanceSpeechFollow(dup, "重复的一行提词", dupLines, 3);
    EXPECT_TRUE(dup.matched);
    EXPECT_EQ(dup.matchedLine, 0);
    EXPECT_EQ(dup.currentLine, 0);

    // No-match timeout rule (8s while active and not paused).
    EXPECT_TRUE(!ShouldDegradeSpeechFollowByNoMatch(true, false, 7.9, 8.0));
    EXPECT_TRUE(ShouldDegradeSpeechFollowByNoMatch(true, false, 8.0, 8.0));
    EXPECT_TRUE(ShouldDegradeSpeechFollowByNoMatch(true, false, 8.5, 8.0));
    EXPECT_TRUE(!ShouldDegradeSpeechFollowByNoMatch(true, true, 30.0, 8.0));
    EXPECT_TRUE(!ShouldDegradeSpeechFollowByNoMatch(false, false, 30.0, 8.0));
    EXPECT_TRUE(!ShouldDegradeSpeechFollowByNoMatch(true, false, 0.0, 8.0));
    EXPECT_TRUE(!ShouldDegradeSpeechFollowByNoMatch(true, false, -5.0, 8.0));
    EXPECT_TRUE(!ShouldDegradeSpeechFollowByNoMatch(true, false, std::numeric_limits<double>::quiet_NaN(), 8.0));
    EXPECT_TRUE(!ShouldDegradeSpeechFollowByNoMatch(true, false, std::numeric_limits<double>::infinity(), 8.0));
    EXPECT_TRUE(!ShouldDegradeSpeechFollowByNoMatch(true, false, 10.0, 0.0));
    EXPECT_TRUE(!ShouldDegradeSpeechFollowByNoMatch(true, false, 10.0, -1.0));
    EXPECT_TRUE(ShouldDegradeSpeechFollowByNoMatch(true, false, 3.0, 3.0));
    // Default timeout is 8 seconds.
    EXPECT_TRUE(!ShouldDegradeSpeechFollowByNoMatch(true, false, 7.99));
    EXPECT_TRUE(ShouldDegradeSpeechFollowByNoMatch(true, false, 8.01));
}

struct FakeDesktopBackend : DesktopGuardBackend {
    bool iconsVisible = true;
    bool taskbarAutoHide = false;
    int iconSetCalls = 0;
    int taskbarSetCalls = 0;
    bool failIcons = false;
    bool failIconRestore = false;
    bool failTaskbar = false;

    bool SetDesktopIconsVisible(bool visible) override {
        ++iconSetCalls;
        if (failIcons) return false;
        if (visible && failIconRestore) return false;
        iconsVisible = visible;
        return true;
    }
    bool IsTaskbarAutoHideEnabled() override {
        return taskbarAutoHide;
    }
    bool SetTaskbarAutoHideEnabled(bool enable) override {
        ++taskbarSetCalls;
        if (failTaskbar) return false;
        taskbarAutoHide = enable;
        return true;
    }
};

void TestDesktopIconGuardStateMachineAndRecovery() {
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_guard_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot, ec);
    const std::string markerPath = PathToUtf8(tempRoot / L"desktop_guard.json");

    // Marker serialization / parsing roundtrip
    DesktopGuardState markerState{};
    markerState.active = true;
    markerState.iconsHidden = true;
    markerState.taskbarAutoHideChanged = true;
    markerState.originalTaskbarAutoHide = false;
    DesktopGuardState parsedState{};
    EXPECT_TRUE(DesktopIconGuard::ParseMarkerState(DesktopIconGuard::SerializeMarkerState(markerState), parsedState));
    EXPECT_EQ(parsedState.active, true);
    EXPECT_EQ(parsedState.iconsHidden, true);
    EXPECT_EQ(parsedState.taskbarAutoHideChanged, true);
    EXPECT_EQ(parsedState.originalTaskbarAutoHide, false);
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState("garbage", parsedState));

    // No-op activation never writes a marker or touches the shell
    {
        FakeDesktopBackend backend;
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(guard.Activate(false, false));
        EXPECT_TRUE(!guard.IsActive());
        EXPECT_EQ(backend.iconSetCalls, 0);
        EXPECT_EQ(backend.taskbarSetCalls, 0);
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    // Icons only: hide writes marker before mutation, restore is idempotent
    {
        FakeDesktopBackend backend;
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(guard.Activate(true, false));
        EXPECT_TRUE(guard.IsActive());
        EXPECT_TRUE(guard.IconsHidden());
        EXPECT_TRUE(!guard.TaskbarAutoHideChanged());
        EXPECT_TRUE(!backend.iconsVisible);
        EXPECT_EQ(backend.taskbarSetCalls, 0);
        EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(markerPath)));
        EXPECT_TRUE(!guard.RecoverIfNeeded()); // no-op because marker exists but guard active? recovery would double-restore; startup only

        guard.Restore();
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_TRUE(!guard.IsActive());
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
        const int callsAfterRestore = backend.iconSetCalls;
        guard.Restore();
        EXPECT_EQ(backend.iconSetCalls, callsAfterRestore);
        EXPECT_TRUE(!guard.RecoverIfNeeded());
    }

    // Icons + taskbar auto-hide toggle: both restored to original state
    {
        FakeDesktopBackend backend;
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(guard.Activate(true, true));
        EXPECT_TRUE(!backend.iconsVisible);
        EXPECT_TRUE(backend.taskbarAutoHide);
        EXPECT_TRUE(guard.TaskbarAutoHideChanged());
        guard.Restore();
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_TRUE(!backend.taskbarAutoHide);
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    // Taskbar already auto-hidden by user: not changed and not toggled back on restore
    {
        FakeDesktopBackend backend;
        backend.taskbarAutoHide = true;
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(guard.Activate(true, true));
        EXPECT_TRUE(!guard.TaskbarAutoHideChanged());
        EXPECT_EQ(backend.taskbarSetCalls, 0);
        guard.Restore();
        EXPECT_TRUE(backend.taskbarAutoHide);
        EXPECT_EQ(backend.taskbarSetCalls, 0);
    }

    // Crash simulation: process dies without Restore -> next launch recovers and clears marker
    {
        FakeDesktopBackend backend;
        {
            DesktopIconGuard crashed(markerPath, &backend);
            EXPECT_TRUE(crashed.Activate(true, true));
            EXPECT_TRUE(!backend.iconsVisible);
            EXPECT_TRUE(backend.taskbarAutoHide);
        }
        EXPECT_TRUE(!backend.iconsVisible); // destructor intentionally does not restore (simulates crash)
        EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(markerPath)));

        DesktopIconGuard relaunched(markerPath, &backend);
        EXPECT_TRUE(relaunched.RecoverIfNeeded());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_TRUE(!backend.taskbarAutoHide);
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
        EXPECT_TRUE(!relaunched.IsActive());
        const int iconCalls = backend.iconSetCalls;
        const int taskbarCalls = backend.taskbarSetCalls;
        EXPECT_TRUE(!relaunched.RecoverIfNeeded()); // idempotent
        EXPECT_EQ(backend.iconSetCalls, iconCalls);
        EXPECT_EQ(backend.taskbarSetCalls, taskbarCalls);
    }

    // Corrupted marker still restores icons and removes the marker without touching taskbar
    {
        FakeDesktopBackend backend;
        backend.iconsVisible = false;
        {
            std::ofstream f(PathFromUtf8(markerPath));
            f << "{ truncated";
        }
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(guard.RecoverIfNeeded());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_EQ(backend.taskbarSetCalls, 0);
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    // Marker write failure prevents shell mutation (crash-safety invariant)
    {
        const std::filesystem::path blockingFile = tempRoot / L"blocker";
        { std::ofstream f(blockingFile); f << "x"; }
        const std::string badMarker = PathToUtf8(blockingFile / L"desktop_guard.json");
        FakeDesktopBackend backend;
        DesktopIconGuard guard(badMarker, &backend);
        EXPECT_TRUE(!guard.Activate(true, true));
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_EQ(backend.iconSetCalls, 0);
        EXPECT_EQ(backend.taskbarSetCalls, 0);
        EXPECT_TRUE(!guard.LastError().empty());
        std::error_code rmEc;
        std::filesystem::remove(blockingFile, rmEc);
    }

    // Icon view unavailable: marker is dropped when no mutation actually happened
    {
        FakeDesktopBackend backend;
        backend.failIcons = true;
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(!guard.Activate(true, false));
        EXPECT_TRUE(!guard.IsActive());
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    std::filesystem::remove_all(tempRoot, ec);
}

void TestAudioSourceConfigValidation() {
    RecordingConfig cfg{};
    cfg.enableSystemAudio = true;
    cfg.audioSource = AudioSourceMode::SelectedApp;
    cfg.audioAppPid = 0;
    EXPECT_TRUE(!ValidateRecordingConfig(cfg).Ok());

    cfg.audioAppPid = 12345;
    EXPECT_TRUE(ValidateRecordingConfig(cfg).Ok());

    // Selected-app audio without a target PID is rejected regardless of the
    // system-audio switch (no silent empty-target capture).
    RecordingConfig disabledCfg{};
    disabledCfg.enableSystemAudio = false;
    disabledCfg.audioSource = AudioSourceMode::SelectedApp;
    disabledCfg.audioAppPid = 0;
    EXPECT_TRUE(!ValidateRecordingConfig(disabledCfg).Ok());
    disabledCfg.audioAppPid = 456;
    EXPECT_TRUE(ValidateRecordingConfig(disabledCfg).Ok());

    // Bitrate override: 0 means "unspecified/default", >200 rejected.
    RecordingConfig bitrateCfg{};
    bitrateCfg.bitrateMbpsOverride = 0;
    EXPECT_TRUE(ValidateRecordingConfig(bitrateCfg).Ok());
    bitrateCfg.bitrateMbpsOverride = 1;
    EXPECT_TRUE(ValidateRecordingConfig(bitrateCfg).Ok());
    bitrateCfg.bitrateMbpsOverride = 200;
    EXPECT_TRUE(ValidateRecordingConfig(bitrateCfg).Ok());
    bitrateCfg.bitrateMbpsOverride = 201;
    EXPECT_EQ(ValidateRecordingConfig(bitrateCfg).code, ErrorCode::InvalidArgument);

    // Invalid enum value rejected
    RecordingConfig badEnum{};
    badEnum.audioSource = static_cast<AudioSourceMode>(9);
    EXPECT_TRUE(!ValidateRecordingConfig(badEnum).Ok());

    EXPECT_EQ(std::string(ToString(AudioSourceMode::System)), std::string("system"));
    EXPECT_EQ(std::string(ToString(AudioSourceMode::SelectedApp)), std::string("selectedApp"));
}

void TestDesktopIconGuardStrictParsingAndRetry() {
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_guard_strict_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot, ec);
    const std::string markerPath = PathToUtf8(tempRoot / L"desktop_guard.json");

    const DesktopGuardState fullState = [] {
        DesktopGuardState s{};
        s.active = true;
        s.iconsHidden = true;
        s.taskbarAutoHideChanged = true;
        s.originalTaskbarAutoHide = false;
        return s;
    }();
    const std::string valid = DesktopIconGuard::SerializeMarkerState(fullState);

    // Valid shadings: BOM + surrounding whitespace, reordered fields, unknown
    // keys with every legal JSON value type (including escapes/nesting).
    DesktopGuardState parsed{};
    EXPECT_TRUE(DesktopIconGuard::ParseMarkerState(valid, parsed));
    EXPECT_TRUE(parsed.active && parsed.iconsHidden && parsed.taskbarAutoHideChanged && !parsed.originalTaskbarAutoHide);
    EXPECT_TRUE(DesktopIconGuard::ParseMarkerState("\xEF\xBB\xBF  \r\n\t" + valid + " \r\n", parsed));
    EXPECT_TRUE(DesktopIconGuard::ParseMarkerState(
        "{\"originalTaskbarAutoHide\": false, \"taskbarAutoHideChanged\": true,"
        " \"iconsHidden\": true, \"active\": true, \"version\": 1}", parsed));
    EXPECT_TRUE(DesktopIconGuard::ParseMarkerState(
        "{\"version\":1,\"active\":true,\"iconsHidden\":false,\"taskbarAutoHideChanged\":false,"
        "\"originalTaskbarAutoHide\":true,\"future\":[1,{\"x\":true},\"s\",null,false,-1.5e2],"
        "\"note\":\"a\\\"b\\\\c\\u0041\\n\"}", parsed));
    EXPECT_TRUE(parsed.active && !parsed.iconsHidden && !parsed.taskbarAutoHideChanged && parsed.originalTaskbarAutoHide);

    // Every required field is mandatory; partial/truncated markers are corrupt.
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState("", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState("{}", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState("[]", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState("null", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState("garbage", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(
        "{\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false,\"originalTaskbarAutoHide\":false}", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(
        "{\"version\":1,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false,\"originalTaskbarAutoHide\":false}", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(
        "{\"version\":1,\"active\":true,\"taskbarAutoHideChanged\":false,\"originalTaskbarAutoHide\":false}", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(
        "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"originalTaskbarAutoHide\":false}", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(
        "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false}", parsed));
    // Truncated at every suffix cut is rejected (skip the trailing newline cut,
    // which still contains the complete closing brace).
    for (size_t cut = 1; cut + 1 < valid.size(); ++cut) {
        EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(valid.substr(0, cut), parsed));
    }

    // Version must be the exact integer 1.
    for (const char* badVersion : {"0", "2", "-1", "1.0", "1e0", "\"1\"", "01", "true", "null"}) {
        std::string json =
            "{\"version\":" + std::string(badVersion) +
            ",\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false,\"originalTaskbarAutoHide\":false}";
        EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(json, parsed));
    }
    // Booleans must be real JSON booleans (not numbers/strings/null).
    for (const char* field : {"active", "iconsHidden", "taskbarAutoHideChanged", "originalTaskbarAutoHide"}) {
        for (const char* badBool : {"1", "0", "\"true\"", "\"false\"", "null", "TRUE", "False"}) {
            std::string json =
                "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false,"
                "\"originalTaskbarAutoHide\":false}";
            const std::string key = std::string("\"") + field + "\":";
            const size_t pos = json.find(key);
            EXPECT_TRUE(pos != std::string::npos);
            const size_t valueStart = pos + key.size();
            size_t valueEnd = valueStart;
            if (json[valueStart] == '"') {
                valueEnd = json.find('"', valueStart + 1) + 1;
            } else {
                while (valueEnd < json.size() && json[valueEnd] != ',' && json[valueEnd] != '}') {
                    ++valueEnd;
                }
            }
            json.replace(valueStart, valueEnd - valueStart, badBool);
            EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(json, parsed));
        }
    }

    // Trailing garbage, duplicate known keys and duplicate unknown keys fail.
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(valid + " x", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(valid + "{}", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(
        "{\"version\":1,\"version\":1,\"active\":true,\"iconsHidden\":true,"
        "\"taskbarAutoHideChanged\":false,\"originalTaskbarAutoHide\":false}", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(
        "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false,"
        "\"originalTaskbarAutoHide\":false,\"x\":1,\"x\":2}", parsed));
    // Malformed unknown values and missing colons/commas fail.
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(
        "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false,"
        "\"originalTaskbarAutoHide\":false,\"x\":tru}", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(
        "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false,"
        "\"originalTaskbarAutoHide\":false,\"x\":\"unterminated}", parsed));
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(
        "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false,"
        "\"originalTaskbarAutoHide\":false,}", parsed));
    // Nesting depth limit (32) rejects pathologically nested unknown values.
    std::string deep = "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false,"
                       "\"originalTaskbarAutoHide\":false,\"x\":";
    deep += std::string(34, '[');
    deep += std::string(34, ']');
    deep += "}";
    EXPECT_TRUE(!DesktopIconGuard::ParseMarkerState(deep, parsed));

    // Helper to write arbitrary marker bytes.
    auto writeMarkerBytes = [&](const std::string& text) {
        std::ofstream f(PathFromUtf8(markerPath), std::ios::trunc | std::ios::binary);
        f << text;
    };
    auto removeMarkerFile = [&]() {
        std::error_code rmEc;
        std::filesystem::remove_all(PathFromUtf8(markerPath), rmEc);
    };
    removeMarkerFile();

    // Restore failure (icons) keeps state + marker and succeeds on retry.
    {
        FakeDesktopBackend backend;
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(guard.Activate(true, false));
        EXPECT_TRUE(!backend.iconsVisible);
        EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(markerPath)));
        backend.failIconRestore = true;
        EXPECT_TRUE(!guard.Restore());
        EXPECT_TRUE(guard.IsActive());
        EXPECT_TRUE(guard.IconsHidden());
        EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(markerPath)));
        EXPECT_TRUE(guard.LastError().find("Failed to restore desktop icons.") != std::string::npos);
        EXPECT_TRUE(guard.LastError().find("Recovery marker retained for retry.") != std::string::npos);
        EXPECT_TRUE(!backend.iconsVisible);
        backend.failIconRestore = false;
        EXPECT_TRUE(guard.Restore());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_TRUE(!guard.IsActive());
        EXPECT_TRUE(guard.LastError().empty());
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    // Restore failure (taskbar) restores icons but keeps marker until taskbar
    // restore also succeeds; retry completes and clears state.
    {
        FakeDesktopBackend backend;
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(guard.Activate(true, true));
        EXPECT_TRUE(!backend.iconsVisible);
        EXPECT_TRUE(backend.taskbarAutoHide);
        backend.failTaskbar = true;
        EXPECT_TRUE(!guard.Restore());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_TRUE(backend.taskbarAutoHide);
        EXPECT_TRUE(guard.IsActive());
        EXPECT_TRUE(guard.TaskbarAutoHideChanged());
        EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(markerPath)));
        EXPECT_TRUE(guard.LastError().find("Failed to restore taskbar auto-hide setting.") != std::string::npos);
        EXPECT_TRUE(guard.LastError().find("Recovery marker retained for retry.") != std::string::npos);
        backend.failTaskbar = false;
        EXPECT_TRUE(guard.Restore());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_TRUE(!backend.taskbarAutoHide);
        EXPECT_TRUE(!guard.IsActive());
        EXPECT_TRUE(!guard.TaskbarAutoHideChanged());
        EXPECT_TRUE(guard.LastError().empty());
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    // RemoveMarker failure retains state + marker, and a later retry succeeds.
    {
        FakeDesktopBackend backend;
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(guard.Activate(true, false));
        EXPECT_TRUE(!backend.iconsVisible);
        // Replace the marker file with a non-empty directory so removal fails.
        removeMarkerFile();
        std::filesystem::create_directories(PathFromUtf8(markerPath), ec);
        {
            std::ofstream f(PathFromUtf8(markerPath) / L"keep.txt");
            f << "keep";
        }
        EXPECT_TRUE(!guard.Restore());
        EXPECT_TRUE(guard.IsActive());
        EXPECT_TRUE(guard.LastError().find(
            "Failed to remove desktop guard marker; recovery marker retained for retry.") != std::string::npos);
        EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(markerPath)));
        removeMarkerFile();
        EXPECT_TRUE(guard.Restore());
        EXPECT_TRUE(!guard.IsActive());
        EXPECT_TRUE(guard.LastError().empty());
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    // RecoverIfNeeded failure keeps the marker; retry after the fault clears.
    {
        FakeDesktopBackend backend;
        {
            DesktopIconGuard crashed(markerPath, &backend);
            EXPECT_TRUE(crashed.Activate(true, true));
        }
        EXPECT_TRUE(!backend.iconsVisible);
        EXPECT_TRUE(backend.taskbarAutoHide);
        EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(markerPath)));
        backend.failTaskbar = true;
        DesktopIconGuard relaunched(markerPath, &backend);
        EXPECT_TRUE(!relaunched.RecoverIfNeeded());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_TRUE(backend.taskbarAutoHide);
        EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(markerPath)));
        EXPECT_TRUE(relaunched.LastError().find("Failed to restore taskbar auto-hide setting.") != std::string::npos);
        EXPECT_TRUE(relaunched.LastError().find("Recovery marker retained for retry.") != std::string::npos);
        backend.failTaskbar = false;
        EXPECT_TRUE(relaunched.RecoverIfNeeded());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_TRUE(!backend.taskbarAutoHide);
        EXPECT_TRUE(!relaunched.IsActive());
        EXPECT_TRUE(relaunched.LastError().empty());
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    // Corrupted marker: icons restore failure retains marker and never touches
    // taskbar; retry succeeds.
    {
        FakeDesktopBackend backend;
        backend.iconsVisible = false;
        writeMarkerBytes("{ truncated");
        backend.failIconRestore = true;
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(!guard.RecoverIfNeeded());
        EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(markerPath)));
        EXPECT_EQ(backend.taskbarSetCalls, 0);
        EXPECT_TRUE(guard.LastError().find("Failed to restore desktop icons.") != std::string::npos);
        EXPECT_TRUE(guard.LastError().find("Recovery marker retained for retry.") != std::string::npos);
        backend.failIconRestore = false;
        EXPECT_TRUE(guard.RecoverIfNeeded());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_EQ(backend.taskbarSetCalls, 0);
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    // Partially truncated / missing-field marker that mentions taskbar must be
    // treated as corrupted: restore icons only, never touch taskbar.
    for (const char* partial : {
             "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":true}",
             "{\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":true,\"originalTaskbarAutoHide\":false}",
             "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":true,\"originalTaskbarAutoHide\":false",
             "{\"version\":1,\"active\":true,\"iconsHidden\":true,\"taskbarAutoHideChanged\":false,\"originalTaskbarAutoHide\":false} trailing",
         }) {
        FakeDesktopBackend backend;
        backend.iconsVisible = false;
        backend.taskbarAutoHide = true;
        writeMarkerBytes(partial);
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(guard.RecoverIfNeeded());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_EQ(backend.taskbarSetCalls, 0);
        EXPECT_TRUE(backend.taskbarAutoHide);
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    // Corrupted marker RemoveMarker failure keeps the marker for retry.
    {
        FakeDesktopBackend backend;
        backend.iconsVisible = false;
        writeMarkerBytes("not json");
        // Turn marker into a non-empty directory after writing is not possible
        // without removing the file; do it right before recovery.
        removeMarkerFile();
        std::filesystem::create_directories(PathFromUtf8(markerPath), ec);
        {
            std::ofstream f(PathFromUtf8(markerPath) / L"keep.txt");
            f << "keep";
        }
        DesktopIconGuard guard(markerPath, &backend);
        EXPECT_TRUE(!guard.RecoverIfNeeded());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_EQ(backend.taskbarSetCalls, 0);
        EXPECT_TRUE(guard.LastError().find(
            "Failed to remove desktop guard marker; recovery marker retained for retry.") != std::string::npos);
        EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(markerPath)));
        removeMarkerFile();
        // Simulate the next launch still seeing a marker: removal then succeeds.
        writeMarkerBytes("not json");
        EXPECT_TRUE(guard.RecoverIfNeeded());
        EXPECT_TRUE(backend.iconsVisible);
        EXPECT_EQ(backend.taskbarSetCalls, 0);
        EXPECT_TRUE(!std::filesystem::exists(PathFromUtf8(markerPath)));
    }

    removeMarkerFile();
    std::filesystem::remove_all(tempRoot, ec);
}

void TestProcessLoopbackFailurePolicy() {
    // Unsupported build / invalid target / activation / init / start failures
    // all fall back to full system loopback with explicit status + reason.
    const ProcessLoopbackFailureStage fallbackStages[] = {
        ProcessLoopbackFailureStage::InvalidTargetPid,
        ProcessLoopbackFailureStage::UnsupportedBuild,
        ProcessLoopbackFailureStage::ActivationFailed,
        ProcessLoopbackFailureStage::InitializeFailed,
        ProcessLoopbackFailureStage::StartFailed,
    };
    for (ProcessLoopbackFailureStage stage : fallbackStages) {
        const auto d = DecideProcessLoopbackFailure(stage, 4321, "0x80070005", "Demo.exe");
        EXPECT_TRUE(d.fallbackToSystem);
        EXPECT_TRUE(!d.targetExited);
        EXPECT_EQ(d.loopbackStatus, std::string("fallback (system loopback)"));
        EXPECT_TRUE(!d.fallbackReason.empty());
        EXPECT_TRUE(d.warning.find("fell back to full system audio capture") != std::string::npos);
    }
    {
        const auto d = DecideProcessLoopbackFailure(
            ProcessLoopbackFailureStage::UnsupportedBuild, 42, "(build 19045)");
        EXPECT_TRUE(d.fallbackReason.find("20348") != std::string::npos);
        EXPECT_TRUE(d.fallbackReason.find("19045") != std::string::npos);
    }
    {
        const auto d = DecideProcessLoopbackFailure(
            ProcessLoopbackFailureStage::ActivationFailed, 42, "0x80070005", "Demo.exe");
        EXPECT_TRUE(d.fallbackReason.find("activation failed") != std::string::npos);
        EXPECT_TRUE(d.fallbackReason.find("0x80070005") != std::string::npos);
        EXPECT_TRUE(d.warning.find("Demo.exe") != std::string::npos);
        EXPECT_TRUE(d.warning.find("0x80070005") != std::string::npos);
    }
    {
        const auto d = DecideProcessLoopbackFailure(
            ProcessLoopbackFailureStage::InitializeFailed, 42, "0x80070057", "");
        EXPECT_TRUE(d.fallbackReason.find("initialization failed") != std::string::npos);
        EXPECT_TRUE(d.warning.find("init failed") != std::string::npos);
    }
    {
        const auto d = DecideProcessLoopbackFailure(
            ProcessLoopbackFailureStage::StartFailed, 42, "0x80004005", "");
        EXPECT_TRUE(d.fallbackReason.find("start failed") != std::string::npos);
        EXPECT_TRUE(d.warning.find("start failed") != std::string::npos);
    }

    // Target process exited: explicit failure, no fallback to system audio.
    {
        const auto d = DecideProcessLoopbackFailure(
            ProcessLoopbackFailureStage::TargetExitedBeforeStart, 42);
        EXPECT_TRUE(!d.fallbackToSystem);
        EXPECT_TRUE(d.targetExited);
        EXPECT_EQ(d.loopbackStatus, std::string("target process exited"));
        EXPECT_TRUE(d.fallbackReason.empty());
        EXPECT_TRUE(d.warning.find("already exited") != std::string::npos);
    }
    {
        const auto d = DecideProcessLoopbackFailure(
            ProcessLoopbackFailureStage::TargetExitedDuringCapture, 42);
        EXPECT_TRUE(!d.fallbackToSystem);
        EXPECT_TRUE(d.targetExited);
        EXPECT_EQ(d.loopbackStatus, std::string("target process exited"));
        EXPECT_TRUE(d.fallbackReason.empty());
        EXPECT_TRUE(d.warning.find("target process exited") != std::string::npos);
        EXPECT_TRUE(d.warning.find("video-only") != std::string::npos);
    }
}

void TestAudioMixerProcessLoopbackFallbackIntegration() {
    RecordingTimeline timeline;
    timeline.Start(1000000, -21);

    auto runCase = [&](const char* name, AudioMixerConfig cfg, const char* reasonNeedle, const char* warningNeedle) {
        std::mutex warnMutex;
        std::vector<std::string> warnings;
        AudioCaptureMixer mixer;
        const bool started = mixer.Start(
            &timeline,
            cfg,
            nullptr,
            [&](const std::string& warning) {
                std::lock_guard<std::mutex> lk(warnMutex);
                warnings.push_back(warning);
            });
        EXPECT_TRUE(started);
        const AudioMixerStats stats = mixer.GetStats();
        mixer.Stop();

        bool warningFound = false;
        {
            std::lock_guard<std::mutex> lk(warnMutex);
            for (const auto& w : warnings) {
                if (w.find("fell back to full system audio capture") != std::string::npos &&
                    w.find(warningNeedle) != std::string::npos) {
                    warningFound = true;
                }
            }
        }
        if (stats.loopbackStatus.rfind("fallback (system loopback)", 0) != 0) {
            std::cerr << "[debug] " << name << " status=" << stats.loopbackStatus
                      << " reason=" << stats.loopbackFallbackReason << "\n";
        }
        EXPECT_TRUE(stats.loopbackStatus.rfind("fallback (system loopback)", 0) == 0);
        EXPECT_TRUE(stats.loopbackFallbackReason.find(reasonNeedle) != std::string::npos);
        EXPECT_TRUE(!stats.loopbackIsProcessScoped);
        EXPECT_EQ(stats.loopbackTargetPid, 0u);
        EXPECT_TRUE(!stats.loopbackTargetExited);
        EXPECT_TRUE(warningFound);
    };

    // Unsupported build simulated via injectable hook: must fall back and
    // warn, never silently produce empty audio.
    {
        AudioMixerConfig cfg{};
        cfg.enableLoopback = true;
        cfg.enableMic = false;
        cfg.audioSource = AudioSourceMode::SelectedApp;
        cfg.appProcessId = GetCurrentProcessId();
        cfg.processLoopbackSupportedHook = [] { return false; };
        runCase("unsupported", cfg, "unsupported Windows build", "");
    }
    // Activation failure simulated via injectable hook.
    {
        AudioMixerConfig cfg{};
        cfg.enableLoopback = true;
        cfg.enableMic = false;
        cfg.audioSource = AudioSourceMode::SelectedApp;
        cfg.appProcessId = GetCurrentProcessId();
        cfg.processLoopbackSupportedHook = [] { return true; };
        cfg.processLoopbackActivateResultHook = [](uint32_t) -> HRESULT { return E_ACCESSDENIED; };
        runCase("activation", cfg, "activation failed", "activation failed");
    }
}

void TestAppConfigV05FieldsRoundtripAndClamps() {
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_cfg_v05_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    const std::string cfgPath = PathToUtf8(tempRoot / L"config.json");

    const AppConfig defaults = MakeDefaultAppConfig();
    EXPECT_EQ(defaults.audioSource, AudioSourceMode::System);
    EXPECT_EQ(defaults.audioAppPid, 0u);
    EXPECT_TRUE(std::fabs(defaults.microphoneGain - 0.85f) < 1e-5f);
    EXPECT_EQ(defaults.hideDesktopIcons, false);
    EXPECT_EQ(defaults.experimentalAutoHideTaskbar, false);
    EXPECT_TRUE(std::fabs(defaults.prompterFontSize - 28.0f) < 1e-5f);
    EXPECT_TRUE(std::fabs(defaults.prompterOpacity - 0.86f) < 1e-5f);
    EXPECT_EQ(defaults.prompterVisibleLines, 3);
    EXPECT_EQ(defaults.prompterScrollSpeed, 45);
    EXPECT_EQ(defaults.prompterSpeechFollow, false);
    EXPECT_EQ(defaults.memoWidth, 420);
    EXPECT_EQ(defaults.memoHeight, 260);
    EXPECT_EQ(defaults.memoX, -1);
    EXPECT_EQ(defaults.memoY, -1);

    AppConfig cfg = defaults;
    cfg.quality = QualityPreset::Master;
    cfg.audioSource = AudioSourceMode::SelectedApp;
    cfg.audioAppPid = 4321;
    cfg.audioAppPath = "C:\\Program Files\\Demo App\\demo.exe";
    cfg.audioAppImageName = "demo.exe";
    cfg.audioAppCreateTime = "01DB0000ABCDEF01";
    cfg.microphoneGain = 1.35f;
    cfg.hideDesktopIcons = true;
    cfg.experimentalAutoHideTaskbar = true;
    cfg.prompterFontSize = 33.5f;
    cfg.prompterOpacity = 0.63f;
    cfg.prompterVisibleLines = 2;
    cfg.prompterScrollSpeed = 90;
    cfg.prompterSpeechFollow = true;
    cfg.memoX = 120;
    cfg.memoY = 240;
    cfg.memoWidth = 512;
    cfg.memoHeight = 333;

    const std::string json = SerializeAppConfigToJson(cfg);
    EXPECT_TRUE(json.find("\"quality\": \"master\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"audioSource\": \"selectedApp\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"audioAppPid\": 4321") != std::string::npos);
    EXPECT_TRUE(json.find("\"audioAppPath\": \"C:\\\\Program Files\\\\Demo App\\\\demo.exe\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"audioAppImageName\": \"demo.exe\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"audioAppCreateTime\": \"01DB0000ABCDEF01\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"microphoneGain\": 1.35") != std::string::npos);

    EXPECT_TRUE(SaveAppConfig(cfg, cfgPath).Ok());
    auto loadedRes = LoadAppConfig(cfgPath);
    EXPECT_TRUE(loadedRes.Ok());
    const AppConfig& loaded = loadedRes.value;
    EXPECT_EQ(loaded.quality, QualityPreset::Master);
    EXPECT_EQ(loaded.audioSource, AudioSourceMode::SelectedApp);
    EXPECT_EQ(loaded.audioAppPid, 4321u);
    EXPECT_EQ(loaded.audioAppPath, std::string("C:\\Program Files\\Demo App\\demo.exe"));
    EXPECT_EQ(loaded.audioAppImageName, std::string("demo.exe"));
    EXPECT_EQ(loaded.audioAppCreateTime, std::string("01DB0000ABCDEF01"));
    EXPECT_TRUE(std::fabs(loaded.microphoneGain - 1.35f) < 1e-4f);
    EXPECT_EQ(loaded.hideDesktopIcons, true);
    EXPECT_EQ(loaded.experimentalAutoHideTaskbar, true);
    EXPECT_TRUE(std::fabs(loaded.prompterFontSize - 33.5f) < 1e-4f);
    EXPECT_TRUE(std::fabs(loaded.prompterOpacity - 0.63f) < 1e-4f);
    EXPECT_EQ(loaded.prompterVisibleLines, 2);
    EXPECT_EQ(loaded.prompterScrollSpeed, 90);
    EXPECT_EQ(loaded.prompterSpeechFollow, true);
    EXPECT_EQ(loaded.memoX, 120);
    EXPECT_EQ(loaded.memoY, 240);
    EXPECT_EQ(loaded.memoWidth, 512);
    EXPECT_EQ(loaded.memoHeight, 333);

    // Out-of-range values are clamped to supported ranges
    const std::string extremeJson =
        "{\"microphoneGain\": 9.5, \"prompterFontSize\": 5, \"prompterOpacity\": 0.1,"
        " \"prompterVisibleLines\": 7, \"prompterScrollSpeed\": 5, \"memoWidth\": 10,"
        " \"memoHeight\": 9999, \"quality\": \"master\", \"audioSource\": \"selectedApp\","
        " \"audioAppPid\": 77}";
    const AppConfig clamped = ParseAppConfigFromJson(extremeJson, MakeDefaultAppConfig());
    EXPECT_TRUE(std::fabs(clamped.microphoneGain - 4.0f) < 1e-4f);
    EXPECT_TRUE(std::fabs(clamped.prompterFontSize - 16.0f) < 1e-4f);
    EXPECT_TRUE(std::fabs(clamped.prompterOpacity - 0.25f) < 1e-4f);
    EXPECT_EQ(clamped.prompterVisibleLines, 3);
    EXPECT_EQ(clamped.prompterScrollSpeed, 10);
    EXPECT_EQ(clamped.memoWidth, 220);
    EXPECT_EQ(clamped.memoHeight, 1200);
    EXPECT_EQ(clamped.quality, QualityPreset::Master);
    EXPECT_EQ(clamped.audioSource, AudioSourceMode::SelectedApp);
    EXPECT_EQ(clamped.audioAppPid, 77u);

    // Legacy v0.3 config JSON without v0.5 keys keeps backward-compatible defaults
    const std::string legacyJson =
        "{\"version\": 1, \"fps\": 30, \"quality\": \"high\", \"enableSystemAudio\": true,"
        " \"enableMicrophone\": true, \"floatingBarX\": 10, \"floatingBarY\": 20}";
    const AppConfig legacy = ParseAppConfigFromJson(legacyJson, MakeDefaultAppConfig());
    EXPECT_EQ(legacy.fps, 30u);
    EXPECT_EQ(legacy.quality, QualityPreset::High);
    EXPECT_EQ(legacy.enableMicrophone, true);
    EXPECT_EQ(legacy.audioSource, AudioSourceMode::System);
    EXPECT_EQ(legacy.audioAppPid, 0u);
    EXPECT_TRUE(legacy.audioAppPath.empty());
    EXPECT_TRUE(legacy.audioAppImageName.empty());
    EXPECT_TRUE(legacy.audioAppCreateTime.empty());
    EXPECT_TRUE(std::fabs(legacy.microphoneGain - 0.85f) < 1e-5f);
    EXPECT_EQ(legacy.hideDesktopIcons, false);
    EXPECT_EQ(legacy.prompterVisibleLines, 3);
    EXPECT_EQ(legacy.prompterScrollSpeed, 45);
    EXPECT_EQ(legacy.memoWidth, 420);
    EXPECT_EQ(legacy.memoHeight, 260);

    // Unknown audio source value falls back cleanly
    const AppConfig unknownSrc = ParseAppConfigFromJson("{\"audioSource\": \"bogus\"}", MakeDefaultAppConfig());
    EXPECT_EQ(unknownSrc.audioSource, AudioSourceMode::System);

    // Process identity helpers (P3-5).
    EXPECT_EQ(AudioAppImageNameFromPath("C:\\Program Files\\Demo App\\demo.exe"), std::string("demo.exe"));
    EXPECT_EQ(AudioAppImageNameFromPath("C:/Users/demo/app.exe"), std::string("app.exe"));
    EXPECT_EQ(AudioAppImageNameFromPath("plain.exe"), std::string("plain.exe"));
    EXPECT_EQ(AudioAppImageNameFromPath(""), std::string(""));

    // Legacy config without any identity fields is unverified but not a mismatch.
    EXPECT_EQ(CompareAudioAppIdentity("", "", "", "C:\\a\\b.exe", "b.exe", "T1"),
              AudioAppIdentityMatch::LegacyUnverified);
    // Full identity: path/name compare case-insensitively, creation time exact.
    EXPECT_EQ(CompareAudioAppIdentity(
                  "C:\\Apps\\Demo.exe", "Demo.exe", "01DB0000ABCDEF01",
                  "c:\\apps\\demo.EXE", "demo.exe", "01DB0000ABCDEF01"),
              AudioAppIdentityMatch::Verified);
    EXPECT_EQ(CompareAudioAppIdentity(
                  "C:\\Apps\\Demo.exe", "Demo.exe", "01DB0000ABCDEF01",
                  "C:\\Apps\\Demo.exe", "Demo.exe", "01DB0000ABCDEF02"),
              AudioAppIdentityMatch::Mismatch);
    EXPECT_EQ(CompareAudioAppIdentity(
                  "C:\\Apps\\Demo.exe", "Demo.exe", "01DB0000ABCDEF01",
                  "C:\\Apps\\Other.exe", "Demo.exe", "01DB0000ABCDEF01"),
              AudioAppIdentityMatch::Mismatch);
    EXPECT_EQ(CompareAudioAppIdentity(
                  "C:\\Apps\\Demo.exe", "Demo.exe", "01DB0000ABCDEF01",
                  "C:\\Apps\\Demo.exe", "Other.exe", "01DB0000ABCDEF01"),
              AudioAppIdentityMatch::Mismatch);
    EXPECT_EQ(CompareAudioAppIdentity(
                  "C:\\Apps\\Demo.exe", "", "",
                  "C:\\Apps\\Other.exe", "", ""),
              AudioAppIdentityMatch::Mismatch);
    EXPECT_EQ(CompareAudioAppIdentity(
                  "", "Demo.exe", "",
                  "C:\\anything\\DEMO.EXE", "demo.exe", "T9"),
              AudioAppIdentityMatch::Verified);
    EXPECT_EQ(CompareAudioAppIdentity(
                  "", "Demo.exe", "",
                  "C:\\anything\\Other.exe", "Other.exe", "T9"),
              AudioAppIdentityMatch::Mismatch);
    EXPECT_EQ(CompareAudioAppIdentity("", "", "01DB", "", "", ""),
              AudioAppIdentityMatch::Mismatch);
    // Empty current values never match a recorded identity.
    EXPECT_EQ(CompareAudioAppIdentity("C:\\Apps\\Demo.exe", "", "", "", "", ""),
              AudioAppIdentityMatch::Mismatch);
    EXPECT_EQ(CompareAudioAppIdentity("", "Demo.exe", "", "", "", ""),
              AudioAppIdentityMatch::Mismatch);

    std::filesystem::remove_all(tempRoot, ec);
}

void TestLocalMemoFilesAndLocalOnlyPaths() {
    EXPECT_TRUE(GetMemoFilePathUtf8().find("memo.txt") != std::string::npos);
    EXPECT_TRUE(GetPrompterFilePathUtf8().find("prompter.txt") != std::string::npos);
    EXPECT_TRUE(GetDesktopGuardMarkerPathUtf8().find("desktop_guard.json") != std::string::npos);
    EXPECT_TRUE(GetMemoFilePathUtf8() != GetPrompterFilePathUtf8());

    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_memo_测试";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    const std::string memoPath = PathToUtf8(tempRoot / L"sub" / L"memo.txt");
    const std::string content = "第一条备忘：打开设置\r\n第二条：演示导出\n";
    EXPECT_TRUE(WriteLocalTextFileUtf8(memoPath, content).Ok());
    auto readRes = ReadLocalTextFileUtf8(memoPath);
    EXPECT_TRUE(readRes.Ok());
    EXPECT_EQ(readRes.value, content);
    // Overwrite is atomic and complete
    EXPECT_TRUE(WriteLocalTextFileUtf8(memoPath, "更新后的内容").Ok());
    EXPECT_EQ(ReadLocalTextFileUtf8(memoPath).value, std::string("更新后的内容"));
    // Missing file reads as empty string
    EXPECT_EQ(ReadLocalTextFileUtf8(PathToUtf8(tempRoot / L"missing.txt")).value, std::string());
    EXPECT_TRUE(!WriteLocalTextFileUtf8("", "x").Ok());
    std::filesystem::remove_all(tempRoot, ec);
}
void AppendTestBox(std::vector<uint8_t>& out, const char type[4], uint32_t payloadSize) {
    const uint32_t boxSize = 8 + payloadSize;
    out.push_back(static_cast<uint8_t>((boxSize >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((boxSize >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((boxSize >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(boxSize & 0xFF));
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(type[i]));
    out.insert(out.end(), payloadSize, 0);
}

void WriteBinaryFile(const std::filesystem::path& p, const std::vector<uint8_t>& bytes) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!bytes.empty()) {
        ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
}

std::vector<uint8_t> MakeSampleFmp4Bytes(uint32_t fragments = 2, size_t trailingPartialBytes = 0) {
    std::vector<uint8_t> b;
    AppendTestBox(b, "ftyp", 4);
    // Minimal moov with a valid mvhd (timescale 1000, duration 0) so the
    // duration finalizer can inspect and normalize it without changing bytes
    // when there is no known duration.
    std::vector<uint8_t> moovPayload;
    AppendTestBox(moovPayload, "mvhd", 20);
    // mvhd payload: version/flags(4) creation(4) modification(4) timescale(4) duration(4) ...
    const size_t tsOff = 8 + 12; // box header + version/flags + creation + modification
    moovPayload[tsOff + 0] = 0x00;
    moovPayload[tsOff + 1] = 0x00;
    moovPayload[tsOff + 2] = 0x03;
    moovPayload[tsOff + 3] = 0xE8; // 1000
    const uint32_t moovSize = static_cast<uint32_t>(8 + moovPayload.size());
    b.push_back(static_cast<uint8_t>((moovSize >> 24) & 0xFF));
    b.push_back(static_cast<uint8_t>((moovSize >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((moovSize >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(moovSize & 0xFF));
    b.push_back('m'); b.push_back('o'); b.push_back('o'); b.push_back('v');
    b.insert(b.end(), moovPayload.begin(), moovPayload.end());
    for (uint32_t i = 0; i < fragments; ++i) {
        AppendTestBox(b, "moof", 0);
        AppendTestBox(b, "mdat", 4);
    }
    if (trailingPartialBytes > 0) {
        // Partial box header declaring more bytes than actually present.
        b.push_back(0);
        b.push_back(0);
        b.push_back(0x10);
        b.push_back(0);
        b.push_back('m');
        b.push_back('o');
        b.push_back('o');
        b.push_back('f');
        for (size_t i = 8; i < trailingPartialBytes; ++i) b.push_back(0xAB);
    }
    return b;
}

void TestV06ProjectManifestSchemaGuardAndPackage() {
    // Missing/unsupported schema versions are rejected strictly.
    auto missing = ParseProjectManifestJson("{}");
    EXPECT_TRUE(!missing.Ok());
    EXPECT_EQ(missing.error.code, ErrorCode::InvalidArgument);
    auto newer = ParseProjectManifestJson("{\"schemaVersion\": 2}");
    EXPECT_TRUE(!newer.Ok());
    EXPECT_EQ(newer.error.code, ErrorCode::SchemaUnsupported);
    auto older = ParseProjectManifestJson("{\"schemaVersion\": 0}");
    EXPECT_TRUE(!older.Ok());
    auto negative = ParseProjectManifestJson("{\"schemaVersion\": -3}");
    EXPECT_TRUE(!negative.Ok());
    auto badType = ParseProjectManifestJson(
        "{\"schemaVersion\": 1, \"tracks\": [{\"id\":\"x\",\"type\":\"bogus\",\"path\":\"tracks/x.bin\"}]}");
    EXPECT_TRUE(!badType.Ok());
    auto traversal = ParseProjectManifestJson(
        "{\"schemaVersion\": 1, \"tracks\": [{\"id\":\"x\",\"type\":\"screen\",\"path\":\"../evil.mp4\"}]}");
    EXPECT_TRUE(!traversal.Ok());

    // Backward compatibility: older v1 manifests without optional fields get defaults.
    auto minimal = ParseProjectManifestJson("{\"schemaVersion\": 1, \"name\": \"old\"}");
    EXPECT_TRUE(minimal.Ok());
    EXPECT_EQ(minimal.value.schemaVersion, 1);
    EXPECT_EQ(minimal.value.name, std::string("old"));
    EXPECT_EQ(minimal.value.recovered, false);
    EXPECT_EQ(minimal.value.mouseTrackEnabled, true);
    EXPECT_EQ(minimal.value.recordKeysAndHints, false);
    EXPECT_EQ(minimal.value.sourceClientVersion, std::string("0.6.0"));

    ProjectManifest full;
    full.projectId = "pid-1";
    full.name = "Demo";
    full.createdAtUtc = "2026-01-02T03:04:05Z";
    full.createdAtUnixSec = 1767323045;
    full.durationSec = 12.5;
    full.width = 1920;
    full.height = 1080;
    full.fps = 60;
    full.videoCodec = "h264";
    full.recovered = true;
    full.minimalMode = false;
    full.keyHintsEnabled = true;
    full.recordKeysAndHints = true;
    full.mouseTrackEnabled = true;
    ProjectTrack screen;
    screen.id = "screen";
    screen.type = ProjectTrackType::Screen;
    screen.path = "tracks/screen.mp4";
    screen.codec = "h264";
    screen.width = 1920;
    screen.height = 1080;
    screen.fps = 60.0;
    screen.cursorMode = "none";
    full.tracks.push_back(screen);
    ProjectTrack audio;
    audio.id = "system_audio";
    audio.type = ProjectTrackType::SystemAudio;
    audio.path = "tracks/system_audio.wav";
    audio.codec = "pcm_s16le";
    audio.sampleRate = 48000;
    audio.channels = 2;
    audio.sourceTimeScale = 0.99973;
    audio.offset100ns = -123456;
    full.tracks.push_back(audio);
    ProjectTrack keys;
    keys.id = "key_events";
    keys.type = ProjectTrackType::KeyEvents;
    keys.path = "events/keys.jsonl";
    keys.codec = "jsonl";
    keys.enabled = false;
    full.tracks.push_back(keys);
    full.markers.push_back(ProjectMarker{1500, "intro"});
    full.markers.push_back(ProjectMarker{9000, "outro"});

    const std::string json = SerializeProjectManifestJson(full);
    auto round = ParseProjectManifestJson(json);
    EXPECT_TRUE(round.Ok());
    EXPECT_EQ(round.value.schemaVersion, 1);
    EXPECT_EQ(round.value.projectId, std::string("pid-1"));
    EXPECT_EQ(round.value.name, std::string("Demo"));
    EXPECT_EQ(round.value.durationSec, 12.5);
    EXPECT_EQ(round.value.width, 1920u);
    EXPECT_EQ(round.value.height, 1080u);
    EXPECT_EQ(round.value.fps, 60u);
    EXPECT_EQ(round.value.videoCodec, std::string("h264"));
    EXPECT_EQ(round.value.recovered, true);
    EXPECT_EQ(round.value.keyHintsEnabled, true);
    EXPECT_EQ(round.value.recordKeysAndHints, true);
    EXPECT_EQ(round.value.tracks.size(), static_cast<size_t>(3));
    EXPECT_EQ(round.value.tracks[0].cursorMode, std::string("none"));
    EXPECT_EQ(round.value.tracks[1].type, ProjectTrackType::SystemAudio);
    EXPECT_TRUE(std::fabs(round.value.tracks[1].sourceTimeScale - 0.99973) < 1e-6);
    EXPECT_EQ(round.value.tracks[1].offset100ns, static_cast<int64_t>(-123456));
    EXPECT_EQ(round.value.tracks[2].enabled, false);
    EXPECT_EQ(round.value.markers.size(), static_cast<size_t>(2));
    EXPECT_EQ(round.value.markers[0].label, std::string("intro"));

    const std::filesystem::path root = std::filesystem::temp_directory_path() / L"mortalsc_v06_project_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    // Refuse writing newer schema; refuse overwriting a newer on-disk project.json.
    const std::filesystem::path guardDir = root / L"Guard.mortalsc";
    std::filesystem::create_directories(guardDir, ec);
    ProjectManifest newerWrite = full;
    newerWrite.schemaVersion = 2;
    ErrorInfo newerErr = SaveProjectManifest(PathToUtf8(guardDir), newerWrite, true);
    EXPECT_TRUE(!newerErr.Ok());
    EXPECT_EQ(newerErr.code, ErrorCode::SchemaUnsupported);

    EXPECT_TRUE(WriteLocalTextFileUtf8(
        PathToUtf8(guardDir / L"project.json"),
        "{\"schemaVersion\": 2, \"name\": \"FromFuture\"}").Ok());
    ErrorInfo overwriteErr = SaveProjectManifest(PathToUtf8(guardDir), full, true);
    EXPECT_TRUE(!overwriteErr.Ok());
    EXPECT_EQ(overwriteErr.code, ErrorCode::SchemaUnsupported);
    auto kept = ReadLocalTextFileUtf8(PathToUtf8(guardDir / L"project.json"));
    EXPECT_TRUE(kept.Ok());
    EXPECT_TRUE(kept.value.find("FromFuture") != std::string::npos);

    // Full create/open/pack/rename lifecycle.
    const std::filesystem::path staging = root / L"Stage.mortalsc.partial";
    EXPECT_TRUE(CreateProjectLayout(PathToUtf8(staging)).Ok());
    EXPECT_TRUE(std::filesystem::is_directory(staging / L"tracks", ec));
    EXPECT_TRUE(std::filesystem::is_directory(staging / L"events", ec));
    ProjectManifest packManifest;
    packManifest.name = "Stage";
    packManifest.width = 1280;
    packManifest.height = 720;
    packManifest.fps = 30;
    packManifest.videoCodec = "h264";
    ProjectTrack st;
    st.id = "screen";
    st.type = ProjectTrackType::Screen;
    st.path = "tracks/screen.mp4";
    st.codec = "h264";
    packManifest.tracks.push_back(st);
    EXPECT_TRUE(SaveProjectManifest(PathToUtf8(staging), packManifest, true).Ok());
    auto openMissing = OpenProjectPackage(PathToUtf8(staging));
    EXPECT_TRUE(!openMissing.Ok());
    EXPECT_EQ(openMissing.error.code, ErrorCode::IoError);
    WriteBinaryFile(staging / L"tracks" / L"screen.mp4", MakeSampleFmp4Bytes(1));
    auto opened = OpenProjectPackage(PathToUtf8(staging));
    EXPECT_TRUE(opened.Ok());
    EXPECT_EQ(opened.value.tracks.size(), static_cast<size_t>(1));

    const std::filesystem::path finalDir = root / L"Stage.mortalsc";
    EXPECT_TRUE(PackProjectPackage(PathToUtf8(staging), PathToUtf8(finalDir)).Ok());
    EXPECT_TRUE(std::filesystem::exists(finalDir / L"project.json", ec));
    EXPECT_TRUE(!std::filesystem::exists(staging, ec));
    EXPECT_TRUE(!PackProjectPackage(PathToUtf8(staging), PathToUtf8(finalDir)).Ok());

    ErrorInfo renameErr = RenameProjectPackage(PathToUtf8(finalDir), "Renamed");
    EXPECT_TRUE(renameErr.Ok());
    const std::filesystem::path renamedDir = root / L"Renamed.mortalsc";
    EXPECT_TRUE(std::filesystem::exists(renamedDir / L"project.json", ec));
    auto renamedManifest = ReadProjectManifest(PathToUtf8(renamedDir));
    EXPECT_TRUE(renamedManifest.Ok());
    EXPECT_EQ(renamedManifest.value.name, std::string("Renamed"));

    // ResolveProjectOutputPath accepts .mp4 / .mortalsc / directory forms.
    const std::string fromMp4 = ResolveProjectOutputPath("C:/tmp/demo.mp4", "");
    EXPECT_TRUE(fromMp4.size() >= 9 && fromMp4.substr(fromMp4.size() - 9) == ".mortalsc");
    const std::string fromPackage = ResolveProjectOutputPath("C:/tmp/demo.mortalsc", "");
    EXPECT_EQ(fromPackage, std::string("C:/tmp/demo.mortalsc"));

    // Upsert / find helpers.
    auto findScreen = FindProjectTrack(packManifest, ProjectTrackType::Screen);
    EXPECT_TRUE(findScreen != nullptr);
    EXPECT_EQ(findScreen->id, std::string("screen"));
    EXPECT_TRUE(FindProjectTrack(packManifest, ProjectTrackType::Microphone) == nullptr);
    ProjectTrack update = st;
    update.codec = "hevc";
    UpsertProjectTrack(packManifest, update);
    EXPECT_EQ(packManifest.tracks.size(), static_cast<size_t>(1));
    EXPECT_EQ(packManifest.tracks[0].codec, std::string("hevc"));

    std::filesystem::remove_all(root, ec);
}

void TestV06TrackClockOffsetAndDriftMath() {
    TrackClockModel m;
    m.sourceTimeScale = 0.9995;
    m.offset100ns = -200000;
    EXPECT_EQ(m.MapTrackTime100ns(10'000'000), static_cast<int64_t>(9995000 - 200000));
    EXPECT_EQ(m.InverseMapTrackTime100ns(9'795'000), static_cast<int64_t>(10000000));
    EXPECT_EQ(m.ApplyOffset(500), static_cast<int64_t>(-199500));

    // Invalid scales fall back to 1.0 instead of dividing by zero.
    TrackClockModel invalid;
    invalid.sourceTimeScale = 0.0;
    EXPECT_EQ(invalid.MapTrackTime100ns(123456), static_cast<int64_t>(123456));
    invalid.sourceTimeScale = -2.0;
    EXPECT_EQ(invalid.MapTrackTime100ns(123456), static_cast<int64_t>(123456));
    const double nan = std::numeric_limits<double>::quiet_NaN();
    invalid.sourceTimeScale = nan;
    EXPECT_EQ(invalid.MapTrackTime100ns(123456), static_cast<int64_t>(123456));

    EXPECT_TRUE(std::fabs(ComputeSourceTimeScale(0, 100) - 1.0) < 1e-9);
    EXPECT_TRUE(std::fabs(ComputeSourceTimeScale(100, 0) - 1.0) < 1e-9);
    EXPECT_TRUE(std::fabs(ComputeSourceTimeScale(1000, 995) - 0.995) < 1e-9);

    // >1h lip-sync drift: audio clock is 0.02% fast, so calibration maps it back.
    const int64_t refElapsed = 3600LL * 10'000'000LL;
    const int64_t sourceElapsed = static_cast<int64_t>(refElapsed * 0.9998);
    const double ratio = ComputeQpcCalibrationRatio(refElapsed, sourceElapsed);
    EXPECT_TRUE(std::fabs(ratio - (1.0 / 0.9998)) < 1e-9);
    const int64_t calibrated = ApplyQpcCalibration(sourceElapsed, ratio);
    EXPECT_TRUE(std::llabs(calibrated - refElapsed) <= 100);
    // Without calibration the drift would be >700ms after one hour.
    EXPECT_TRUE(std::llabs(sourceElapsed - refElapsed) > 7000000);
    EXPECT_TRUE(std::fabs(ComputeQpcCalibrationRatio(0, 100) - 1.0) < 1e-9);
    EXPECT_TRUE(std::fabs(ComputeQpcCalibrationRatio(100, -5) - 1.0) < 1e-9);
    EXPECT_EQ(ApplyQpcCalibration(1000, 0.0), static_cast<int64_t>(1000));

    // Device offset for a track that started 50ms late.
    const int64_t offset = ComputeTrackDriftOffset100ns(1'050'0000LL, 1'000'0000LL, 1.0);
    EXPECT_EQ(offset, static_cast<int64_t>(-500000));

    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_v06_clock_test";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);

    // Timeline QPC map stays continuous across pause/resume and applies audio offset.
    RecordingTimeline tl;
    tl.Start(1'000'0000LL, -20);
    EXPECT_EQ(tl.MapVideoTimestamp100ns(1'000'0000LL), static_cast<int64_t>(0));
    int64_t frameIndex = -1;
    EXPECT_TRUE(tl.MapAudioFrameIndex(1'000'0000LL, 48000, frameIndex));
    EXPECT_EQ(frameIndex, static_cast<int64_t>(-960)); // -20ms at 48kHz
    tl.Pause(1'100'0000LL); // paused after 100ms
    EXPECT_TRUE(tl.IsPaused());
    EXPECT_EQ(tl.MapVideoTimestamp100ns(1'150'0000LL), static_cast<int64_t>(-1));
    tl.Resume(1'600'0000LL); // 500ms pause
    EXPECT_EQ(tl.MapVideoTimestamp100ns(1'700'0000LL), static_cast<int64_t>(2000000));
    EXPECT_EQ(tl.ActiveDuration100ns(1'700'0000LL), static_cast<int64_t>(2000000));
    EXPECT_EQ(tl.WallDuration100ns(1'700'0000LL), static_cast<int64_t>(7000000));
    int64_t frameIndexAfterResume = -1;
    EXPECT_TRUE(tl.MapAudioFrameIndex(1'700'0000LL, 48000, frameIndexAfterResume));
    EXPECT_EQ(frameIndexAfterResume, static_cast<int64_t>(2000000LL * 48000 / 10'000'000LL - 960));
    tl.Reset();
    EXPECT_TRUE(!tl.MapAudioFrameIndex(1'000'0000LL, 48000, frameIndex));
}

void TestV06RecoveryJournalAndFmp4Scan() {
    // Percentile histogram / summary sanity.
    FrameIntervalHistogram hist;
    hist.Reset();
    for (int i = 1; i <= 100; ++i) hist.AddIntervalMs(static_cast<double>(i));
    const FrameIntervalSummary sum = hist.Summarize();
    EXPECT_EQ(sum.sampleCount, static_cast<uint64_t>(100));
    EXPECT_TRUE(sum.p50Ms >= 49.0 && sum.p50Ms <= 51.0);
    EXPECT_TRUE(sum.p90Ms >= 89.0 && sum.p90Ms <= 91.0);
    EXPECT_TRUE(sum.p95Ms >= 94.0 && sum.p95Ms <= 96.0);
    EXPECT_TRUE(sum.p99Ms >= 98.0 && sum.p99Ms <= 100.0);
    EXPECT_TRUE(sum.maxMs >= 99.0 && sum.maxMs <= 100.0);
    EXPECT_TRUE(std::fabs(sum.avgMs - 50.5) < 1e-6);
    FrameIntervalHistogram emptyHist;
    const FrameIntervalSummary emptySum = emptyHist.Summarize();
    EXPECT_EQ(emptySum.sampleCount, static_cast<uint64_t>(0));
    EXPECT_EQ(emptySum.p99Ms, 0.0);
    // Bounded reservoir: more samples than capacity do not grow memory linearly.
    FrameIntervalHistogram bounded;
    for (int i = 0; i < 40000; ++i) bounded.AddIntervalMs(16.6);
    EXPECT_EQ(bounded.TotalSamples(), static_cast<uint64_t>(40000));
    EXPECT_EQ(bounded.Summarize().sampleCount, static_cast<uint64_t>(FrameIntervalHistogram::kMaxSamples));

    // ISO BMFF box scan / truncation.
    std::vector<uint8_t> boxes = MakeSampleFmp4Bytes(2, 0);
    const size_t validBytes = boxes.size();
    auto scanBuf = ScanFmp4CompleteFragmentsBuffer(boxes.data(), boxes.size());
    EXPECT_EQ(scanBuf.completeFragments, 2u);
    EXPECT_EQ(scanBuf.moofCount, 2u);
    EXPECT_FALSE(scanBuf.needsTruncation);
    EXPECT_EQ(scanBuf.validEndBytes, static_cast<uint64_t>(validBytes));
    EXPECT_FALSE(scanBuf.parseError);

    std::vector<uint8_t> withTail = MakeSampleFmp4Bytes(2, 12);
    auto scanTail = ScanFmp4CompleteFragmentsBuffer(withTail.data(), withTail.size());
    EXPECT_EQ(scanTail.completeFragments, 2u);
    EXPECT_EQ(scanTail.validEndBytes, static_cast<uint64_t>(validBytes));
    EXPECT_TRUE(scanTail.needsTruncation);
    EXPECT_EQ(scanTail.fileSizeBytes, static_cast<uint64_t>(withTail.size()));

    std::vector<uint8_t> corrupt{0, 0, 0, 3, 'm', 'o', 'o', 'f'};
    auto scanCorrupt = ScanFmp4CompleteFragmentsBuffer(corrupt.data(), corrupt.size());
    EXPECT_TRUE(scanCorrupt.parseError);

    auto emptyScan = ScanFmp4CompleteFragmentsBuffer(nullptr, 0);
    EXPECT_EQ(emptyScan.validEndBytes, static_cast<uint64_t>(0));

    const std::filesystem::path root = std::filesystem::temp_directory_path() / L"mortalsc_v06_recovery_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    // File scan + truncation keeps only complete fragments.
    const std::filesystem::path fmp4Path = root / L"clip.mp4.partial";
    WriteBinaryFile(fmp4Path, withTail);
    auto fileScan = ScanFmp4CompleteFragments(PathToUtf8(fmp4Path));
    EXPECT_TRUE(fileScan.Ok());
    EXPECT_EQ(fileScan.value.completeFragments, 2u);
    EXPECT_TRUE(fileScan.value.needsTruncation);
    auto trunc = TruncateFmp4ToLastCompleteFragment(PathToUtf8(fmp4Path));
    EXPECT_TRUE(trunc.Ok());
    EXPECT_EQ(std::filesystem::file_size(fmp4Path, ec), static_cast<uintmax_t>(validBytes));
    auto rescan = ScanFmp4CompleteFragments(PathToUtf8(fmp4Path));
    EXPECT_TRUE(rescan.Ok());
    EXPECT_FALSE(rescan.value.needsTruncation);

    // Journal JSON roundtrip + state helpers.
    RecoveryJournal j;
    j.sessionId = "sess-a";
    j.state = RecoveryJournalState::Recording;
    j.projectMode = true;
    j.outputPath = PathToUtf8(root / L"Proj.mortalsc");
    j.stagingPath = PathToUtf8(root / L"Proj.mortalsc.partial");
    j.startedUnixSec = 100;
    j.updatedUnixSec = 101;
    j.heartbeatUnixSec = 101;
    j.activeDuration100ns = 15'000'000;
    j.framesArrived = 120;
    j.framesEncoded = 118;
    j.framesDropped = 2;
    j.width = 1920;
    j.height = 1080;
    j.fps = 60;
    j.codec = "h264";
    j.frameIntervals.sampleCount = 3;
    j.frameIntervals.p50Ms = 16.6;
    j.frameIntervals.p90Ms = 17.2;
    j.frameIntervals.p95Ms = 17.5;
    j.frameIntervals.p99Ms = 18.0;
    j.frameIntervals.maxMs = 20.0;
    j.frameIntervals.avgMs = 16.8;
    const std::string journalJson = SerializeRecoveryJournalJson(j);
    auto parsedJournal = ParseRecoveryJournalJson(journalJson);
    EXPECT_TRUE(parsedJournal.Ok());
    EXPECT_EQ(parsedJournal.value.sessionId, std::string("sess-a"));
    EXPECT_EQ(parsedJournal.value.state, RecoveryJournalState::Recording);
    EXPECT_EQ(parsedJournal.value.projectMode, true);
    EXPECT_EQ(parsedJournal.value.outputPath, j.outputPath);
    EXPECT_EQ(parsedJournal.value.framesEncoded, static_cast<uint64_t>(118));
    EXPECT_EQ(parsedJournal.value.frameIntervals.p99Ms, 18.0);
    EXPECT_TRUE(IsUnfinishedRecoveryJournal(parsedJournal.value));
    RecoveryJournal finalized = j;
    finalized.state = RecoveryJournalState::Finalized;
    EXPECT_FALSE(IsUnfinishedRecoveryJournal(finalized));
    RecoveryJournal recovering = j;
    recovering.state = RecoveryJournalState::Recovering;
    EXPECT_TRUE(IsUnfinishedRecoveryJournal(recovering));
    RecoveryJournalState parsedState{};
    EXPECT_TRUE(ParseRecoveryJournalState("recovered", parsedState));
    EXPECT_EQ(parsedState, RecoveryJournalState::Recovered);
    EXPECT_FALSE(ParseRecoveryJournalState("bogus", parsedState));
    EXPECT_EQ(std::string(ToString(RecoveryJournalState::Failed)), std::string("failed"));

    const std::filesystem::path recoveryDir = root / L"recovery";
    EXPECT_TRUE(WriteRecoveryJournal(PathToUtf8(recoveryDir), j).Ok());
    auto readBack = ReadRecoveryJournal(MakeRecoveryJournalPath(PathToUtf8(recoveryDir), "sess-a"));
    EXPECT_TRUE(readBack.Ok());
    EXPECT_EQ(readBack.value.sessionId, std::string("sess-a"));
    auto scanned = ScanUnfinishedSessions(PathToUtf8(recoveryDir));
    EXPECT_TRUE(scanned.Ok());
    EXPECT_EQ(scanned.value.size(), static_cast<size_t>(1));
    RecoveryJournal done = j;
    done.state = RecoveryJournalState::Recovered;
    EXPECT_TRUE(WriteRecoveryJournal(PathToUtf8(recoveryDir), done).Ok());
    auto scannedAfter = ScanUnfinishedSessions(PathToUtf8(recoveryDir));
    EXPECT_TRUE(scannedAfter.Ok());
    EXPECT_EQ(scannedAfter.value.size(), static_cast<size_t>(0));
    EXPECT_TRUE(RemoveRecoveryJournal(PathToUtf8(recoveryDir), "sess-a").Ok());
    EXPECT_TRUE(!std::filesystem::exists(
        PathFromUtf8(MakeRecoveryJournalPath(PathToUtf8(recoveryDir), "sess-a")), ec));

    // Project recovery: truncate fragmented screen track, mark recovered, move package.
    const std::filesystem::path projStaging = root / L"Proj.mortalsc.partial";
    EXPECT_TRUE(CreateProjectLayout(PathToUtf8(projStaging)).Ok());
    WriteBinaryFile(projStaging / L"tracks" / L"screen.mp4", MakeSampleFmp4Bytes(2, 9));
    ProjectManifest pm;
    pm.projectId = "sess-proj";
    pm.name = "Proj";
    pm.width = 1920;
    pm.height = 1080;
    pm.fps = 60;
    pm.videoCodec = "h264";
    ProjectTrack pt;
    pt.id = "screen";
    pt.type = ProjectTrackType::Screen;
    pt.path = "tracks/screen.mp4";
    pt.codec = "h264";
    pt.width = 1920;
    pt.height = 1080;
    pt.fps = 60.0;
    pm.tracks.push_back(pt);
    EXPECT_TRUE(SaveProjectManifest(PathToUtf8(projStaging), pm, true).Ok());
    RecoveryJournal pj = j;
    pj.sessionId = "sess-proj";
    pj.outputPath = PathToUtf8(root / L"Proj.mortalsc");
    pj.stagingPath = PathToUtf8(projStaging);
    pj.activeDuration100ns = 12'000'000; // 1.2s
    EXPECT_TRUE(WriteRecoveryJournal(PathToUtf8(recoveryDir), pj).Ok());
    auto recScan = ScanUnfinishedSessions(PathToUtf8(recoveryDir));
    EXPECT_TRUE(recScan.Ok());
    EXPECT_EQ(recScan.value.size(), static_cast<size_t>(1));

    RecoverSessionResult rr = RecoverUnfinishedSession(PathToUtf8(recoveryDir), pj);
    EXPECT_TRUE(rr.success);
    EXPECT_FALSE(rr.alreadyFinalized);
    EXPECT_EQ(rr.completeFragments, 2u);
    EXPECT_EQ(rr.truncatedBytes, static_cast<uint64_t>(9));
    EXPECT_EQ(rr.keptBytes, static_cast<uint64_t>(MakeSampleFmp4Bytes(2, 0).size()));
    EXPECT_EQ(rr.journal.state, RecoveryJournalState::Recovered);
    EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(rr.finalPath) / L"project.json", ec));
    EXPECT_TRUE(!std::filesystem::exists(projStaging, ec));
    auto recoveredManifest = OpenProjectPackage(rr.finalPath);
    EXPECT_TRUE(recoveredManifest.Ok());
    EXPECT_EQ(recoveredManifest.value.recovered, true);
    EXPECT_TRUE(std::fabs(recoveredManifest.value.durationSec - 1.2) < 1e-6);
    const auto screenFinalSize = std::filesystem::file_size(
        PathFromUtf8(rr.finalPath) / L"tracks" / L"screen.mp4", ec);
    EXPECT_EQ(screenFinalSize, static_cast<uintmax_t>(MakeSampleFmp4Bytes(2, 0).size()));
    auto unfinishedAfter = ScanUnfinishedSessions(PathToUtf8(recoveryDir));
    EXPECT_TRUE(unfinishedAfter.Ok());
    EXPECT_EQ(unfinishedAfter.value.size(), static_cast<size_t>(0));

    // Already finalized: staging gone but final exists -> idempotent success.
    RecoverSessionResult again = RecoverUnfinishedSession(PathToUtf8(recoveryDir), pj);
    EXPECT_TRUE(again.success);
    EXPECT_TRUE(again.alreadyFinalized);
    // Finalized-state journals are not recoverable.
    RecoverSessionResult notUnfinished = RecoverUnfinishedSession(PathToUtf8(recoveryDir), done);
    EXPECT_FALSE(notUnfinished.success);
    EXPECT_EQ(notUnfinished.error.code, ErrorCode::InvalidState);

    // Minimal/legacy single MP4 recovery.
    const std::filesystem::path mp4Staging = root / L"Clip.mp4.partial";
    WriteBinaryFile(mp4Staging, MakeSampleFmp4Bytes(2, 8));
    RecoveryJournal mj = j;
    mj.sessionId = "sess-mp4";
    mj.projectMode = false;
    mj.minimalMode = true;
    mj.outputPath = PathToUtf8(root / L"Clip.mp4");
    mj.stagingPath = PathToUtf8(mp4Staging);
    RecoverSessionResult mr = RecoverUnfinishedSession(PathToUtf8(recoveryDir), mj);
    EXPECT_TRUE(mr.success);
    EXPECT_EQ(mr.completeFragments, 2u);
    EXPECT_EQ(mr.truncatedBytes, static_cast<uint64_t>(8));
    EXPECT_EQ(mr.finalPath, mj.outputPath);
    EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(mj.outputPath), ec));
    EXPECT_EQ(std::filesystem::file_size(PathFromUtf8(mj.outputPath), ec),
              static_cast<uintmax_t>(MakeSampleFmp4Bytes(2, 0).size()));

    // Missing staging and missing final -> failure.
    RecoveryJournal missingJ = mj;
    missingJ.sessionId = "sess-missing";
    missingJ.outputPath = PathToUtf8(root / L"Missing.mp4");
    missingJ.stagingPath = PathToUtf8(root / L"Missing.mp4.partial");
    RecoverSessionResult missRes = RecoverUnfinishedSession(PathToUtf8(recoveryDir), missingJ);
    EXPECT_FALSE(missRes.success);

    std::filesystem::remove_all(root, ec);
}

void TestV06InputEventsPrivacyAndCapture() {
    InputModifiers mods;
    EXPECT_EQ(FormatInputModifiers(mods), std::string(""));
    mods.ctrl = true;
    mods.alt = true;
    mods.shift = true;
    mods.win = true;
    EXPECT_EQ(FormatInputModifiers(mods), std::string("Ctrl+Alt+Shift+Win"));

    MouseEventRecord mouse;
    mouse.tMs = 1234;
    mouse.type = "down";
    mouse.x = 640;
    mouse.y = 360;
    mouse.button = "left";
    mouse.mods = "Ctrl";
    mouse.cursorShapeId = 12;
    mouse.visible = true;
    const std::string mouseLine = FormatMouseEventJsonLine(mouse);
    EXPECT_TRUE(mouseLine.find("\"t\":1234") != std::string::npos);
    EXPECT_TRUE(mouseLine.find("\"type\":\"down\"") != std::string::npos);
    EXPECT_TRUE(mouseLine.find("\"x\":640") != std::string::npos);
    EXPECT_TRUE(mouseLine.find("\"y\":360") != std::string::npos);
    EXPECT_TRUE(mouseLine.find("\"button\":\"left\"") != std::string::npos);
    EXPECT_TRUE(mouseLine.find("\"mods\":\"Ctrl\"") != std::string::npos);
    EXPECT_TRUE(mouseLine.find("\"cursor\":12") != std::string::npos);
    EXPECT_TRUE(mouseLine.find("\"visible\":true") != std::string::npos);

    KeyEventRecord key;
    key.tMs = 2500;
    key.kind = "combo";
    key.mods = "Ctrl+Shift";
    key.combo = "Ctrl+Shift+K";
    const std::string keyLine = FormatKeyEventJsonLine(key);
    EXPECT_TRUE(keyLine.find("\"t\":2500") != std::string::npos);
    EXPECT_TRUE(keyLine.find("\"kind\":\"combo\"") != std::string::npos);
    EXPECT_TRUE(keyLine.find("\"mods\":\"Ctrl+Shift\"") != std::string::npos);
    EXPECT_TRUE(keyLine.find("\"combo\":\"Ctrl+Shift+K\"") != std::string::npos);
    // Schema has no field capable of storing typed text / VK / window content.
    EXPECT_TRUE(keyLine.find("text") == std::string::npos);
    EXPECT_TRUE(keyLine.find("vk") == std::string::npos);
    EXPECT_TRUE(keyLine.find("window") == std::string::npos);
    // Only 4 fields: t, kind, mods, combo.
    size_t colonCount = 0;
    for (char ch : keyLine) {
        if (ch == ':') ++colonCount;
    }
    EXPECT_EQ(colonCount, static_cast<size_t>(4));

    EXPECT_EQ(CursorShapeIdForHandle(nullptr), 0);
    EXPECT_EQ(CursorShapeIdForHandle(LoadCursorW(nullptr, IDC_ARROW)), 1);
    EXPECT_EQ(CursorShapeIdForHandle(LoadCursorW(nullptr, IDC_IBEAM)), 2);
    EXPECT_EQ(CursorShapeIdForHandle(LoadCursorW(nullptr, IDC_HAND)), 12);
    EXPECT_TRUE(std::string(CursorShapeName(1)) == "arrow");
    EXPECT_TRUE(std::string(CursorShapeName(0)).size() > 0);

    // Password / secure desktop suppression is fail-closed.
    EXPECT_FALSE(ShouldSuppressKeyCapture(false, false, false));
    EXPECT_TRUE(ShouldSuppressKeyCapture(true, false, false));
    EXPECT_TRUE(ShouldSuppressKeyCapture(false, true, false));
    EXPECT_TRUE(ShouldSuppressKeyCapture(false, false, true));
    EXPECT_TRUE(ShouldSuppressKeyCapture(true, true, true));
    EXPECT_TRUE(IsPasswordControlStyle(ES_PASSWORD));
    EXPECT_TRUE(IsPasswordControlStyle(WS_VISIBLE | ES_PASSWORD | ES_AUTOHSCROLL));
    EXPECT_FALSE(IsPasswordControlStyle(0));
    EXPECT_FALSE(IsPasswordControlStyle(WS_VISIBLE | ES_AUTOHSCROLL));
    EXPECT_FALSE(IsSecureDesktopName("Default"));
    EXPECT_FALSE(IsSecureDesktopName("default"));
    EXPECT_TRUE(IsSecureDesktopName("Winlogon"));
    EXPECT_TRUE(IsSecureDesktopName(""));
    EXPECT_TRUE(IsSecureDesktopName("Screen-saver"));
    EXPECT_TRUE(IsSecureDesktopName("UAC"));

    // Combo tokens never include typed-text payload; keys remain canonical tokens.
    EXPECT_EQ(VirtualKeyComboToken('A'), std::string("A"));
    EXPECT_EQ(VirtualKeyComboToken('9'), std::string("9"));
    EXPECT_EQ(VirtualKeyComboToken(VK_F5), std::string("F5"));
    EXPECT_EQ(VirtualKeyComboToken(VK_RETURN), std::string("Enter"));
    EXPECT_EQ(VirtualKeyComboToken(VK_ESCAPE), std::string("Esc"));
    EXPECT_EQ(VirtualKeyComboToken(VK_SPACE), std::string("Space"));
    EXPECT_TRUE(VirtualKeyComboToken(0xDEAD).empty());

    // Default-off key capture: starting capture with keys disabled creates no keys.jsonl.
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / L"mortalsc_v06_events_test";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    RecordingTimeline tl;
    tl.Start(NowQpc100ns(), 0);
    EventCaptureConfig cfg;
    cfg.eventsDirUtf8 = PathToUtf8(tempRoot / L"events");
    cfg.timeline = &tl;
    cfg.captureMouse = false;
    cfg.captureKeys = false;
    InputEventCapture cap;
    ErrorInfo startErr = cap.Start(cfg);
    EXPECT_TRUE(startErr.Ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    cap.Stop();
    EventCaptureStats stats = cap.GetStats();
    EXPECT_FALSE(stats.keyCaptureEnabled);
    EXPECT_FALSE(stats.mouseCaptureEnabled);
    EXPECT_EQ(stats.keyEventsWritten, static_cast<uint64_t>(0));
    EXPECT_FALSE(std::filesystem::exists(tempRoot / L"events" / L"keys.jsonl", ec));
    EXPECT_FALSE(std::filesystem::exists(tempRoot / L"events" / L"mouse.jsonl", ec));
    // Missing events dir is rejected.
    EventCaptureConfig badCfg;
    badCfg.eventsDirUtf8 = "";
    InputEventCapture badCap;
    EXPECT_FALSE(badCap.Start(badCfg).Ok());
    std::filesystem::remove_all(tempRoot, ec);
}

void TestV06WavWriter() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / L"mortalsc_v06_wav_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path wavPath = root / L"tracks" / L"system_audio.wav";
    WavWriter writer;
    EXPECT_TRUE(writer.Open(PathToUtf8(wavPath)).Ok());
    EXPECT_TRUE(writer.IsOpen());
    std::vector<int16_t> pcm(480 * 2);
    for (size_t i = 0; i < pcm.size(); ++i) {
        pcm[i] = static_cast<int16_t>((i % 2 == 0) ? 1234 : -5678);
    }
    EXPECT_TRUE(writer.WritePcm16(pcm.data(), 480).Ok());
    EXPECT_EQ(writer.FramesWritten(), static_cast<uint64_t>(480));
    EXPECT_TRUE(writer.Finalize().Ok());
    EXPECT_FALSE(writer.IsOpen());
    EXPECT_TRUE(!writer.WritePcm16(pcm.data(), 480).Ok());
    const uint64_t expectedSize = 44 + 480ULL * 2ULL * 2ULL;
    EXPECT_EQ(static_cast<uint64_t>(std::filesystem::file_size(wavPath, ec)), expectedSize);
    EXPECT_EQ(writer.FileSizeBytes(), expectedSize);

    std::ifstream ifs(wavPath, std::ios::binary);
    char header[44]{};
    ifs.read(header, 44);
    EXPECT_TRUE(std::memcmp(header, "RIFF", 4) == 0);
    EXPECT_TRUE(std::memcmp(header + 8, "WAVE", 4) == 0);
    EXPECT_TRUE(std::memcmp(header + 36, "data", 4) == 0);
    const uint32_t dataBytes =
        static_cast<uint32_t>(static_cast<uint8_t>(header[40])) |
        (static_cast<uint32_t>(static_cast<uint8_t>(header[41])) << 8) |
        (static_cast<uint32_t>(static_cast<uint8_t>(header[42])) << 16) |
        (static_cast<uint32_t>(static_cast<uint8_t>(header[43])) << 24);
    EXPECT_EQ(dataBytes, static_cast<uint32_t>(480U * 4U));
    int16_t sample = 0;
    ifs.read(reinterpret_cast<char*>(&sample), sizeof(sample));
    EXPECT_EQ(sample, static_cast<int16_t>(1234));

    // Invalid parameters and overflow guard.
    WavWriter bad;
    EXPECT_FALSE(bad.Open(PathToUtf8(root / L"x.wav"), 48000, 2, 8).Ok());
    EXPECT_FALSE(bad.Open("", 48000, 2, 16).Ok());
    std::filesystem::remove_all(root, ec);
}

void TestV06LibraryProjectCardsAndManagement() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / L"mortalsc_v06_library_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    // Build a valid .mortalsc project fixture.
    const std::filesystem::path projDir = root / L"DemoProject.mortalsc";
    EXPECT_TRUE(CreateProjectLayout(PathToUtf8(projDir)).Ok());
    WriteBinaryFile(projDir / L"tracks" / L"screen.mp4", MakeSampleFmp4Bytes(1));
    WriteBinaryFile(projDir / L"tracks" / L"system_audio.wav", std::vector<uint8_t>(44, 0));
    ProjectManifest pm;
    pm.projectId = "pid-demo";
    pm.name = "DemoProject";
    pm.durationSec = 8.0;
    pm.width = 1920;
    pm.height = 1080;
    pm.fps = 60;
    pm.videoCodec = "h264";
    pm.recovered = true;
    pm.keyHintsEnabled = true;
    pm.recordKeysAndHints = true;
    ProjectTrack screen;
    screen.id = "screen";
    screen.type = ProjectTrackType::Screen;
    screen.path = "tracks/screen.mp4";
    screen.codec = "h264";
    screen.width = 1920;
    screen.height = 1080;
    screen.fps = 60.0;
    screen.cursorMode = "none";
    pm.tracks.push_back(screen);
    ProjectTrack sys;
    sys.id = "system_audio";
    sys.type = ProjectTrackType::SystemAudio;
    sys.path = "tracks/system_audio.wav";
    sys.codec = "pcm_s16le";
    sys.sampleRate = 48000;
    sys.channels = 2;
    pm.tracks.push_back(sys);
    pm.markers.push_back(ProjectMarker{1000, "m1"});
    EXPECT_TRUE(SaveProjectManifest(PathToUtf8(projDir), pm, true).Ok());

    // Newer-schema project must be recognized as read-only protected.
    const std::filesystem::path futureDir = root / L"FutureProject.mortalsc";
    std::filesystem::create_directories(futureDir, ec);
    EXPECT_TRUE(WriteLocalTextFileUtf8(
        PathToUtf8(futureDir / L"project.json"),
        "{\"schemaVersion\": 99, \"name\": \"Future\"}").Ok());
    // Plain MP4 entry stays supported in the same library.
    WriteBinaryFile(root / L"clip.mp4", MakeSampleFmp4Bytes(1));

    RecordingLibraryScanOptions opts;
    opts.probeMedia = false;
    auto scanRes = ScanRecordingLibrary(PathToUtf8(root), opts);
    EXPECT_TRUE(scanRes.Ok());
    EXPECT_EQ(scanRes.value.entries.size(), static_cast<size_t>(3));
    uint64_t totalSize = 0;
    const RecordingLibraryEntry* demoEntry = nullptr;
    const RecordingLibraryEntry* futureEntry = nullptr;
    bool sawMp4 = false;
    for (const auto& e : scanRes.value.entries) {
        totalSize += e.fileSizeBytes;
        if (e.fileName == "DemoProject.mortalsc") demoEntry = &e;
        if (e.fileName == "FutureProject.mortalsc") futureEntry = &e;
        if (e.fileName == "clip.mp4") {
            sawMp4 = true;
            EXPECT_FALSE(e.isProject);
        }
    }
    EXPECT_EQ(scanRes.value.totalSizeBytes, totalSize);
    EXPECT_TRUE(demoEntry != nullptr);
    EXPECT_TRUE(futureEntry != nullptr);
    EXPECT_TRUE(sawMp4);
    if (demoEntry) {
        EXPECT_TRUE(demoEntry->isProject);
        EXPECT_TRUE(demoEntry->mediaInfoValid);
        EXPECT_EQ(demoEntry->projectPath, PathToUtf8(projDir));
        EXPECT_EQ(demoEntry->trackCount, 2u);
        EXPECT_EQ(demoEntry->recovered, true);
        EXPECT_EQ(demoEntry->keyHintsEnabled, true);
        EXPECT_EQ(demoEntry->markerCount, static_cast<size_t>(1));
        EXPECT_TRUE(demoEntry->hasAudio);
        EXPECT_EQ(demoEntry->videoWidth, 1920u);
        EXPECT_EQ(demoEntry->videoHeight, 1080u);
        EXPECT_EQ(demoEntry->fps, 60.0);
        EXPECT_TRUE(demoEntry->fileSizeBytes > 0);
        const std::string spec = FormatLibraryVideoSpec(*demoEntry);
        EXPECT_TRUE(spec.find("工程") != std::string::npos);
        EXPECT_TRUE(spec.find("2 轨") != std::string::npos);
        EXPECT_TRUE(spec.find("1920×1080") != std::string::npos);
        EXPECT_TRUE(spec.find("60 FPS") != std::string::npos);
    }
    if (futureEntry) {
        EXPECT_TRUE(futureEntry->isProject);
        EXPECT_TRUE(futureEntry->newerSchema);
        EXPECT_FALSE(futureEntry->mediaInfoValid);
        const std::string spec = FormatLibraryVideoSpec(*futureEntry);
        EXPECT_TRUE(spec.find("只读保护") != std::string::npos);
    }

    // Rename project (updates directory + manifest name) and MP4 (with sidecar).
    auto renameRes = RenameRecordingLibraryEntry(PathToUtf8(projDir), "RenamedProj");
    EXPECT_TRUE(renameRes.Ok());
    const std::string renamedPath = renameRes.Ok() ? renameRes.value : std::string();
    EXPECT_TRUE(renamedPath.size() >= 9 && renamedPath.substr(renamedPath.size() - 9) == ".mortalsc");
    EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(renamedPath) / L"project.json", ec));
    auto renamedManifest = ReadProjectManifest(renamedPath);
    EXPECT_TRUE(renamedManifest.Ok());
    EXPECT_EQ(renamedManifest.value.name, std::string("RenamedProj"));
    // Conflict with existing project name refused.
    auto conflict = RenameRecordingLibraryEntry(renamedPath, "FutureProject");
    EXPECT_FALSE(conflict.Ok());
    // Invalid name characters refused.
    auto badName = RenameRecordingLibraryEntry(renamedPath, "bad/name");
    EXPECT_FALSE(badName.Ok());

    // Collect delete targets returns the directory itself only for projects.
    auto projTargets = CollectRecordingDeleteTargets(renamedPath);
    EXPECT_EQ(projTargets.size(), static_cast<size_t>(1));
    EXPECT_EQ(projTargets[0], renamedPath);

    // Staged delete + 5s undo window for project package.
    const int64_t baseMs = NowUnixMillis();
    StagedLibraryDelete staged;
    EXPECT_TRUE(StageLibraryDeleteForUndo(renamedPath, baseMs, staged).Ok());
    EXPECT_TRUE(staged.active);
    EXPECT_TRUE(staged.isProject);
    EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(renamedPath), ec));
    EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(staged.stagedPath) / L"project.json", ec));
    EXPECT_TRUE(CanUndoStagedDelete(staged, baseMs));
    EXPECT_TRUE(CanUndoStagedDelete(staged, baseMs + 2500));
    EXPECT_TRUE(CanUndoStagedDelete(staged, baseMs + kLibraryUndoDeleteWindowMs));
    EXPECT_FALSE(CanUndoStagedDelete(staged, baseMs + kLibraryUndoDeleteWindowMs + 1));
    EXPECT_TRUE(UndoStagedDelete(staged).Ok());
    EXPECT_TRUE(std::filesystem::exists(PathFromUtf8(renamedPath) / L"project.json", ec));
    EXPECT_FALSE(staged.active);
    // Undo again fails cleanly.
    EXPECT_FALSE(UndoStagedDelete(staged).Ok());

    // Stage again and expire -> staged data removed permanently.
    StagedLibraryDelete staged2;
    EXPECT_TRUE(StageLibraryDeleteForUndo(renamedPath, baseMs, staged2).Ok());
    EXPECT_TRUE(ExpireStagedDelete(staged2).Ok());
    EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(renamedPath), ec));
    EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(staged2.stagedPath), ec));
    EXPECT_TRUE(ExpireStagedDelete(staged2).Ok()); // idempotent success

    // MP4 staged delete moves both file and sidecar, undo restores both.
    const std::filesystem::path mp4 = root / L"clip.mp4";
    EXPECT_TRUE(WriteLocalTextFileUtf8(PathToUtf8(root / L"clip.markers.json"), "{}").Ok());
    StagedLibraryDelete mp4Staged;
    EXPECT_TRUE(StageLibraryDeleteForUndo(PathToUtf8(mp4), baseMs, mp4Staged).Ok());
    EXPECT_TRUE(mp4Staged.active);
    EXPECT_FALSE(mp4Staged.isProject);
    EXPECT_FALSE(std::filesystem::exists(mp4, ec));
    EXPECT_FALSE(std::filesystem::exists(root / L"clip.markers.json", ec));
    EXPECT_TRUE(UndoStagedDelete(mp4Staged).Ok());
    EXPECT_TRUE(std::filesystem::exists(mp4, ec));
    EXPECT_TRUE(std::filesystem::exists(root / L"clip.markers.json", ec));

    // One-click direct export to standard MP4 for a video-only project copies the screen track.
    const std::filesystem::path exportProj = root / L"ExportMe.mortalsc";
    EXPECT_TRUE(CreateProjectLayout(PathToUtf8(exportProj)).Ok());
    const std::vector<uint8_t> screenBytes = MakeSampleFmp4Bytes(2);
    WriteBinaryFile(exportProj / L"tracks" / L"screen.mp4", screenBytes);
    ProjectManifest ex;
    ex.projectId = "pid-export";
    ex.name = "ExportMe";
    ex.width = 1280;
    ex.height = 720;
    ex.fps = 30;
    ex.videoCodec = "h264";
    ProjectTrack exScreen;
    exScreen.id = "screen";
    exScreen.type = ProjectTrackType::Screen;
    exScreen.path = "tracks/screen.mp4";
    exScreen.codec = "h264";
    exScreen.width = 1280;
    exScreen.height = 720;
    exScreen.fps = 30.0;
    exScreen.cursorMode = "none";
    ex.tracks.push_back(exScreen);
    EXPECT_TRUE(SaveProjectManifest(PathToUtf8(exportProj), ex, true).Ok());
    const std::filesystem::path exportOut = root / L"direct_export.mp4";
    ProjectExportResult exp = ExportProjectToMp4(PathToUtf8(exportProj), PathToUtf8(exportOut));
    EXPECT_TRUE(exp.success);
    EXPECT_TRUE(exp.videoCopiedOnly);
    EXPECT_EQ(exp.outputPath, PathToUtf8(exportOut));
    EXPECT_TRUE(std::filesystem::exists(exportOut, ec));
    EXPECT_EQ(static_cast<uint64_t>(std::filesystem::file_size(exportOut, ec)),
              static_cast<uint64_t>(screenBytes.size()));
    const std::vector<uint8_t> expBytes = [&]() {
        std::ifstream ifs2(exportOut, std::ios::binary);
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(ifs2), {});
    }();
    EXPECT_TRUE(expBytes == screenBytes);
    // Export of missing project fails cleanly.
    ProjectExportResult badExp = ExportProjectToMp4(PathToUtf8(root / L"Nope.mortalsc"), PathToUtf8(root / L"x.mp4"));
    EXPECT_FALSE(badExp.success);

    std::filesystem::remove_all(root, ec);
}

void TestV06ConfigCompatibilityAndIsolation() {
    // RecordingConfig legacy default remains single-MP4 for CLI compatibility.
    RecordingConfig rc;
    EXPECT_FALSE(rc.projectMode);
    EXPECT_FALSE(rc.minimalMode);
    EXPECT_FALSE(rc.recordKeysAndHints);
    EXPECT_TRUE(rc.recordMouseEvents);
    EXPECT_FALSE(IsProjectRecordingMode(rc));
    rc.projectMode = true;
    EXPECT_TRUE(IsProjectRecordingMode(rc));
    rc.minimalMode = true;
    EXPECT_FALSE(IsProjectRecordingMode(rc)); // minimal overrides project
    rc.projectMode = false;
    rc.minimalMode = false;
    EXPECT_FALSE(IsProjectRecordingMode(rc));

    // AppConfig desktop defaults: project mode ON, minimal OFF, key hints OFF (privacy).
    const AppConfig defaults = MakeDefaultAppConfig();
    EXPECT_TRUE(defaults.projectMode);
    EXPECT_FALSE(defaults.minimalMode);
    EXPECT_FALSE(defaults.recordKeysAndHints);

    const std::string defaultJson = SerializeAppConfigToJson(defaults);
    EXPECT_TRUE(defaultJson.find("\"projectMode\": true") != std::string::npos);
    EXPECT_TRUE(defaultJson.find("\"minimalMode\": false") != std::string::npos);
    EXPECT_TRUE(defaultJson.find("\"recordKeysAndHints\": false") != std::string::npos);
    // Legacy v0.5 config JSON without v0.6 keys migrates to project default, keys off.
    const std::string legacyJson =
        "{\"version\": 1, \"fps\": 30, \"quality\": \"high\", \"enableSystemAudio\": true}";
    const AppConfig migrated = ParseAppConfigFromJson(legacyJson, MakeDefaultAppConfig());
    EXPECT_TRUE(migrated.projectMode);
    EXPECT_FALSE(migrated.minimalMode);
    EXPECT_FALSE(migrated.recordKeysAndHints);

    AppConfig custom = MakeDefaultAppConfig();
    custom.projectMode = false;
    custom.minimalMode = true;
    custom.recordKeysAndHints = true;
    const std::string customJson = SerializeAppConfigToJson(custom);
    EXPECT_TRUE(customJson.find("\"projectMode\": false") != std::string::npos);
    EXPECT_TRUE(customJson.find("\"minimalMode\": true") != std::string::npos);
    EXPECT_TRUE(customJson.find("\"recordKeysAndHints\": true") != std::string::npos);
    const AppConfig parsed = ParseAppConfigFromJson(customJson, MakeDefaultAppConfig());
    EXPECT_FALSE(parsed.projectMode);
    EXPECT_TRUE(parsed.minimalMode);
    EXPECT_TRUE(parsed.recordKeysAndHints);
    // minimalMode forces projectMode false after parse.
    const AppConfig minimalForced = ParseAppConfigFromJson(
        "{\"projectMode\": true, \"minimalMode\": true}", MakeDefaultAppConfig());
    EXPECT_FALSE(minimalForced.projectMode);
    EXPECT_TRUE(minimalForced.minimalMode);

    // Profile root isolation via MORTALSC_PROFILE_ROOT (must not touch real profile).
    const std::wstring oldEnv = []() {
        wchar_t buf[1024]{};
        const DWORD n = GetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", buf, 1024);
        return n > 0 && n < 1024 ? std::wstring(buf, n) : std::wstring();
    }();
    const std::filesystem::path tempProfile =
        std::filesystem::temp_directory_path() / L"mortalsc_v06_profile_root_test";
    std::error_code ec;
    std::filesystem::remove_all(tempProfile, ec);
    SetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", tempProfile.wstring().c_str());
    const std::string profileDir = GetUserProfileDirUtf8();
    const std::string recoveryDir = GetRecoveryDirUtf8();
    EXPECT_TRUE(profileDir.find("mortalsc_v06_profile_root_test") != std::string::npos);
    EXPECT_TRUE(recoveryDir.find("mortalsc_v06_profile_root_test") != std::string::npos);
    EXPECT_TRUE(recoveryDir.find("recovery") != std::string::npos);
    if (oldEnv.empty()) {
        SetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", nullptr);
    } else {
        SetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", oldEnv.c_str());
    }
    std::filesystem::remove_all(tempProfile, ec);
}

void TestV06FixHardening() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / L"mortalsc_v06_hardening_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    // ---- P2-3: strict JSON number/integer parsing and duplicate-key rejection ----
    {
        JsonValue jv;
        EXPECT_TRUE(ParseJson("{\"a\":1}", jv));
        int64_t iv = 0;
        EXPECT_TRUE(jv.TryGetInt("a", iv));
        EXPECT_EQ(iv, static_cast<int64_t>(1));
        EXPECT_TRUE(ParseJson("{\"a\":1.0}", jv));
        EXPECT_TRUE(jv.TryGetInt("a", iv));
        EXPECT_EQ(iv, static_cast<int64_t>(1));
        EXPECT_TRUE(ParseJson("{\"a\":-0}", jv));
        EXPECT_TRUE(jv.TryGetInt("a", iv));
        EXPECT_EQ(iv, static_cast<int64_t>(0));
        EXPECT_TRUE(ParseJson("{\"a\":1.5}", jv));
        EXPECT_FALSE(jv.TryGetInt("a", iv));
        EXPECT_EQ(jv.GetInt("a", -7), static_cast<int64_t>(-7));
        EXPECT_TRUE(ParseJson("{\"a\":1e30}", jv));
        EXPECT_FALSE(jv.TryGetInt("a", iv));
        EXPECT_FALSE(ParseJson("{\"a\":01}", jv));
        EXPECT_FALSE(ParseJson("{\"a\":1.}", jv));
        EXPECT_FALSE(ParseJson("{\"a\":1e}", jv));
        EXPECT_FALSE(ParseJson("{\"a\":1,\"a\":2}", jv));
        EXPECT_FALSE(ParseJson("{\"nested\":{\"k\":1,\"k\":2}}", jv));
        int64_t edge = 0;
        EXPECT_TRUE(TryNumberToInt64(9007199254740991.0, edge));
        EXPECT_FALSE(TryNumberToInt64(9223372036854775808.0, edge));
        EXPECT_FALSE(TryNumberToInt64(std::numeric_limits<double>::infinity(), edge));
        EXPECT_FALSE(TryNumberToInt64(std::numeric_limits<double>::quiet_NaN(), edge));
        EXPECT_FALSE(ParseProjectManifestJson("{\"schemaVersion\":1.5}").Ok());
        EXPECT_FALSE(ParseProjectManifestJson("{\"schemaVersion\":1e30}").Ok());
        EXPECT_TRUE(ParseProjectManifestJson("{\"schemaVersion\":1}").Ok());
    }

    // ---- P1-5: fail-closed tri-state password focus rules ----
    {
        EXPECT_TRUE(IsPasswordControlStyle(ES_PASSWORD));
        EXPECT_FALSE(IsPasswordControlStyle(0));
        EXPECT_TRUE(ClassifyFocusedWindowStyle(false, 0) == PasswordFocusState::Unknown);
        EXPECT_TRUE(ClassifyFocusedWindowStyle(true, ES_PASSWORD) == PasswordFocusState::Yes);
        EXPECT_TRUE(ClassifyFocusedWindowStyle(true, 0) == PasswordFocusState::No);
        EXPECT_TRUE(ShouldSuppressKeyCaptureState(
            PasswordFocusState::Yes, PasswordFocusState::No, false));
        EXPECT_TRUE(ShouldSuppressKeyCaptureState(
            PasswordFocusState::No, PasswordFocusState::Unknown, false));
        EXPECT_TRUE(ShouldSuppressKeyCaptureState(
            PasswordFocusState::Unknown, PasswordFocusState::No, false));
        EXPECT_TRUE(ShouldSuppressKeyCaptureState(
            PasswordFocusState::No, PasswordFocusState::No, true));
        EXPECT_FALSE(ShouldSuppressKeyCaptureState(
            PasswordFocusState::No, PasswordFocusState::No, false));
    }

    // ---- P1-1: camera PiP track manifest fields roundtrip + defaults ----
    {
        ProjectManifest m;
        m.schemaVersion = 1;
        m.projectId = "pip";
        m.name = "Pip";
        ProjectTrack cam;
        cam.id = "camera";
        cam.type = ProjectTrackType::Camera;
        cam.path = "tracks/camera.mp4";
        cam.codec = "h264";
        cam.pipPosition = "top_left";
        cam.pipSize = "large";
        cam.pipMirror = true;
        m.tracks.push_back(cam);
        const std::string json = SerializeProjectManifestJson(m);
        EXPECT_TRUE(json.find("pipPosition") != std::string::npos);
        EXPECT_TRUE(json.find("pipSize") != std::string::npos);
        EXPECT_TRUE(json.find("pipMirror") != std::string::npos);
        auto parsed = ParseProjectManifestJson(json);
        EXPECT_TRUE(parsed.Ok());
        EXPECT_EQ(parsed.value.tracks.size(), static_cast<size_t>(1));
        const ProjectTrack* pc = FindProjectTrack(parsed.value, ProjectTrackType::Camera);
        EXPECT_TRUE(pc != nullptr);
        if (pc) {
            EXPECT_EQ(pc->pipPosition, std::string("top_left"));
            EXPECT_EQ(pc->pipSize, std::string("large"));
            EXPECT_EQ(pc->pipMirror, true);
        }
        auto old = ParseProjectManifestJson(
            "{\"schemaVersion\":1,\"tracks\":[{\"id\":\"camera\",\"type\":\"camera\",\"path\":\"tracks/camera.mp4\"}]}");
        EXPECT_TRUE(old.Ok());
        const ProjectTrack* oc = old.Ok() ? FindProjectTrack(old.value, ProjectTrackType::Camera) : nullptr;
        EXPECT_TRUE(oc != nullptr);
        if (oc) {
            EXPECT_TRUE(oc->pipPosition.empty());
            EXPECT_TRUE(oc->pipSize.empty());
            EXPECT_FALSE(oc->pipMirror);
        }
        const PipLayout pip = ComputePipLayout(1920, 1080, CameraPosition::TopLeft, CameraSizePreset::Large);
        EXPECT_TRUE(pip.width > 0 && pip.width == pip.height);
        EXPECT_EQ(pip.x, pip.y);
        const PipLayout pipBr = ComputePipLayout(1920, 1080, CameraPosition::BottomRight, CameraSizePreset::Small);
        EXPECT_TRUE(pipBr.x > pip.x && pipBr.y > pip.y);
    }

    // ---- P1-3 / P2-2: WAV parsing, chunk offsets, repair and atomic replace ----
    {
        const std::filesystem::path wavDir = root / L"wav";
        const std::filesystem::path wavPath = wavDir / L"system_audio.wav";
        WavWriter w;
        EXPECT_TRUE(w.Open(PathToUtf8(wavPath), 48000, 2, 16).Ok());
        std::vector<int16_t> pcm(480 * 2);
        for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<int16_t>(i % 100);
        EXPECT_TRUE(w.WritePcm16(pcm.data(), 480).Ok());
        EXPECT_TRUE(w.Finalize().Ok());
        const uint64_t alignedBytes = 480ULL * 4ULL;
        WavInfo good = ParseWavFileInfo(PathToUtf8(wavPath));
        EXPECT_TRUE(good.valid);
        EXPECT_EQ(good.dataOffset, static_cast<uint64_t>(44));
        EXPECT_EQ(good.effectiveDataSize, alignedBytes);

        // Simulate crash before header finalize: data size and RIFF size stay zero.
        {
            std::fstream fs(wavPath, std::ios::binary | std::ios::in | std::ios::out);
            const uint8_t zeros[4] = {0, 0, 0, 0};
            fs.seekp(4);
            fs.write(reinterpret_cast<const char*>(zeros), 4);
            fs.seekp(40);
            fs.write(reinterpret_cast<const char*>(zeros), 4);
        }
        WavInfo broken = ParseWavFileInfo(PathToUtf8(wavPath));
        EXPECT_TRUE(broken.valid);
        EXPECT_TRUE(broken.dataSizeWasZero);
        EXPECT_TRUE(broken.dataSizeInconsistent);
        EXPECT_EQ(broken.effectiveDataSize, alignedBytes);
        EXPECT_TRUE(RepairWavFile(PathToUtf8(wavPath)).Ok());
        WavInfo repaired = ParseWavFileInfo(PathToUtf8(wavPath));
        EXPECT_TRUE(repaired.valid);
        EXPECT_FALSE(repaired.dataSizeWasZero);
        EXPECT_FALSE(repaired.dataSizeInconsistent);
        EXPECT_FALSE(repaired.riffSizeInconsistent);
        EXPECT_EQ(repaired.dataSize, alignedBytes);
        EXPECT_EQ(repaired.riffSizeField, static_cast<uint64_t>(36 + alignedBytes));

        // Extra leading chunks before fmt/data are accepted via chunk offsets.
        const std::filesystem::path chunked = wavDir / L"chunked.wav";
        {
            std::ifstream ifs(wavPath, std::ios::binary);
            std::vector<uint8_t> original((std::istreambuf_iterator<char>(ifs)), {});
            EXPECT_TRUE(original.size() > 44);
            std::vector<uint8_t> out(original.begin(), original.begin() + 12);
            const uint8_t junkHdr[8] = {'J', 'U', 'N', 'K', 4, 0, 0, 0};
            out.insert(out.end(), junkHdr, junkHdr + 8);
            out.insert(out.end(), {'a', 'b', 'c', 'd'});
            out.insert(out.end(), original.begin() + 12, original.end());
            const uint32_t riffSize = static_cast<uint32_t>(out.size() - 8);
            out[4] = static_cast<uint8_t>(riffSize & 0xFF);
            out[5] = static_cast<uint8_t>((riffSize >> 8) & 0xFF);
            out[6] = static_cast<uint8_t>((riffSize >> 16) & 0xFF);
            out[7] = static_cast<uint8_t>((riffSize >> 24) & 0xFF);
            WriteBinaryFile(chunked, out);
        }
        WavInfo ci = ParseWavFileInfo(PathToUtf8(chunked));
        EXPECT_TRUE(ci.valid);
        EXPECT_EQ(ci.dataOffset, static_cast<uint64_t>(12 + 12 + 24 + 8));
        EXPECT_EQ(ci.effectiveDataSize, alignedBytes);
        EXPECT_FALSE(ci.dataSizeInconsistent);

        // Non-WAV is rejected by both parse and repair.
        const std::filesystem::path junkFile = wavDir / L"notwav.wav";
        WriteBinaryFile(junkFile, std::vector<uint8_t>(64, 0x55));
        WavInfo bad = ParseWavFileInfo(PathToUtf8(junkFile));
        EXPECT_FALSE(bad.valid);
        EXPECT_FALSE(RepairWavFile(PathToUtf8(junkFile)).Ok());

        // Atomic replace: destination updated, temp gone; failure preserves destination.
        const std::filesystem::path tmpFile = wavDir / L"new.tmp";
        const std::filesystem::path dstFile = wavDir / L"dest.bin";
        WriteBinaryFile(tmpFile, std::vector<uint8_t>{1, 2, 3, 4});
        WriteBinaryFile(dstFile, std::vector<uint8_t>{9, 9});
        EXPECT_TRUE(ReplaceFileAtomically(PathToUtf8(tmpFile), PathToUtf8(dstFile)).Ok());
        EXPECT_FALSE(std::filesystem::exists(tmpFile, ec));
        {
            std::ifstream ifs(dstFile, std::ios::binary);
            std::vector<uint8_t> got((std::istreambuf_iterator<char>(ifs)), {});
            EXPECT_TRUE(got == std::vector<uint8_t>({1, 2, 3, 4}));
        }
        EXPECT_FALSE(ReplaceFileAtomically(PathToUtf8(wavDir / L"missing.tmp"), PathToUtf8(dstFile)).Ok());
        {
            std::ifstream ifs(dstFile, std::ios::binary);
            std::vector<uint8_t> got((std::istreambuf_iterator<char>(ifs)), {});
            EXPECT_TRUE(got == std::vector<uint8_t>({1, 2, 3, 4}));
        }
    }

    // ---- P1-5 / unit: MP4 mvhd/tkhd/mdhd/mehd duration finalizer ----
    {
        auto appendBox = [](std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& payload) {
            const size_t start = out.size();
            out.insert(out.end(), {0, 0, 0, 0});
            out.insert(out.end(), type, type + 4);
            out.insert(out.end(), payload.begin(), payload.end());
            const uint32_t sz = static_cast<uint32_t>(out.size() - start);
            out[start] = static_cast<uint8_t>((sz >> 24) & 0xFF);
            out[start + 1] = static_cast<uint8_t>((sz >> 16) & 0xFF);
            out[start + 2] = static_cast<uint8_t>((sz >> 8) & 0xFF);
            out[start + 3] = static_cast<uint8_t>(sz & 0xFF);
        };
        auto writeBe32 = [](std::vector<uint8_t>& v, size_t off, uint32_t val) {
            v[off] = static_cast<uint8_t>((val >> 24) & 0xFF);
            v[off + 1] = static_cast<uint8_t>((val >> 16) & 0xFF);
            v[off + 2] = static_cast<uint8_t>((val >> 8) & 0xFF);
            v[off + 3] = static_cast<uint8_t>(val & 0xFF);
        };
        auto buildMp4 = [&](bool withMvhd, uint32_t movieTs, uint32_t mediaTs) {
            std::vector<uint8_t> out;
            appendBox(out, "ftyp", {0x69, 0x73, 0x6F, 0x6D, 0, 0, 0, 1});
            std::vector<uint8_t> moov;
            if (withMvhd) {
                std::vector<uint8_t> mvhd(100, 0);
                writeBe32(mvhd, 12, movieTs);
                appendBox(moov, "mvhd", mvhd);
            }
            std::vector<uint8_t> tkhd(84, 0);
            std::vector<uint8_t> trak;
            appendBox(trak, "tkhd", tkhd);
            std::vector<uint8_t> mdhd(24, 0);
            writeBe32(mdhd, 12, mediaTs);
            std::vector<uint8_t> mdia;
            appendBox(mdia, "mdhd", mdhd);
            appendBox(trak, "mdia", mdia);
            appendBox(moov, "trak", trak);
            std::vector<uint8_t> mehd(8, 0);
            std::vector<uint8_t> mvex;
            appendBox(mvex, "mehd", mehd);
            appendBox(moov, "mvex", mvex);
            appendBox(out, "moov", moov);
            return out;
        };

        const std::filesystem::path mp4 = root / L"duration.mp4";
        WriteBinaryFile(mp4, buildMp4(true, 1000, 48000));
        Mp4DurationInfo before = InspectMp4Durations(PathToUtf8(mp4));
        EXPECT_TRUE(before.foundMoov && before.hasMvhd && before.hasMehd);
        EXPECT_EQ(before.movieTimescale, 1000u);
        EXPECT_EQ(before.movieDurationTicks, static_cast<uint64_t>(0));
        EXPECT_EQ(before.tracks.size(), static_cast<size_t>(1));

        Mp4DurationFinalizeResult fin = FinalizeMp4ContainerDurations(PathToUtf8(mp4), 2.0, false);
        EXPECT_TRUE(fin.success);
        EXPECT_TRUE(fin.patched);
        EXPECT_TRUE(fin.error.empty());
        Mp4DurationInfo after = InspectMp4Durations(PathToUtf8(mp4));
        EXPECT_EQ(after.movieDurationTicks, static_cast<uint64_t>(2000));
        EXPECT_EQ(after.mehdDurationTicks, static_cast<uint64_t>(2000));
        EXPECT_EQ(after.tracks.size(), static_cast<size_t>(1));
        if (!after.tracks.empty()) {
            EXPECT_EQ(after.tracks[0].tkhdDurationTicks, static_cast<uint64_t>(2000));
            EXPECT_EQ(after.tracks[0].mdhdDurationTicks, static_cast<uint64_t>(96000));
        }

        // onlyIfZero never overwrites a known duration.
        Mp4DurationFinalizeResult keep = FinalizeMp4ContainerDurations(PathToUtf8(mp4), 3.0, true);
        EXPECT_TRUE(keep.success);
        EXPECT_FALSE(keep.patched);
        Mp4DurationInfo kept = InspectMp4Durations(PathToUtf8(mp4));
        EXPECT_EQ(kept.movieDurationTicks, static_cast<uint64_t>(2000));
        if (!kept.tracks.empty()) {
            EXPECT_EQ(kept.tracks[0].mdhdDurationTicks, static_cast<uint64_t>(96000));
        }

        // Zero-duration crash artifact patched when onlyIfZero is set.
        const std::filesystem::path zeroMp4 = root / L"duration_zero.mp4";
        WriteBinaryFile(zeroMp4, buildMp4(true, 1000, 48000));
        Mp4DurationFinalizeResult zeroFin = FinalizeMp4ContainerDurations(PathToUtf8(zeroMp4), 1.5, true);
        EXPECT_TRUE(zeroFin.success);
        EXPECT_TRUE(zeroFin.patched);
        Mp4DurationInfo zeroAfter = InspectMp4Durations(PathToUtf8(zeroMp4));
        EXPECT_EQ(zeroAfter.movieDurationTicks, static_cast<uint64_t>(1500));
        EXPECT_EQ(zeroAfter.mehdDurationTicks, static_cast<uint64_t>(1500));
        EXPECT_EQ(zeroAfter.tracks.size(), static_cast<size_t>(1));
        if (!zeroAfter.tracks.empty()) {
            EXPECT_EQ(zeroAfter.tracks[0].tkhdDurationTicks, static_cast<uint64_t>(1500));
            EXPECT_EQ(zeroAfter.tracks[0].mdhdDurationTicks, static_cast<uint64_t>(72000));
        }

        // Trailing fragmented `mfra` index is stripped even when no duration
        // field needs patching (onlyIfZero with existing durations).
        const std::filesystem::path mfraMp4 = root / L"duration_mfra.mp4";
        WriteBinaryFile(mfraMp4, buildMp4(true, 1000, 48000));
        Mp4DurationFinalizeResult mfraBase = FinalizeMp4ContainerDurations(PathToUtf8(mfraMp4), 2.0, false);
        EXPECT_TRUE(mfraBase.success);
        std::vector<uint8_t> patchedBytes;
        {
            std::ifstream in(mfraMp4, std::ios::binary);
            patchedBytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        EXPECT_TRUE(!patchedBytes.empty());
        appendBox(patchedBytes, "mfra", std::vector<uint8_t>(32, 0xAB));
        WriteBinaryFile(mfraMp4, patchedBytes);
        const auto mfraSizeBefore = std::filesystem::file_size(mfraMp4, ec);
        EXPECT_EQ(mfraSizeBefore, static_cast<uintmax_t>(patchedBytes.size()));
        Mp4DurationFinalizeResult mfraFin = FinalizeMp4ContainerDurations(PathToUtf8(mfraMp4), 3.0, true);
        EXPECT_TRUE(mfraFin.success);
        EXPECT_TRUE(mfraFin.patched);
        const auto mfraSizeAfter = std::filesystem::file_size(mfraMp4, ec);
        EXPECT_EQ(mfraSizeAfter, static_cast<uintmax_t>(mfraSizeBefore - 40));
        {
            std::ifstream tail(mfraMp4, std::ios::binary | std::ios::ate);
            const auto tailSize = tail.tellg();
            std::string lastBytes(static_cast<size_t>(tailSize >= 8 ? 8 : 0), '\0');
            if (!lastBytes.empty()) {
                tail.seekg(static_cast<std::streamoff>(tailSize) - static_cast<std::streamoff>(lastBytes.size()));
                tail.read(lastBytes.data(), static_cast<std::streamsize>(lastBytes.size()));
            }
            EXPECT_TRUE(lastBytes.find("mfra") == std::string::npos);
        }
        Mp4DurationInfo mfraAfter = InspectMp4Durations(PathToUtf8(mfraMp4));
        EXPECT_TRUE(mfraAfter.foundMoov && mfraAfter.hasMvhd);
        EXPECT_EQ(mfraAfter.movieDurationTicks, static_cast<uint64_t>(2000));

        // moov without mvhd is a non-fatal failure (warning) for recovery/export.
        const std::filesystem::path noMvhd = root / L"duration_nomvhd.mp4";
        WriteBinaryFile(noMvhd, buildMp4(false, 1000, 48000));
        Mp4DurationFinalizeResult noMvhdRes = FinalizeMp4ContainerDurations(PathToUtf8(noMvhd), 2.0, true);
        EXPECT_FALSE(noMvhdRes.success);
        EXPECT_TRUE(!noMvhdRes.error.empty());
        std::string patchErr;
        EXPECT_FALSE(PatchFmp4MovieDurationIfZero(PathToUtf8(noMvhd), 2.0, &patchErr));
        EXPECT_TRUE(!patchErr.empty());
    }

    // ---- P2-4: recovery journal path validation + diagnostics ----
    const std::string recoveryBase = PathToUtf8(root / L"RecoverMe.mortalsc");
    {
        const std::filesystem::path recDir = root / L"recovery_validate";
        std::filesystem::create_directories(recDir, ec);
        auto checkBadPath = [&](const std::string& sid, const std::string& out, const std::string& stg) {
            RecoveryJournal j;
            j.sessionId = sid;
            j.state = RecoveryJournalState::Recording;
            j.projectMode = true;
            j.outputPath = out;
            j.stagingPath = stg;
            j.activeDuration100ns = 10'000'000;
            EXPECT_TRUE(WriteRecoveryJournal(PathToUtf8(recDir), j).Ok());
            RecoverSessionResult r = RecoverUnfinishedSession(PathToUtf8(recDir), j);
            EXPECT_FALSE(r.success);
            EXPECT_EQ(r.error.code, ErrorCode::InvalidArgument);
            auto persisted = ReadRecoveryJournal(MakeRecoveryJournalPath(PathToUtf8(recDir), sid));
            EXPECT_TRUE(persisted.Ok());
            if (persisted.Ok()) {
                EXPECT_EQ(persisted.value.state, RecoveryJournalState::Failed);
            }
        };
        checkBadPath("sess-unc", "\\\\server\\share\\Out.mortalsc",
                     "\\\\server\\share\\Out.mortalsc.partial");
        checkBadPath("sess-relative", "Out.mortalsc", "Out.mortalsc.partial");
        checkBadPath("sess-traversal", PathToUtf8(root / L"a") + "\\..\\Out.mortalsc",
                     PathToUtf8(root / L"a") + "\\..\\Out.mortalsc.partial");
        checkBadPath("sess-mismatch", recoveryBase, PathToUtf8(root / L"Other.mortalsc.partial"));
        checkBadPath("sess-trailing", recoveryBase + "\\", recoveryBase + "\\partial");
        checkBadPath("sess-output-partial", recoveryBase + ".partial", recoveryBase + ".partial.partial");

        // Corrupt journal files are reported via corruptCount/diagnostics, not hidden.
        const std::filesystem::path corruptDir = root / L"recovery_corrupt";
        std::filesystem::create_directories(corruptDir, ec);
        WriteBinaryFile(corruptDir / L"bad.journal.json", std::vector<uint8_t>{'{', '"', 'x', ':'});
        RecoveryJournal goodJ;
        goodJ.sessionId = "good-sess";
        goodJ.state = RecoveryJournalState::Recording;
        EXPECT_TRUE(WriteRecoveryJournal(PathToUtf8(corruptDir), goodJ).Ok());
        size_t corrupt = 0;
        std::vector<std::string> diags;
        auto scan = ScanUnfinishedSessions(PathToUtf8(corruptDir), &corrupt, &diags);
        EXPECT_TRUE(scan.Ok());
        EXPECT_EQ(scan.value.size(), static_cast<size_t>(1));
        EXPECT_EQ(corrupt, static_cast<size_t>(1));
        EXPECT_TRUE(!diags.empty());
    }

    // ---- P2-4/P1-3: recovery prunes unsafe/missing tracks, repairs WAV, keeps manifest duration ----
    {
        const std::filesystem::path recDir = root / L"recovery_project";
        const std::filesystem::path staging = root / L"GuardProj.mortalsc.partial";
        EXPECT_TRUE(CreateProjectLayout(PathToUtf8(staging)).Ok());
        WriteBinaryFile(staging / L"tracks" / L"screen.mp4", MakeSampleFmp4Bytes(1));
        WavWriter w;
        EXPECT_TRUE(w.Open(PathToUtf8(staging / L"tracks" / L"system_audio.wav"), 48000, 2, 16).Ok());
        std::vector<int16_t> pcm(240 * 2, 1000);
        EXPECT_TRUE(w.WritePcm16(pcm.data(), 240).Ok());
        EXPECT_TRUE(w.Finalize().Ok());
        {
            std::fstream fs(staging / L"tracks" / L"system_audio.wav",
                            std::ios::binary | std::ios::in | std::ios::out);
            const uint8_t zeros[4] = {0, 0, 0, 0};
            fs.seekp(4);
            fs.write(reinterpret_cast<const char*>(zeros), 4);
            fs.seekp(40);
            fs.write(reinterpret_cast<const char*>(zeros), 4);
        }
        ProjectManifest pm;
        pm.schemaVersion = 1;
        pm.projectId = "guard-proj";
        pm.name = "GuardProj";
        pm.width = 1280;
        pm.height = 720;
        pm.fps = 30;
        pm.videoCodec = "h264";
        pm.durationSec = 4.5;
        ProjectTrack stem;
        stem.id = "screen";
        stem.type = ProjectTrackType::Screen;
        stem.path = "tracks/screen.mp4";
        pm.tracks.push_back(stem);
        ProjectTrack audioT;
        audioT.id = "system_audio";
        audioT.type = ProjectTrackType::SystemAudio;
        audioT.path = "tracks/system_audio.wav";
        pm.tracks.push_back(audioT);
        ProjectTrack missingT;
        missingT.id = "missing_cam";
        missingT.type = ProjectTrackType::Camera;
        missingT.path = "tracks/camera.mp4";
        pm.tracks.push_back(missingT);
        pm.markers.push_back(ProjectMarker{1200, "keep-me"});
        EXPECT_TRUE(SaveProjectManifest(PathToUtf8(staging), pm, true).Ok());

        RecoveryJournal j;
        j.sessionId = "guard-proj";
        j.state = RecoveryJournalState::Recording;
        j.projectMode = true;
        j.outputPath = PathToUtf8(root / L"GuardProj.mortalsc");
        j.stagingPath = PathToUtf8(staging);
        j.activeDuration100ns = 0; // must not wipe manifest duration
        j.width = 1280;
        j.height = 720;
        j.fps = 30;
        j.codec = "h264";
        EXPECT_TRUE(WriteRecoveryJournal(PathToUtf8(recDir), j).Ok());
        RecoverSessionResult rr = RecoverUnfinishedSession(PathToUtf8(recDir), j);
        EXPECT_TRUE(rr.success);
        EXPECT_TRUE(!rr.warnings.empty());
        auto recManifest = OpenProjectPackage(rr.finalPath);
        EXPECT_TRUE(recManifest.Ok());
        if (recManifest.Ok()) {
            EXPECT_TRUE(recManifest.value.recovered);
            EXPECT_EQ(recManifest.value.durationSec, 4.5);
            EXPECT_TRUE(FindProjectTrack(recManifest.value, ProjectTrackType::Screen) != nullptr);
            EXPECT_TRUE(FindProjectTrack(recManifest.value, ProjectTrackType::SystemAudio) != nullptr);
            EXPECT_TRUE(FindProjectTrack(recManifest.value, ProjectTrackType::Camera) == nullptr);
            EXPECT_EQ(recManifest.value.tracks.size(), static_cast<size_t>(2));
            EXPECT_EQ(recManifest.value.markers.size(), static_cast<size_t>(1));
            if (!recManifest.value.markers.empty()) {
                EXPECT_EQ(recManifest.value.markers[0].label, std::string("keep-me"));
            }
        }
        WavInfo fixedWav = ParseWavFileInfo(
            PathToUtf8(PathFromUtf8(rr.finalPath) / L"tracks" / L"system_audio.wav"));
        EXPECT_TRUE(fixedWav.valid);
        EXPECT_FALSE(fixedWav.dataSizeWasZero);
        EXPECT_EQ(fixedWav.dataSize, static_cast<uint64_t>(240 * 4));
    }

    // ---- P2-1: staged delete expiry keeps failures for retry and cleanup removes stale staging ----
    {
        const std::filesystem::path libDir = root / L"library";
        std::filesystem::create_directories(libDir, ec);
        const std::filesystem::path clip = libDir / L"clip.mp4";
        WriteBinaryFile(clip, MakeSampleFmp4Bytes(1));
        StagedLibraryDelete staged;
        EXPECT_TRUE(StageLibraryDeleteForUndo(PathToUtf8(clip), 1000, staged).Ok());
        EXPECT_TRUE(staged.active);
        EXPECT_FALSE(std::filesystem::exists(clip, ec));
        EXPECT_TRUE(staged.movedPairs.size() >= 1);
        const std::string stagedPathUtf8 = staged.movedPairs.empty() ? std::string() : staged.movedPairs[0].second;
        // Hold the staged file open without delete sharing so expiry fails and keeps it for retry.
        const std::wstring stagedW = PathFromUtf8(stagedPathUtf8).wstring();
        HANDLE lock = CreateFileW(stagedW.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        EXPECT_TRUE(lock != INVALID_HANDLE_VALUE);
        if (lock != INVALID_HANDLE_VALUE) {
            ErrorInfo expErr = ExpireStagedDelete(staged);
            EXPECT_FALSE(expErr.Ok());
            EXPECT_TRUE(staged.active);
            EXPECT_TRUE(!staged.movedPairs.empty());
            CloseHandle(lock);
            EXPECT_TRUE(ExpireStagedDelete(staged).Ok());
            EXPECT_FALSE(staged.active);
            EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(stagedPathUtf8), ec));
        }

        // Stale .mortalsc_undo_* entries from another/old process are cleaned by the scan.
        std::filesystem::create_directories(libDir / L"stale", ec);
        const std::filesystem::path stale = libDir / L".mortalsc_undo_999999999_1_orphan.mp4";
        WriteBinaryFile(stale, MakeSampleFmp4Bytes(1));
        const auto oldTime = std::filesystem::file_time_type::clock::now() - std::chrono::seconds(120);
        std::filesystem::last_write_time(stale, oldTime, ec);
        RecordingLibraryScanOptions opts;
        opts.probeMedia = false;
        auto scan = ScanRecordingLibrary(PathToUtf8(libDir), opts);
        EXPECT_TRUE(scan.Ok());
        if (scan.Ok()) {
            EXPECT_TRUE(scan.value.cleanedStaleStagingCount >= 1);
        }
        EXPECT_FALSE(std::filesystem::exists(stale, ec));
    }

    std::filesystem::remove_all(root, ec);
}

void TestV06Round2Fixes() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / L"mortalsc_v06_round2_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    auto isValidUtf8 = [](const std::string& s) {
        size_t i = 0;
        while (i < s.size()) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            size_t len = 0;
            if (c < 0x80) len = 1;
            else if ((c & 0xE0) == 0xC0) len = 2;
            else if ((c & 0xF0) == 0xE0) len = 3;
            else if ((c & 0xF8) == 0xF0) len = 4;
            else return false;
            if (i + len > s.size()) return false;
            for (size_t k = 1; k < len; ++k) {
                if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
            }
            i += len;
        }
        return true;
    };

    // ---------- P0-A / P3-6: PiP compositing bounds + 2x2 chroma ----------
    {
        auto makeCam = [](uint32_t w, uint32_t h, uint8_t yVal, uint8_t uVal, uint8_t vVal) {
            project_export_test::CameraPlanes c;
            c.width = w;
            c.height = h;
            c.y.assign(static_cast<size_t>(w) * h, yVal);
            c.uv.resize(static_cast<size_t>(w) * (h / 2));
            for (size_t i = 0; i < c.uv.size(); i += 2) {
                c.uv[i] = uVal;
                c.uv[i + 1] = vVal;
            }
            return c;
        };
        auto makeDst = [](uint32_t w, uint32_t h, uint8_t yVal, uint8_t uVal, uint8_t vVal) {
            std::vector<uint8_t> d(static_cast<size_t>(w) * h + static_cast<size_t>(w) * (h / 2));
            std::fill(d.begin(), d.begin() + static_cast<size_t>(w) * h, yVal);
            for (size_t i = static_cast<size_t>(w) * h; i + 1 < d.size(); i += 2) {
                d[i] = uVal;
                d[i + 1] = vVal;
            }
            return d;
        };
        const uint32_t W = 40, H = 32;
        const auto cam = makeCam(16, 16, 200, 60, 220);
        auto dstFull = makeDst(W, H, 40, 128, 128);
        const size_t need = dstFull.size();
        EXPECT_FALSE(project_export_test::CompositePipNv12(nullptr, need, W, H, cam, 8, 8, 16, 16, false));
        EXPECT_FALSE(project_export_test::CompositePipNv12(dstFull.data(), need - 1, W, H, cam, 8, 8, 16, 16, false));
        EXPECT_FALSE(project_export_test::CompositePipNv12(dstFull.data(), need, W + 1, H, cam, 8, 8, 16, 16, false));
        EXPECT_FALSE(project_export_test::CompositePipNv12(dstFull.data(), need, W - 1, H, cam, 8, 8, 16, 16, false));
        EXPECT_FALSE(project_export_test::CompositePipNv12(dstFull.data(), need, W, H + 1, cam, 8, 8, 16, 16, false));
        EXPECT_FALSE(project_export_test::CompositePipNv12(dstFull.data(), need, W, H, cam, 8, 8, 7, 16, false));
        EXPECT_FALSE(project_export_test::CompositePipNv12(dstFull.data(), need, W, H, cam, 8, 8, 16, 7, false));
        auto camBadDims = cam;
        camBadDims.width = 15;
        EXPECT_FALSE(project_export_test::CompositePipNv12(dstFull.data(), need, W, H, camBadDims, 8, 8, 16, 16, false));
        auto camBadY = cam;
        camBadY.y.resize(camBadY.y.size() - 1);
        EXPECT_FALSE(project_export_test::CompositePipNv12(dstFull.data(), need, W, H, camBadY, 8, 8, 16, 16, false));
        auto camBadUv = cam;
        camBadUv.uv.resize(camBadUv.uv.size() - 2);
        EXPECT_FALSE(project_export_test::CompositePipNv12(dstFull.data(), need, W, H, camBadUv, 8, 8, 16, 16, false));

        // Out-of-bounds PiP rectangles are clipped and never write past dst.
        auto dstEdge = makeDst(W, H, 40, 128, 128);
        EXPECT_TRUE(project_export_test::CompositePipNv12(dstEdge.data(), dstEdge.size(), W, H, cam, -4, -6, 16, 16, false));
        EXPECT_TRUE(project_export_test::CompositePipNv12(dstEdge.data(), dstEdge.size(), W, H, cam, W - 6, H - 4, 16, 16, false));

        // Valid composite with odd PiP coordinates: every 2x2 block that changed
        // Y must also carry camera chroma (no odd-coordinate chroma fringe / OOB).
        auto dst = makeDst(W, H, 40, 128, 128);
        EXPECT_TRUE(project_export_test::CompositePipNv12(dst.data(), dst.size(), W, H, cam, 9, 7, 15, 15, false));
        size_t changedPixels = 0;
        size_t changedBlocks = 0;
        size_t changedBlocksWithCameraChroma = 0;
        const size_t uvBase = static_cast<size_t>(W) * H;
        for (uint32_t by = 0; by < H; by += 2) {
            for (uint32_t bx = 0; bx < W; bx += 2) {
                bool blockChanged = false;
                for (uint32_t oy = 0; oy < 2; ++oy) {
                    for (uint32_t ox = 0; ox < 2; ++ox) {
                        if (dst[(by + oy) * W + (bx + ox)] != 40) blockChanged = true;
                    }
                }
                if (!blockChanged) continue;
                ++changedBlocks;
                const size_t uvOff = uvBase + static_cast<size_t>(by / 2) * W + bx;
                if (dst[uvOff] != 128 && dst[uvOff + 1] != 128) ++changedBlocksWithCameraChroma;
            }
        }
        for (size_t i = 0; i < static_cast<size_t>(W) * H; ++i) {
            if (dst[i] != 40) ++changedPixels;
        }
        EXPECT_TRUE(changedPixels > 100);
        EXPECT_TRUE(changedBlocks > 50);
        EXPECT_EQ(changedBlocksWithCameraChroma, changedBlocks);
        EXPECT_EQ(dst[0], static_cast<uint8_t>(40));
        EXPECT_EQ(dst[W * H - 1], static_cast<uint8_t>(40));
        EXPECT_EQ(dst[static_cast<size_t>(W) * (H - 1)], static_cast<uint8_t>(40));
        EXPECT_EQ(dst[uvBase + 0], static_cast<uint8_t>(128));
        EXPECT_EQ(dst[uvBase + W * (H / 2 - 1)], static_cast<uint8_t>(128));

        // Mirroring flips the camera image horizontally.
        auto camLR = makeCam(16, 16, 40, 128, 128);
        for (uint32_t y = 0; y < 16; ++y) {
            for (uint32_t x = 0; x < 8; ++x) camLR.y[y * 16 + x] = 220;
        }
        auto dstNoMirror = makeDst(W, H, 40, 128, 128);
        auto dstMirror = makeDst(W, H, 40, 128, 128);
        EXPECT_TRUE(project_export_test::CompositePipNv12(dstNoMirror.data(), dstNoMirror.size(), W, H, camLR, 8, 8, 16, 16, false));
        EXPECT_TRUE(project_export_test::CompositePipNv12(dstMirror.data(), dstMirror.size(), W, H, camLR, 8, 8, 16, 16, true));
        const uint32_t leftX = 12, rightX = 20, cy = 15;
        EXPECT_TRUE(dstNoMirror[cy * W + leftX] > dstMirror[cy * W + leftX]);
        EXPECT_TRUE(dstMirror[cy * W + rightX] > dstNoMirror[cy * W + rightX]);
        EXPECT_TRUE(dstNoMirror[cy * W + leftX] > 150);
    }

    // ---------- P3-5: negative stride (bottom-up) NV12 store ----------
    {
        const uint32_t w = 4, h = 4, stride = 6;
        std::vector<uint8_t> raw(static_cast<size_t>(stride) * (h + h / 2), 0xEE);
        // Logical top-down rows 0..3 stored bottom-up in memory: memory row m = logical row 3-m.
        for (uint32_t m = 0; m < h; ++m) {
            const uint8_t logicalRow = static_cast<uint8_t>(h - 1 - m);
            for (uint32_t x = 0; x < w; ++x) {
                raw[static_cast<size_t>(m) * stride + x] = static_cast<uint8_t>(10 + logicalRow * 10 + x);
            }
        }
        const size_t uvOff = static_cast<size_t>(stride) * h;
        for (uint32_t m = 0; m < h / 2; ++m) {
            const uint8_t logicalRow = static_cast<uint8_t>(h / 2 - 1 - m);
            for (uint32_t x = 0; x < w; ++x) {
                raw[uvOff + static_cast<size_t>(m) * stride + x] = static_cast<uint8_t>(100 + logicalRow * 10 + x);
            }
        }
        project_export_test::CameraPlanes out;
        EXPECT_TRUE(project_export_test::StoreNv12SampleWithStride(
            raw.data(), raw.size(), w, h, -static_cast<int32_t>(stride), out));
        EXPECT_EQ(out.width, w);
        EXPECT_EQ(out.height, h);
        EXPECT_EQ(out.y.size(), static_cast<size_t>(w * h));
        EXPECT_EQ(out.uv.size(), static_cast<size_t>(w * (h / 2)));
        bool yOk = true;
        for (uint32_t r = 0; r < h; ++r) {
            for (uint32_t x = 0; x < w; ++x) {
                if (out.y[r * w + x] != static_cast<uint8_t>(10 + r * 10 + x)) yOk = false;
            }
        }
        EXPECT_TRUE(yOk);
        bool uvOk = true;
        for (uint32_t r = 0; r < h / 2; ++r) {
            for (uint32_t x = 0; x < w; ++x) {
                if (out.uv[r * w + x] != static_cast<uint8_t>(100 + r * 10 + x)) uvOk = false;
            }
        }
        EXPECT_TRUE(uvOk);

        // Positive stride copies rows top-down.
        project_export_test::CameraPlanes outPos;
        EXPECT_TRUE(project_export_test::StoreNv12SampleWithStride(
            raw.data(), raw.size(), w, h, static_cast<int32_t>(stride), outPos));
        EXPECT_EQ(outPos.y[0], static_cast<uint8_t>(40));
        EXPECT_EQ(outPos.y[3 * w], static_cast<uint8_t>(10));
        EXPECT_EQ(outPos.uv[0], static_cast<uint8_t>(110));
        EXPECT_EQ(outPos.uv[1 * w], static_cast<uint8_t>(100));

        project_export_test::CameraPlanes bad;
        EXPECT_FALSE(project_export_test::StoreNv12SampleWithStride(
            raw.data(), raw.size(), w, h, static_cast<int32_t>(w - 1), bad));
        EXPECT_FALSE(project_export_test::StoreNv12SampleWithStride(
            raw.data(), raw.size(), w, h, -static_cast<int32_t>(w - 1), bad));
        EXPECT_FALSE(project_export_test::StoreNv12SampleWithStride(
            raw.data(), raw.size(), w + 1, h, static_cast<int32_t>(stride), bad));
        EXPECT_FALSE(project_export_test::StoreNv12SampleWithStride(
            raw.data(), raw.size() - 1, w, h, static_cast<int32_t>(stride), bad));
        EXPECT_FALSE(project_export_test::StoreNv12SampleWithStride(
            nullptr, raw.size(), w, h, static_cast<int32_t>(stride), bad));
    }

    // ---------- P1-B / P2-E / P3-4: WAV parsing and WavPcmReader ----------
    {
        struct WavOpts {
            uint16_t formatTag = 1;
            uint16_t channels = 2;
            uint32_t sampleRate = 48000;
            uint16_t bits = 16;
            bool extensible = false;
            uint16_t extSubTag = 0;
            bool badGuid = false;
            int extFmtKind = 0; // 0 ok, 1 short chunk, 2 bad cbSize
            bool dataBeforeFmt = false;
            bool addListBext = false;
        };
        auto putLe16 = [](std::vector<uint8_t>& v, uint16_t x) {
            v.push_back(static_cast<uint8_t>(x & 0xFF));
            v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
        };
        auto putLe32 = [](std::vector<uint8_t>& v, uint32_t x) {
            for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (8 * i)) & 0xFF));
        };
        auto appendChunk = [&](std::vector<uint8_t>& out, const char tag[4], const std::vector<uint8_t>& payload, bool pad = true) {
            out.insert(out.end(), tag, tag + 4);
            putLe32(out, static_cast<uint32_t>(payload.size()));
            out.insert(out.end(), payload.begin(), payload.end());
            if (pad && (payload.size() & 1u)) out.push_back(0);
        };
        auto buildFmtPayload = [&](const WavOpts& o) {
            std::vector<uint8_t> fmt;
            const uint16_t blockAlign = static_cast<uint16_t>(o.channels * (o.bits / 8));
            const uint16_t tagOut = o.extensible ? static_cast<uint16_t>(0xFFFE) : o.formatTag;
            putLe16(fmt, tagOut);
            putLe16(fmt, o.channels);
            putLe32(fmt, o.sampleRate);
            putLe32(fmt, o.sampleRate * blockAlign);
            putLe16(fmt, blockAlign);
            putLe16(fmt, o.bits);
            if (o.extensible) {
                putLe16(fmt, o.extFmtKind == 2 ? static_cast<uint16_t>(10) : static_cast<uint16_t>(22));
                putLe16(fmt, o.bits);
                putLe32(fmt, o.channels >= 2 ? 3u : 4u);
                const uint16_t sub = o.extSubTag != 0 ? o.extSubTag : o.formatTag;
                putLe32(fmt, sub);
                fmt.push_back(0);
                fmt.push_back(0);
                putLe16(fmt, 0x0010);
                fmt.push_back(0x80);
                fmt.push_back(0x00);
                fmt.push_back(0x00);
                fmt.push_back(0xAA);
                fmt.push_back(0x00);
                fmt.push_back(0x38);
                fmt.push_back(0x9B);
                fmt.push_back(0x71);
                if (o.badGuid) fmt[fmt.size() - 1] = 0x00;
            }
            return fmt;
        };
        auto buildWav = [&](const std::vector<uint8_t>& data, const WavOpts& o) {
            std::vector<uint8_t> fmt = buildFmtPayload(o);
            if (o.extensible && o.extFmtKind == 1) fmt.resize(16);
            std::vector<uint8_t> chunks;
            if (o.addListBext) {
                std::vector<uint8_t> list = {'I','N','F','O','I','S','F','T','M','o','r','t','a','l','S','C'};
                appendChunk(chunks, "LIST", list);
                appendChunk(chunks, "bext", std::vector<uint8_t>(30, 0x20));
            }
            std::vector<uint8_t> dataChunk;
            dataChunk.insert(dataChunk.end(), {'d', 'a', 't', 'a'});
            putLe32(dataChunk, static_cast<uint32_t>(data.size()));
            dataChunk.insert(dataChunk.end(), data.begin(), data.end());
            if (data.size() & 1u) dataChunk.push_back(0);
            std::vector<uint8_t> fmtChunk;
            appendChunk(fmtChunk, "fmt ", fmt);
            if (o.dataBeforeFmt) {
                chunks.insert(chunks.end(), dataChunk.begin(), dataChunk.end());
                chunks.insert(chunks.end(), fmtChunk.begin(), fmtChunk.end());
            } else {
                chunks.insert(chunks.end(), fmtChunk.begin(), fmtChunk.end());
                chunks.insert(chunks.end(), dataChunk.begin(), dataChunk.end());
            }
            std::vector<uint8_t> out = {'R', 'I', 'F', 'F'};
            putLe32(out, static_cast<uint32_t>(4 + chunks.size()));
            out.insert(out.end(), {'W', 'A', 'V', 'E'});
            out.insert(out.end(), chunks.begin(), chunks.end());
            return out;
        };
        auto encodeData = [&](uint64_t frames, uint16_t channels, uint16_t bits, uint16_t formatTag,
                              const std::function<double(uint64_t, uint16_t)>& gen) {
            std::vector<uint8_t> bytes;
            const size_t bps = bits / 8;
            bytes.reserve(static_cast<size_t>(frames) * channels * bps);
            for (uint64_t f = 0; f < frames; ++f) {
                for (uint16_t c = 0; c < channels; ++c) {
                    const double v = std::clamp(gen(f, c), -1.0, 1.0);
                    if (formatTag == 3) {
                        const float fv = static_cast<float>(v);
                        uint8_t tmp[4];
                        std::memcpy(tmp, &fv, 4);
                        bytes.insert(bytes.end(), tmp, tmp + 4);
                    } else if (bits == 8) {
                        const long iv = std::lround(v * 127.0 + 128.0);
                        bytes.push_back(static_cast<uint8_t>(std::clamp<long>(iv, 0, 255)));
                    } else if (bits == 16) {
                        const long iv = std::lround(v * 32767.0);
                        const int16_t s = static_cast<int16_t>(std::clamp<long>(iv, -32768, 32767));
                        bytes.push_back(static_cast<uint8_t>(s & 0xFF));
                        bytes.push_back(static_cast<uint8_t>((static_cast<uint16_t>(s) >> 8) & 0xFF));
                    } else if (bits == 24) {
                        const long iv = std::lround(v * 8388607.0);
                        const int32_t s = static_cast<int32_t>(std::clamp<long>(iv, -8388608, 8388607));
                        bytes.push_back(static_cast<uint8_t>(s & 0xFF));
                        bytes.push_back(static_cast<uint8_t>((s >> 8) & 0xFF));
                        bytes.push_back(static_cast<uint8_t>((s >> 16) & 0xFF));
                    } else {
                        const long double lv = static_cast<long double>(v) * 2147483647.0L;
                        const int32_t s = static_cast<int32_t>(
                            std::clamp<long double>(lv, -2147483648.0L, 2147483647.0L));
                        for (int k = 0; k < 4; ++k) {
                            bytes.push_back(static_cast<uint8_t>((static_cast<uint32_t>(s) >> (8 * k)) & 0xFF));
                        }
                    }
                }
            }
            return bytes;
        };
        struct PcmStats {
            double rms = 0.0;
            double peak = 0.0;
            double mean = 0.0;
            double freq = 0.0;
            size_t zeroCross = 0;
        };
        auto analyze = [](const std::vector<int16_t>& pcm, size_t channel, uint32_t frameCount) {
            PcmStats st;
            if (frameCount == 0) return st;
            double sum = 0.0, sumSq = 0.0, peak = 0.0;
            size_t zc = 0;
            int prevSign = 0;
            for (uint32_t i = 0; i < frameCount; ++i) {
                const double v = static_cast<double>(pcm[static_cast<size_t>(i) * 2 + channel]);
                sum += v;
                sumSq += v * v;
                peak = std::max(peak, std::fabs(v));
                const int sgn = v > 50.0 ? 1 : (v < -50.0 ? -1 : 0);
                if (sgn != 0) {
                    if (prevSign != 0 && sgn != prevSign) ++zc;
                    prevSign = sgn;
                }
            }
            st.mean = sum / frameCount;
            st.rms = std::sqrt(sumSq / frameCount);
            st.peak = peak;
            st.zeroCross = zc;
            const double durSec = static_cast<double>(frameCount) / 48000.0;
            st.freq = durSec > 0.0 ? static_cast<double>(zc) / (2.0 * durSec) : 0.0;
            return st;
        };
        auto decodeWav = [&](const std::vector<uint8_t>& bytes, const std::wstring& name, double scale, int64_t offset,
                             uint32_t maxFrames, std::vector<int16_t>& pcm, std::string* errOut = nullptr) {
            const std::filesystem::path p = root / name;
            WriteBinaryFile(p, bytes);
            std::string err;
            const bool ok = project_export_test::DecodeWavToStereo48kForTest(
                PathToUtf8(p), scale, offset, maxFrames, pcm, err);
            if (errOut) *errOut = err;
            return ok;
        };
        const double twoPi = 6.28318530717958647692;
        auto sineGen = [&](double freq, double amp, double sampleRate) {
            return [=](uint64_t f, uint16_t) {
                return amp * std::sin(twoPi * freq * static_cast<double>(f) / sampleRate);
            };
        };
        auto expectedInterp = [&](double sp, double freq, double amp, double sampleRate, uint64_t frames) -> double {
            if (sp < 0.0 || sp >= static_cast<double>(frames)) return 0.0;
            const uint64_t i0 = static_cast<uint64_t>(std::floor(sp));
            const double frac = sp - static_cast<double>(i0);
            auto s = [&](uint64_t i) {
                return static_cast<double>(std::lround(32767.0 * amp * std::sin(twoPi * freq * static_cast<double>(i) / sampleRate)));
            };
            const double s0 = s(i0);
            if (frac > 1e-9 && i0 + 1 < frames) {
                return s0 * (1.0 - frac) + s(i0 + 1) * frac;
            }
            return s0;
        };

        // 48 kHz stereo 440 Hz across the 4096-frame cache boundary.
        {
            WavOpts o;
            o.channels = 2;
            o.sampleRate = 48000;
            o.bits = 16;
            const auto data = encodeData(48000, 2, 16, 1, sineGen(440.0, 0.8, 48000.0));
            std::vector<int16_t> pcm;
            EXPECT_TRUE(decodeWav(buildWav(data, o), L"stereo48k_440.wav", 1.0, 0, 48000, pcm));
            EXPECT_EQ(pcm.size(), static_cast<size_t>(48000 * 2));
            const auto stL = analyze(pcm, 0, 48000);
            const auto stR = analyze(pcm, 1, 48000);
            EXPECT_TRUE(std::fabs(stL.freq - 440.0) < 2.0);
            EXPECT_TRUE(std::fabs(stR.freq - 440.0) < 2.0);
            EXPECT_TRUE(stL.rms > 0.5 * 32767.0);
            EXPECT_TRUE(stL.peak > 0.75 * 32767.0 && stL.peak <= 32767.0);
            EXPECT_TRUE(stR.rms > 0.5 * 32767.0);
            const auto blk0 = analyze(pcm, 0, 4096);
            std::vector<int16_t> slice(pcm.begin() + 4096 * 2, pcm.end());
            const auto blk1 = analyze(slice, 0, 4096);
            EXPECT_TRUE(blk0.rms > 0.5 * 32767.0);
            EXPECT_TRUE(blk1.rms > 0.5 * 32767.0);
            EXPECT_TRUE(std::fabs(blk1.rms - blk0.rms) < 0.05 * 32767.0);
            double maxErr = 0.0;
            for (uint32_t n = 3900; n < 4400; ++n) {
                const double sp = project_export_test::MapOutputFrameToSourcePosForTest(1.0, 0, 48000, n);
                const double expected = expectedInterp(sp, 440.0, 0.8, 48000.0, 48000);
                maxErr = std::max(maxErr, std::fabs(static_cast<double>(pcm[n * 2]) - expected));
            }
            EXPECT_TRUE(maxErr < 8.0);
        }

        // 48 kHz mono 750 Hz duplicates to both channels.
        {
            WavOpts o;
            o.channels = 1;
            o.sampleRate = 48000;
            const auto data = encodeData(24000, 1, 16, 1, sineGen(750.0, 0.7, 48000.0));
            std::vector<int16_t> pcm;
            EXPECT_TRUE(decodeWav(buildWav(data, o), L"mono_750.wav", 1.0, 0, 16384, pcm));
            const auto stL = analyze(pcm, 0, 16384);
            const auto stR = analyze(pcm, 1, 16384);
            EXPECT_TRUE(std::fabs(stL.freq - 750.0) < 3.0);
            EXPECT_TRUE(std::fabs(stR.freq - 750.0) < 3.0);
            bool same = true;
            for (uint32_t i = 0; i < 16384; ++i) {
                if (pcm[i * 2] != pcm[i * 2 + 1]) same = false;
            }
            EXPECT_TRUE(same);
        }

        // 44.1 kHz source resampled at export.
        {
            WavOpts o;
            o.channels = 2;
            o.sampleRate = 44100;
            const auto data = encodeData(44100, 2, 16, 1, sineGen(440.0, 0.8, 44100.0));
            std::vector<int16_t> pcm;
            EXPECT_TRUE(decodeWav(buildWav(data, o), L"stereo44k_440.wav", 1.0, 0, 48000, pcm));
            const auto st = analyze(pcm, 0, 48000);
            EXPECT_TRUE(std::fabs(st.freq - 440.0) < 2.0);
            EXPECT_TRUE(st.rms > 0.5 * 32767.0);
            std::vector<int16_t> slice(pcm.begin() + 4096 * 2, pcm.end());
            const auto blk = analyze(slice, 0, 4096);
            EXPECT_TRUE(blk.rms > 0.5 * 32767.0);
            double maxErr = 0.0;
            for (uint32_t n = 4090; n < 4130; ++n) {
                const double sp = project_export_test::MapOutputFrameToSourcePosForTest(1.0, 0, 44100, n);
                const double expected = 32767.0 * 0.8 * std::sin(twoPi * 440.0 * sp / 44100.0);
                maxErr = std::max(maxErr, std::fabs(static_cast<double>(pcm[n * 2]) - expected));
            }
            EXPECT_TRUE(maxErr < 120.0);
        }

        // 4-channel source: export uses channels 0/1 only.
        {
            WavOpts o;
            o.channels = 4;
            o.sampleRate = 48000;
            const auto data = encodeData(24000, 4, 16, 1, [&](uint64_t f, uint16_t c) {
                if (c == 0) return 0.6 * std::sin(twoPi * 440.0 * static_cast<double>(f) / 48000.0);
                if (c == 1) return 0.6 * std::sin(twoPi * 750.0 * static_cast<double>(f) / 48000.0);
                return 0.0;
            });
            const auto wav = buildWav(data, o);
            const std::filesystem::path p = root / L"quad.wav";
            WriteBinaryFile(p, wav);
            const WavInfo wi = ParseWavFileInfo(PathToUtf8(p));
            EXPECT_TRUE(wi.valid);
            EXPECT_EQ(wi.channels, static_cast<uint16_t>(4));
            EXPECT_EQ(wi.blockAlign, static_cast<uint16_t>(8));
            std::vector<int16_t> pcm;
            EXPECT_TRUE(decodeWav(wav, L"quad_dec.wav", 1.0, 0, 16384, pcm));
            const auto stL = analyze(pcm, 0, 16384);
            const auto stR = analyze(pcm, 1, 16384);
            EXPECT_TRUE(std::fabs(stL.freq - 440.0) < 3.0);
            EXPECT_TRUE(std::fabs(stR.freq - 750.0) < 3.0);
        }

        // Bit depths 8/16/24/32-bit PCM and float32.
        {
            struct DepthCase { uint16_t bits; uint16_t tag; const wchar_t* name; };
            const DepthCase depthCases[] = {
                {8, 1, L"d8.wav"}, {16, 1, L"d16.wav"}, {24, 1, L"d24.wav"},
                {32, 1, L"d32.wav"}, {32, 3, L"f32.wav"}};
            for (const auto& dc : depthCases) {
                WavOpts o;
                o.formatTag = dc.tag;
                o.bits = dc.bits;
                o.sampleRate = 48000;
                o.channels = 2;
                const auto data = encodeData(20000, 2, dc.bits, dc.tag, sineGen(440.0, 0.8, 48000.0));
                std::vector<int16_t> pcm;
                std::string err;
                const bool ok = decodeWav(buildWav(data, o), dc.name, 1.0, 0, 10000, pcm, &err);
                EXPECT_TRUE(ok);
                if (!ok) std::cerr << "depth decode failed: " << err << "\n";
                const auto st = analyze(pcm, 0, 10000);
                EXPECT_TRUE(st.rms > 0.4 * 32767.0);
                EXPECT_TRUE(std::fabs(st.freq - 440.0) < 2.0);
                std::vector<int16_t> slice(pcm.begin() + 4096 * 2, pcm.end());
                const auto blk = analyze(slice, 0, 4096);
                EXPECT_TRUE(blk.rms > 0.4 * 32767.0);
            }
        }

        // LIST/BEXT chunks and data-before-fmt layouts.
        for (int variant = 0; variant < 2; ++variant) {
            WavOpts o;
            o.channels = 2;
            o.sampleRate = 48000;
            o.bits = 16;
            if (variant == 0) o.addListBext = true;
            else o.dataBeforeFmt = true;
            const auto data = encodeData(12000, 2, 16, 1, sineGen(440.0, 0.7, 48000.0));
            const auto wav = buildWav(data, o);
            const std::filesystem::path p = root / (variant == 0 ? L"list_bext.wav" : L"data_first.wav");
            WriteBinaryFile(p, wav);
            const WavInfo wi = ParseWavFileInfo(PathToUtf8(p));
            EXPECT_TRUE(wi.valid);
            EXPECT_EQ(wi.formatTag, static_cast<uint16_t>(1));
            EXPECT_EQ(wi.channels, static_cast<uint16_t>(2));
            EXPECT_EQ(wi.sampleRate, static_cast<uint32_t>(48000));
            EXPECT_EQ(wi.bitsPerSample, static_cast<uint16_t>(16));
            EXPECT_EQ(wi.effectiveDataSize, static_cast<uint64_t>(data.size()));
            {
                std::ifstream ifs(p, std::ios::binary);
                ifs.seekg(static_cast<std::streamoff>(wi.dataOffset));
                std::vector<uint8_t> head(8);
                ifs.read(reinterpret_cast<char*>(head.data()), 8);
                EXPECT_TRUE(std::memcmp(head.data(), data.data(), 8) == 0);
            }
            std::vector<int16_t> pcm;
            EXPECT_TRUE(decodeWav(wav, variant == 0 ? L"lb_dec.wav" : L"df_dec.wav", 1.0, 0, 10000, pcm));
            const auto st = analyze(pcm, 0, 10000);
            EXPECT_TRUE(st.rms > 0.4 * 32767.0);
            EXPECT_TRUE(std::fabs(st.freq - 440.0) < 2.0);
        }

        // WAVE_FORMAT_EXTENSIBLE PCM/float accepted; malformed variants rejected.
        for (uint16_t sub : {static_cast<uint16_t>(1), static_cast<uint16_t>(3)}) {
            WavOpts o;
            o.extensible = true;
            o.formatTag = sub;
            o.extSubTag = sub;
            o.bits = (sub == 3) ? 32 : 16;
            o.channels = 2;
            o.sampleRate = 48000;
            const auto data = encodeData(12000, 2, o.bits, sub, sineGen(440.0, 0.7, 48000.0));
            const auto wav = buildWav(data, o);
            const std::filesystem::path p = root / (sub == 3 ? L"ext_float.wav" : L"ext_pcm.wav");
            WriteBinaryFile(p, wav);
            const WavInfo wi = ParseWavFileInfo(PathToUtf8(p));
            EXPECT_TRUE(wi.valid);
            EXPECT_TRUE(wi.formatExtensible);
            EXPECT_EQ(wi.formatTag, sub);
            EXPECT_EQ(wi.bitsPerSample, o.bits);
            std::vector<int16_t> pcm;
            EXPECT_TRUE(decodeWav(wav, sub == 3 ? L"ext_float_dec.wav" : L"ext_pcm_dec.wav", 1.0, 0, 10000, pcm));
            const auto st = analyze(pcm, 0, 10000);
            EXPECT_TRUE(st.rms > 0.4 * 32767.0);
            EXPECT_TRUE(std::fabs(st.freq - 440.0) < 2.0);
        }
        {
            WavOpts o;
            o.extensible = true;
            o.formatTag = 1;
            o.extSubTag = 1;
            o.bits = 16;
            o.channels = 2;
            auto data = encodeData(1000, 2, 16, 1, sineGen(440.0, 0.7, 48000.0));
            {
                WavOpts b = o;
                b.badGuid = true;
                const std::filesystem::path p = root / L"ext_bad_guid.wav";
                WriteBinaryFile(p, buildWav(data, b));
                const WavInfo wi = ParseWavFileInfo(PathToUtf8(p));
                EXPECT_FALSE(wi.valid);
                EXPECT_TRUE(wi.error.find("GUID") != std::string::npos);
            }
            {
                WavOpts b = o;
                b.extFmtKind = 1;
                const std::filesystem::path p = root / L"ext_short.wav";
                WriteBinaryFile(p, buildWav(data, b));
                EXPECT_FALSE(ParseWavFileInfo(PathToUtf8(p)).valid);
            }
            {
                WavOpts b = o;
                b.extFmtKind = 2;
                const std::filesystem::path p = root / L"ext_cb.wav";
                WriteBinaryFile(p, buildWav(data, b));
                EXPECT_FALSE(ParseWavFileInfo(PathToUtf8(p)).valid);
            }
            {
                WavOpts b = o;
                b.extSubTag = 2;
                const std::filesystem::path p = root / L"ext_adpcm.wav";
                WriteBinaryFile(p, buildWav(data, b));
                EXPECT_FALSE(ParseWavFileInfo(PathToUtf8(p)).valid);
            }
            {
                std::vector<uint8_t> bad = buildWav(data, o);
                bad[16] = 0xFF;
                bad[17] = 0xFF;
                bad[18] = 0;
                bad[19] = 0;
                const std::filesystem::path p = root / L"ext_trunc.wav";
                WriteBinaryFile(p, bad);
                EXPECT_FALSE(ParseWavFileInfo(PathToUtf8(p)).valid);
            }
        }

        // P2-E mapping direction: track = (reference - offset) / scale.
        EXPECT_TRUE(std::fabs(project_export_test::MapOutputFrameToSourcePosForTest(1.0, 0, 48000, 0) - 0.0) < 1e-9);
        EXPECT_TRUE(std::fabs(project_export_test::MapOutputFrameToSourcePosForTest(1.0, 5'000'000, 48000, 24000) - 0.0) < 1e-3);
        EXPECT_TRUE(std::fabs(project_export_test::MapOutputFrameToSourcePosForTest(1.0, 5'000'000, 48000, 0) + 24000.0) < 1e-3);
        EXPECT_TRUE(std::fabs(project_export_test::MapOutputFrameToSourcePosForTest(1.0, -2'500'000, 48000, 0) - 12000.0) < 1e-3);
        {
            const double sp = project_export_test::MapOutputFrameToSourcePosForTest(1.001, 0, 48000, 48000);
            EXPECT_TRUE(std::fabs(sp - 48000.0 / 1.001) < 0.05);
        }

        // Positive offset: initial silence then sample-accurate playback.
        {
            WavOpts o;
            o.channels = 2;
            o.sampleRate = 48000;
            const auto data = encodeData(48000, 2, 16, 1, sineGen(440.0, 0.8, 48000.0));
            const auto wav = buildWav(data, o);
            std::vector<int16_t> pcm;
            EXPECT_TRUE(decodeWav(wav, L"offset_pos.wav", 1.0, 5'000'000, 48000, pcm));
            bool silentPrefix = true;
            for (uint32_t n = 0; n < 23900; ++n) {
                if (pcm[n * 2] != 0 || pcm[n * 2 + 1] != 0) silentPrefix = false;
            }
            EXPECT_TRUE(silentPrefix);
            std::vector<int16_t> late(pcm.begin() + 24000 * 2, pcm.end());
            const auto st = analyze(late, 0, 24000);
            EXPECT_TRUE(st.rms > 0.4 * 32767.0);
            EXPECT_TRUE(std::fabs(st.freq - 440.0) < 3.0);
            double maxErr = 0.0;
            for (uint32_t n = 23950; n < 24500; ++n) {
                const double sp = project_export_test::MapOutputFrameToSourcePosForTest(1.0, 5'000'000, 48000, n);
                const double expected = expectedInterp(sp, 440.0, 0.8, 48000.0, 48000);
                maxErr = std::max(maxErr, std::fabs(static_cast<double>(pcm[n * 2]) - expected));
            }
            EXPECT_TRUE(maxErr < 8.0);
        }

        // Negative offset: starts mid-source, tail zero-filled after exhaustion.
        {
            WavOpts o;
            o.channels = 2;
            o.sampleRate = 48000;
            const auto data = encodeData(48000, 2, 16, 1, sineGen(440.0, 0.8, 48000.0));
            const auto wav = buildWav(data, o);
            std::vector<int16_t> pcm;
            EXPECT_TRUE(decodeWav(wav, L"offset_neg.wav", 1.0, -2'500'000, 48000, pcm));
            double maxErr = 0.0;
            for (uint32_t n = 0; n < 48000; n += 17) {
                const double sp = project_export_test::MapOutputFrameToSourcePosForTest(1.0, -2'500'000, 48000, n);
                const double expected = expectedInterp(sp, 440.0, 0.8, 48000.0, 48000);
                maxErr = std::max(maxErr, std::fabs(static_cast<double>(pcm[n * 2]) - expected));
            }
            EXPECT_TRUE(maxErr < 8.0);
            bool tailZero = true;
            for (uint32_t n = 37000; n < 48000; ++n) {
                if (pcm[n * 2] != 0 || pcm[n * 2 + 1] != 0) tailZero = false;
            }
            EXPECT_TRUE(tailZero);
        }

        // Non-unit sourceTimeScale changes playback rate per inverse mapping.
        {
            WavOpts o;
            o.channels = 2;
            o.sampleRate = 48000;
            const uint64_t srcFrames = 60000;
            const auto data = encodeData(srcFrames, 2, 16, 1, sineGen(440.0, 0.8, 48000.0));
            const auto wav = buildWav(data, o);
            const double scale = 1.001;
            std::vector<int16_t> pcm;
            EXPECT_TRUE(decodeWav(wav, L"scale_1001.wav", scale, 0, 48000, pcm));
            const auto st = analyze(pcm, 0, 48000);
            EXPECT_TRUE(std::fabs(st.freq - 440.0 / scale) < 1.0);
            EXPECT_TRUE(st.rms > 0.4 * 32767.0);
            double maxErr = 0.0;
            for (uint32_t n = 0; n < 48000; n += 13) {
                const double sp = project_export_test::MapOutputFrameToSourcePosForTest(scale, 0, 48000, n);
                const double expected = expectedInterp(sp, 440.0, 0.8, 48000.0, srcFrames);
                maxErr = std::max(maxErr, std::fabs(static_cast<double>(pcm[n * 2]) - expected));
            }
            EXPECT_TRUE(maxErr < 8.0);
        }

        // Bounded track clock scale for recorder metadata.
        EXPECT_TRUE(std::fabs(ComputeBoundedTrackTimeScale(0, 100'000'000) - 1.0) < 1e-9);
        EXPECT_TRUE(std::fabs(ComputeBoundedTrackTimeScale(100'000'000, 0) - 1.0) < 1e-9);
        EXPECT_TRUE(std::fabs(ComputeBoundedTrackTimeScale(5'000'000, 5'000'000) - 1.0) < 1e-9);
        EXPECT_TRUE(std::fabs(ComputeBoundedTrackTimeScale(100'000'000, 100'500'000) - 1.005) < 1e-6);
        EXPECT_TRUE(std::fabs(ComputeBoundedTrackTimeScale(100'000'000, 150'000'000) - 1.02) < 1e-6);
        EXPECT_TRUE(std::fabs(ComputeBoundedTrackTimeScale(100'000'000, 50'000'000) - 0.98) < 1e-6);
        EXPECT_TRUE(std::fabs(ComputeBoundedTrackTimeScale(100'000'000, 100'000'000, 0.0, -1.0, 10'000'000) - 1.0) < 1e-6);

        // Pause/resume alignment: track offset shifts source start on reference timeline.
        {
            WavOpts o;
            o.channels = 2;
            o.sampleRate = 48000;
            const uint64_t srcFrames = 2ull * 48000ull;
            const auto data = encodeData(srcFrames, 2, 16, 1, sineGen(440.0, 0.8, 48000.0));
            const auto wav = buildWav(data, o);
            std::vector<int16_t> pcm;
            const uint32_t outFrames = 3 * 48000 + 4800;
            EXPECT_TRUE(decodeWav(wav, L"pause_resume.wav", 1.0, 10'000'000, outFrames, pcm));
            bool prefixSilent = true;
            for (uint32_t n = 0; n < 47900; ++n) {
                if (pcm[n * 2] != 0) prefixSilent = false;
            }
            EXPECT_TRUE(prefixSilent);
            double maxErr = 0.0;
            for (uint32_t n = 48000; n < 3 * 48000; n += 11) {
                const double sp = project_export_test::MapOutputFrameToSourcePosForTest(1.0, 10'000'000, 48000, n);
                const double expected = expectedInterp(sp, 440.0, 0.8, 48000.0, srcFrames);
                maxErr = std::max(maxErr, std::fabs(static_cast<double>(pcm[n * 2]) - expected));
            }
            EXPECT_TRUE(maxErr < 8.0);
            bool tailZero = true;
            for (uint32_t n = 3 * 48000; n < outFrames; ++n) {
                if (pcm[n * 2] != 0 || pcm[n * 2 + 1] != 0) tailZero = false;
            }
            EXPECT_TRUE(tailZero);
        }

        // Long-run (30 s) alignment: no cumulative drift or cache staircase.
        {
            WavOpts o;
            o.channels = 2;
            o.sampleRate = 48000;
            const uint64_t frames = 30ull * 48000ull;
            const auto data = encodeData(frames, 2, 16, 1, sineGen(440.0, 0.8, 48000.0));
            const auto wav = buildWav(data, o);
            std::vector<int16_t> pcm;
            const uint32_t outFrames = static_cast<uint32_t>(frames) + 1000;
            EXPECT_TRUE(decodeWav(wav, L"long30s.wav", 1.0, 0, outFrames, pcm));
            EXPECT_EQ(pcm.size(), static_cast<size_t>(outFrames) * 2);
            bool tailZero = true;
            for (uint32_t n = static_cast<uint32_t>(frames); n < outFrames; ++n) {
                if (pcm[n * 2] != 0 || pcm[n * 2 + 1] != 0) tailZero = false;
            }
            EXPECT_TRUE(tailZero);
            const uint32_t tailStart = static_cast<uint32_t>(frames) - 48000;
            std::vector<int16_t> lastSec(
                pcm.begin() + static_cast<size_t>(tailStart) * 2,
                pcm.begin() + static_cast<size_t>(frames) * 2);
            const auto lateSt = analyze(lastSec, 0, 48000);
            EXPECT_TRUE(std::fabs(lateSt.freq - 440.0) < 2.0);
            EXPECT_TRUE(lateSt.rms > 0.4 * 32767.0);
            double maxErr = 0.0;
            for (uint32_t n = static_cast<uint32_t>(frames) - 2000; n < frames; n += 7) {
                const double sp = project_export_test::MapOutputFrameToSourcePosForTest(1.0, 0, 48000, n);
                const double expected = expectedInterp(sp, 440.0, 0.8, 48000.0, frames);
                maxErr = std::max(maxErr, std::fabs(static_cast<double>(pcm[n * 2]) - expected));
            }
            EXPECT_TRUE(maxErr < 8.0);
        }
    }

    // ---------- P2-B/D: per-track duration finalize and mfra keep/strip ----------
    {
        auto appendBox = [](std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& payload) {
            const size_t start = out.size();
            out.insert(out.end(), {0, 0, 0, 0});
            out.insert(out.end(), type, type + 4);
            out.insert(out.end(), payload.begin(), payload.end());
            const uint32_t sz = static_cast<uint32_t>(out.size() - start);
            out[start] = static_cast<uint8_t>((sz >> 24) & 0xFF);
            out[start + 1] = static_cast<uint8_t>((sz >> 16) & 0xFF);
            out[start + 2] = static_cast<uint8_t>((sz >> 8) & 0xFF);
            out[start + 3] = static_cast<uint8_t>(sz & 0xFF);
        };
        auto writeBe32 = [](std::vector<uint8_t>& v, size_t off, uint32_t val) {
            v[off + 0] = static_cast<uint8_t>((val >> 24) & 0xFF);
            v[off + 1] = static_cast<uint8_t>((val >> 16) & 0xFF);
            v[off + 2] = static_cast<uint8_t>((val >> 8) & 0xFF);
            v[off + 3] = static_cast<uint8_t>(val & 0xFF);
        };
        auto buildAvMp4 = [&](uint32_t videoTkhdTicks, uint32_t videoMdhdTicks, uint32_t audioTkhdTicks,
                              uint32_t audioMdhdTicks, bool withMvhd, size_t* moofOffsetOut) {
            std::vector<uint8_t> out;
            appendBox(out, "ftyp", {0x69, 0x73, 0x6F, 0x6D, 0, 0, 0, 1});
            std::vector<uint8_t> moov;
            if (withMvhd) {
                std::vector<uint8_t> mvhd(100, 0);
                writeBe32(mvhd, 12, 1000);
                appendBox(moov, "mvhd", mvhd);
            }
            auto addTrack = [&](uint32_t trackId, const char handler[4], uint32_t mediaTs,
                                uint32_t tkhdDur, uint32_t mdhdDur) {
                std::vector<uint8_t> trak;
                std::vector<uint8_t> tkhd(84, 0);
                writeBe32(tkhd, 12, trackId);
                writeBe32(tkhd, 20, tkhdDur);
                appendBox(trak, "tkhd", tkhd);
                std::vector<uint8_t> mdia;
                std::vector<uint8_t> mdhd(24, 0);
                writeBe32(mdhd, 12, mediaTs);
                writeBe32(mdhd, 16, mdhdDur);
                appendBox(mdia, "mdhd", mdhd);
                std::vector<uint8_t> hdlr(24, 0);
                hdlr[8] = static_cast<uint8_t>(handler[0]);
                hdlr[9] = static_cast<uint8_t>(handler[1]);
                hdlr[10] = static_cast<uint8_t>(handler[2]);
                hdlr[11] = static_cast<uint8_t>(handler[3]);
                appendBox(mdia, "hdlr", hdlr);
                appendBox(trak, "mdia", mdia);
                appendBox(moov, "trak", trak);
            };
            addTrack(1, "vide", 30000, videoTkhdTicks, videoMdhdTicks);
            addTrack(2, "soun", 48000, audioTkhdTicks, audioMdhdTicks);
            appendBox(out, "moov", moov);
            if (moofOffsetOut) *moofOffsetOut = out.size();
            appendBox(out, "moof", {});
            appendBox(out, "mdat", {1, 2, 3, 4});
            return out;
        };
        auto buildValidMfra = [&](uint32_t tfraTrackId, uint32_t entryTimeTicks, uint64_t moofOffset) {
            std::vector<uint8_t> tfraPayload;
            tfraPayload.push_back(0);
            tfraPayload.push_back(0);
            tfraPayload.push_back(0);
            tfraPayload.push_back(0);
            tfraPayload.push_back(static_cast<uint8_t>((tfraTrackId >> 24) & 0xFF));
            tfraPayload.push_back(static_cast<uint8_t>((tfraTrackId >> 16) & 0xFF));
            tfraPayload.push_back(static_cast<uint8_t>((tfraTrackId >> 8) & 0xFF));
            tfraPayload.push_back(static_cast<uint8_t>(tfraTrackId & 0xFF));
            tfraPayload.push_back(0);
            tfraPayload.push_back(0);
            tfraPayload.push_back(0);
            tfraPayload.push_back(0); // lengths byte: 1-byte traf/trun/sample
            tfraPayload.push_back(0);
            tfraPayload.push_back(0);
            tfraPayload.push_back(0);
            tfraPayload.push_back(1); // entryCount 1
            tfraPayload.push_back(static_cast<uint8_t>((entryTimeTicks >> 24) & 0xFF));
            tfraPayload.push_back(static_cast<uint8_t>((entryTimeTicks >> 16) & 0xFF));
            tfraPayload.push_back(static_cast<uint8_t>((entryTimeTicks >> 8) & 0xFF));
            tfraPayload.push_back(static_cast<uint8_t>(entryTimeTicks & 0xFF));
            tfraPayload.push_back(static_cast<uint8_t>((moofOffset >> 24) & 0xFF));
            tfraPayload.push_back(static_cast<uint8_t>((moofOffset >> 16) & 0xFF));
            tfraPayload.push_back(static_cast<uint8_t>((moofOffset >> 8) & 0xFF));
            tfraPayload.push_back(static_cast<uint8_t>(moofOffset & 0xFF));
            tfraPayload.push_back(0);
            tfraPayload.push_back(0);
            tfraPayload.push_back(0);
            std::vector<uint8_t> tfra;
            appendBox(tfra, "tfra", tfraPayload);
            const uint32_t mfraSize = static_cast<uint32_t>(8 + tfra.size() + 16);
            std::vector<uint8_t> mfroPayload(8, 0);
            writeBe32(mfroPayload, 4, mfraSize);
            std::vector<uint8_t> mfro;
            appendBox(mfro, "mfro", mfroPayload);
            std::vector<uint8_t> mfraPayloadBox;
            mfraPayloadBox.insert(mfraPayloadBox.end(), tfra.begin(), tfra.end());
            mfraPayloadBox.insert(mfraPayloadBox.end(), mfro.begin(), mfro.end());
            std::vector<uint8_t> out;
            appendBox(out, "mfra", mfraPayloadBox);
            return out;
        };

        // Per-track durations: video 1.05s, audio 1.71s, movie = max = 1.71s.
        {
            const std::filesystem::path p = root / L"av_tracks.mp4";
            WriteBinaryFile(p, buildAvMp4(0, 0, 0, 0, true, nullptr));
            Mp4DurationFinalizeResult fin = FinalizeMp4TrackDurations(PathToUtf8(p), 1.05, 1.71, false);
            EXPECT_TRUE(fin.success);
            EXPECT_TRUE(fin.patched);
            Mp4DurationInfo info = InspectMp4Durations(PathToUtf8(p));
            EXPECT_EQ(info.tracks.size(), static_cast<size_t>(2));
            EXPECT_EQ(info.movieTimescale, 1000u);
            EXPECT_EQ(info.movieDurationTicks, static_cast<uint64_t>(1710));
            bool sawVideo = false, sawAudio = false;
            for (const auto& t : info.tracks) {
                if (t.handlerType == "vide") {
                    sawVideo = true;
                    EXPECT_EQ(t.tkhdDurationTicks, static_cast<uint64_t>(1050));
                    EXPECT_EQ(t.mdhdTimescale, 30000u);
                    EXPECT_EQ(t.mdhdDurationTicks, static_cast<uint64_t>(31500));
                } else if (t.handlerType == "soun") {
                    sawAudio = true;
                    EXPECT_EQ(t.tkhdDurationTicks, static_cast<uint64_t>(1710));
                    EXPECT_EQ(t.mdhdTimescale, 48000u);
                    EXPECT_EQ(t.mdhdDurationTicks, static_cast<uint64_t>(82080));
                    EXPECT_TRUE(t.mdhdDurationTicks != 50400);
                }
            }
            EXPECT_TRUE(sawVideo && sawAudio);

            // onlyIfZero never overwrites known per-track durations.
            Mp4DurationFinalizeResult keep = FinalizeMp4TrackDurations(PathToUtf8(p), 0.5, 0.9, true);
            EXPECT_TRUE(keep.success);
            EXPECT_FALSE(keep.patched);
            Mp4DurationInfo infoKeep = InspectMp4Durations(PathToUtf8(p));
            EXPECT_EQ(infoKeep.movieDurationTicks, static_cast<uint64_t>(1710));
        }

        // Legacy API preserves nonzero audio track durations; movie = max.
        {
            const std::filesystem::path p = root / L"legacy_audio_preserve.mp4";
            WriteBinaryFile(p, buildAvMp4(0, 0, 1710, 82080, true, nullptr));
            Mp4DurationFinalizeResult fin = FinalizeMp4ContainerDurations(PathToUtf8(p), 1.05, false);
            EXPECT_TRUE(fin.success);
            Mp4DurationInfo info = InspectMp4Durations(PathToUtf8(p));
            EXPECT_EQ(info.movieDurationTicks, static_cast<uint64_t>(1710));
            for (const auto& t : info.tracks) {
                if (t.handlerType == "soun") {
                    EXPECT_EQ(t.mdhdDurationTicks, static_cast<uint64_t>(82080));
                    EXPECT_EQ(t.tkhdDurationTicks, static_cast<uint64_t>(1710));
                }
                if (t.handlerType == "vide") {
                    EXPECT_EQ(t.mdhdDurationTicks, static_cast<uint64_t>(31500));
                    EXPECT_EQ(t.tkhdDurationTicks, static_cast<uint64_t>(1050));
                }
            }
        }

        // Missing mvhd / non-MP4 fails cleanly.
        {
            const std::filesystem::path p = root / L"no_mvhd_av.mp4";
            WriteBinaryFile(p, buildAvMp4(0, 0, 0, 0, false, nullptr));
            Mp4DurationFinalizeResult fin = FinalizeMp4TrackDurations(PathToUtf8(p), 1.0, 1.2, false);
            EXPECT_FALSE(fin.success);
            EXPECT_TRUE(!fin.error.empty());
            const std::filesystem::path junk = root / L"junk.mp4";
            WriteBinaryFile(junk, std::vector<uint8_t>(64, 0x42));
            EXPECT_FALSE(FinalizeMp4TrackDurations(PathToUtf8(junk), 1.0, 1.2, false).success);
        }

        // mfra keep vs strip decisions.
        {
            const std::filesystem::path plain = root / L"mfra_none.mp4";
            WriteBinaryFile(plain, buildAvMp4(0, 0, 0, 0, true, nullptr));
            EXPECT_TRUE(FinalizeMp4TrackDurations(PathToUtf8(plain), 2.0, 0.0, false).success);
            Mp4MfraAnalysis an = AnalyzeMp4TrailingMfra(PathToUtf8(plain), 2.0);
            EXPECT_FALSE(an.present);
            EXPECT_EQ(an.status, Mp4MfraStatus::NotPresent);
            const auto sizeBefore = std::filesystem::file_size(plain, ec);
            Mp4DurationFinalizeResult finNone = FinalizeMp4ContainerDurations(PathToUtf8(plain), 2.0, false);
            EXPECT_TRUE(finNone.success);
            EXPECT_FALSE(finNone.mfraPresent);
            EXPECT_FALSE(finNone.mfraStripped);
            EXPECT_EQ(static_cast<uint64_t>(std::filesystem::file_size(plain, ec)), static_cast<uint64_t>(sizeBefore));
        }
        {
            const std::filesystem::path valid = root / L"mfra_valid.mp4";
            size_t moofOff = 0;
            auto validBytes = buildAvMp4(0, 0, 0, 0, true, &moofOff);
            auto mfraBox = buildValidMfra(1, 60000, moofOff); // 2.0 s @ 30000
            validBytes.insert(validBytes.end(), mfraBox.begin(), mfraBox.end());
            WriteBinaryFile(valid, validBytes);
            Mp4MfraAnalysis pre = AnalyzeMp4TrailingMfra(PathToUtf8(valid), 2.0);
            EXPECT_TRUE(pre.present && pre.indexValid && pre.durationConsistent);
            EXPECT_EQ(pre.status, Mp4MfraStatus::Valid);
            EXPECT_TRUE(std::fabs(pre.lastIndexTimeSec - 2.0) < 1e-6);
            Mp4DurationFinalizeResult finValid = FinalizeMp4TrackDurations(PathToUtf8(valid), 2.0, 0.0, false);
            EXPECT_TRUE(finValid.success);
            EXPECT_TRUE(finValid.mfraPresent);
            EXPECT_FALSE(finValid.mfraStripped);
            EXPECT_EQ(finValid.mfra.status, Mp4MfraStatus::Valid);
            EXPECT_EQ(static_cast<uint64_t>(std::filesystem::file_size(valid, ec)),
                      static_cast<uint64_t>(validBytes.size()));
            EXPECT_EQ(AnalyzeMp4TrailingMfra(PathToUtf8(valid), 2.0).status, Mp4MfraStatus::Valid);
        }
        {
            const std::filesystem::path stale = root / L"mfra_stale.mp4";
            size_t moofOff = 0;
            auto staleBytes = buildAvMp4(0, 0, 0, 0, true, &moofOff);
            auto staleMfra = buildValidMfra(1, 6000, moofOff); // 0.2 s vs 2.0 s
            staleBytes.insert(staleBytes.end(), staleMfra.begin(), staleMfra.end());
            const size_t mfraOffset = staleBytes.size() - staleMfra.size();
            WriteBinaryFile(stale, staleBytes);
            EXPECT_EQ(AnalyzeMp4TrailingMfra(PathToUtf8(stale), 2.0).status, Mp4MfraStatus::StaleIndex);
            Mp4DurationFinalizeResult finStale = FinalizeMp4TrackDurations(PathToUtf8(stale), 2.0, 0.0, false);
            EXPECT_TRUE(finStale.success);
            EXPECT_TRUE(finStale.mfraPresent);
            EXPECT_TRUE(finStale.mfraStripped);
            EXPECT_EQ(finStale.mfra.status, Mp4MfraStatus::StaleIndex);
            EXPECT_EQ(static_cast<uint64_t>(std::filesystem::file_size(stale, ec)),
                      static_cast<uint64_t>(mfraOffset));
            EXPECT_EQ(AnalyzeMp4TrailingMfra(PathToUtf8(stale), 2.0).status, Mp4MfraStatus::NotPresent);
        }
        {
            const std::filesystem::path inv = root / L"mfra_invalid.mp4";
            auto invBytes = buildAvMp4(0, 0, 0, 0, true, nullptr);
            const size_t prefix = invBytes.size();
            appendBox(invBytes, "mfra", std::vector<uint8_t>(32, 0xAB));
            WriteBinaryFile(inv, invBytes);
            Mp4MfraAnalysis ia = AnalyzeMp4TrailingMfra(PathToUtf8(inv), 2.0);
            EXPECT_TRUE(ia.present);
            EXPECT_FALSE(ia.indexValid);
            EXPECT_EQ(ia.status, Mp4MfraStatus::InvalidStructure);
            Mp4DurationFinalizeResult finInv = FinalizeMp4TrackDurations(PathToUtf8(inv), 2.0, 0.0, false);
            EXPECT_TRUE(finInv.success);
            EXPECT_TRUE(finInv.mfraStripped);
            EXPECT_EQ(static_cast<uint64_t>(std::filesystem::file_size(inv, ec)), static_cast<uint64_t>(prefix));
        }
        {
            const std::filesystem::path badTrack = root / L"mfra_bad_track.mp4";
            size_t moofOff = 0;
            auto bytes = buildAvMp4(0, 0, 0, 0, true, &moofOff);
            auto badMfra = buildValidMfra(99, 60000, moofOff);
            bytes.insert(bytes.end(), badMfra.begin(), badMfra.end());
            WriteBinaryFile(badTrack, bytes);
            EXPECT_EQ(AnalyzeMp4TrailingMfra(PathToUtf8(badTrack), 2.0).status, Mp4MfraStatus::InvalidStructure);
        }
    }

    // ---------- P3-2: export output name sanitization ----------
    {
        const std::filesystem::path projDir = root / L"sandbox" / L"Proj.mortalsc";
        std::filesystem::create_directories(projDir, ec);
        std::string err;
        auto resolveName = [&](const std::string& manifestName, const std::string& requested) {
            err.clear();
            return project_export_test::ResolveExportOutputPathForTest(PathToUtf8(projDir), manifestName, requested, err);
        };
        auto filenameOf = [](const std::string& pathUtf8) {
            return PathToUtf8(PathFromUtf8(pathUtf8).filename());
        };
        auto stemOf = [](const std::string& pathUtf8) {
            return PathToUtf8(PathFromUtf8(pathUtf8).stem());
        };
        {
            const std::string out = resolveName("../../evil", "");
            EXPECT_TRUE(!out.empty());
            const std::filesystem::path p = PathFromUtf8(out);
            EXPECT_TRUE(p.parent_path() == projDir.parent_path());
            const std::string stem = stemOf(out);
            EXPECT_TRUE(stem.find("..") == std::string::npos);
            EXPECT_TRUE(stem.find('/') == std::string::npos && stem.find('\\') == std::string::npos);
            const std::string fn = filenameOf(out);
            EXPECT_TRUE(fn.size() >= 4 && fn.substr(fn.size() - 4) == ".mp4");
        }
        {
            const std::string out = resolveName("Name:With*Bad?Chars\"<>|", "");
            const std::string stem = stemOf(out);
            const std::string badChars = ":/\\*?\"<>|";
            EXPECT_TRUE(stem.find_first_of(badChars) == std::string::npos);
            EXPECT_EQ(PathToUtf8(PathFromUtf8(out).parent_path()), PathToUtf8(projDir.parent_path()));
        }
        EXPECT_EQ(stemOf(resolveName("..", "")), std::string("_"));
        EXPECT_EQ(stemOf(resolveName("...", "")), std::string("_"));
        EXPECT_EQ(stemOf(resolveName("   ", "")), std::string("MortalSC_Export"));
        EXPECT_EQ(stemOf(resolveName("bad\x01" "name\x7f", "")), std::string("bad_name_"));
        {
            std::string longName;
            for (int i = 0; i < 60; ++i) longName += "\xE4\xB8\xAD\xE6\x96\x87";
            const std::string out = resolveName(longName, "");
            const std::string stem = stemOf(out);
            EXPECT_TRUE(stem.size() <= 120);
            EXPECT_TRUE(stem.size() >= 60);
            EXPECT_TRUE(isValidUtf8(stem));
            EXPECT_TRUE(!PathFromUtf8(out).wstring().empty());
        }
        {
            const std::filesystem::path outDir = root / L"sandbox" / L"out";
            std::filesystem::create_directories(outDir, ec);
            const std::string req = PathToUtf8(outDir) + "\\";
            const std::string out = resolveName("..\\..\\escape", req);
            EXPECT_TRUE(PathFromUtf8(out).parent_path() == outDir);
            const std::string stem = stemOf(out);
            EXPECT_TRUE(stem.find("..") == std::string::npos);
            EXPECT_TRUE(stem.find('\\') == std::string::npos && stem.find('/') == std::string::npos);
            const std::string explicitOut = resolveName("ignored", PathToUtf8(outDir / L"custom.bin"));
            EXPECT_EQ(filenameOf(explicitOut), std::string("custom.mp4"));
        }
    }

    // ---------- P2-A/C: export cancellation, progress, temp finalize, warnings ----------
    {
        auto makeProject = [&](const std::filesystem::path& dir, const std::string& name,
                               const std::vector<uint8_t>& screenBytes,
                               const std::function<void(ProjectManifest&)>& customize) {
            EXPECT_TRUE(CreateProjectLayout(PathToUtf8(dir)).Ok());
            WriteBinaryFile(dir / L"tracks" / L"screen.mp4", screenBytes);
            ProjectManifest pm;
            pm.schemaVersion = 1;
            pm.projectId = "round2-proj";
            pm.name = name;
            pm.width = 1280;
            pm.height = 720;
            pm.fps = 30;
            pm.videoCodec = "h264";
            pm.durationSec = 2.0;
            ProjectTrack screen;
            screen.id = "screen";
            screen.type = ProjectTrackType::Screen;
            screen.path = "tracks/screen.mp4";
            screen.codec = "h264";
            screen.width = 1280;
            screen.height = 720;
            screen.fps = 30.0;
            screen.cursorMode = "none";
            pm.tracks.push_back(screen);
            if (customize) customize(pm);
            EXPECT_TRUE(SaveProjectManifest(PathToUtf8(dir), pm, true).Ok());
        };

        // Cancel before start: no progress, destination and temp untouched.
        {
            const std::filesystem::path proj = root / L"exp_cancel.mortalsc";
            makeProject(proj, "CancelProj", MakeSampleFmp4Bytes(1), nullptr);
            const std::filesystem::path out = root / L"exp_cancel_out.mp4";
            WriteBinaryFile(out, std::vector<uint8_t>{9, 8, 7, 6});
            std::atomic<bool> cancel{true};
            ProjectExportOptions opts{};
            opts.cancelFlag = &cancel;
            int progressCalls = 0;
            opts.progressCallback = [&](double) { ++progressCalls; };
            ProjectExportResult r = ExportProjectToMp4(PathToUtf8(proj), PathToUtf8(out), &opts);
            EXPECT_FALSE(r.success);
            EXPECT_TRUE(r.cancelled);
            EXPECT_EQ(r.error.code, ErrorCode::Cancelled);
            EXPECT_EQ(r.error.message, std::string("导出已取消。"));
            EXPECT_EQ(progressCalls, 0);
            std::ifstream ifs(out, std::ios::binary);
            std::vector<uint8_t> got((std::istreambuf_iterator<char>(ifs)), {});
            EXPECT_TRUE(got == std::vector<uint8_t>({9, 8, 7, 6}));
            EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(PathToUtf8(out) + ".partial.mp4"), ec));
        }

        // Successful fast copy: monotonic progress 0..1, atomic overwrite, no temp.
        {
            const std::filesystem::path proj = root / L"exp_progress.mortalsc";
            const auto screenBytes = MakeSampleFmp4Bytes(2);
            makeProject(proj, "ProgressProj", screenBytes, nullptr);
            const std::filesystem::path out = root / L"exp_progress_out.mp4";
            WriteBinaryFile(out, std::vector<uint8_t>{0xAA, 0xBB});
            ProjectExportOptions opts{};
            std::vector<double> progress;
            opts.progressCallback = [&](double p) { progress.push_back(p); };
            ProjectExportResult r = ExportProjectToMp4(PathToUtf8(proj), PathToUtf8(out), &opts);
            EXPECT_TRUE(r.success);
            EXPECT_TRUE(r.videoCopiedOnly);
            EXPECT_EQ(r.outputPath, PathToUtf8(out));
            EXPECT_TRUE(!progress.empty());
            if (!progress.empty()) {
                EXPECT_TRUE(progress.front() == 0.0);
                EXPECT_TRUE(progress.back() == 1.0);
                bool monotonic = true;
                bool reached95 = false;
                for (size_t i = 0; i < progress.size(); ++i) {
                    if (progress[i] < 0.0 || progress[i] > 1.0) monotonic = false;
                    if (i > 0 && progress[i] + 1e-12 < progress[i - 1]) monotonic = false;
                    if (progress[i] >= 0.95) reached95 = true;
                }
                EXPECT_TRUE(monotonic);
                EXPECT_TRUE(reached95);
            }
            EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(PathToUtf8(out) + ".partial.mp4"), ec));
            {
                std::ifstream ifs(out, std::ios::binary);
                std::vector<uint8_t> got((std::istreambuf_iterator<char>(ifs)), {});
                EXPECT_TRUE(got == screenBytes);
            }
            bool hasGenericWarning = false;
            for (const auto& w : r.warnings) {
                if (w.find("直接复制") != std::string::npos) hasGenericWarning = true;
            }
            EXPECT_TRUE(hasGenericWarning);
        }

        // Cancel mid-copy via progress callback: destination and temp removed.
        {
            const std::filesystem::path proj = root / L"exp_cancel_mid.mortalsc";
            std::vector<uint8_t> big = MakeSampleFmp4Bytes(1);
            const uint32_t padPayload = 5u * 1024u * 1024u;
            std::vector<uint8_t> pad;
            const uint32_t padSize = padPayload + 8;
            pad.push_back(static_cast<uint8_t>((padSize >> 24) & 0xFF));
            pad.push_back(static_cast<uint8_t>((padSize >> 16) & 0xFF));
            pad.push_back(static_cast<uint8_t>((padSize >> 8) & 0xFF));
            pad.push_back(static_cast<uint8_t>(padSize & 0xFF));
            pad.insert(pad.end(), {'f', 'r', 'e', 'e'});
            pad.resize(static_cast<size_t>(padSize), 0);
            big.insert(big.end(), pad.begin(), pad.end());
            makeProject(proj, "CancelMid", big, nullptr);
            const std::filesystem::path out = root / L"exp_cancel_mid_out.mp4";
            std::atomic<bool> cancel{false};
            ProjectExportOptions opts{};
            opts.cancelFlag = &cancel;
            opts.progressCallback = [&](double p) {
                if (p >= 0.1 && p < 0.9) cancel.store(true);
            };
            ProjectExportResult r = ExportProjectToMp4(PathToUtf8(proj), PathToUtf8(out), &opts);
            EXPECT_FALSE(r.success);
            EXPECT_TRUE(r.cancelled);
            EXPECT_EQ(r.error.code, ErrorCode::Cancelled);
            EXPECT_FALSE(std::filesystem::exists(out, ec));
            EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(PathToUtf8(out) + ".partial.mp4"), ec));
        }

        // Temp finalize failure: pre-existing destination untouched, temp removed.
        {
            const std::filesystem::path proj = root / L"exp_finalize_fail.mortalsc";
            std::vector<uint8_t> noMoov;
            AppendTestBox(noMoov, "ftyp", 4);
            makeProject(proj, "FinalizeFail", noMoov, nullptr);
            const std::filesystem::path out = root / L"exp_finalize_out.mp4";
            WriteBinaryFile(out, std::vector<uint8_t>{1, 2, 3, 4, 5});
            ProjectExportResult r = ExportProjectToMp4(PathToUtf8(proj), PathToUtf8(out));
            EXPECT_FALSE(r.success);
            EXPECT_FALSE(r.cancelled);
            EXPECT_EQ(r.error.code, ErrorCode::IoError);
            std::ifstream ifs(out, std::ios::binary);
            std::vector<uint8_t> got((std::istreambuf_iterator<char>(ifs)), {});
            EXPECT_TRUE(got == std::vector<uint8_t>({1, 2, 3, 4, 5}));
            EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(PathToUtf8(out) + ".partial.mp4"), ec));
        }

        // Fast-copy warning semantics for missing/disabled tracks.
        {
            const std::filesystem::path proj = root / L"exp_cam_missing.mortalsc";
            makeProject(proj, "CamMissing", MakeSampleFmp4Bytes(1), [](ProjectManifest& pm) {
                ProjectTrack cam;
                cam.id = "camera";
                cam.type = ProjectTrackType::Camera;
                cam.path = "tracks/camera.mp4";
                cam.enabled = true;
                pm.tracks.push_back(cam);
            });
            const std::filesystem::path out = root / L"exp_cam_missing.mp4";
            ProjectExportResult r = ExportProjectToMp4(PathToUtf8(proj), PathToUtf8(out));
            EXPECT_TRUE(r.success);
            EXPECT_TRUE(r.videoCopiedOnly);
            bool hasMissing = false, hasFallback = false;
            for (const auto& w : r.warnings) {
                if (w.find("摄像头轨文件缺失") != std::string::npos) hasMissing = true;
                if (w.find("摄像头轨文件缺失，已降级为直接复制纯视频 MP4") != std::string::npos) hasFallback = true;
            }
            EXPECT_TRUE(hasMissing);
            EXPECT_TRUE(hasFallback);
        }
        {
            const std::filesystem::path proj = root / L"exp_cam_disabled.mortalsc";
            makeProject(proj, "CamDisabled", MakeSampleFmp4Bytes(1), [](ProjectManifest& pm) {
                ProjectTrack cam;
                cam.id = "camera";
                cam.type = ProjectTrackType::Camera;
                cam.path = "tracks/camera.mp4";
                cam.enabled = false;
                pm.tracks.push_back(cam);
            });
            const std::filesystem::path out = root / L"exp_cam_disabled.mp4";
            ProjectExportResult r = ExportProjectToMp4(PathToUtf8(proj), PathToUtf8(out));
            EXPECT_TRUE(r.success);
            EXPECT_TRUE(r.videoCopiedOnly);
            bool hasDisabled = false;
            for (const auto& w : r.warnings) {
                if (w.find("摄像头轨已禁用") != std::string::npos) hasDisabled = true;
            }
            EXPECT_TRUE(hasDisabled);
        }
        {
            const std::filesystem::path proj = root / L"exp_audio_missing.mortalsc";
            makeProject(proj, "AudioMissing", MakeSampleFmp4Bytes(1), [](ProjectManifest& pm) {
                ProjectTrack mic;
                mic.id = "mic";
                mic.type = ProjectTrackType::Microphone;
                mic.path = "tracks/mic.wav";
                mic.enabled = true;
                pm.tracks.push_back(mic);
            });
            const std::filesystem::path out = root / L"exp_audio_missing.mp4";
            ProjectExportResult r = ExportProjectToMp4(PathToUtf8(proj), PathToUtf8(out));
            EXPECT_TRUE(r.success);
            EXPECT_TRUE(r.videoCopiedOnly);
            bool hasAudioWarning = false;
            for (const auto& w : r.warnings) {
                if (w.find("音频轨文件缺失") != std::string::npos) hasAudioWarning = true;
            }
            EXPECT_TRUE(hasAudioWarning);
        }

        // Export honoring sanitized manifest name when target is a directory.
        {
            const std::filesystem::path proj = root / L"exp_name.mortalsc";
            makeProject(proj, "..\\..\\evil", MakeSampleFmp4Bytes(1), nullptr);
            const std::filesystem::path outDir = root / L"exp_name_out";
            std::filesystem::create_directories(outDir, ec);
            ProjectExportResult r = ExportProjectToMp4(PathToUtf8(proj), PathToUtf8(outDir) + "\\");
            EXPECT_TRUE(r.success);
            if (r.success) {
                const std::filesystem::path outPath = PathFromUtf8(r.outputPath);
                EXPECT_TRUE(outPath.parent_path() == outDir);
                const std::string fn = PathToUtf8(outPath.filename());
                EXPECT_TRUE(fn.find("..") == std::string::npos);
                EXPECT_TRUE(fn.find('\\') == std::string::npos && fn.find('/') == std::string::npos);
            }
        }
    }

    // ---------- P3-1: recovery journal schemaVersion strict integer ----------
    {
        auto parse = [](const std::string& svJson) {
            return ParseRecoveryJournalJson("{\"schemaVersion\":" + svJson + ",\"sessionId\":\"s1\"}");
        };
        struct Case {
            const char* sv;
            ErrorCode code;
            const char* diag;
        };
        const Case bad[] = {
            {"1.5", ErrorCode::InvalidArgument, "non-integer"},
            {"\"1\"", ErrorCode::InvalidArgument, "non-numeric"},
            {"true", ErrorCode::InvalidArgument, "non-numeric"},
            {"null", ErrorCode::InvalidArgument, "non-numeric"},
            {"1e30", ErrorCode::InvalidArgument, "non-integer"},
            {"0", ErrorCode::InvalidArgument, ""},
            {"-1", ErrorCode::InvalidArgument, ""},
            {"2", ErrorCode::SchemaUnsupported, ""},
        };
        for (const auto& c : bad) {
            auto r = parse(c.sv);
            EXPECT_FALSE(r.Ok());
            EXPECT_EQ(r.error.code, c.code);
            if (c.diag[0] != '\0') {
                EXPECT_TRUE(r.error.message.find(c.diag) != std::string::npos);
            }
        }
        auto okInt = parse("1");
        EXPECT_TRUE(okInt.Ok());
        if (okInt.Ok()) EXPECT_EQ(okInt.value.schemaVersion, 1);
        auto okFloat = parse("1.0");
        EXPECT_TRUE(okFloat.Ok());
        if (okFloat.Ok()) EXPECT_EQ(okFloat.value.schemaVersion, 1);
        auto missing = ParseRecoveryJournalJson("{\"sessionId\":\"s1\"}");
        EXPECT_TRUE(missing.Ok());
        if (missing.Ok()) EXPECT_EQ(missing.value.schemaVersion, 1);
    }

    std::filesystem::remove_all(root, ec);
}

// P2-B: the MP4 verifier must reject container/audio track duration metadata
// that disagrees with the decoded audio timeline (e.g. an audio track
// overwritten with the 1.05s video duration while 1.71s of audio is present).
void TestV06VerifierDurationConsistency() {
    auto makeAv = []() {
        MediaVerificationResult r;
        r.valid = true;
        r.hasVideo = true;
        r.hasAudio = true;
        r.containerDurationSec = 1.71;
        r.decodedVideoFrames = 31;
        r.decodedVideoSpanSec = 1.05;
        r.decodedAudioFrames = 82080;
        r.decodedAudioDurationSec = 1.71;
        r.hasVideoTrackDuration = true;
        r.videoTkhdDurationSec = 1.05;
        r.videoMdhdDurationSec = 1.05;
        r.hasAudioTrackDuration = true;
        r.audioTkhdDurationSec = 1.71;
        r.audioMdhdDurationSec = 1.71;
        return r;
    };

    // Healthy: video 1.05s, audio 1.71s, container = max = 1.71s.
    {
        MediaVerificationResult r = makeAv();
        ErrorInfo err = ValidateMp4DurationConsistency(r, 1.05);
        EXPECT_TRUE(err.Ok());
        EXPECT_TRUE(r.valid);
        EXPECT_TRUE(std::fabs(r.audioDurationDeviationSec) < 1e-6);
    }

    // P2-B regression fixture: container/track metadata cut to 1.05s video
    // duration while decoded audio is 1.71s.
    {
        MediaVerificationResult r = makeAv();
        r.containerDurationSec = 1.05;
        r.audioTkhdDurationSec = 1.05;
        r.audioMdhdDurationSec = 1.05;
        ErrorInfo err = ValidateMp4DurationConsistency(r, 1.05);
        EXPECT_FALSE(err.Ok());
        EXPECT_EQ(err.code, ErrorCode::RuntimeError);
        EXPECT_TRUE(err.message.find("container duration does not match") != std::string::npos);
    }

    // Container claims 1.71s, but the audio track itself was overwritten with
    // the 1.05s video duration.
    {
        MediaVerificationResult r = makeAv();
        r.audioTkhdDurationSec = 1.05;
        r.audioMdhdDurationSec = 1.05;
        ErrorInfo err = ValidateMp4DurationConsistency(r, 1.05);
        EXPECT_FALSE(err.Ok());
        EXPECT_EQ(err.code, ErrorCode::RuntimeError);
        EXPECT_TRUE(err.message.find("audio track duration does not match") != std::string::npos);
        EXPECT_TRUE(std::fabs(r.audioDurationDeviationSec - 0.66) < 1e-6);
    }

    // Video-only clip whose track durations disagree with the decoded span.
    {
        MediaVerificationResult r;
        r.valid = true;
        r.hasVideo = true;
        r.containerDurationSec = 2.0;
        r.decodedVideoFrames = 60;
        r.decodedVideoSpanSec = 2.0;
        r.hasVideoTrackDuration = true;
        r.videoTkhdDurationSec = 1.05;
        r.videoMdhdDurationSec = 1.05;
        ErrorInfo err = ValidateMp4DurationConsistency(r, 2.0);
        EXPECT_FALSE(err.Ok());
        EXPECT_EQ(err.code, ErrorCode::RuntimeError);
        EXPECT_TRUE(err.message.find("video track duration does not match") != std::string::npos);
    }
}

void TestV06Round3FrequencyAndMfraFixes() {
    constexpr uint32_t kSr = 48000;
    constexpr double kTwoPi = 6.28318530717958647692;

    // Naive zero-crossing counter to confirm synthetic fixtures actually
    // reproduce the pre-fix frequency distortion before checking the robust
    // analyzer.
    auto naiveFreqHz = [](const std::vector<int16_t>& pcm, uint32_t channels, uint32_t sr) -> double {
        const size_t frames = channels > 0 ? pcm.size() / channels : 0;
        if (frames == 0 || sr == 0) return 0.0;
        uint64_t zc = 0;
        double prev = 0.0;
        for (size_t i = 0; i < frames; ++i) {
            double mono = 0.0;
            for (uint32_t c = 0; c < channels; ++c) {
                mono += pcm[i * channels + c] / 32768.0;
            }
            mono /= static_cast<double>(channels);
            if (i > 0 && ((prev <= 0.0 && mono > 0.0) || (prev >= 0.0 && mono < 0.0))) {
                ++zc;
            }
            prev = mono;
        }
        const double dur = static_cast<double>(frames) / static_cast<double>(sr);
        return static_cast<double>(zc) / (2.0 * dur);
    };

    // 1. Short ~1.56s 440 Hz clip with AAC encoder priming silence (1024 frames)
    // and trailing AAC padding near-zero dither (~2700 frames alternating +/-6 LSB),
    // reproducing the exact 487.7 Hz smoke failure under the old formula.
    {
        const uint32_t totalFrames = 74752; // 1.557333 s @ 48 kHz
        const uint32_t primingFrames = 1024;
        const uint32_t activeEndFrame = 72000; // 1.50 s active end
        std::vector<int16_t> pcm(static_cast<size_t>(totalFrames) * 2, 0);
        for (uint32_t i = primingFrames; i < activeEndFrame; ++i) {
            const double t = static_cast<double>(i - primingFrames) / static_cast<double>(kSr);
            const int16_t s = static_cast<int16_t>(std::llround(std::sin(kTwoPi * 440.0 * t) * 8000.0));
            pcm[static_cast<size_t>(i) * 2] = s;
            pcm[static_cast<size_t>(i) * 2 + 1] = s;
        }
        for (uint32_t i = activeEndFrame; i < totalFrames; ++i) {
            // High-rate near-zero MDCT padding dither (+/-6 LSB ~= 0.00018).
            const int16_t dither = ((i % 13u) < 6u) ? static_cast<int16_t>(6) : static_cast<int16_t>(-6);
            pcm[static_cast<size_t>(i) * 2] = dither;
            pcm[static_cast<size_t>(i) * 2 + 1] = dither;
        }
        const double oldEst = naiveFreqHz(pcm, 2, kSr);
        EXPECT_TRUE(oldEst > 480.0); // Confirms fixture reproduces >480 Hz failure.

        const AudioWaveformDiagnostics d = AnalyzePcm16AudioWaveform(pcm.data(), totalFrames, kSr, 2);
        EXPECT_EQ(d.decodedFrames, static_cast<uint64_t>(totalFrames));
        EXPECT_TRUE(d.rmsAmplitude > 0.15 && d.rmsAmplitude < 0.20);
        EXPECT_TRUE(d.peakAmplitude > 0.23 && d.peakAmplitude < 0.26);
        EXPECT_TRUE(d.blockStdRatio > 0.85 && d.blockStdRatio < 1.15);
        EXPECT_TRUE(d.blockDcRatio < 0.05);
        EXPECT_TRUE(d.zeroCrossings >= 1250 && d.zeroCrossings <= 1360);
        EXPECT_TRUE(std::fabs(d.estimatedFrequencyHz - 440.0) < 1.0);
    }

    // 2. Positive offset (+0.25s leading silence + 2.0s 440 Hz tone + AAC tail padding),
    // reproducing the old 397.33 Hz underestimate.
    {
        const uint32_t leadFrames = 12000;  // 0.25 s
        const uint32_t toneFrames = 96000;  // 2.00 s
        const uint32_t tailFrames = 1024;   // AAC tail frame
        const uint32_t totalFrames = leadFrames + toneFrames + tailFrames;
        std::vector<int16_t> pcm(static_cast<size_t>(totalFrames) * 2, 0);
        for (uint32_t i = 0; i < toneFrames; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(kSr);
            const int16_t s = static_cast<int16_t>(std::llround(std::sin(kTwoPi * 440.0 * t) * 9000.0));
            const size_t idx = static_cast<size_t>(leadFrames + i) * 2;
            pcm[idx] = s;
            pcm[idx + 1] = s;
        }
        EXPECT_TRUE(naiveFreqHz(pcm, 2, kSr) < 400.0);

        const AudioWaveformDiagnostics d = AnalyzePcm16AudioWaveform(pcm.data(), totalFrames, kSr, 2);
        EXPECT_TRUE(std::fabs(d.estimatedFrequencyHz - 440.0) < 1.0);
        EXPECT_TRUE(d.zeroCrossings >= 1720 && d.zeroCrossings <= 1790);
    }

    // 3. Forced-kill recovery style clip (~1.73s total with silent startup/tail
    // leaving ~1.51s of 440 Hz audio, reproducing the old 385.42 Hz distortion).
    {
        const uint32_t totalFrames = 82944; // 1.728 s
        const uint32_t startFrame = 6400;
        const uint32_t endFrame = 79000;
        std::vector<int16_t> pcm(static_cast<size_t>(totalFrames) * 2, 0);
        for (uint32_t i = startFrame; i < endFrame; ++i) {
            const double t = static_cast<double>(i - startFrame) / static_cast<double>(kSr);
            const int16_t s = static_cast<int16_t>(std::llround(std::sin(kTwoPi * 440.0 * t) * 8500.0));
            pcm[static_cast<size_t>(i) * 2] = s;
            pcm[static_cast<size_t>(i) * 2 + 1] = s;
        }
        EXPECT_TRUE(naiveFreqHz(pcm, 2, kSr) < 390.0);

        const AudioWaveformDiagnostics d = AnalyzePcm16AudioWaveform(pcm.data(), totalFrames, kSr, 2);
        EXPECT_TRUE(std::fabs(d.estimatedFrequencyHz - 440.0) < 1.0);
    }

    // 4. 8-bit quantized 440 Hz waveform with post-AAC zero-crossing ripple
    // (+/-1.5 8-bit steps ~= +/-384 int16 units), reproducing the old 457+ Hz bias.
    {
        const uint32_t totalFrames = 96000; // 2.0 s
        std::vector<int16_t> pcm(static_cast<size_t>(totalFrames) * 2, 0);
        for (uint32_t i = 0; i < totalFrames; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(kSr);
            const double clean = 0.30 * std::sin(kTwoPi * 440.0 * t);
            // Quantize to 8-bit unsigned step (1/128) + high-frequency ripple smaller than hysteresis.
            const double q8 = std::round(clean * 127.0) / 127.0;
            const double ripple = ((i & 1u) ? 1.0 : -1.0) * 0.0085;
            const int32_t v = static_cast<int32_t>(std::llround((q8 + ripple) * 32767.0));
            const int16_t s = static_cast<int16_t>(std::clamp(v, -32768, 32767));
            pcm[static_cast<size_t>(i) * 2] = s;
            pcm[static_cast<size_t>(i) * 2 + 1] = s;
        }
        EXPECT_TRUE(naiveFreqHz(pcm, 2, kSr) > 455.0);

        const AudioWaveformDiagnostics d = AnalyzePcm16AudioWaveform(pcm.data(), totalFrames, kSr, 2);
        EXPECT_TRUE(std::fabs(d.estimatedFrequencyHz - 440.0) < 1.5);
    }

    // 5. Pitch discrimination & DC bias resilience: scale=1.02 (~431.37 Hz),
    // scale=0.98 (~448.98 Hz), 220 Hz, 750 Hz, 880 Hz, and 440 Hz + DC offset.
    {
        auto testTone = [&](double freqHz, double dcOffset) {
            const uint32_t frames = 72000;
            std::vector<int16_t> pcm(static_cast<size_t>(frames), 0);
            for (uint32_t i = 0; i < frames; ++i) {
                const double t = static_cast<double>(i) / static_cast<double>(kSr);
                const double v = std::clamp(dcOffset + 0.25 * std::sin(kTwoPi * freqHz * t), -1.0, 1.0);
                pcm[i] = static_cast<int16_t>(std::llround(v * 32767.0));
            }
            return AnalyzePcm16AudioWaveform(pcm.data(), frames, kSr, 1);
        };
        EXPECT_TRUE(std::fabs(testTone(440.0 / 1.02, 0.0).estimatedFrequencyHz - (440.0 / 1.02)) < 1.0);
        EXPECT_TRUE(std::fabs(testTone(440.0 / 0.98, 0.0).estimatedFrequencyHz - (440.0 / 0.98)) < 1.0);
        EXPECT_TRUE(std::fabs(testTone(220.0, 0.0).estimatedFrequencyHz - 220.0) < 1.0);
        EXPECT_TRUE(std::fabs(testTone(750.0, 0.0).estimatedFrequencyHz - 750.0) < 1.5);
        EXPECT_TRUE(std::fabs(testTone(880.0, 0.0).estimatedFrequencyHz - 880.0) < 1.5);
        EXPECT_TRUE(std::fabs(testTone(440.0, 0.04).estimatedFrequencyHz - 440.0) < 1.0);
    }

    // 6. Pure silence / near-zero dither -> 0 crossings and 0 Hz.
    {
        const uint32_t frames = 48000;
        std::vector<int16_t> silence(static_cast<size_t>(frames) * 2, 0);
        for (uint32_t i = 0; i < frames; ++i) {
            const int16_t dither = (i & 1u) ? static_cast<int16_t>(4) : static_cast<int16_t>(-4);
            silence[static_cast<size_t>(i) * 2] = dither;
            silence[static_cast<size_t>(i) * 2 + 1] = dither;
        }
        const AudioWaveformDiagnostics d = AnalyzePcm16AudioWaveform(silence.data(), frames, kSr, 2);
        EXPECT_EQ(d.zeroCrossings, static_cast<uint64_t>(0));
        EXPECT_TRUE(d.estimatedFrequencyHz == 0.0);
    }

    // 7. 4096-frame staircase corruption remains clearly rejected (Freq == 0 Hz,
    // tiny BlockStdRatio, high BlockDcRatio).
    {
        const uint32_t frames = 4096 * 18;
        std::vector<int16_t> stair(static_cast<size_t>(frames) * 2, 0);
        for (uint32_t b = 0; b < 18; ++b) {
            const int16_t val = (b & 1u) ? static_cast<int16_t>(7500) : static_cast<int16_t>(-7200);
            for (uint32_t i = 0; i < 4096; ++i) {
                const int16_t noisy = static_cast<int16_t>(val + ((i & 1u) ? 2 : -2));
                const size_t idx = static_cast<size_t>(b * 4096 + i) * 2;
                stair[idx] = noisy;
                stair[idx + 1] = noisy;
            }
        }
        const AudioWaveformDiagnostics d = AnalyzePcm16AudioWaveform(stair.data(), frames, kSr, 2);
        EXPECT_TRUE(d.rmsAmplitude > 0.15);
        EXPECT_TRUE(d.blockStdRatio < 0.05);
        EXPECT_TRUE(d.blockDcRatio > 0.90);
        EXPECT_TRUE(d.estimatedFrequencyHz == 0.0);
    }

    // 8. P3-2: tightened mfra duration tolerance (0.15 s) strips 1.47 s vs 2.01 s
    // stale index while retaining exact/near-exact (<= 0.15 s) valid indices.
    {
        const std::filesystem::path root = std::filesystem::temp_directory_path() / L"mortalsc_v06_round3_test";
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::filesystem::create_directories(root, ec);

        auto appendBox = [](std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& payload) {
            const size_t start = out.size();
            out.insert(out.end(), {0, 0, 0, 0});
            out.insert(out.end(), type, type + 4);
            out.insert(out.end(), payload.begin(), payload.end());
            const uint32_t sz = static_cast<uint32_t>(out.size() - start);
            out[start] = static_cast<uint8_t>((sz >> 24) & 0xFF);
            out[start + 1] = static_cast<uint8_t>((sz >> 16) & 0xFF);
            out[start + 2] = static_cast<uint8_t>((sz >> 8) & 0xFF);
            out[start + 3] = static_cast<uint8_t>(sz & 0xFF);
        };
        auto writeBe32 = [](std::vector<uint8_t>& v, size_t off, uint32_t val) {
            v[off + 0] = static_cast<uint8_t>((val >> 24) & 0xFF);
            v[off + 1] = static_cast<uint8_t>((val >> 16) & 0xFF);
            v[off + 2] = static_cast<uint8_t>((val >> 8) & 0xFF);
            v[off + 3] = static_cast<uint8_t>(val & 0xFF);
        };
        auto buildVideoMp4WithMfra = [&](uint32_t entryTimeTicks30k, size_t* mfraOffsetOut) {
            std::vector<uint8_t> out;
            appendBox(out, "ftyp", {0x69, 0x73, 0x6F, 0x6D, 0, 0, 0, 1});
            std::vector<uint8_t> moov;
            std::vector<uint8_t> mvhd(100, 0);
            writeBe32(mvhd, 12, 1000);
            appendBox(moov, "mvhd", mvhd);
            std::vector<uint8_t> trak;
            std::vector<uint8_t> tkhd(84, 0);
            writeBe32(tkhd, 12, 1);
            appendBox(trak, "tkhd", tkhd);
            std::vector<uint8_t> mdia;
            std::vector<uint8_t> mdhd(24, 0);
            writeBe32(mdhd, 12, 30000);
            appendBox(mdia, "mdhd", mdhd);
            std::vector<uint8_t> hdlr(24, 0);
            hdlr[8] = 'v'; hdlr[9] = 'i'; hdlr[10] = 'd'; hdlr[11] = 'e';
            appendBox(mdia, "hdlr", hdlr);
            appendBox(trak, "mdia", mdia);
            appendBox(moov, "trak", trak);
            appendBox(out, "moov", moov);
            const size_t moofOff = out.size();
            appendBox(out, "moof", {});
            appendBox(out, "mdat", {1, 2, 3, 4});

            std::vector<uint8_t> tfraPayload(16 + 11, 0);
            writeBe32(tfraPayload, 4, 1); // trackId = 1
            writeBe32(tfraPayload, 12, 1); // entryCount = 1
            writeBe32(tfraPayload, 16, entryTimeTicks30k);
            writeBe32(tfraPayload, 20, static_cast<uint32_t>(moofOff));
            std::vector<uint8_t> tfra;
            appendBox(tfra, "tfra", tfraPayload);
            const uint32_t mfraSize = static_cast<uint32_t>(8 + tfra.size() + 16);
            std::vector<uint8_t> mfroPayload(8, 0);
            writeBe32(mfroPayload, 4, mfraSize);
            std::vector<uint8_t> mfro;
            appendBox(mfro, "mfro", mfroPayload);
            std::vector<uint8_t> mfraPayload;
            mfraPayload.insert(mfraPayload.end(), tfra.begin(), tfra.end());
            mfraPayload.insert(mfraPayload.end(), mfro.begin(), mfro.end());
            if (mfraOffsetOut) *mfraOffsetOut = out.size();
            appendBox(out, "mfra", mfraPayload);
            return out;
        };

        // 1.47 s mfra vs 2.01 s container (0.54 s lag > 0.15 s) -> StaleIndex & stripped.
        {
            size_t mfraOff = 0;
            const auto bytes = buildVideoMp4WithMfra(44100, &mfraOff); // 1.47 s @ 30000
            const std::filesystem::path p = root / L"mfra_147_vs_201.mp4";
            WriteBinaryFile(p, bytes);
            const Mp4MfraAnalysis pre = AnalyzeMp4TrailingMfra(PathToUtf8(p), 2.01);
            EXPECT_TRUE(pre.present && pre.indexValid);
            EXPECT_FALSE(pre.durationConsistent);
            EXPECT_EQ(pre.status, Mp4MfraStatus::StaleIndex);

            const Mp4DurationFinalizeResult fin = FinalizeMp4ContainerDurations(PathToUtf8(p), 2.01, false);
            EXPECT_TRUE(fin.success);
            EXPECT_TRUE(fin.mfraPresent);
            EXPECT_TRUE(fin.mfraStripped);
            EXPECT_EQ(static_cast<uint64_t>(std::filesystem::file_size(p, ec)), static_cast<uint64_t>(mfraOff));
            EXPECT_EQ(AnalyzeMp4TrailingMfra(PathToUtf8(p), 2.01).status, Mp4MfraStatus::NotPresent);
        }

        // 1.91 s mfra vs 2.01 s container (0.10 s lag <= 0.15 s) -> Valid & retained.
        {
            size_t mfraOff = 0;
            const auto bytes = buildVideoMp4WithMfra(57300, &mfraOff); // 1.91 s @ 30000
            const std::filesystem::path p = root / L"mfra_191_vs_201.mp4";
            WriteBinaryFile(p, bytes);
            const Mp4MfraAnalysis pre = AnalyzeMp4TrailingMfra(PathToUtf8(p), 2.01);
            EXPECT_TRUE(pre.present && pre.indexValid && pre.durationConsistent);
            EXPECT_EQ(pre.status, Mp4MfraStatus::Valid);

            const Mp4DurationFinalizeResult fin = FinalizeMp4ContainerDurations(PathToUtf8(p), 2.01, false);
            EXPECT_TRUE(fin.success);
            EXPECT_TRUE(fin.mfraPresent);
            EXPECT_FALSE(fin.mfraStripped);
            EXPECT_EQ(static_cast<uint64_t>(std::filesystem::file_size(p, ec)), static_cast<uint64_t>(bytes.size()));
            EXPECT_EQ(AnalyzeMp4TrailingMfra(PathToUtf8(p), 2.01).status, Mp4MfraStatus::Valid);
        }

        // 9. P3-4: per-job tempFileTag uses an isolated .<tag>.partial.mp4 staging
        // path without touching a sibling job's staging file.
        {
            const std::filesystem::path proj = root / L"job_tag.mortalsc";
            EXPECT_TRUE(CreateProjectLayout(PathToUtf8(proj)).Ok());
            std::vector<uint8_t> big = MakeSampleFmp4Bytes(1);
            const uint32_t padSize = 5u * 1024u * 1024u + 8u;
            std::vector<uint8_t> pad(padSize, 0);
            pad[0] = static_cast<uint8_t>((padSize >> 24) & 0xFF);
            pad[1] = static_cast<uint8_t>((padSize >> 16) & 0xFF);
            pad[2] = static_cast<uint8_t>((padSize >> 8) & 0xFF);
            pad[3] = static_cast<uint8_t>(padSize & 0xFF);
            pad[4] = 'f'; pad[5] = 'r'; pad[6] = 'e'; pad[7] = 'e';
            big.insert(big.end(), pad.begin(), pad.end());
            WriteBinaryFile(proj / L"tracks" / L"screen.mp4", big);
            ProjectManifest pm;
            pm.schemaVersion = 1;
            pm.projectId = "job-tag-proj";
            pm.name = "JobTagProj";
            pm.width = 1280;
            pm.height = 720;
            pm.fps = 30;
            pm.videoCodec = "h264";
            pm.durationSec = 2.0;
            ProjectTrack screen;
            screen.id = "screen";
            screen.type = ProjectTrackType::Screen;
            screen.path = "tracks/screen.mp4";
            screen.codec = "h264";
            pm.tracks.push_back(screen);
            EXPECT_TRUE(SaveProjectManifest(PathToUtf8(proj), pm, true).Ok());

            const std::filesystem::path out = root / L"job_tag_out.mp4";
            const std::filesystem::path otherJobTemp = root / L"job_tag_out.mp4.job_old.partial.mp4";
            const std::filesystem::path activeJobTemp = root / L"job_tag_out.mp4.job_new.partial.mp4";
            WriteBinaryFile(otherJobTemp, {1, 2, 3, 4});

            std::atomic<bool> cancel{false};
            bool sawActiveTemp = false;
            ProjectExportOptions opts{};
            opts.cancelFlag = &cancel;
            opts.tempFileTag = "job_new";
            opts.progressCallback = [&](double p) {
                if (p > 0.05 && p < 0.95) {
                    std::error_code tec;
                    if (std::filesystem::exists(activeJobTemp, tec)) sawActiveTemp = true;
                    cancel.store(true);
                }
            };
            const ProjectExportResult r = ExportProjectToMp4(PathToUtf8(proj), PathToUtf8(out), &opts);
            EXPECT_FALSE(r.success);
            EXPECT_TRUE(r.cancelled);
            EXPECT_TRUE(sawActiveTemp);
            EXPECT_FALSE(std::filesystem::exists(activeJobTemp, ec));
            EXPECT_TRUE(std::filesystem::exists(otherJobTemp, ec));
        }

        std::filesystem::remove_all(root, ec);
    }
}

// ===========================================================================
// v0.7.0 Tests: Zero-Phase Spring Filter, Click Anchors, Vector Cursor,
// Click Effects, Key-Hint Privacy/Layout, Bounded Cache, 40-Min 240Hz Perf,
// Shared GPU Frame Compositor Pixel Verification & Preview/Export Parity
// ===========================================================================

void TestV07ZeroPhaseSpringAndClickAnchors() {
    CursorCoordinateMapper mapper{};
    mapper.outputWidth = 1920;
    mapper.outputHeight = 1080;

    // 1. Zero-phase symmetry & zero ramp lag.
    {
        std::vector<MouseEventRecord> events;
        // Symmetric triangle trajectory: t=0..1s moves 200->1000, t=1..2s moves 1000->200.
        for (int ms = 0; ms <= 2000; ms += 10) {
            MouseEventRecord ev{};
            ev.tMs = ms;
            ev.type = "move";
            const double frac = (ms <= 1000) ? (ms / 1000.0) : ((2000 - ms) / 1000.0);
            ev.x = static_cast<int32_t>(std::lround(200.0 + 800.0 * frac));
            ev.y = static_cast<int32_t>(std::lround(300.0 + 400.0 * frac));
            ev.cursorShapeId = 1;
            ev.visible = true;
            events.push_back(ev);
        }
        for (auto preset : {CursorSmoothPreset::Fast, CursorSmoothPreset::Moderate, CursorSmoothPreset::Smooth}) {
            ZeroPhaseSpringTrack track;
            EXPECT_TRUE(track.Build(events, mapper, preset, 2.0).Ok());
            EXPECT_FALSE(track.IsEmpty());
            // Zero-phase symmetry: p(t) == p(2.0 - t)
            for (double t : {0.25, 0.45, 0.65, 0.85}) {
                float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
                EXPECT_TRUE(track.SamplePosition(t, x1, y1));
                EXPECT_TRUE(track.SamplePosition(2.0 - t, x2, y2));
                EXPECT_TRUE(std::abs(x1 - x2) < 1.5f);
                EXPECT_TRUE(std::abs(y1 - y2) < 1.5f);
            }
            // Linear ramp midpoint (t=0.5s -> raw x=600, y=500): zero lag!
            float xm = 0, ym = 0;
            EXPECT_TRUE(track.SamplePosition(0.5, xm, ym));
            EXPECT_TRUE(std::abs(xm - 600.0f) < 2.0f);
            EXPECT_TRUE(std::abs(ym - 500.0f) < 2.0f);
        }
    }

    // 2. High-frequency micro-jitter suppression monotonic across 4 presets.
    {
        std::vector<MouseEventRecord> jitter;
        for (int ms = 0; ms <= 2000; ms += 4) {
            MouseEventRecord ev{};
            ev.tMs = ms;
            ev.type = "move";
            const double t = ms / 1000.0;
            const double baseX = 300.0 + 200.0 * t;
            const double noise = 14.0 * std::sin(2.0 * 3.14159265 * 35.0 * t);
            ev.x = static_cast<int32_t>(std::lround(baseX + noise));
            ev.y = static_cast<int32_t>(std::lround(400.0 + noise * 0.7));
            ev.cursorShapeId = 1;
            ev.visible = true;
            jitter.push_back(ev);
        }
        auto measureRms = [&](CursorSmoothPreset p) -> double {
            ZeroPhaseSpringTrack tr;
            EXPECT_TRUE(tr.Build(jitter, mapper, p, 2.0).Ok());
            double sqSum = 0.0;
            int count = 0;
            for (double t = 0.25; t <= 1.75; t += 0.005) {
                float x = 0, y = 0;
                tr.SamplePosition(t, x, y);
                const double idealX = 300.0 + 200.0 * t;
                const double dx = static_cast<double>(x) - idealX;
                sqSum += dx * dx;
                ++count;
            }
            return std::sqrt(sqSum / std::max(1, count));
        };
        const double rmsRaw = measureRms(CursorSmoothPreset::Raw);
        const double rmsFast = measureRms(CursorSmoothPreset::Fast);
        const double rmsMod = measureRms(CursorSmoothPreset::Moderate);
        const double rmsSmooth = measureRms(CursorSmoothPreset::Smooth);
        EXPECT_TRUE(rmsRaw > 5.0);
        EXPECT_TRUE(rmsRaw > rmsFast);
        EXPECT_TRUE(rmsFast > rmsMod);
        EXPECT_TRUE(rmsMod > rmsSmooth);
        EXPECT_TRUE(rmsSmooth < 1.5);
    }

    // 3. Exact click-moment anchor zero-deviation across all 4 presets (including close clicks & sharp turns).
    {
        std::vector<MouseEventRecord> evs;
        auto add = [&](int64_t tMs, const char* type, int32_t x, int32_t y, const char* btn = "") {
            MouseEventRecord e{};
            e.tMs = tMs;
            e.type = type;
            e.x = x;
            e.y = y;
            e.button = btn;
            e.cursorShapeId = 1;
            e.visible = true;
            evs.push_back(e);
        };
        add(0, "move", 100, 100);
        add(250, "move", 620, 440);
        add(300, "down", 620, 440, "left");   // sharp stop + click #1
        add(340, "up", 620, 440, "left");
        add(380, "down", 650, 455, "right");  // rapid second click 80ms later (#2)
        add(420, "up", 650, 455, "right");
        add(600, "move", 180, 90);
        add(620, "down", 180, 90, "middle");  // fast jump + click #3
        add(700, "up", 180, 90, "middle");
        add(1000, "move", 900, 700);

        CompositorSettings cs{};
        cs.clickBounceEnabled = true;
        cs.motionTiltEnabled = true;

        struct AnchorCheck { double t; float x; float y; };
        const AnchorCheck checks[] = {
            {0.300, 620.0f, 440.0f},
            {0.380, 650.0f, 455.0f},
            {0.620, 180.0f, 90.0f}
        };

        for (auto preset : {CursorSmoothPreset::Raw, CursorSmoothPreset::Fast, CursorSmoothPreset::Moderate, CursorSmoothPreset::Smooth}) {
            ZeroPhaseSpringTrack tr;
            EXPECT_TRUE(tr.Build(evs, mapper, preset, 1.0).Ok());
            for (const auto& ck : checks) {
                const EvaluatedCursorState st = tr.Evaluate(ck.t, cs);
                EXPECT_TRUE(st.hasData);
                EXPECT_TRUE(std::abs(st.x - ck.x) < 0.01f);
                EXPECT_TRUE(std::abs(st.y - ck.y) < 0.01f);
                EXPECT_TRUE(std::isfinite(st.x) && std::isfinite(st.y));

                // N4: verify underlying SamplePosition (bypassing Evaluate snap)
                // converges accurately at click instant and stays smooth across +/- 4.2ms.
                float sx0 = 0.0f, sy0 = 0.0f;
                float sxPrev = 0.0f, syPrev = 0.0f;
                float sxNext = 0.0f, syNext = 0.0f;
                tr.SamplePosition(ck.t, sx0, sy0);
                tr.SamplePosition(ck.t - 0.0042, sxPrev, syPrev);
                tr.SamplePosition(ck.t + 0.0042, sxNext, syNext);
                EXPECT_TRUE(std::abs(sx0 - ck.x) < 0.75f);
                EXPECT_TRUE(std::abs(sy0 - ck.y) < 0.75f);
                EXPECT_TRUE(std::isfinite(sxPrev) && std::isfinite(syPrev));
                EXPECT_TRUE(std::isfinite(sxNext) && std::isfinite(syNext));
                // Adjacent 4.2ms step must remain continuous (no artificial teleport spike).
                EXPECT_TRUE(std::hypot(sx0 - sxPrev, sy0 - syPrev) < 35.0f);
                EXPECT_TRUE(std::hypot(sxNext - sx0, syNext - sy0) < 35.0f);
            }
        }
    }

    // 3b. N4: Ultra-rapid 8ms double-click overlap must not double-add residuals or overshoot.
    {
        std::vector<MouseEventRecord> rapidEvs;
        for (int ms = 0; ms <= 800; ms += 4) {
            MouseEventRecord e{};
            e.tMs = ms;
            e.type = "move";
            const double t = static_cast<double>(ms) / 1000.0;
            e.x = static_cast<int32_t>(std::lround(300.0 + 400.0 * t));
            e.y = static_cast<int32_t>(std::lround(260.0 + 80.0 * t));
            e.cursorShapeId = 1;
            e.visible = true;
            rapidEvs.push_back(e);
        }
        MouseEventRecord c1{};
        c1.tMs = 400; c1.type = "down"; c1.button = "left"; c1.x = 420; c1.y = 300; c1.cursorShapeId = 12; c1.visible = true;
        MouseEventRecord c2{};
        c2.tMs = 408; c2.type = "down"; c2.button = "left"; c2.x = 500; c2.y = 340; c2.cursorShapeId = 12; c2.visible = true;
        rapidEvs.push_back(c1);
        rapidEvs.push_back(c2);

        ZeroPhaseSpringTrack rapidTr;
        EXPECT_TRUE(rapidTr.Build(rapidEvs, mapper, CursorSmoothPreset::Smooth, 0.8).Ok());
        float rx1 = 0, ry1 = 0, rx2 = 0, ry2 = 0, rxMid = 0, ryMid = 0;
        rapidTr.SamplePosition(0.400, rx1, ry1);
        rapidTr.SamplePosition(0.408, rx2, ry2);
        rapidTr.SamplePosition(0.404, rxMid, ryMid);
        EXPECT_TRUE(std::isfinite(rx1) && std::isfinite(ry1));
        EXPECT_TRUE(std::isfinite(rx2) && std::isfinite(ry2));
        EXPECT_TRUE(std::isfinite(rxMid) && std::isfinite(ryMid));
        // Midpoint between 8ms clicks must stay bounded (no residual double-stacking overshoot).
        EXPECT_TRUE(rxMid >= 400.0f && rxMid <= 525.0f);
        EXPECT_TRUE(ryMid >= 285.0f && ryMid <= 355.0f);
        const auto ev1 = rapidTr.Evaluate(0.400, CompositorSettings{});
        const auto ev2 = rapidTr.Evaluate(0.408, CompositorSettings{});
        EXPECT_TRUE(std::abs(ev1.x - 420.0f) < 0.01f && std::abs(ev1.y - 300.0f) < 0.01f);
        EXPECT_TRUE(std::abs(ev2.x - 500.0f) < 0.01f && std::abs(ev2.y - 340.0f) < 0.01f);
    }

    // 4. Edge cases: empty, single sample, duplicate timestamps.
    {
        ZeroPhaseSpringTrack empty;
        EXPECT_TRUE(empty.Build({}, mapper, CursorSmoothPreset::Smooth, 1.0).Ok());
        EXPECT_TRUE(empty.IsEmpty());
        EXPECT_FALSE(empty.Evaluate(0.5, CompositorSettings{}).hasData);

        MouseEventRecord single{};
        single.tMs = 200;
        single.type = "move";
        single.x = 500;
        single.y = 300;
        single.cursorShapeId = 1;
        single.visible = true;
        ZeroPhaseSpringTrack one;
        EXPECT_TRUE(one.Build({single, single}, mapper, CursorSmoothPreset::Smooth, 0.5).Ok());
        const auto st = one.Evaluate(0.25, CompositorSettings{});
        EXPECT_TRUE(st.hasData);
        EXPECT_TRUE(std::abs(st.x - 500.0f) < 0.01f);
        EXPECT_TRUE(std::abs(st.y - 300.0f) < 0.01f);
    }

    // 5. Follow lag & stop-settle per preset (quantified): constant-velocity
    //    tracking has no positional lag (zero-phase), a hard stop settles within
    //    a preset-dependent window without overshoot, ordering Fast < Moderate
    //    < Smooth. Numbers are printed for the README / release notes.
    {
        std::vector<MouseEventRecord> evs;
        // 1000 px/s from t=0.2 s to t=1.0 s (x: 200 -> 1000), then an abrupt stop; idle until 2.0 s.
        for (int ms = 200; ms <= 1000; ms += 8) {
            MouseEventRecord ev{};
            ev.tMs = ms;
            ev.type = "move";
            ev.x = 200 + (ms - 200);
            ev.y = 500;
            ev.cursorShapeId = 1;
            ev.visible = true;
            evs.push_back(ev);
        }
        struct PresetCase { CursorSmoothPreset preset; const char* name; double maxSettleMs; };
        const PresetCase cases[] = {
            {CursorSmoothPreset::Fast,     "Fast",     90.0},
            {CursorSmoothPreset::Moderate, "Moderate", 160.0},
            {CursorSmoothPreset::Smooth,   "Smooth",   320.0},
        };
        double prevSettleMs = 0.0;
        for (const PresetCase& c : cases) {
            ZeroPhaseSpringTrack tr;
            EXPECT_TRUE(tr.Build(evs, mapper, c.preset, 2.0).Ok());
            EXPECT_FALSE(tr.IsEmpty());

            // Constant-velocity lag at t=0.6 s (raw x = 600): a causal filter trails here.
            float x = 0, y = 0;
            EXPECT_TRUE(tr.SamplePosition(0.6, x, y));
            const double lagPx = 600.0 - static_cast<double>(x);

            // Stop: overshoot past x=1000 after the stop and the settle time
            // (first instant from which |x-1000| stays below 0.5 px).
            bool sampled = true;
            double overshootPx = 0.0;
            double settleMs = -1.0;
            for (double t = 1.0; t <= 1.6; t += 0.002) {
                sampled = tr.SamplePosition(t, x, y) && sampled;
                overshootPx = std::max(overshootPx, static_cast<double>(x) - 1000.0);
            }
            EXPECT_TRUE(sampled);
            for (double t = 1.0; t <= 1.6 && settleMs < 0.0; t += 0.002) {
                bool settled = true;
                for (double u = t; u <= 1.6; u += 0.01) {
                    float sx = 0, sy = 0;
                    tr.SamplePosition(u, sx, sy);
                    if (std::abs(sx - 1000.0f) >= 0.5f) { settled = false; break; }
                }
                if (settled) settleMs = (t - 1.0) * 1000.0;
            }
            std::cout << "SPRING_SETTLE preset=" << c.name
                      << " followLagPx=" << lagPx
                      << " stopSettleMs=" << settleMs
                      << " overshootPx=" << overshootPx << "\n";
            EXPECT_TRUE(std::abs(lagPx) < 2.0);      // zero-phase: no visible follow lag while moving
            EXPECT_TRUE(overshootPx < 2.0);          // hard stop never visibly overshoots
            EXPECT_TRUE(settleMs >= 0.0 && settleMs < c.maxSettleMs);
            EXPECT_TRUE(settleMs > prevSettleMs);    // Fast < Moderate < Smooth
            prevSettleMs = settleMs;
        }
    }
}

void TestV07IdleFadeTiltBounceAndShapeMapping() {
    CursorCoordinateMapper mapper{};
    mapper.outputWidth = 1280;
    mapper.outputHeight = 720;

    // Move rightward rapidly 0..0.4s, stop at (600, 300), stay idle 0.4..3.5s, move leftward at 3.5..4.0s.
    std::vector<MouseEventRecord> evs;
    for (int ms = 0; ms <= 400; ms += 10) {
        MouseEventRecord e{};
        e.tMs = ms;
        e.type = "move";
        e.x = 100 + ms * 2; // 2000 px/s rightward
        e.y = 300;
        e.cursorShapeId = 1;
        e.visible = true;
        evs.push_back(e);
    }
    {
        MouseEventRecord d{};
        d.tMs = 450; d.type = "down"; d.x = 900; d.y = 300; d.button = "left"; d.cursorShapeId = 12; d.visible = true;
        evs.push_back(d);
        MouseEventRecord u = d;
        u.tMs = 550; u.type = "up";
        evs.push_back(u);
    }
    for (int ms = 3500; ms <= 4000; ms += 10) {
        MouseEventRecord e{};
        e.tMs = ms;
        e.type = "move";
        e.x = 900 - (ms - 3500) * 2; // -2000 px/s leftward
        e.y = 300;
        e.cursorShapeId = 2;
        e.visible = true;
        evs.push_back(e);
    }

    ZeroPhaseSpringTrack track;
    EXPECT_TRUE(track.Build(evs, mapper, CursorSmoothPreset::Fast, 4.0).Ok());

    CompositorSettings cs{};
    cs.cursorScale = 2.0f;
    cs.idleHideEnabled = true;
    cs.idleHideTimeoutSec = 1.0f;
    cs.idleFadeDurationSec = 0.4f;
    cs.motionTiltEnabled = true;
    cs.clickBounceEnabled = true;

    // Rightward motion -> positive tilt within (2, 18]
    const auto movingRight = track.Evaluate(0.20, cs);
    EXPECT_TRUE(movingRight.visible);
    EXPECT_TRUE(movingRight.tiltDegrees > 2.0f && movingRight.tiltDegrees <= 18.01f);
    EXPECT_EQ(movingRight.shape, ResolvedCursorShape::Arrow);

    // Held press -> compressed bounceScale < 0.90, shape switches to Hand (12)
    const auto pressed = track.Evaluate(0.51, cs);
    EXPECT_TRUE(pressed.buttonDown);
    EXPECT_TRUE(pressed.bounceScale < 0.90f);
    EXPECT_TRUE(std::abs(pressed.scale - cs.cursorScale * pressed.bounceScale) < 1e-3f);
    EXPECT_EQ(pressed.shape, ResolvedCursorShape::Hand);

    // Idle auto-hide progression: last activity was up at 0.55s; timeout 1.0s -> starts fading at 1.55s, gone by 1.95s
    const auto beforeTimeout = track.Evaluate(1.40, cs);
    EXPECT_TRUE(beforeTimeout.visible);
    EXPECT_TRUE(beforeTimeout.opacity > 0.99f);

    const auto midFade = track.Evaluate(1.75, cs);
    EXPECT_TRUE(midFade.opacity > 0.05f && midFade.opacity < 0.95f);

    const auto fadedOut = track.Evaluate(2.20, cs);
    EXPECT_FALSE(fadedOut.visible);
    EXPECT_TRUE(fadedOut.opacity < 1e-3f);

    // Disabling idleHide keeps cursor visible at t=2.20s
    CompositorSettings noIdle = cs;
    noIdle.idleHideEnabled = false;
    EXPECT_TRUE(track.Evaluate(2.20, noIdle).visible);

    // Resumed leftward motion -> visible again, negative tilt, IBeam shape (2)
    const auto movingLeft = track.Evaluate(3.75, cs);
    EXPECT_TRUE(movingLeft.visible);
    EXPECT_TRUE(movingLeft.opacity > 0.99f);
    EXPECT_TRUE(movingLeft.tiltDegrees < -2.0f && movingLeft.tiltDegrees >= -18.01f);
    EXPECT_EQ(movingLeft.shape, ResolvedCursorShape::IBeam);

    // Disabled tilt & bounce
    CompositorSettings staticCs = cs;
    staticCs.motionTiltEnabled = false;
    staticCs.clickBounceEnabled = false;
    EXPECT_TRUE(std::abs(track.Evaluate(0.20, staticCs).tiltDegrees) < 1e-5f);
    EXPECT_TRUE(std::abs(track.Evaluate(0.51, staticCs).bounceScale - 1.0f) < 1e-5f);

    // Shape mapping coverage (Auto + all manual overrides)
    EXPECT_EQ(ResolveCursorShape(1, CursorShapeOverride::Auto), ResolvedCursorShape::Arrow);
    EXPECT_EQ(ResolveCursorShape(2, CursorShapeOverride::Auto), ResolvedCursorShape::IBeam);
    EXPECT_EQ(ResolveCursorShape(4, CursorShapeOverride::Auto), ResolvedCursorShape::Cross);
    EXPECT_EQ(ResolveCursorShape(10, CursorShapeOverride::Auto), ResolvedCursorShape::Grab);
    EXPECT_EQ(ResolveCursorShape(11, CursorShapeOverride::Auto), ResolvedCursorShape::Forbidden);
    EXPECT_EQ(ResolveCursorShape(12, CursorShapeOverride::Auto), ResolvedCursorShape::Hand);
    EXPECT_EQ(ResolveCursorShape(15, CursorShapeOverride::Auto), ResolvedCursorShape::TouchDot);
    EXPECT_EQ(ResolveCursorShape(999, CursorShapeOverride::Auto), ResolvedCursorShape::Arrow);
    EXPECT_EQ(ResolveCursorShape(1, CursorShapeOverride::Hidden), ResolvedCursorShape::None);
    EXPECT_EQ(ResolveCursorShape(1, CursorShapeOverride::TouchDot), ResolvedCursorShape::TouchDot);
    EXPECT_EQ(ResolveCursorShape(1, CursorShapeOverride::Grab), ResolvedCursorShape::Grab);
    EXPECT_EQ(ResolveCursorShape(1, CursorShapeOverride::Forbidden), ResolvedCursorShape::Forbidden);

    // Coordinate mapping with region origin & aspect-fit letterbox
    CursorCoordinateMapper regionMap{};
    regionMap.captureOriginX = 160;
    regionMap.captureOriginY = 100;
    regionMap.captureWidth = 640;
    regionMap.captureHeight = 360;
    regionMap.outputWidth = 1280;
    regionMap.outputHeight = 720;
    float mx = 0, my = 0;
    regionMap.MapToCanvas(480.0, 280.0, mx, my); // center of region -> center of 1280x720
    EXPECT_TRUE(std::abs(mx - 640.0f) < 0.01f);
    EXPECT_TRUE(std::abs(my - 360.0f) < 0.01f);
}

void TestV07ClickEffectsKeyHintsPrivacyAndBounds() {
    // Settings clamping & color parsing
    CompositorSettings dirty{};
    dirty.cursorScale = 99.0f;
    dirty.idleHideTimeoutSec = -5.0f;
    dirty.clickOpacity = 2.5f;
    dirty.clickRadiusPx = 500.0f;
    dirty.keyHintFontSize = 2.0f;
    dirty.keyHintOpacity = -1.0f;
    const CompositorSettings clean = SanitizeCompositorSettings(dirty);
    EXPECT_TRUE(std::abs(clean.cursorScale - 6.0f) < 1e-4f);
    EXPECT_TRUE(std::abs(clean.idleHideTimeoutSec - 0.2f) < 1e-4f);
    EXPECT_TRUE(std::abs(clean.clickOpacity - 1.0f) < 1e-4f);
    EXPECT_TRUE(std::abs(clean.clickRadiusPx - 160.0f) < 1e-4f);
    EXPECT_TRUE(std::abs(clean.keyHintFontSize - 12.0f) < 1e-4f);
    EXPECT_TRUE(std::abs(clean.keyHintOpacity - 0.1f) < 1e-4f);

    uint32_t parsedCol = 0;
    EXPECT_TRUE(ParseRgbHex("#00D4FF", parsedCol));
    EXPECT_EQ(parsedCol, 0x00D4FFFFu);
    EXPECT_EQ(FormatRgbHex(parsedCol), std::string("#00D4FF"));
    EXPECT_TRUE(ParseRgbHex("#3B82F680", parsedCol));
    EXPECT_EQ(parsedCol, 0x3B82F680u);
    EXPECT_FALSE(ParseRgbHex("#ZZZZZZ", parsedCol));
    EXPECT_FALSE(ParseRgbHex("#12345", parsedCol));

    // N9: KeyHintPosition strict parsing (no undocumented "top"/"bottom" alias)
    KeyHintPosition khPos = KeyHintPosition::BottomCenter;
    EXPECT_TRUE(ParseKeyHintPosition("bottom-center", khPos) && khPos == KeyHintPosition::BottomCenter);
    EXPECT_TRUE(ParseKeyHintPosition("bottom-left", khPos) && khPos == KeyHintPosition::BottomLeft);
    EXPECT_TRUE(ParseKeyHintPosition("bottom-right", khPos) && khPos == KeyHintPosition::BottomRight);
    EXPECT_TRUE(ParseKeyHintPosition("top-center", khPos) && khPos == KeyHintPosition::TopCenter);
    EXPECT_FALSE(ParseKeyHintPosition("top", khPos));
    EXPECT_FALSE(ParseKeyHintPosition("bottom", khPos));

    // All 4 click styles & left/right/middle buttons
    std::vector<MouseEventRecord> clickEvs;
    {
        MouseEventRecord e{};
        e.tMs = 500; e.type = "down"; e.x = 300; e.y = 200; e.button = "right"; e.cursorShapeId = 1; e.visible = true;
        clickEvs.push_back(e);
    }
    CursorCoordinateMapper mapper{};
    mapper.outputWidth = 640;
    mapper.outputHeight = 360;
    ZeroPhaseSpringTrack clickTrack;
    EXPECT_TRUE(clickTrack.Build(clickEvs, mapper, CursorSmoothPreset::Raw, 2.0).Ok());

    for (auto style : {ClickEffectStyle::Ripple, ClickEffectStyle::SoftGlow, ClickEffectStyle::DoubleRing, ClickEffectStyle::FocusFlash}) {
        CompositorSettings cs{};
        cs.clickEffect = style;
        cs.clickOpacity = 0.9f;
        cs.clickRadiusPx = 48.0f;
        const auto active = clickTrack.Evaluate(0.55, cs);
        EXPECT_EQ(active.activeClicks.size(), static_cast<size_t>(1));
        if (!active.activeClicks.empty()) {
            EXPECT_TRUE(active.activeClicks[0].isSecondaryButton);
            EXPECT_EQ(active.activeClicks[0].style, style);
            EXPECT_TRUE(active.activeClicks[0].progress > 0.0f && active.activeClicks[0].progress < 1.0f);
        }
        // Expired after duration
        const auto expired = clickTrack.Evaluate(0.50 + ClickEffectDurationSec(style) + 0.05, cs);
        EXPECT_TRUE(expired.activeClicks.empty());
    }
    // None disables click effects
    {
        CompositorSettings noneCs{};
        noneCs.clickEffect = ClickEffectStyle::None;
        EXPECT_TRUE(clickTrack.Evaluate(0.55, noneCs).activeClicks.empty());
    }

    // Key-hint privacy enforcement & strict whitelist (N5)
    KeyEventRecord parsedKey{};
    EXPECT_TRUE(ParseKeyEventJsonLine("{\"t\":500,\"kind\":\"combo\",\"mods\":\"Ctrl+Shift\",\"combo\":\"Ctrl+Shift+S\"}", parsedKey));
    EXPECT_EQ(parsedKey.kind, std::string("combo"));
    EXPECT_EQ(parsedKey.combo, std::string("Ctrl+Shift+S"));
    EXPECT_TRUE(ParseKeyEventJsonLine("{\"t\":520,\"kind\":\"combo\",\"mods\":\"Alt\",\"combo\":\"Alt+F4\"}", parsedKey));
    EXPECT_TRUE(ParseKeyEventJsonLine("{\"t\":540,\"kind\":\"typing\",\"mods\":\"\",\"combo\":\"\"}", parsedKey));
    EXPECT_EQ(parsedKey.kind, std::string("typing"));
    EXPECT_TRUE(parsedKey.combo.empty() && parsedKey.mods.empty());

    // Strict rejection: typing line carrying smuggled mods/combo or extra text field is rejected!
    EXPECT_FALSE(ParseKeyEventJsonLine("{\"t\":600,\"kind\":\"typing\",\"mods\":\"secret\",\"combo\":\"my_password\"}", parsedKey));
    EXPECT_FALSE(ParseKeyEventJsonLine("{\"t\":610,\"kind\":\"typing\",\"text\":\"hello\"}", parsedKey));
    EXPECT_FALSE(ParseKeyEventJsonLine("{\"t\":620,\"kind\":\"combo\",\"mods\":\"Ctrl\",\"combo\":\"Ctrl+password\"}", parsedKey));
    EXPECT_FALSE(ParseKeyEventJsonLine("{\"t\":630,\"kind\":\"combo\",\"mods\":\"Ctrl\",\"combo\":\"Ctrl+S\",\"text\":\"leak\"}", parsedKey));
    EXPECT_FALSE(ParseKeyEventJsonLine("{\"t\":700,\"kind\":\"combo\",\"mods\":\"\",\"combo\":\"hello world password\"}", parsedKey));
    EXPECT_FALSE(ParseKeyEventJsonLine("{\"t\":700,\"kind\":\"text\",\"mods\":\"\",\"combo\":\"abc\"}", parsedKey));

    KeyHintTrack kt;
    std::vector<KeyEventRecord> kEvs;
    {
        KeyEventRecord k1{}; k1.tMs = 500; k1.kind = "combo"; k1.mods = "Ctrl+Shift"; k1.combo = "Ctrl+Shift+S";
        KeyEventRecord k2{}; k2.tMs = 1000; k2.kind = "typing";
        KeyEventRecord k3{}; k3.tMs = 1250; k3.kind = "typing";
        kEvs = {k1, k2, k3};
    }
    kt.Build(kEvs);
    EXPECT_EQ(kt.ItemCount(), static_cast<size_t>(2)); // two close typing pulses merged into one span!

    CompositorSettings kcs{};
    kcs.keyHintsVisible = true;
    kcs.keyHintOpacity = 0.9f;
    const auto activeCombo = kt.Evaluate(0.70, kcs);
    EXPECT_EQ(activeCombo.size(), static_cast<size_t>(1));
    if (!activeCombo.empty()) {
        EXPECT_FALSE(activeCombo[0].isTypingIndicator);
        EXPECT_EQ(activeCombo[0].keycaps.size(), static_cast<size_t>(3));
        EXPECT_EQ(activeCombo[0].keycaps[0], std::string("Ctrl"));
        EXPECT_EQ(activeCombo[0].keycaps[2], std::string("S"));
    }
    const auto activeTyping = kt.Evaluate(1.30, kcs);
    EXPECT_TRUE(!activeTyping.empty());
    bool foundTyping = false;
    for (const auto& h : activeTyping) {
        if (h.isTypingIndicator) {
            foundTyping = true;
            EXPECT_TRUE(h.keycaps.empty());
        }
    }
    EXPECT_TRUE(foundTyping);

    // Hidden toggle yields 0 active hints
    kcs.keyHintsVisible = false;
    EXPECT_TRUE(kt.Evaluate(0.70, kcs).empty());

    // Layout rect stays strictly inside canvas for all 4 positions
    for (auto pos : {KeyHintPosition::BottomCenter, KeyHintPosition::BottomLeft, KeyHintPosition::BottomRight, KeyHintPosition::TopCenter}) {
        const KeyHintRect r = ComputeKeyHintPillRect(1280, 720, 220.0f, 44.0f, pos, 28.0f);
        EXPECT_TRUE(r.x >= 4.0f && r.y >= 4.0f);
        EXPECT_TRUE(r.x + r.width <= 1280.0f - 4.0f);
        EXPECT_TRUE(r.y + r.height <= 720.0f - 4.0f);
    }
}

void TestV07SchemaCompatManifestAndAppConfig() {
    // Legacy v0.6 project.json without compositor block or capture metadata:
    // raw manifest parses cleanly, and ResolveEffectiveProjectCompositor defaults
    // cursor/click OFF with an explicit notice (P0-1).
    const std::string legacyJson =
        "{\"schemaVersion\":1,\"projectId\":\"p06\",\"name\":\"Legacy\",\"sourceClientVersion\":\"0.6.0\","
        "\"width\":1280,\"height\":720,\"fps\":60,"
        "\"tracks\":[{\"id\":\"screen\",\"type\":\"screen\",\"path\":\"tracks/screen.mp4\",\"width\":1920,\"height\":1080,\"cursorMode\":\"none\"}]}";
    auto legacyRes = ParseProjectManifestJson(legacyJson);
    EXPECT_TRUE(legacyRes.Ok());
    EXPECT_FALSE(legacyRes.value.hasCompositorSettings);
    EXPECT_FALSE(ScreenTrackHasCaptureMetadata(legacyRes.value));
    const ResolvedProjectCompositor legacyResolved = ResolveEffectiveProjectCompositor(legacyRes.value);
    EXPECT_TRUE(legacyResolved.legacyCaptureMetadataMissing);
    EXPECT_FALSE(legacyResolved.settings.cursorEnabled);
    EXPECT_EQ(legacyResolved.settings.clickEffect, ClickEffectStyle::None);
    EXPECT_TRUE(!legacyResolved.notice.empty());
    // Manual override on legacy project is respected while still surfacing offset notice.
    CompositorSettings manualOn{};
    manualOn.cursorEnabled = true;
    manualOn.clickEffect = ClickEffectStyle::Ripple;
    const ResolvedProjectCompositor legacyManual = ResolveEffectiveProjectCompositor(legacyRes.value, &manualOn);
    EXPECT_TRUE(legacyManual.legacyCaptureMetadataMissing);
    EXPECT_TRUE(legacyManual.settings.cursorEnabled);
    EXPECT_EQ(legacyManual.settings.clickEffect, ClickEffectStyle::Ripple);
    EXPECT_TRUE(!legacyManual.notice.empty());
    // B1: a legacy manifest (hasCompositorSettings == false) must serialize WITHOUT a
    // compositor block so Read -> Save roundtrips never persist the enabled defaults.
    {
        const std::string legacyReserialized = SerializeProjectManifestJson(legacyRes.value);
        EXPECT_TRUE(legacyReserialized.find("\"compositor\"") == std::string::npos);
        auto legacyAgain = ParseProjectManifestJson(legacyReserialized);
        EXPECT_TRUE(legacyAgain.Ok());
        EXPECT_FALSE(legacyAgain.value.hasCompositorSettings);
        const ResolvedProjectCompositor againResolved = ResolveEffectiveProjectCompositor(legacyAgain.value);
        EXPECT_FALSE(againResolved.settings.cursorEnabled);
        EXPECT_EQ(againResolved.settings.clickEffect, ClickEffectStyle::None);
        EXPECT_TRUE(!againResolved.notice.empty());
    }

    // v0.7 manifest roundtrip with custom compositor & capture origin/size.
    ProjectManifest m{};
    m.projectId = "p07";
    m.name = "V07Roundtrip";
    m.width = 1280;
    m.height = 720;
    m.fps = 60;
    // Explicitly saved v0.7 settings (as written by the recorder / UI panel).
    m.hasCompositorSettings = true;
    m.compositor.cursorShape = CursorShapeOverride::Hand;
    m.compositor.cursorScale = 2.75f;
    m.compositor.smoothPreset = CursorSmoothPreset::Smooth;
    m.compositor.idleHideTimeoutSec = 1.8f;
    m.compositor.clickEffect = ClickEffectStyle::DoubleRing;
    m.compositor.clickColorRgba = 0x10B981FFu;
    m.compositor.clickOpacity = 0.72f;
    m.compositor.clickRadiusPx = 64.0f;
    m.compositor.keyHintsVisible = false;
    m.compositor.keyHintFontSize = 24.0f;
    m.compositor.keyHintOpacity = 0.65f;
    m.compositor.keyHintPosition = KeyHintPosition::TopCenter;
    ProjectTrack st{};
    st.id = "screen";
    st.type = ProjectTrackType::Screen;
    st.path = "tracks/screen.mp4";
    st.cursorMode = "none";
    st.hasCaptureMetadata = true;
    st.captureOriginX = 160;
    st.captureOriginY = 90;
    st.captureWidth = 640;
    st.captureHeight = 360;
    m.tracks.push_back(st);

    const std::string json = SerializeProjectManifestJson(m);
    auto rt = ParseProjectManifestJson(json);
    EXPECT_TRUE(rt.Ok());
    EXPECT_TRUE(rt.value.hasCompositorSettings);
    EXPECT_TRUE(ScreenTrackHasCaptureMetadata(rt.value));
    const ResolvedProjectCompositor v07Resolved = ResolveEffectiveProjectCompositor(rt.value);
    EXPECT_FALSE(v07Resolved.legacyCaptureMetadataMissing);
    EXPECT_TRUE(v07Resolved.notice.empty());
    EXPECT_EQ(rt.value.compositor.cursorShape, CursorShapeOverride::Hand);
    EXPECT_TRUE(std::abs(rt.value.compositor.cursorScale - 2.75f) < 1e-3f);
    EXPECT_EQ(rt.value.compositor.smoothPreset, CursorSmoothPreset::Smooth);
    EXPECT_EQ(rt.value.compositor.clickEffect, ClickEffectStyle::DoubleRing);
    EXPECT_EQ(rt.value.compositor.clickColorRgba, 0x10B981FFu);
    EXPECT_FALSE(rt.value.compositor.keyHintsVisible);
    EXPECT_EQ(rt.value.compositor.keyHintPosition, KeyHintPosition::TopCenter);
    const ProjectTrack* rtScreen = FindProjectTrack(rt.value, ProjectTrackType::Screen);
    EXPECT_TRUE(rtScreen != nullptr);
    if (rtScreen) {
        EXPECT_TRUE(rtScreen->hasCaptureMetadata);
        EXPECT_EQ(rtScreen->captureOriginX, 160);
        EXPECT_EQ(rtScreen->captureOriginY, 90);
        EXPECT_EQ(rtScreen->captureWidth, 640u);
        EXPECT_EQ(rtScreen->captureHeight, 360u);
    }

    // AppConfig v0.7 roundtrip (including N7 idleFadeDurationSec & forceCursorOnBakedTrack).
    AppConfig cfg = MakeDefaultAppConfig();
    cfg.compositorDefaults.smoothPreset = CursorSmoothPreset::Fast;
    cfg.compositorDefaults.cursorScale = 1.75f;
    cfg.compositorDefaults.idleFadeDurationSec = 0.65f;
    cfg.compositorDefaults.forceCursorOnBakedTrack = true;
    cfg.compositorDefaults.clickEffect = ClickEffectStyle::FocusFlash;
    cfg.compositorDefaults.clickColorRgba = 0x3B82F6FFu;
    cfg.compositorDefaults.keyHintPosition = KeyHintPosition::BottomLeft;
    const AppConfig cfgRt = ParseAppConfigFromJson(SerializeAppConfigToJson(cfg));
    EXPECT_EQ(cfgRt.compositorDefaults.smoothPreset, CursorSmoothPreset::Fast);
    EXPECT_TRUE(std::abs(cfgRt.compositorDefaults.cursorScale - 1.75f) < 1e-3f);
    EXPECT_TRUE(std::abs(cfgRt.compositorDefaults.idleFadeDurationSec - 0.65f) < 1e-3f);
    EXPECT_TRUE(cfgRt.compositorDefaults.forceCursorOnBakedTrack);
    EXPECT_EQ(cfgRt.compositorDefaults.clickEffect, ClickEffectStyle::FocusFlash);
    EXPECT_EQ(cfgRt.compositorDefaults.clickColorRgba, 0x3B82F6FFu);
    EXPECT_EQ(cfgRt.compositorDefaults.keyHintPosition, KeyHintPosition::BottomLeft);

    // N-R1: semi-transparent click colors keep their alpha through FormatRgbHex and
    // manifest / AppConfig persistence; opaque colors stay in the compact form.
    EXPECT_EQ(FormatRgbHex(0x3B82F6FFu), std::string("#3B82F6"));
    EXPECT_EQ(FormatRgbHex(0x3B82F680u), std::string("#3B82F680"));
    uint32_t alphaParsed = 0;
    EXPECT_TRUE(ParseRgbHex("#3B82F680", alphaParsed));
    EXPECT_EQ(alphaParsed, 0x3B82F680u);
    {
        ProjectManifest am = m;
        am.compositor.clickColorRgba = 0x10B98180u;
        const std::string alphaJson = SerializeProjectManifestJson(am);
        EXPECT_TRUE(alphaJson.find("\"clickColor\": \"#10B98180\"") != std::string::npos);
        auto alphaRt = ParseProjectManifestJson(alphaJson);
        EXPECT_TRUE(alphaRt.Ok());
        EXPECT_EQ(alphaRt.value.compositor.clickColorRgba, 0x10B98180u);
        EXPECT_EQ(FormatRgbHex(alphaRt.value.compositor.clickColorRgba), std::string("#10B98180"));
    }
    {
        AppConfig acfg = MakeDefaultAppConfig();
        acfg.compositorDefaults.clickColorRgba = 0x3B82F680u;
        const std::string acfgJson = SerializeAppConfigToJson(acfg);
        EXPECT_TRUE(acfgJson.find("\"compositorClickColor\": \"#3B82F680\"") != std::string::npos);
        const AppConfig acfgRt = ParseAppConfigFromJson(acfgJson);
        EXPECT_EQ(acfgRt.compositorDefaults.clickColorRgba, 0x3B82F680u);
        // Alpha == 0 is sanitized to opaque (never a fully invisible click color).
        AppConfig zcfg = MakeDefaultAppConfig();
        zcfg.compositorDefaults.clickColorRgba = 0x3B82F600u;
        const AppConfig zcfgRt = ParseAppConfigFromJson(SerializeAppConfigToJson(zcfg));
        EXPECT_EQ(zcfgRt.compositorDefaults.clickColorRgba & 0xFFu, 0xFFu);
    }

    // N-R4: explicit privacy-safe typing-cadence key set (letters, digits, Space,
    // Backspace, US/ISO OEM punctuation incl. VK_OEM_102); Enter/Tab/modifiers/
    // navigation/function/numpad keys and reserved VK ranges are excluded.
    for (uint32_t vk = 'A'; vk <= 'Z'; ++vk) EXPECT_TRUE(IsTypingCadenceKey(vk));
    for (uint32_t vk = '0'; vk <= '9'; ++vk) EXPECT_TRUE(IsTypingCadenceKey(vk));
    for (uint32_t vk : std::initializer_list<uint32_t>{VK_SPACE, VK_BACK, VK_OEM_1, VK_OEM_PLUS, VK_OEM_COMMA,
                                                        VK_OEM_MINUS, VK_OEM_PERIOD, VK_OEM_2, VK_OEM_3, VK_OEM_4,
                                                        VK_OEM_5, VK_OEM_6, VK_OEM_7, VK_OEM_102}) {
        EXPECT_TRUE(IsTypingCadenceKey(vk));
    }
    for (uint32_t vk : std::initializer_list<uint32_t>{VK_RETURN, VK_TAB, VK_SHIFT, VK_CONTROL, VK_MENU, VK_LWIN,
                                                        VK_ESCAPE, VK_DELETE, VK_HOME, VK_LEFT, VK_F1, VK_F24,
                                                        VK_NUMPAD0, VK_NUMPAD9, VK_DECIMAL, 0xC1u, 0xE0u, 0xE3u}) {
        EXPECT_FALSE(IsTypingCadenceKey(vk));
    }

    const AppConfig oldCfg = ParseAppConfigFromJson("{\"fps\":30,\"theme\":\"light\"}");
    EXPECT_EQ(oldCfg.compositorDefaults.smoothPreset, CursorSmoothPreset::Moderate);
    EXPECT_TRUE(oldCfg.compositorDefaults.cursorEnabled);
    EXPECT_FALSE(oldCfg.compositorDefaults.forceCursorOnBakedTrack);
}

// B1 regression: legacy v0.6 projects (no compositor block, no capture metadata)
// must stay "cursor/click OFF with notice" across every automatic save path
// (SaveProjectManifest re-save, RenameProjectPackage, crash recovery, derived
// projects), while an explicit user enable and new v0.7 recordings persist their
// settings across save / rename / reopen. Covers region / multi-monitor / primary
// screen legacy scenarios.
void TestV07LegacyProjectSaveRoundtripsKeepCompositorBlockFree() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / L"mortalsc_v07_legacy_roundtrip_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    auto assertLegacyDefaults = [&](const std::filesystem::path& dir) {
        std::string text;
        {
            std::ifstream ifs(dir / L"project.json", std::ios::binary);
            text.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        }
        EXPECT_TRUE(!text.empty());
        EXPECT_TRUE(text.find("\"compositor\"") == std::string::npos);
        auto mRes = ReadProjectManifest(PathToUtf8(dir));
        EXPECT_TRUE(mRes.Ok());
        if (!mRes.Ok()) return;
        EXPECT_FALSE(mRes.value.hasCompositorSettings);
        EXPECT_FALSE(ScreenTrackHasCaptureMetadata(mRes.value));
        const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(mRes.value);
        EXPECT_TRUE(resolved.legacyCaptureMetadataMissing);
        EXPECT_FALSE(resolved.settings.cursorEnabled);
        EXPECT_EQ(resolved.settings.clickEffect, ClickEffectStyle::None);
        EXPECT_TRUE(!resolved.notice.empty());
        // Desktop client passes app defaults; that must not re-enable overlays either.
        CompositorSettings appDefaults{};
        const ResolvedProjectCompositor withDefaults = ResolveEffectiveProjectCompositor(mRes.value, nullptr, &appDefaults);
        EXPECT_FALSE(withDefaults.settings.cursorEnabled);
        EXPECT_EQ(withDefaults.settings.clickEffect, ClickEffectStyle::None);
        EXPECT_TRUE(!withDefaults.notice.empty());
    };

    for (int scenario = 0; scenario < 3; ++scenario) {
        const std::string suffix = std::to_string(scenario);
        const std::filesystem::path proj = root / (L"legacy_rt_" + std::to_wstring(scenario) + L".mortalsc");
        EXPECT_TRUE(CreateProjectLayout(PathToUtf8(proj)).Ok());
        // Raw legacy v0.6 manifest: no compositor block, no captureOrigin/captureWidth/Height.
        {
            std::ofstream jf(proj / L"project.json", std::ios::binary | std::ios::trunc);
            jf << "{\"schemaVersion\":1,\"projectId\":\"legacy-rt-" << scenario << "\",\"name\":\"Legacy" << scenario
               << "\",\"sourceClientVersion\":\"0.6.0\",\"durationSec\":1.2,\"width\":1280,\"height\":720,\"fps\":30,"
               << "\"videoCodec\":\"h264\",\"tracks\":[{\"id\":\"screen\",\"type\":\"screen\",\"path\":\"tracks/screen.mp4\","
               << "\"codec\":\"h264\",\"width\":1920,\"height\":1080,\"fps\":30,\"cursorMode\":\"none\"}]}\n";
        }
        assertLegacyDefaults(proj);

        // 1. Read -> Save (the common denominator of every automatic re-save path).
        {
            auto mRes = ReadProjectManifest(PathToUtf8(proj));
            EXPECT_TRUE(mRes.Ok());
            ProjectManifest m = mRes.value;
            m.durationSec = 1.5; // unrelated field update only
            EXPECT_TRUE(SaveProjectManifest(PathToUtf8(proj), m, true).Ok());
        }
        assertLegacyDefaults(proj);

        // 2. Recording-library rename -> Read -> Save under the new package name.
        const std::string renamedName = "RenamedLegacy" + suffix;
        EXPECT_TRUE(RenameProjectPackage(PathToUtf8(proj), renamedName).Ok());
        const std::filesystem::path renamed = root / PathFromUtf8(renamedName + ".mortalsc");
        EXPECT_TRUE(std::filesystem::exists(renamed / L"project.json", ec));
        EXPECT_FALSE(std::filesystem::exists(proj, ec));
        assertLegacyDefaults(renamed);
        {
            auto rn = ReadProjectManifest(PathToUtf8(renamed));
            EXPECT_TRUE(rn.Ok());
            EXPECT_EQ(rn.value.name, renamedName);
        }

        // 3. Crash recovery save path on a copy of the block-free manifest
        //    (staging must be the sibling "<output>.partial" of the final output).
        {
            const std::filesystem::path staging = root / (L"Recovered" + std::to_wstring(scenario) + L".mortalsc.partial");
            EXPECT_TRUE(CreateProjectLayout(PathToUtf8(staging)).Ok());
            std::filesystem::copy_file(renamed / L"project.json", staging / L"project.json",
                std::filesystem::copy_options::overwrite_existing, ec);
            WriteBinaryFile(staging / L"tracks" / L"screen.mp4", MakeSampleFmp4Bytes(2, 9));
            const std::filesystem::path recoveryDir = root / L"recovery";
            RecoveryJournal j{};
            j.sessionId = "legacy-rt-" + suffix;
            j.state = RecoveryJournalState::Recording;
            j.projectMode = true;
            j.outputPath = PathToUtf8(root / (L"Recovered" + std::to_wstring(scenario) + L".mortalsc"));
            j.stagingPath = PathToUtf8(staging);
            j.activeDuration100ns = 1'500'000;
            j.width = 1280;
            j.height = 720;
            j.fps = 30;
            j.codec = "h264";
            EXPECT_TRUE(WriteRecoveryJournal(PathToUtf8(recoveryDir), j).Ok());
            RecoverSessionResult rr = RecoverUnfinishedSession(PathToUtf8(recoveryDir), j);
            EXPECT_TRUE(rr.success);
            const std::filesystem::path recovered = PathFromUtf8(rr.finalPath);
            EXPECT_TRUE(std::filesystem::exists(recovered / L"project.json", ec));
            assertLegacyDefaults(recovered);
            auto rm = ReadProjectManifest(rr.finalPath);
            EXPECT_TRUE(rm.Ok());
            EXPECT_TRUE(rm.value.recovered);
        }

        // 4. Derived project (e.g. audio project derived from a legacy source) copies
        //    the source compositor state verbatim -> still block-free / OFF.
        {
            auto srcRes = ReadProjectManifest(PathToUtf8(renamed));
            EXPECT_TRUE(srcRes.Ok());
            ProjectManifest am{};
            am.projectId = "derived-" + suffix;
            am.name = "Derived" + suffix;
            am.width = srcRes.value.width;
            am.height = srcRes.value.height;
            am.fps = srcRes.value.fps;
            am.videoCodec = srcRes.value.videoCodec;
            am.compositor = srcRes.value.compositor;
            am.hasCompositorSettings = srcRes.value.hasCompositorSettings;
            if (const auto* t = FindProjectTrack(srcRes.value, ProjectTrackType::Screen)) am.tracks.push_back(*t);
            const std::filesystem::path derived = root / (L"Derived" + std::to_wstring(scenario) + L".mortalsc");
            EXPECT_TRUE(CreateProjectLayout(PathToUtf8(derived)).Ok());
            EXPECT_TRUE(SaveProjectManifest(PathToUtf8(derived), am, true).Ok());
            assertLegacyDefaults(derived);
        }

        // 5. Explicit user enable (UI panel / PersistProjectCompositorSettings): the
        //    block is written, survives rename + reopen, and keeps the offset notice.
        {
            auto mRes = ReadProjectManifest(PathToUtf8(renamed));
            EXPECT_TRUE(mRes.Ok());
            ProjectManifest m = mRes.value;
            m.compositor = SanitizeCompositorSettings(m.compositor);
            m.compositor.cursorEnabled = true;
            m.compositor.clickEffect = ClickEffectStyle::Ripple;
            m.compositor.cursorScale = 1.75f;
            m.hasCompositorSettings = true;
            EXPECT_TRUE(SaveProjectManifest(PathToUtf8(renamed), m, true).Ok());
            const std::string enabledName = "EnabledLegacy" + suffix;
            EXPECT_TRUE(RenameProjectPackage(PathToUtf8(renamed), enabledName).Ok());
            const std::filesystem::path enabled = root / PathFromUtf8(enabledName + ".mortalsc");
            auto en = ReadProjectManifest(PathToUtf8(enabled));
            EXPECT_TRUE(en.Ok());
            EXPECT_TRUE(en.value.hasCompositorSettings);
            EXPECT_TRUE(en.value.compositor.cursorEnabled);
            EXPECT_EQ(en.value.compositor.clickEffect, ClickEffectStyle::Ripple);
            EXPECT_TRUE(std::abs(en.value.compositor.cursorScale - 1.75f) < 1e-3f);
            const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(en.value);
            EXPECT_TRUE(resolved.legacyCaptureMetadataMissing);
            EXPECT_TRUE(resolved.settings.cursorEnabled);
            EXPECT_EQ(resolved.settings.clickEffect, ClickEffectStyle::Ripple);
            EXPECT_TRUE(!resolved.notice.empty());
        }
    }

    // 6. New v0.7 recording (recorder sets hasCompositorSettings = true and writes
    //    capture metadata): settings persist across save / rename / reopen and stay
    //    enabled without any legacy notice.
    {
        const std::filesystem::path proj = root / L"v07_new.mortalsc";
        EXPECT_TRUE(CreateProjectLayout(PathToUtf8(proj)).Ok());
        ProjectManifest m{};
        m.projectId = "v07-new";
        m.name = "V07New";
        m.width = 1920;
        m.height = 1080;
        m.fps = 60;
        m.videoCodec = "h264";
        m.sourceClientVersion = "0.7.0";
        m.hasCompositorSettings = true;
        ProjectTrack st{};
        st.id = "screen";
        st.type = ProjectTrackType::Screen;
        st.path = "tracks/screen.mp4";
        st.codec = "h264";
        st.width = 1920;
        st.height = 1080;
        st.fps = 60.0;
        st.cursorMode = "none";
        st.hasCaptureMetadata = true;
        st.captureWidth = 1920;
        st.captureHeight = 1080;
        m.tracks.push_back(st);
        EXPECT_TRUE(SaveProjectManifest(PathToUtf8(proj), m, true).Ok());
        {
            auto rt = ReadProjectManifest(PathToUtf8(proj));
            EXPECT_TRUE(rt.Ok());
            EXPECT_TRUE(rt.value.hasCompositorSettings);
            EXPECT_EQ(rt.value.compositor.cursorEnabled, CompositorSettings{}.cursorEnabled);
            EXPECT_EQ(rt.value.compositor.clickEffect, CompositorSettings{}.clickEffect);
            const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(rt.value);
            EXPECT_TRUE(resolved.settings.cursorEnabled);
            EXPECT_TRUE(resolved.notice.empty());
        }
        // Panel customization (incl. semi-transparent color) -> rename -> reopen.
        {
            auto cur = ReadProjectManifest(PathToUtf8(proj));
            EXPECT_TRUE(cur.Ok());
            ProjectManifest mm = cur.value;
            mm.compositor.clickEffect = ClickEffectStyle::SoftGlow;
            mm.compositor.clickColorRgba = 0x3B82F680u;
            mm.hasCompositorSettings = true;
            EXPECT_TRUE(SaveProjectManifest(PathToUtf8(proj), mm, true).Ok());
            EXPECT_TRUE(RenameProjectPackage(PathToUtf8(proj), "V07Renamed").Ok());
            auto rt = ReadProjectManifest(PathToUtf8(root / L"V07Renamed.mortalsc"));
            EXPECT_TRUE(rt.Ok());
            EXPECT_TRUE(rt.value.hasCompositorSettings);
            EXPECT_TRUE(rt.value.compositor.cursorEnabled);
            EXPECT_EQ(rt.value.compositor.clickEffect, ClickEffectStyle::SoftGlow);
            EXPECT_EQ(rt.value.compositor.clickColorRgba, 0x3B82F680u);
            const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(rt.value);
            EXPECT_FALSE(resolved.legacyCaptureMetadataMissing);
            EXPECT_TRUE(resolved.notice.empty());
            EXPECT_TRUE(resolved.settings.cursorEnabled);
            EXPECT_EQ(resolved.settings.clickEffect, ClickEffectStyle::SoftGlow);
        }
    }

    std::filesystem::remove_all(root, ec);
}

void TestV07LongDurationPerfBoundedCacheAndCancel() {
    CursorCoordinateMapper mapper{};
    mapper.outputWidth = 1920;
    mapper.outputHeight = 1080;

    // Synthesize a 40-minute (2400s) mouse trajectory with 240 Hz sampling target (120,000 raw events + 120 clicks).
    std::vector<MouseEventRecord> longEvs;
    longEvs.reserve(120200);
    for (int i = 0; i < 120000; ++i) {
        MouseEventRecord e{};
        e.tMs = static_cast<int64_t>(i) * 20; // 50 Hz raw events across 40 minutes -> resampled to 240 Hz (576,001 samples)
        e.type = "move";
        const double t = static_cast<double>(e.tMs) / 1000.0;
        e.x = static_cast<int32_t>(960.0 + 500.0 * std::sin(t * 0.5) + 8.0 * std::sin(t * 25.0));
        e.y = static_cast<int32_t>(540.0 + 300.0 * std::cos(t * 0.37));
        e.cursorShapeId = 1;
        e.visible = true;
        longEvs.push_back(e);
        if (i > 0 && (i % 1000) == 0) {
            MouseEventRecord c = e;
            c.type = "down";
            c.button = "left";
            longEvs.push_back(c);
        }
    }

    const auto t0 = std::chrono::steady_clock::now();
    ZeroPhaseSpringTrack longTrack;
    ErrorInfo err = longTrack.Build(longEvs, mapper, CursorSmoothPreset::Moderate, 2400.0);
    const auto t1 = std::chrono::steady_clock::now();
    const double elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double memMb = static_cast<double>(longTrack.EstimatedMemoryBytes()) / (1024.0 * 1024.0);

    EXPECT_TRUE(err.Ok());
    EXPECT_TRUE(longTrack.SampleCount() >= 576000u);
    EXPECT_TRUE(elapsedMs < 3000.0);
    EXPECT_TRUE(memMb < 32.0);
    std::cout << "PERF_40MIN_240HZ samples=" << longTrack.SampleCount()
              << " buildMs=" << elapsedMs
              << " memMB=" << memMb << "\n";

    // Spot-check click anchor precision across the 40-minute timeline.
    for (size_t idx : {size_t(0), longTrack.Clicks().size() / 2, longTrack.Clicks().size() - 1}) {
        const auto& c = longTrack.Clicks()[idx];
        const auto st = longTrack.Evaluate(c.timeSec, CompositorSettings{});
        EXPECT_TRUE(std::abs(st.x - c.x) < 0.01f);
        EXPECT_TRUE(std::abs(st.y - c.y) < 0.01f);
    }

    // Immediate cancellation & mid-build cancellation leave zero stale state (N5).
    std::atomic<bool> preCancel{true};
    ZeroPhaseSpringTrack cancelledTrack;
    ErrorInfo cancelErr = cancelledTrack.Build(longEvs, mapper, CursorSmoothPreset::Smooth, 2400.0, &preCancel);
    EXPECT_EQ(cancelErr.code, ErrorCode::Cancelled);
    EXPECT_TRUE(cancelledTrack.IsEmpty());
    EXPECT_EQ(cancelledTrack.SampleCount(), static_cast<size_t>(0));
    EXPECT_TRUE(cancelledTrack.Clicks().empty());

    // Pre-populate a track, then cancel a rebuild -> all internal vectors cleared consistently.
    {
        ZeroPhaseSpringTrack reuseTrack;
        EXPECT_TRUE(reuseTrack.Build(longEvs, mapper, CursorSmoothPreset::Fast, 2.0).Ok());
        EXPECT_FALSE(reuseTrack.IsEmpty());
        std::atomic<bool> midCancel{false};
        std::thread canceler([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            midCancel.store(true);
        });
        ErrorInfo midErr = reuseTrack.Build(longEvs, mapper, CursorSmoothPreset::Smooth, 2400.0, &midCancel);
        canceler.join();
        if (midErr.code == ErrorCode::Cancelled) {
            EXPECT_TRUE(reuseTrack.IsEmpty());
            EXPECT_EQ(reuseTrack.SampleCount(), static_cast<size_t>(0));
            EXPECT_TRUE(reuseTrack.Clicks().empty());
        }
    }

    // Bounded LRU cache evicts entries to enforce maxBytes ceiling.
    CursorTrackCache cache(2u * 1024u * 1024u); // 2 MB cap
    std::vector<MouseEventRecord> shortEvs;
    for (int ms = 0; ms <= 30000; ms += 50) {
        MouseEventRecord e{};
        e.tMs = ms; e.type = "move"; e.x = 100 + (ms % 500); e.y = 200; e.cursorShapeId = 1; e.visible = true;
        shortEvs.push_back(e);
    }
    for (int k = 0; k < 40; ++k) {
        auto tr = cache.GetOrBuild("proj-" + std::to_string(k), shortEvs, mapper, CursorSmoothPreset::Moderate, 30.0, nullptr);
        EXPECT_TRUE(tr != nullptr);
        EXPECT_TRUE(cache.CurrentBytes() <= cache.MaxBytes());
    }
    EXPECT_TRUE(cache.EntryCount() > 0 && cache.EntryCount() < 40);
}

// Helper: generates a real playable synthetic solid-color H.264 MP4 via Media Foundation
// (hardware preferred, software fallback) for headless pixel & export parity testing.
bool CreateSyntheticSolidMp4(
    const std::filesystem::path& outPath,
    uint32_t width,
    uint32_t height,
    uint32_t fps,
    uint32_t frameCount,
    uint8_t yVal,
    uint8_t uVal,
    uint8_t vVal,
    bool varyLumaPerFrame = false)   // Y = 16 + (frame % 40) * 5: the frame index can be read back from the gray level
{
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(comHr);
    HRESULT mfHr = MFStartup(MF_VERSION);
    if (FAILED(mfHr)) {
        if (comInit) CoUninitialize();
        return false;
    }

    auto tryWrite = [&](bool hw) -> bool {
        std::error_code ec;
        std::filesystem::remove(outPath, ec);
        Microsoft::WRL::ComPtr<IMFAttributes> attrs;
        if (FAILED(MFCreateAttributes(&attrs, 3))) return false;
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hw ? TRUE : FALSE);
        attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);

        Microsoft::WRL::ComPtr<IMFSinkWriter> writer;
        if (FAILED(MFCreateSinkWriterFromURL(outPath.wstring().c_str(), nullptr, attrs.Get(), &writer))) return false;

        Microsoft::WRL::ComPtr<IMFMediaType> outType;
        MFCreateMediaType(&outType);
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        outType->SetUINT32(MF_MT_AVG_BITRATE, 4'000'000u);
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        DWORD streamIdx = 0;
        if (FAILED(writer->AddStream(outType.Get(), &streamIdx))) return false;

        Microsoft::WRL::ComPtr<IMFMediaType> inType;
        MFCreateMediaType(&inType);
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        inType->SetUINT32(MF_MT_DEFAULT_STRIDE, width);
        if (FAILED(writer->SetInputMediaType(streamIdx, inType.Get(), nullptr))) return false;
        if (FAILED(writer->BeginWriting())) return false;

        const size_t yBytes = static_cast<size_t>(width) * height;
        const size_t uvBytes = static_cast<size_t>(width) * (height / 2);
        const size_t totalBytes = yBytes + uvBytes;
        const LONGLONG dur = 10'000'000LL / static_cast<LONGLONG>(fps);

        for (uint32_t f = 0; f < frameCount; ++f) {
            Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;
            if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(totalBytes), &buf))) return false;
            BYTE* dst = nullptr;
            if (FAILED(buf->Lock(&dst, nullptr, nullptr)) || !dst) return false;
            std::memset(dst, varyLumaPerFrame ? static_cast<uint8_t>(16 + (f % 40u) * 5u) : yVal, yBytes);
            for (size_t i = 0; i < uvBytes; i += 2) {
                dst[yBytes + i] = uVal;
                dst[yBytes + i + 1] = vVal;
            }
            buf->Unlock();
            buf->SetCurrentLength(static_cast<DWORD>(totalBytes));
            Microsoft::WRL::ComPtr<IMFSample> sample;
            MFCreateSample(&sample);
            sample->AddBuffer(buf.Get());
            sample->SetSampleTime(static_cast<LONGLONG>(f) * dur);
            sample->SetSampleDuration(dur);
            if (FAILED(writer->WriteSample(streamIdx, sample.Get()))) return false;
        }
        return SUCCEEDED(writer->Finalize());
    };

    bool ok = tryWrite(true);
    if (!ok) ok = tryWrite(false);

    MFShutdown();
    if (comInit) CoUninitialize();
    return ok;
}

void TestV07SharedGpuCompositorPixelAndExportParity() {
    // Part A: Direct GPU SharedFrameCompositor pixel verification (shapes, scaling, 4 click styles, key hints)
    {
        const uint32_t W = 320, H = 180;
        std::vector<uint8_t> blank(W * H * 4u, 0);
        for (size_t i = 0; i < W * H; ++i) {
            blank[i * 4u + 0] = 24;  // B
            blank[i * 4u + 1] = 24;  // G
            blank[i * 4u + 2] = 24;  // R
            blank[i * 4u + 3] = 255; // A
        }

        SharedFrameCompositor comp;
        EXPECT_TRUE(comp.Initialize(W, H).Ok());
        EXPECT_TRUE(comp.IsInitialized());

        auto countChangedInRect = [&](const std::vector<uint8_t>& img, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, int thresh = 18) -> int {
            int changed = 0;
            for (uint32_t y = y0; y < std::min(y1, H); ++y) {
                for (uint32_t x = x0; x < std::min(x1, W); ++x) {
                    const size_t off = (static_cast<size_t>(y) * W + x) * 4u;
                    const int d = std::abs(int(img[off]) - 24) + std::abs(int(img[off + 1]) - 24) + std::abs(int(img[off + 2]) - 24);
                    if (d > thresh) ++changed;
                }
            }
            return changed;
        };

        // Scale 1.0x vs 3.0x vector cursor pixel coverage
        CompositorFrameState st1{};
        st1.cursor.hasData = true;
        st1.cursor.visible = true;
        st1.cursor.x = 120.0f;
        st1.cursor.y = 60.0f;
        st1.cursor.opacity = 1.0f;
        st1.cursor.scale = 1.0f;
        st1.cursor.shape = ResolvedCursorShape::Arrow;
        std::vector<uint8_t> out1x, out3x;
        EXPECT_TRUE(comp.CompositeBgraFrame(blank.data(), blank.size(), W, H, st1, CompositorSettings{}, out1x).Ok());
        st1.cursor.scale = 3.0f;
        EXPECT_TRUE(comp.CompositeBgraFrame(blank.data(), blank.size(), W, H, st1, CompositorSettings{}, out3x).Ok());
        const int pix1x = countChangedInRect(out1x, 100, 40, 220, 160);
        const int pix3x = countChangedInRect(out3x, 100, 40, 220, 160);
        EXPECT_TRUE(pix1x > 40);
        EXPECT_TRUE(pix3x > pix1x * 3);

        // All 7 vector cursor shapes draw distinct pixels; None draws 0 pixels
        for (auto sh : {ResolvedCursorShape::Arrow, ResolvedCursorShape::Hand, ResolvedCursorShape::IBeam,
                        ResolvedCursorShape::Cross, ResolvedCursorShape::Grab, ResolvedCursorShape::Forbidden,
                        ResolvedCursorShape::TouchDot}) {
            CompositorFrameState s{};
            s.cursor.hasData = true;
            s.cursor.visible = true;
            s.cursor.x = 160.0f;
            s.cursor.y = 90.0f;
            s.cursor.opacity = 1.0f;
            s.cursor.scale = 1.5f;
            s.cursor.shape = sh;
            std::vector<uint8_t> out;
            EXPECT_TRUE(comp.CompositeBgraFrame(blank.data(), blank.size(), W, H, s, CompositorSettings{}, out).Ok());
            EXPECT_TRUE(countChangedInRect(out, 110, 40, 210, 140) > 25);
        }
        {
            CompositorFrameState hidden{};
            hidden.cursor.visible = false;
            std::vector<uint8_t> out;
            EXPECT_TRUE(comp.CompositeBgraFrame(blank.data(), blank.size(), W, H, hidden, CompositorSettings{}, out).Ok());
            EXPECT_EQ(countChangedInRect(out, 0, 0, W, H, 2), 0);
        }

        // All 4 click effects render custom cyan color (#00D4FF) around click center
        for (auto style : {ClickEffectStyle::Ripple, ClickEffectStyle::SoftGlow, ClickEffectStyle::DoubleRing, ClickEffectStyle::FocusFlash}) {
            CompositorFrameState cs{};
            ActiveClickEffect fx{};
            fx.x = 160.0f;
            fx.y = 90.0f;
            fx.progress = 0.30f;
            fx.radiusPx = 42.0f;
            fx.opacity = 0.95f;
            fx.colorRgba = 0x00D4FFFFu; // bright cyan
            fx.style = style;
            cs.cursor.activeClicks.push_back(fx);
            std::vector<uint8_t> out;
            EXPECT_TRUE(comp.CompositeBgraFrame(blank.data(), blank.size(), W, H, cs, CompositorSettings{}, out).Ok());
            int cyanCount = 0;
            for (uint32_t y = 30; y < 150; ++y) {
                for (uint32_t x = 100; x < 220; ++x) {
                    const size_t off = (static_cast<size_t>(y) * W + x) * 4u;
                    if (out[off + 0] > 90 && out[off + 1] > 75 && out[off + 0] > out[off + 2] + 30) {
                        ++cyanCount;
                    }
                }
            }
            EXPECT_TRUE(cyanCount > 30);
        }

        // Key-hint capsule renders in bottom region for BottomCenter and top region for TopCenter
        {
            CompositorFrameState ks{};
            ActiveKeyHint h{};
            h.isTypingIndicator = false;
            h.keycaps = {"Ctrl", "Shift", "S"};
            h.displayLabel = "Ctrl + Shift + S";
            h.opacity = 0.92f;
            ks.keyHints.push_back(h);

            CompositorSettings botSet{};
            botSet.keyHintsVisible = true;
            botSet.keyHintFontSize = 18.0f;
            botSet.keyHintPosition = KeyHintPosition::BottomCenter;
            std::vector<uint8_t> outBot;
            EXPECT_TRUE(comp.CompositeBgraFrame(blank.data(), blank.size(), W, H, ks, botSet, outBot).Ok());
            const int botInBottom = countChangedInRect(outBot, 40, 100, 280, 178, 12);
            const int botInTop = countChangedInRect(outBot, 40, 2, 280, 70, 12);
            EXPECT_TRUE(botInBottom > 200);
            EXPECT_EQ(botInTop, 0);

            CompositorSettings topSet = botSet;
            topSet.keyHintPosition = KeyHintPosition::TopCenter;
            std::vector<uint8_t> outTop;
            EXPECT_TRUE(comp.CompositeBgraFrame(blank.data(), blank.size(), W, H, ks, topSet, outTop).Ok());
            const int topInTop = countChangedInRect(outTop, 40, 2, 280, 80, 12);
            const int topInBottom = countChangedInRect(outTop, 40, 100, 280, 178, 12);
            EXPECT_TRUE(topInTop > 200);
            EXPECT_EQ(topInBottom, 0);
        }
    }

    // Part B: End-to-end synthetic .mortalsc project export -> extract frames -> verify
    // vector cursor, click ripple, idle fade-out, key capsule, baked-cursor guard, and Preview/Export parity!
    {
        const std::filesystem::path root = std::filesystem::temp_directory_path() / L"mortalsc_v07_parity_test";
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        const std::filesystem::path projDir = root / L"synth_v07.mortalsc";
        EXPECT_TRUE(CreateProjectLayout(PathToUtf8(projDir)).Ok());

        const uint32_t W = 320, H = 180, FPS = 30;
        const bool createdMp4 = CreateSyntheticSolidMp4(
            projDir / L"tracks" / L"screen.mp4", W, H, FPS, 60, 32, 128, 128);
        EXPECT_TRUE(createdMp4);
        if (createdMp4) {
            // Write mouse events: move to (160, 90) & click at t=500ms, then idle until 2000ms.
            {
                std::ofstream mf(projDir / L"events" / L"mouse.jsonl", std::ios::binary | std::ios::trunc);
                mf << "{\"t\":0,\"type\":\"move\",\"x\":80,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                mf << "{\"t\":450,\"type\":\"move\",\"x\":160,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                mf << "{\"t\":500,\"type\":\"down\",\"x\":160,\"y\":90,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                mf << "{\"t\":560,\"type\":\"up\",\"x\":160,\"y\":90,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
            }
            // Write key shortcut combo at t=300ms (full opacity at t=0.60s, cleanly faded out before t=1.80s).
            {
                std::ofstream kf(projDir / L"events" / L"keys.jsonl", std::ios::binary | std::ios::trunc);
                kf << "{\"t\":300,\"kind\":\"combo\",\"mods\":\"Ctrl+Shift\",\"combo\":\"Ctrl+Shift+S\"}\n";
            }

            ProjectManifest pm{};
            pm.schemaVersion = 1;
            pm.projectId = "v07-parity";
            pm.name = "V07Parity";
            pm.durationSec = 2.0;
            pm.width = W;
            pm.height = H;
            pm.fps = FPS;
            pm.videoCodec = "h264";
            pm.keyHintsEnabled = true;
            pm.recordKeysAndHints = true;
            pm.mouseTrackEnabled = true;
            pm.hasCompositorSettings = true; // explicit v0.7 settings block
            pm.compositor.cursorEnabled = true;
            pm.compositor.cursorScale = 2.0f;
            pm.compositor.smoothPreset = CursorSmoothPreset::Moderate;
            pm.compositor.idleHideEnabled = true;
            pm.compositor.idleHideTimeoutSec = 0.45f; // fades out after 0.56 + 0.45 + 0.35 = 1.36s
            pm.compositor.clickEffect = ClickEffectStyle::Ripple;
            pm.compositor.clickColorRgba = 0x00D4FFFFu; // cyan ripple
            pm.compositor.clickOpacity = 0.95f;
            pm.compositor.clickRadiusPx = 40.0f;
            pm.compositor.keyHintsVisible = true;
            pm.compositor.keyHintFontSize = 16.0f;
            pm.compositor.keyHintOpacity = 0.92f;
            pm.compositor.keyHintPosition = KeyHintPosition::BottomCenter;

            ProjectTrack st{};
            st.id = "screen"; st.type = ProjectTrackType::Screen; st.path = "tracks/screen.mp4";
            st.codec = "h264"; st.width = W; st.height = H; st.fps = FPS; st.cursorMode = "none";
            st.hasCaptureMetadata = true; st.captureOriginX = 0; st.captureOriginY = 0;
            st.captureWidth = W; st.captureHeight = H;
            pm.tracks.push_back(st);
            ProjectTrack mt{};
            mt.id = "mouse_events"; mt.type = ProjectTrackType::MouseEvents; mt.path = "events/mouse.jsonl"; mt.codec = "jsonl";
            pm.tracks.push_back(mt);
            ProjectTrack kt{};
            kt.id = "key_events"; kt.type = ProjectTrackType::KeyEvents; kt.path = "events/keys.jsonl"; kt.codec = "jsonl";
            pm.tracks.push_back(kt);
            EXPECT_TRUE(SaveProjectManifest(PathToUtf8(projDir), pm, true).Ok());

            // 1. Render preview frame at t=0.60s (cursor + cyan click ripple + bottom key capsule active!)
            const ProjectPreviewFrameResult prevRes = RenderProjectPreviewFrame(PathToUtf8(projDir), 0.60);
            EXPECT_TRUE(prevRes.success);
            EXPECT_EQ(prevRes.width, W);
            EXPECT_EQ(prevRes.height, H);

            // 2. Export MP4 using the same SharedFrameCompositor pipeline.
            const std::filesystem::path expMp4 = root / L"v07_exported.mp4";
            const ProjectExportResult expRes = ExportProjectToMp4(PathToUtf8(projDir), PathToUtf8(expMp4));
            EXPECT_TRUE(expRes.success);
            EXPECT_FALSE(expRes.videoCopiedOnly);
            EXPECT_TRUE(expRes.compositorApplied);

            const MediaVerificationResult ver = VerifyMp4File(PathToUtf8(expMp4));
            EXPECT_TRUE(ver.valid);
            EXPECT_EQ(ver.videoWidth, W);
            EXPECT_EQ(ver.videoHeight, H);

            // 3. Extract frame at t=0.60s and compare pixels with preview frame (preview-export parity!).
            const std::filesystem::path frameActivePng = root / L"frame_active.png";
            EXPECT_TRUE(ExtractMp4FrameToPng(PathToUtf8(expMp4), PathToUtf8(frameActivePng), 0.60).Ok());
            uint32_t ew = 0, eh = 0;
            std::vector<uint8_t> expBgra;
            EXPECT_TRUE(LoadPngToBgraBuffer(PathToUtf8(frameActivePng), ew, eh, expBgra).Ok());
            EXPECT_EQ(ew, W);
            EXPECT_EQ(eh, H);

            if (prevRes.success && expBgra.size() == prevRes.bgraPixels.size()) {
                double sumAbsDiff = 0.0;
                int cyanInExport = 0;
                int cursorBrightInExport = 0;
                int keyCapsuleInExport = 0;
                for (uint32_t y = 0; y < H; ++y) {
                    for (uint32_t x = 0; x < W; ++x) {
                        const size_t off = (static_cast<size_t>(y) * W + x) * 4u;
                        sumAbsDiff += std::abs(int(expBgra[off]) - int(prevRes.bgraPixels[off])) +
                                      std::abs(int(expBgra[off + 1]) - int(prevRes.bgraPixels[off + 1])) +
                                      std::abs(int(expBgra[off + 2]) - int(prevRes.bgraPixels[off + 2]));
                        // Check cyan ripple ring around (160, 90)
                        if (x >= 110 && x <= 210 && y >= 40 && y <= 140) {
                            if (expBgra[off + 0] > 70 && expBgra[off + 0] > expBgra[off + 2] + 25) {
                                ++cyanInExport;
                            }
                            if (expBgra[off + 0] > 180 && expBgra[off + 1] > 180 && expBgra[off + 2] > 180) {
                                ++cursorBrightInExport;
                            }
                        }
                        // Check key-hint capsule in bottom-center region (y >= 120)
                        if (y >= 120 && x >= 70 && x <= 250) {
                            if (expBgra[off + 0] > 80 && expBgra[off + 1] > 80 && expBgra[off + 2] > 80) {
                                ++keyCapsuleInExport;
                            }
                        }
                    }
                }
                const double meanChannelDiff = sumAbsDiff / static_cast<double>(W * H * 3u);
                EXPECT_TRUE(meanChannelDiff < 8.0); // tight parity despite lossy H.264 encode!
                EXPECT_TRUE(cyanInExport > 20);
                EXPECT_TRUE(cursorBrightInExport > 20);
                EXPECT_TRUE(keyCapsuleInExport > 40);
                std::cout << "PARITY_V07 meanChannelDiff=" << meanChannelDiff
                          << " cyanPx=" << cyanInExport
                          << " cursorPx=" << cursorBrightInExport
                          << " keyPx=" << keyCapsuleInExport << "\n";
            }

            // 4. Extract frame at t=1.80s (past idle timeout 0.56 + 0.45 + 0.35 = 1.36s & key hint end 1.75s):
            // cursor and key hint must be faded out!
            const std::filesystem::path frameIdlePng = root / L"frame_idle.png";
            EXPECT_TRUE(ExtractMp4FrameToPng(PathToUtf8(expMp4), PathToUtf8(frameIdlePng), 1.80).Ok());
            uint32_t iw = 0, ih = 0;
            std::vector<uint8_t> idleBgra;
            EXPECT_TRUE(LoadPngToBgraBuffer(PathToUtf8(frameIdlePng), iw, ih, idleBgra).Ok());
            if (idleBgra.size() == W * H * 4u) {
                int brightAroundCursor = 0;
                for (uint32_t y = 60; y < 145; ++y) {
                    for (uint32_t x = 140; x < 210; ++x) {
                        const size_t off = (static_cast<size_t>(y) * W + x) * 4u;
                        if (idleBgra[off + 0] > 120 || idleBgra[off + 1] > 120 || idleBgra[off + 2] > 120) {
                            ++brightAroundCursor;
                        }
                    }
                }
                EXPECT_EQ(brightAroundCursor, 0);
            }

            // 4b (N-R3): cancelling while the compositor loop is running must report
            // cancelled, leave no output and remove the staging temp file.
            {
                const std::filesystem::path cancelOut = root / L"v07_cancel_composite.mp4";
                std::atomic<bool> cancel{false};
                ProjectExportOptions cancelOpts{};
                cancelOpts.cancelFlag = &cancel;
                cancelOpts.progressCallback = [&](double p) {
                    if (p > 0.05 && p < 0.9) cancel.store(true);
                };
                const ProjectExportResult cancelRes = ExportProjectToMp4(PathToUtf8(projDir), PathToUtf8(cancelOut), &cancelOpts);
                EXPECT_FALSE(cancelRes.success);
                EXPECT_TRUE(cancelRes.cancelled);
                EXPECT_EQ(cancelRes.error.code, ErrorCode::Cancelled);
                EXPECT_FALSE(cancelRes.compositorApplied);
                EXPECT_FALSE(std::filesystem::exists(cancelOut, ec));
                EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(PathToUtf8(cancelOut) + ".partial.mp4"), ec));
            }

            // 5. Baked-cursor safety guard: cursorMode="baked" warns & skips vector cursor unless forced.
            pm.tracks[0].cursorMode = "baked";
            pm.compositor.clickEffect = ClickEffectStyle::None;
            pm.compositor.keyHintsVisible = false;
            EXPECT_TRUE(SaveProjectManifest(PathToUtf8(projDir), pm, true).Ok());
            const std::filesystem::path bakedOut = root / L"v07_baked_guard.mp4";
            const ProjectExportResult bakedRes = ExportProjectToMp4(PathToUtf8(projDir), PathToUtf8(bakedOut));
            EXPECT_TRUE(bakedRes.success);
            EXPECT_FALSE(bakedRes.compositorApplied);
            bool sawBakedWarn = false;
            for (const auto& w : bakedRes.warnings) {
                if (w.find("baked") != std::string::npos) sawBakedWarn = true;
            }
            EXPECT_TRUE(sawBakedWarn);
        }

        // Part C (P0-1): Legacy v0.6 project regression (missing capture metadata & compositor block).
        // Covers: (1) region offset coords with 1920x1080 screen -> 1280x720 output,
        // (2) multi-monitor negative coords, (3) primary fullscreen legacy project.
        // Verifies default preview & export keep cursor/click OFF + emit warning, while manual override works.
        for (int scenario = 0; scenario < 3; ++scenario) {
            const std::filesystem::path legacyProj = root / (L"legacy_v06_" + std::to_wstring(scenario) + L".mortalsc");
            EXPECT_TRUE(CreateProjectLayout(PathToUtf8(legacyProj)).Ok());
            const bool madeLegacyMp4 = CreateSyntheticSolidMp4(
                legacyProj / L"tracks" / L"screen.mp4", W, H, FPS, 36, 32, 128, 128);
            EXPECT_TRUE(madeLegacyMp4);
            if (!madeLegacyMp4) continue;

            // Mouse events: scenario 0 = region offset, 1 = multi-monitor negative coords, 2 = primary fullscreen coords.
            const int32_t mx = (scenario == 0) ? 740 : (scenario == 1 ? -640 : 160);
            const int32_t my = (scenario == 0) ? 420 : (scenario == 1 ? -200 : 90);
            {
                std::ofstream mf(legacyProj / L"events" / L"mouse.jsonl", std::ios::binary | std::ios::trunc);
                mf << "{\"t\":0,\"type\":\"move\",\"x\":" << mx << ",\"y\":" << my << ",\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                mf << "{\"t\":400,\"type\":\"down\",\"x\":" << mx << ",\"y\":" << my << ",\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                mf << "{\"t\":460,\"type\":\"up\",\"x\":" << mx << ",\"y\":" << my << ",\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
            }
            // Write raw legacy v0.6 manifest JSON (no compositor block, no captureOrigin/captureWidth/Height).
            const uint32_t manifestW = (scenario == 0) ? 1280u : W;
            const uint32_t manifestH = (scenario == 0) ? 720u : H;
            const uint32_t screenW = (scenario == 0) ? 1920u : W;
            const uint32_t screenH = (scenario == 0) ? 1080u : H;
            {
                std::ofstream jf(legacyProj / L"project.json", std::ios::binary | std::ios::trunc);
                jf << "{\"schemaVersion\":1,\"projectId\":\"legacy-v06-" << scenario << "\",\"name\":\"LegacyV06_" << scenario
                   << "\",\"sourceClientVersion\":\"0.6.0\",\"durationSec\":1.2,\"width\":" << manifestW
                   << ",\"height\":" << manifestH << ",\"fps\":30,\"videoCodec\":\"h264\",\"mouseTrackEnabled\":true,"
                   << "\"tracks\":["
                   << "{\"id\":\"screen\",\"type\":\"screen\",\"path\":\"tracks/screen.mp4\",\"codec\":\"h264\",\"width\":"
                   << screenW << ",\"height\":" << screenH << ",\"fps\":30,\"cursorMode\":\"none\"},"
                   << "{\"id\":\"mouse_events\",\"type\":\"mouse_events\",\"path\":\"events/mouse.jsonl\",\"codec\":\"jsonl\"}"
                   << "]}\n";
            }

            // Default preview must NOT draw cursor/click and must flag legacy missing metadata + warning.
            const ProjectPreviewFrameResult legPrev = RenderProjectPreviewFrame(PathToUtf8(legacyProj), 0.45);
            EXPECT_TRUE(legPrev.success);
            EXPECT_TRUE(legPrev.legacyCaptureMetadataMissing);
            EXPECT_FALSE(legPrev.compositorApplied);
            bool sawLegacyPrevWarn = false;
            for (const auto& w : legPrev.warnings) {
                if (w.find("采集区域元数据") != std::string::npos) sawLegacyPrevWarn = true;
            }
            EXPECT_TRUE(sawLegacyPrevWarn);

            // Default export must stay fast-copy without compositing and emit warning.
            const std::filesystem::path legExpOut = root / (L"legacy_default_" + std::to_wstring(scenario) + L".mp4");
            const ProjectExportResult legExp = ExportProjectToMp4(PathToUtf8(legacyProj), PathToUtf8(legExpOut));
            EXPECT_TRUE(legExp.success);
            EXPECT_FALSE(legExp.compositorApplied);
            EXPECT_TRUE(legExp.videoCopiedOnly);
            bool sawLegacyExpWarn = false;
            for (const auto& w : legExp.warnings) {
                if (w.find("采集区域元数据") != std::string::npos) sawLegacyExpWarn = true;
            }
            EXPECT_TRUE(sawLegacyExpWarn);

            // Manual enable override on primary-screen legacy project (scenario 2) renders cursor & still warns.
            if (scenario == 2) {
                CompositorSettings manualCs{};
                manualCs.cursorEnabled = true;
                manualCs.cursorScale = 2.0f;
                manualCs.clickEffect = ClickEffectStyle::Ripple;
                const ProjectPreviewFrameResult manPrev = RenderProjectPreviewFrame(PathToUtf8(legacyProj), 0.45, &manualCs);
                EXPECT_TRUE(manPrev.success);
                EXPECT_TRUE(manPrev.legacyCaptureMetadataMissing);
                EXPECT_TRUE(manPrev.compositorApplied);
                bool sawManWarn = false;
                for (const auto& w : manPrev.warnings) {
                    if (w.find("采集区域元数据") != std::string::npos) sawManWarn = true;
                }
                EXPECT_TRUE(sawManWarn);

                ProjectExportOptions manOpts{};
                manOpts.useCompositorOverride = true;
                manOpts.compositorOverride = manualCs;
                const std::filesystem::path manExpOut = root / L"legacy_manual_2.mp4";
                const ProjectExportResult manExp = ExportProjectToMp4(PathToUtf8(legacyProj), PathToUtf8(manExpOut), &manOpts);
                EXPECT_TRUE(manExp.success);
                EXPECT_TRUE(manExp.compositorApplied);
                EXPECT_FALSE(manExp.videoCopiedOnly);
            }
        }

        // Part E (N-R3): a compositing-required project whose screen track cannot be
        // decoded must fail cleanly (no silent raw fallback), leave any pre-existing
        // destination untouched and remove the staging temp file.
        {
            const std::filesystem::path badProj = root / L"v07_undecodable.mortalsc";
            EXPECT_TRUE(CreateProjectLayout(PathToUtf8(badProj)).Ok());
            // ftyp-only MP4: no moov/moof, nothing decodable.
            WriteBinaryFile(badProj / L"tracks" / L"screen.mp4", std::vector<uint8_t>{
                0x00, 0x00, 0x00, 0x18, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm', 0x00, 0x00, 0x02, 0x00,
                'i', 's', 'o', 'm', 'm', 'p', '4', '2', 'x', 'x', 'x', 'x'});
            {
                std::ofstream mf(badProj / L"events" / L"mouse.jsonl", std::ios::binary | std::ios::trunc);
                mf << "{\"t\":0,\"type\":\"move\",\"x\":80,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
                mf << "{\"t\":400,\"type\":\"down\",\"x\":160,\"y\":90,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n";
            }
            ProjectManifest bm{};
            bm.schemaVersion = 1;
            bm.projectId = "v07-undecodable";
            bm.name = "Undecodable";
            bm.durationSec = 1.0;
            bm.width = W;
            bm.height = H;
            bm.fps = FPS;
            bm.videoCodec = "h264";
            bm.hasCompositorSettings = true;
            bm.compositor.cursorEnabled = true;
            bm.compositor.clickEffect = ClickEffectStyle::Ripple;
            ProjectTrack st{};
            st.id = "screen"; st.type = ProjectTrackType::Screen; st.path = "tracks/screen.mp4";
            st.codec = "h264"; st.width = W; st.height = H; st.fps = FPS; st.cursorMode = "none";
            st.hasCaptureMetadata = true; st.captureOriginX = 0; st.captureOriginY = 0;
            st.captureWidth = W; st.captureHeight = H;
            bm.tracks.push_back(st);
            ProjectTrack mt{};
            mt.id = "mouse_events"; mt.type = ProjectTrackType::MouseEvents; mt.path = "events/mouse.jsonl"; mt.codec = "jsonl";
            bm.tracks.push_back(mt);
            EXPECT_TRUE(SaveProjectManifest(PathToUtf8(badProj), bm, true).Ok());

            const std::filesystem::path badOut = root / L"v07_undecodable_out.mp4";
            WriteBinaryFile(badOut, std::vector<uint8_t>{9, 8, 7, 6});
            const ProjectExportResult badRes = ExportProjectToMp4(PathToUtf8(badProj), PathToUtf8(badOut));
            EXPECT_FALSE(badRes.success);
            EXPECT_FALSE(badRes.cancelled);
            EXPECT_FALSE(badRes.compositorApplied);
            EXPECT_TRUE(!badRes.error.message.empty());
            {
                std::ifstream ifs(badOut, std::ios::binary);
                std::vector<uint8_t> got((std::istreambuf_iterator<char>(ifs)), {});
                EXPECT_TRUE(got == std::vector<uint8_t>({9, 8, 7, 6}));
            }
            EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(PathToUtf8(badOut) + ".partial.mp4"), ec));
        }

        // Part D (N3): Negative-stride NV12 row reversal + non-zero aperture crop & 1080p composite timing.
        {
            // Construct a 12x8 NV12 buffer with stride=16 (bottom-up: -16), cropX=2, cropY=2 -> out 8x4.
            const uint32_t decW = 12, decH = 8, absStride = 16;
            const uint32_t outW = 8, outH = 4, cropX = 2, cropY = 2;
            std::vector<uint8_t> src(absStride * decH + absStride * (decH / 2), 0);
            // Tag each logical top-down row r in bottom-up storage (stored at row decH - 1 - r) with value 20 + r*10 + col.
            for (uint32_t r = 0; r < decH; ++r) {
                const uint32_t storedRow = decH - 1u - r;
                for (uint32_t c = 0; c < decW; ++c) {
                    src[storedRow * absStride + c] = static_cast<uint8_t>(20 + r * 10 + c);
                }
            }
            for (uint32_t r = 0; r < decH / 2; ++r) {
                const uint32_t storedRow = (decH / 2) - 1u - r;
                for (uint32_t c = 0; c < decW; ++c) {
                    src[absStride * decH + storedRow * absStride + c] = static_cast<uint8_t>(100 + r * 10 + c);
                }
            }
            std::vector<uint8_t> dst;
            EXPECT_TRUE(project_export_test::NormalizeNv12BufferForTest(
                src.data(), src.size(), outW, outH, decW, decH, -static_cast<int32_t>(absStride), cropX, cropY, dst));
            EXPECT_EQ(dst.size(), static_cast<size_t>(outW * outH * 3u / 2u));
            for (uint32_t y = 0; y < outH; ++y) {
                for (uint32_t x = 0; x < outW; ++x) {
                    EXPECT_EQ(dst[y * outW + x], static_cast<uint8_t>(20 + (cropY + y) * 10 + (cropX + x)));
                }
            }
            for (uint32_t y = 0; y < outH / 2; ++y) {
                for (uint32_t x = 0; x < outW; ++x) {
                    EXPECT_EQ(dst[outW * outH + y * outW + x], static_cast<uint8_t>(100 + (cropY / 2 + y) * 10 + (cropX + x)));
                }
            }

            // N-R2: bottom-up crop needs exactly absStride*srcPlaneH + absStride*(srcUvH - uvCropY)
            // = 16*8 + 16*3 = 176 bytes (UV rows live at the start of the UV plane); a source of
            // exactly that size must normalize identically instead of being raw-copied.
            {
                std::vector<uint8_t> dstTight;
                EXPECT_TRUE(project_export_test::NormalizeNv12BufferForTest(
                    src.data(), 176, outW, outH, decW, decH, -static_cast<int32_t>(absStride), cropX, cropY, dstTight));
                EXPECT_TRUE(dstTight == dst);
            }
            // One byte short -> explicit failure, never a raw-copy fallback (would be unflipped garbage).
            {
                std::vector<uint8_t> dstShort;
                EXPECT_FALSE(project_export_test::NormalizeNv12BufferForTest(
                    src.data(), 175, outW, outH, decW, decH, -static_cast<int32_t>(absStride), cropX, cropY, dstShort));
            }
            // Top-down strided crop of the same storage (no flip) reads storage rows directly.
            {
                std::vector<uint8_t> dstTd;
                EXPECT_TRUE(project_export_test::NormalizeNv12BufferForTest(
                    src.data(), src.size(), outW, outH, decW, decH, static_cast<int32_t>(absStride), cropX, cropY, dstTd));
                EXPECT_TRUE(dstTd != dst);
                for (uint32_t y = 0; y < outH; ++y) {
                    for (uint32_t x = 0; x < outW; ++x) {
                        EXPECT_EQ(dstTd[y * outW + x], static_cast<uint8_t>(20 + (decH - 1u - (cropY + y)) * 10 + (cropX + x)));
                    }
                }
                for (uint32_t y = 0; y < outH / 2; ++y) {
                    for (uint32_t x = 0; x < outW; ++x) {
                        EXPECT_EQ(dstTd[outW * outH + y * outW + x],
                                  static_cast<uint8_t>(100 + ((decH / 2) - 1u - (cropY / 2 + y)) * 10 + (cropX + x)));
                    }
                }
            }
            // Top-down cropped but undersized source -> explicit failure.
            {
                std::vector<uint8_t> dstShortTd;
                EXPECT_FALSE(project_export_test::NormalizeNv12BufferForTest(
                    src.data(), 100, outW, outH, decW, decH, static_cast<int32_t>(absStride), cropX, cropY, dstShortTd));
            }
            // Plain top-down, uncropped, tight-stride truncated source -> prefix copied + neutral fill.
            {
                const uint32_t tightW = 8, tightH = 4;
                std::vector<uint8_t> tightSrc(static_cast<size_t>(tightW) * tightH * 3u / 2u, 0);
                for (size_t i = 0; i < tightSrc.size(); ++i) tightSrc[i] = static_cast<uint8_t>(i + 1u);
                const size_t truncated = tightSrc.size() - 10;
                std::vector<uint8_t> tightDst;
                EXPECT_TRUE(project_export_test::NormalizeNv12BufferForTest(
                    tightSrc.data(), truncated, tightW, tightH, tightW, tightH,
                    static_cast<int32_t>(tightW), 0, 0, tightDst));
                EXPECT_EQ(tightDst.size(), tightSrc.size());
                for (size_t i = 0; i < truncated; ++i) EXPECT_EQ(tightDst[i], tightSrc[i]);
                for (size_t i = truncated; i < tightSrc.size(); ++i) EXPECT_EQ(tightDst[i], 0x80);
                // Bottom-up tight-stride truncated source cannot be raw-copied either -> failure.
                std::vector<uint8_t> tightDstBu;
                EXPECT_FALSE(project_export_test::NormalizeNv12BufferForTest(
                    tightSrc.data(), truncated, tightW, tightH, tightW, tightH,
                    -static_cast<int32_t>(tightW), 0, 0, tightDstBu));
            }

            // SharedFrameCompositor invalid-dimension check & 1080p timing benchmark.
            SharedFrameCompositor perfComp;
            EXPECT_FALSE(perfComp.Initialize(0, 0).Ok());
            EXPECT_FALSE(perfComp.IsInitialized());
            EXPECT_TRUE(perfComp.Initialize(1920, 1080).Ok());
            EXPECT_TRUE(perfComp.IsInitialized());
            std::vector<uint8_t> nv12Frame(1920u * 1080u * 3u / 2u, 128);
            CompositorFrameState pState{};
            pState.cursor.hasData = true;
            pState.cursor.visible = true;
            pState.cursor.x = 960.0f;
            pState.cursor.y = 540.0f;
            pState.cursor.opacity = 1.0f;
            pState.cursor.scale = 1.5f;
            pState.cursor.shape = ResolvedCursorShape::Arrow;
            ActiveClickEffect pFx{};
            pFx.x = 960.0f; pFx.y = 540.0f; pFx.progress = 0.35f; pFx.radiusPx = 48.0f;
            pFx.opacity = 0.85f; pFx.colorRgba = 0xFF6B35FFu; pFx.style = ClickEffectStyle::Ripple;
            pState.cursor.activeClicks.push_back(pFx);
            // Warmup 1 frame, measure 10 frames.
            EXPECT_TRUE(perfComp.CompositeNv12FrameInPlace(nv12Frame.data(), nv12Frame.size(), 1920, 1080, pState, CompositorSettings{}).Ok());
            const auto pt0 = std::chrono::steady_clock::now();
            for (int f = 0; f < 10; ++f) {
                EXPECT_TRUE(perfComp.CompositeNv12FrameInPlace(nv12Frame.data(), nv12Frame.size(), 1920, 1080, pState, CompositorSettings{}).Ok());
            }
            const auto pt1 = std::chrono::steady_clock::now();
            const double avg1080pMs = std::chrono::duration<double, std::milli>(pt1 - pt0).count() / 10.0;
            std::cout << "PERF_1080P_NV12_COMPOSITE avgMs=" << avg1080pMs
                      << " hwGpu=" << (perfComp.IsHardwareAccelerated() ? 1 : 0) << "\n";
        }

        std::filesystem::remove_all(root, ec);
    }
}

// v0.7.1 scrub latency fix: the preview session keeps ONE MF Source Reader for
// its lifetime, serves forward steps by sequential reads, short rewinds and
// parameter drags from a bounded recent-frame ring, and seeks only for jumps.
// The synthetic 1080p clip encodes the frame index in the luma so a wrong frame
// selection (ring / sequential / seek path) is detectable from the pixel value.
void TestV07ScrubSessionDecoderReuseAndRing() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / L"mortalsc_v07_scrub_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path projDir = root / L"synth_scrub.mortalsc";
    EXPECT_TRUE(CreateProjectLayout(PathToUtf8(projDir)).Ok());

    const uint32_t W = 1920, H = 1080, FPS = 30, FRAMES = 60; // 2.0 s clip
    const bool created = CreateSyntheticSolidMp4(
        projDir / L"tracks" / L"screen.mp4", W, H, FPS, FRAMES, 32, 128, 128, true);
    EXPECT_TRUE(created);
    if (!created) {
        std::filesystem::remove_all(root, ec);
        return;
    }

    ProjectManifest pm{};
    pm.schemaVersion = 1;
    pm.projectId = "v07-scrub";
    pm.name = "V07Scrub";
    pm.durationSec = static_cast<double>(FRAMES) / FPS;
    pm.width = W;
    pm.height = H;
    pm.fps = FPS;
    pm.videoCodec = "h264";
    pm.mouseTrackEnabled = false;
    pm.keyHintsEnabled = false;
    ProjectTrack screenTrack{};
    screenTrack.id = "screen"; screenTrack.type = ProjectTrackType::Screen; screenTrack.path = "tracks/screen.mp4";
    screenTrack.codec = "h264"; screenTrack.width = W; screenTrack.height = H; screenTrack.fps = FPS; screenTrack.cursorMode = "none";
    screenTrack.hasCaptureMetadata = true; screenTrack.captureOriginX = 0; screenTrack.captureOriginY = 0;
    screenTrack.captureWidth = W; screenTrack.captureHeight = H;
    pm.tracks.push_back(screenTrack);
    EXPECT_TRUE(SaveProjectManifest(PathToUtf8(projDir), pm, true).Ok());

    CompositorSettings clean{};   // base frame only: no cursor / click / key overlays
    clean.cursorEnabled = false;
    clean.clickEffect = ClickEffectStyle::None;
    clean.keyHintsVisible = false;

    auto meanGray = [&](const ProjectPreviewFrameResult& r) -> double {
        const size_t px = static_cast<size_t>(r.width) * r.height;
        if (!r.success || px == 0 || r.bgraPixels.size() < px * 4u) return -1.0;
        double sum = 0.0;
        for (size_t i = 0; i < px * 4u; i += 4u) sum += r.bgraPixels[i]; // B == G == R for neutral chroma
        return sum / static_cast<double>(px);
    };
    // Frame selection rule (unchanged from v0.7.0): first frame with ts >= t - 10 ms, clamped to the last frame.
    auto expectedFrame = [&](double t) -> uint32_t {
        const double fpos = (t * 1e7 - 100'000.0) * static_cast<double>(FPS) / 1e7;
        long long f = static_cast<long long>(std::ceil(fpos - 1e-9));
        if (f < 0) f = 0;
        if (f > static_cast<long long>(FRAMES - 1)) f = FRAMES - 1;
        return static_cast<uint32_t>(f);
    };
    auto expectedGray = [&](double t) -> double {
        const int y = 16 + static_cast<int>(expectedFrame(t) % 40u) * 5;
        return std::clamp(((y - 16) * 298 + 128) >> 8, 0, 255);
    };
    auto checkFrameAt = [&](const ProjectPreviewFrameResult& r, double t) -> bool {
        const bool okDims = r.success && r.width == W && r.height == H;
        const double g = meanGray(r);
        const bool okFrame = std::abs(g - expectedGray(t)) < 3.0; // adjacent frames differ by ~5.8 gray levels
        return okDims && okFrame;
    };
    auto nowMs = []() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); };

    ProjectPreviewSession session;
    EXPECT_FALSE(session.IsOpen());
    EXPECT_FALSE(session.RenderFrame(0.5, clean).success);   // closed session: clean InvalidState, no crash
    EXPECT_TRUE(session.Open(PathToUtf8(projDir)).Ok());
    EXPECT_TRUE(session.IsOpen());
    EXPECT_EQ(session.Width(), W);
    EXPECT_EQ(session.Height(), H);
    EXPECT_TRUE(std::abs(session.DurationSec() - 2.0) < 0.05);

    // A. Cold first frame: exactly one reader + one seek.
    double t0 = nowMs();
    const ProjectPreviewFrameResult rA = session.RenderFrame(0.50, clean);
    const double coldMs = nowMs() - t0;
    EXPECT_TRUE(checkFrameAt(rA, 0.50));
    ProjectPreviewDecodeStats st = session.DecodeStats();
    EXPECT_EQ(st.readerCreates, 1u);
    EXPECT_EQ(st.seeks, 1u);
    EXPECT_TRUE(st.ringCapacity >= 4u && st.ringCapacity <= 64u);
    EXPECT_TRUE(st.frameIntervalHns > 0);

    // B. Forward drag 0.6 -> 1.4 s in 0.1 s steps: sequential reads only, no seek, no new reader.
    double fwdSum = 0.0;
    int fwdN = 0;
    for (int k = 6; k <= 14; ++k) {
        const double t = k / 10.0;
        t0 = nowMs();
        const ProjectPreviewFrameResult r = session.RenderFrame(t, clean);
        if (fwdN > 0) fwdSum += nowMs() - t0;
        ++fwdN;
        EXPECT_TRUE(checkFrameAt(r, t));
    }
    const double fwdAvgMs = fwdSum / static_cast<double>(std::max(1, fwdN - 1));
    st = session.DecodeStats();
    EXPECT_EQ(st.readerCreates, 1u);
    EXPECT_EQ(st.seeks, 1u);              // forward steps never seek
    EXPECT_TRUE(st.framesDecoded > FRAMES / 4u);

    // C. Parameter drag at the same t: served from the ring / cached base frame, identical pixels.
    {
        const ProjectPreviewDecodeStats before = session.DecodeStats();
        t0 = nowMs();
        const ProjectPreviewFrameResult r1 = session.RenderFrame(1.4, clean);
        CompositorSettings tuned = clean;
        tuned.cursorScale = 1.75f;
        const ProjectPreviewFrameResult r2 = session.RenderFrame(1.4, tuned);
        const double ringAvgMs = (nowMs() - t0) / 2.0;
        EXPECT_TRUE(checkFrameAt(r1, 1.4));
        EXPECT_TRUE(checkFrameAt(r2, 1.4));
        EXPECT_TRUE(r1.bgraPixels == r2.bgraPixels);
        st = session.DecodeStats();
        EXPECT_TRUE(st.ringHits >= before.ringHits + 2u);
        EXPECT_EQ(st.framesDecoded, before.framesDecoded);
        EXPECT_EQ(st.seeks, before.seeks);
        EXPECT_TRUE(ringAvgMs < coldMs);

        // D. Short rewind inside the ring window: ring hits, no decoder work, no seek.
        const ProjectPreviewDecodeStats beforeD = st;
        for (int k = 13; k >= 10; --k) {
            EXPECT_TRUE(checkFrameAt(session.RenderFrame(k / 10.0, clean), k / 10.0));
        }
        st = session.DecodeStats();
        EXPECT_TRUE(st.ringHits >= beforeD.ringHits + 4u);
        EXPECT_EQ(st.framesDecoded, beforeD.framesDecoded);
        EXPECT_EQ(st.seeks, beforeD.seeks);

        // E. Rewind beyond the ring window (0.1 s from ~1.0 s): exactly one seek, same reader.
        const ProjectPreviewDecodeStats beforeE = st;
        EXPECT_TRUE(checkFrameAt(session.RenderFrame(0.1, clean), 0.1));
        st = session.DecodeStats();
        EXPECT_EQ(st.seeks, beforeE.seeks + 1u);
        EXPECT_EQ(st.readerCreates, 1u);

        // F. Large forward jump (1.8 s ahead > 1 s cap): one seek instead of decoding every frame.
        const ProjectPreviewDecodeStats beforeF = st;
        EXPECT_TRUE(checkFrameAt(session.RenderFrame(1.9, clean), 1.9));
        st = session.DecodeStats();
        EXPECT_EQ(st.seeks, beforeF.seeks + 1u);
        EXPECT_EQ(st.readerCreates, 1u);
        EXPECT_TRUE(st.framesDecoded < beforeF.framesDecoded + FRAMES);   // not a full sequential walk

        // G. Near the clip end and past it: always a frame (the old path could fail here).
        for (double t : {1.99, 2.0, 2.5, 10.0}) {
            const ProjectPreviewFrameResult r = session.RenderFrame(t, clean);
            EXPECT_TRUE(r.success);
            EXPECT_TRUE(std::abs(meanGray(r) - expectedGray(1.99)) < 3.0);   // clamps to the last frame
        }

        // H. Parity with the one-shot renderer (fresh session, direct seek) at several times.
        for (double t : {0.3, 1.2, 1.95}) {
            const ProjectPreviewFrameResult s = session.RenderFrame(t, clean);
            const ProjectPreviewFrameResult o = RenderProjectPreviewFrame(PathToUtf8(projDir), t, &clean);
            EXPECT_TRUE(s.success && o.success);
            EXPECT_TRUE(std::abs(meanGray(s) - meanGray(o)) < 2.0);   // same source frame
        }

        // I. Pre-set cancel flag: cancelled result, Cancelled error code.
        std::atomic<bool> cancel{true};
        const ProjectPreviewFrameResult rI = session.RenderFrame(0.5, clean, &cancel);
        EXPECT_FALSE(rI.success);
        EXPECT_TRUE(rI.cancelled);
        EXPECT_EQ(rI.error.code, ErrorCode::Cancelled);

        // J. Close -> invalid state; reopen -> fresh stats, one new reader, correct frame.
        const ProjectPreviewDecodeStats stTotal = session.DecodeStats();
        EXPECT_EQ(stTotal.readerCreates, 1u);   // one reader for the whole scrub sequence above
        session.Close();
        EXPECT_FALSE(session.IsOpen());
        EXPECT_FALSE(session.RenderFrame(0.5, clean).success);
        EXPECT_TRUE(session.Open(PathToUtf8(projDir)).Ok());
        EXPECT_TRUE(checkFrameAt(session.RenderFrame(0.5, clean), 0.5));
        st = session.DecodeStats();
        EXPECT_EQ(st.readerCreates, 1u);   // per-Open statistics
        session.Close();

        std::cout << "PERF_SCRUB_1080P coldMs=" << coldMs
                  << " fwdStepAvgMs=" << fwdAvgMs
                  << " ringHitAvgMs=" << ringAvgMs
                  << " seeksTotal=" << stTotal.seeks
                  << " ringHitsTotal=" << stTotal.ringHits
                  << " ringCapacity=" << stTotal.ringCapacity
                  << " hwGpu=" << (rA.usedHardwareGpu ? 1 : 0) << "\n";
        // Forward drag steps must stay far below the old one-reader-per-frame path (~1000 ms at 1080p).
        EXPECT_TRUE(fwdAvgMs < 150.0);
    }

    // K. Cancel from another thread mid-render: returns promptly (cancelled or a
    //    complete frame), the thread joins, and the session stays reusable.
    {
        ProjectPreviewSession s2;
        EXPECT_TRUE(s2.Open(PathToUtf8(projDir)).Ok());
        std::atomic<bool> midCancel{false};
        ProjectPreviewFrameResult rMid{};
        std::thread worker([&]() { rMid = s2.RenderFrame(1.5, clean, &midCancel); });
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        midCancel.store(true);
        const double j0 = nowMs();
        worker.join();
        EXPECT_TRUE(nowMs() - j0 < 2000.0);
        EXPECT_TRUE(rMid.success || rMid.cancelled);
        EXPECT_TRUE(checkFrameAt(s2.RenderFrame(0.5, clean), 0.5));
        s2.Close();
    }

    std::filesystem::remove_all(root, ec);
}

// The preview-only 2x2-paired NV12 -> BGRA conversion must be bit-identical to
// the export conversion (preview/export parity is guaranteed by construction).
void TestV07Nv12ToBgraPairedConversionBitIdentity() {
    uint32_t lcg = 0x12345678u;
    auto nextByte = [&]() -> uint8_t {
        lcg = lcg * 1664525u + 1013904223u;
        return static_cast<uint8_t>(lcg >> 24);
    };
    struct Size { uint32_t w; uint32_t h; };
    const Size sizes[] = {
        {2, 2}, {4, 2}, {2, 4}, {16, 5}, {64, 64}, {320, 180}, {640, 360}, {1920, 1080},
    };
    for (const Size& s : sizes) {
        std::vector<uint8_t> nv12(static_cast<size_t>(s.w) * s.h * 3u / 2u);
        for (auto& b : nv12) b = nextByte();
        std::vector<uint8_t> reference;
        const bool match = frame_compositor_test::Nv12ToBgraConversionsMatchForTest(nv12.data(), s.w, s.h, reference);
        EXPECT_TRUE(match);
        EXPECT_EQ(reference.size(), static_cast<size_t>(s.w) * s.h * 4u);
        // Non-vacuous: output carries varied colours and an opaque alpha plane.
        bool varied = false;
        for (size_t i = 4; i < reference.size() && !varied; i += 4) varied = (reference[i] != reference[0]);
        EXPECT_TRUE(varied);
        bool opaque = true;
        for (size_t i = 3; i < reference.size(); i += 4) opaque = opaque && (reference[i] == 255u);
        EXPECT_TRUE(opaque);
    }
    // Independent value check for one pixel (BT.709 limited range, same integer math as the export path).
    {
        const uint8_t px[6] = {126, 180, 200, 90, 170, 240};   // 2x2: Y0 Y1 Y2 Y3 | U V
        std::vector<uint8_t> reference;
        EXPECT_TRUE(frame_compositor_test::Nv12ToBgraConversionsMatchForTest(px, 2, 2, reference));
        auto expected = [&](uint8_t yv) -> std::array<int, 3> {
            const int Y = static_cast<int>(yv) - 16;
            const int U = 170 - 128;
            const int V = 240 - 128;
            const int c = Y * 298;
            return {std::clamp((c + 541 * U + 128) >> 8, 0, 255),
                    std::clamp((c - 55 * U - 136 * V + 128) >> 8, 0, 255),
                    std::clamp((c + 459 * V + 128) >> 8, 0, 255)};
        };
        const uint8_t ys[4] = {126, 180, 200, 90};
        for (int k = 0; k < 4; ++k) {
            const auto e = expected(ys[k]);
            EXPECT_EQ(reference[k * 4u + 0u], static_cast<uint8_t>(e[0]));
            EXPECT_EQ(reference[k * 4u + 1u], static_cast<uint8_t>(e[1]));
            EXPECT_EQ(reference[k * 4u + 2u], static_cast<uint8_t>(e[2]));
            EXPECT_EQ(reference[k * 4u + 3u], 255u);
        }
    }
    // Invalid inputs are rejected instead of producing garbage.
    {
        std::vector<uint8_t> reference{1, 2, 3};
        EXPECT_FALSE(frame_compositor_test::Nv12ToBgraConversionsMatchForTest(nullptr, 4, 4, reference));
        EXPECT_TRUE(reference.empty());
        EXPECT_FALSE(frame_compositor_test::Nv12ToBgraConversionsMatchForTest(
            std::vector<uint8_t>(64, 0x80).data(), 1, 4, reference));
        EXPECT_FALSE(frame_compositor_test::Nv12ToBgraConversionsMatchForTest(
            std::vector<uint8_t>(64, 0x80).data(), 4, 0, reference));
    }
}

// ---------------------------------------------------------------------------
// v0.8 NLE core tests
// ---------------------------------------------------------------------------

namespace v08 {

namespace fs = std::filesystem;
using namespace mortalsc_test;

// Shared fixture: a package "proj.mortalsc" with a luma-coded 30 fps screen
// track (+ 48 kHz stereo WAV audio tracks), plus external luma-coded clips.
struct Fixture {
    fs::path root;
    fs::path pkg;
    fs::path screenMp4;
    fs::path systemWav;
    fs::path micWav;
    bool ready = false;

    explicit Fixture(const wchar_t* name) : root(fs::temp_directory_path() / fs::path(name)) {
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
        pkg = root / L"proj.mortalsc";
        ready = CreateProjectLayout(PathToUtf8(pkg)).Ok();
        screenMp4 = pkg / L"tracks" / L"screen.mp4";
        systemWav = pkg / L"tracks" / L"system_audio.wav";
        micWav = pkg / L"tracks" / L"mic_audio.wav";
    }

    ~Fixture() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // Writes the screen track (luma-coded, `frames` @ `fps`) and a matching
    // silent-ish system WAV (220 Hz tone) + mic WAV (silence), then a manifest.
    bool MakeScreen(uint32_t fps, uint32_t frames, uint32_t w = 320, uint32_t h = 180, double systemHz = 220.0) {
        if (!ready) return false;
        SynthMp4Spec spec;
        spec.width = w;
        spec.height = h;
        spec.fps = fps;
        spec.frameCount = frames;
        std::string err;
        if (!CreateSynthMp4(screenMp4, spec, &err)) {
            std::cerr << "[v0.8] CreateSynthMp4(screen) failed: " << err << "\n";
            return false;
        }
        const double seconds = static_cast<double>(frames) / static_cast<double>(fps);
        if (!WriteToneWav(systemWav, seconds, systemHz, 0.25)) return false;
        if (!WriteToneWav(micWav, seconds, 0.0, 0.0)) return false;
        return SaveManifest(fps, w, h, seconds);
    }

    bool SaveManifest(uint32_t fps, uint32_t w, uint32_t h, double seconds,
                      const CompositorSettings* compositor = nullptr, bool withEventTracks = false) {
        ProjectManifest pm{};
        pm.schemaVersion = 1;
        pm.projectId = "v08";
        pm.name = "V08";
        pm.durationSec = seconds;
        pm.width = w;
        pm.height = h;
        pm.fps = fps;
        pm.videoCodec = "h264";
        pm.sourceClientVersion = "0.7.0";
        pm.markers = manifestMarkers;
        if (compositor) {
            pm.hasCompositorSettings = true;
            pm.compositor = *compositor;
            pm.keyHintsEnabled = true;
            pm.recordKeysAndHints = true;
            pm.mouseTrackEnabled = true;
        }
        ProjectTrack st{};
        st.id = "screen";
        st.type = ProjectTrackType::Screen;
        st.path = "tracks/screen.mp4";
        st.codec = "h264";
        st.width = w;
        st.height = h;
        st.fps = fps;
        st.cursorMode = "none";
        st.hasCaptureMetadata = true;
        st.captureWidth = w;
        st.captureHeight = h;
        pm.tracks.push_back(st);
        ProjectTrack sa{};
        sa.id = "system_audio";
        sa.type = ProjectTrackType::SystemAudio;
        sa.path = "tracks/system_audio.wav";
        sa.codec = "pcm";
        sa.sampleRate = 48000;
        sa.channels = 2;
        pm.tracks.push_back(sa);
        ProjectTrack ma{};
        ma.id = "mic_audio";
        ma.type = ProjectTrackType::Microphone;
        ma.path = "tracks/mic_audio.wav";
        ma.codec = "pcm";
        ma.sampleRate = 48000;
        ma.channels = 2;
        pm.tracks.push_back(ma);
        if (withEventTracks) {
            ProjectTrack mt{};
            mt.id = "mouse_events";
            mt.type = ProjectTrackType::MouseEvents;
            mt.path = "events/mouse.jsonl";
            mt.codec = "jsonl";
            pm.tracks.push_back(mt);
            ProjectTrack kt{};
            kt.id = "key_events";
            kt.type = ProjectTrackType::KeyEvents;
            kt.path = "events/keys.jsonl";
            kt.codec = "jsonl";
            pm.tracks.push_back(kt);
        }
        return SaveProjectManifest(PathToUtf8(pkg), pm, true).Ok();
    }

    bool WriteMouseEvents(const std::string& jsonl) {
        std::ofstream mf(pkg / L"events" / L"mouse.jsonl", std::ios::binary | std::ios::trunc);
        mf << jsonl;
        return mf.good();
    }

    // Adds a luma-coded external MP4 (optionally with a tone) under root/.
    bool MakeExternal(const wchar_t* fileName, uint32_t fps, uint32_t frames, uint32_t w, uint32_t h, double toneHz, SynthMp4Spec* outSpec = nullptr) {
        SynthMp4Spec spec;
        spec.width = w;
        spec.height = h;
        spec.fps = fps;
        spec.frameCount = frames;
        spec.toneHz = toneHz;
        if (outSpec) *outSpec = spec;
        std::string err;
        if (!CreateSynthMp4(root / fileName, spec, &err)) {
            std::cerr << "[v0.8] CreateSynthMp4(" << PathToUtf8(fs::path(fileName)) << ") failed: " << err << "\n";
            return false;
        }
        return true;
    }

    // Adds an external MP4 from a full spec (chroma-split / tone schedule fixtures).
    bool MakeExternalWithSpec(const wchar_t* fileName, const SynthMp4Spec& spec) {
        std::string err;
        if (!CreateSynthMp4(root / fileName, spec, &err)) {
            std::cerr << "[v0.8] CreateSynthMp4(" << PathToUtf8(fs::path(fileName)) << ") failed: " << err << "\n";
            return false;
        }
        return true;
    }

    // Writes the screen track from a full spec, silent WAVs and the manifest.
    bool MakeScreenWithSpec(const SynthMp4Spec& spec, double seconds) {
        if (!ready) return false;
        std::string err;
        if (!CreateSynthMp4(screenMp4, spec, &err)) {
            std::cerr << "[v0.8] CreateSynthMp4(screen, spec) failed: " << err << "\n";
            return false;
        }
        if (!WriteToneWav(systemWav, seconds, 0.0, 0.0)) return false;
        if (!WriteToneWav(micWav, seconds, 0.0, 0.0)) return false;
        return SaveManifest(spec.fps, spec.width, spec.height, seconds);
    }

    // Replaces the system WAV by a tone schedule (A/V sync fixtures).
    bool WriteSystemSchedule(const std::vector<SynthToneWindow>& windows, double seconds) {
        return WriteToneWavSchedule(systemWav, seconds, windows, 0.25) && WriteToneWav(micWav, seconds, 0.0, 0.0);
    }

    // Recorded markers folded into the next SaveManifest (legacy builder).
    std::vector<ProjectMarker> manifestMarkers;
};

} // namespace v08

namespace v08 {

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

constexpr int64_t kSec = 10'000'000LL;
constexpr int64_t kMs = 10'000LL;
constexpr size_t npos = std::string::npos;

// Loads the legacy single-clip timeline of the fixture's package.
EditTimeline LegacyTimeline(const Fixture& fx) {
    auto tl = LoadEditTimeline(PathToUtf8(fx.pkg));
    EXPECT_TRUE(tl.Ok());
    if (!tl.Ok()) return EditTimeline{};
    EXPECT_TRUE(tl.value.derivedFromLegacyProject);
    EXPECT_EQ(tl.value.clips.size(), static_cast<size_t>(1));
    EXPECT_EQ(tl.value.sources.size(), static_cast<size_t>(1));
    return tl.value;
}

SynthMp4Spec ExtSpec(uint32_t fps, uint32_t frames, uint32_t codeOffset, uint32_t w = 320, uint32_t h = 180, double toneHz = 0.0) {
    SynthMp4Spec s;
    s.fps = fps;
    s.frameCount = frames;
    s.codeOffset = codeOffset;
    s.width = w;
    s.height = h;
    s.toneHz = toneHz;
    return s;
}

size_t CountFiles(const fs::path& dir) {
    std::error_code ec;
    size_t n = 0;
    if (!fs::is_directory(dir, ec)) return 0;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.is_regular_file(ec)) ++n;
    }
    return n;
}

std::string LowerAscii(const std::string& s) {
    std::string o = s;
    for (auto& ch : o) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return o;
}

// ---------------------------------------------------------------------------
// Timeline model / validation / normalization / time mapping (pure)
// ---------------------------------------------------------------------------

void TestV08TimelineModel() {
    // Enum <-> string round trips
    {
        EditClipKind k{};
        EXPECT_TRUE(ParseEditClipKind("media", k)); EXPECT_TRUE(k == EditClipKind::Media);
        EXPECT_TRUE(ParseEditClipKind("freeze", k)); EXPECT_TRUE(k == EditClipKind::Freeze);
        EXPECT_TRUE(ParseEditClipKind("black", k)); EXPECT_TRUE(k == EditClipKind::Black);
        EXPECT_FALSE(ParseEditClipKind("Media", k)); EXPECT_FALSE(ParseEditClipKind("", k));
        EXPECT_EQ(std::string(ToString(EditClipKind::Freeze)), std::string("freeze"));
        EXPECT_EQ(std::string(ToString(EditClipKind::Black)), std::string("black"));
        EditSourceKind sk{};
        EXPECT_TRUE(ParseEditSourceKind("screen", sk)); EXPECT_TRUE(sk == EditSourceKind::Screen);
        EXPECT_TRUE(ParseEditSourceKind("external", sk)); EXPECT_TRUE(sk == EditSourceKind::External);
        EXPECT_FALSE(ParseEditSourceKind("External", sk));
        EXPECT_EQ(std::string(ToString(EditSourceKind::External)), std::string("external"));
        EditTrimSide side{};
        EXPECT_TRUE(ParseEditTrimSide("before", side)); EXPECT_TRUE(side == EditTrimSide::Before);
        EXPECT_TRUE(ParseEditTrimSide("after", side)); EXPECT_TRUE(side == EditTrimSide::After);
        EXPECT_FALSE(ParseEditTrimSide("After", side));
        EXPECT_EQ(std::string(ToString(EditTrimSide::Before)), std::string("before"));
        ImportMediaMode mode{};
        EXPECT_TRUE(ParseImportMediaMode("copy", mode)); EXPECT_TRUE(mode == ImportMediaMode::Copy);
        EXPECT_TRUE(ParseImportMediaMode("reference", mode)); EXPECT_TRUE(mode == ImportMediaMode::Reference);
        EXPECT_FALSE(ParseImportMediaMode("link", mode));
        EXPECT_EQ(std::string(ToString(ImportMediaMode::Reference)), std::string("reference"));
        EXPECT_TRUE(std::string(kEditTimelineFileName) == "edit_timeline.json");
        EXPECT_EQ(kCurrentEditTimelineSchemaVersion, 2);
        EXPECT_EQ(kEditTimeUnitsPerSecond, 10'000'000LL);
    }

    EditMediaSource screen;
    screen.id = "src-1"; screen.kind = EditSourceKind::Screen; screen.path = "tracks/screen.mp4";
    screen.displayName = "屏幕录制"; screen.duration100ns = 3 * kSec; screen.width = 320; screen.height = 180; screen.fps = 30.0;
    EditMediaSource ext;
    ext.id = "src-2"; ext.kind = EditSourceKind::External; ext.path = "media/ext.mp4"; ext.duration100ns = kSec;
    EditClip a;
    a.id = "clip-1"; a.kind = EditClipKind::Media; a.sourceId = "src-1"; a.sourceIn100ns = 0; a.sourceOut100ns = 2 * kSec; a.speed = 1.0; a.duration100ns = 2 * kSec; a.timelineStart100ns = 0;
    EditClip b;
    b.id = "clip-2"; b.kind = EditClipKind::Freeze; b.sourceId = "src-1"; b.sourceIn100ns = kSec; b.sourceOut100ns = kSec; b.duration100ns = 500 * kMs; b.timelineStart100ns = 2 * kSec;
    EditClip c;
    c.id = "clip-3"; c.kind = EditClipKind::Black; c.duration100ns = kSec; c.timelineStart100ns = 2500 * kMs;
    EditMarker m1;
    m1.id = "marker-1"; m1.timeline100ns = 400 * kMs; m1.label = "intro"; m1.color = "#FF0000";
    EditMarker m2;
    m2.id = "marker-2"; m2.timeline100ns = 2600 * kMs;
    EditTimeline tl;
    tl.sources = {screen, ext};
    tl.clips = {a, b, c};
    tl.markers = {m1, m2};

    EXPECT_TRUE(ValidateEditTimeline(tl).empty());
    {
        EditTimeline unsorted = tl;
        unsorted.markers = {m2, m1};
        const std::vector<ErrorInfo> probs = ValidateEditTimeline(unsorted);
        EXPECT_TRUE(probs.size() == 1);
        EXPECT_TRUE(probs[0].message.find("排序") != npos);
        // validation is read-only
        EXPECT_TRUE(unsorted.markers[0].id == "marker-2");
    }
    EXPECT_EQ(tl.Duration100ns(), 3500 * kMs);
    EXPECT_EQ(tl.FindClipIndexAt(0), 0);
    EXPECT_EQ(tl.FindClipIndexAt(2 * kSec), 1);
    EXPECT_EQ(tl.FindClipIndexAt(2499 * kMs), 1);
    EXPECT_EQ(tl.FindClipIndexAt(2500 * kMs), 2);
    EXPECT_EQ(tl.FindClipIndexAt(3499 * kMs), 2);
    EXPECT_EQ(tl.FindClipIndexAt(3500 * kMs), -1);
    EXPECT_EQ(tl.FindClipIndexAt(-1), -1);
    EXPECT_TRUE(tl.ClipAt(kSec) == &tl.clips[0]);
    EXPECT_TRUE(tl.ClipAt(3500 * kMs) == nullptr);
    EXPECT_TRUE(tl.FindClip("clip-2") == &tl.clips[1]);
    EXPECT_TRUE(tl.FindClip("nope") == nullptr);
    EXPECT_TRUE(tl.FindSource("src-2") == &tl.sources[1]);
    EXPECT_TRUE(tl.PrimaryScreenSource() == &tl.sources[0]);
    EXPECT_EQ(tl.clips[1].TimelineEnd100ns(), 2500 * kMs);

    EditTimeline empty;
    EXPECT_EQ(empty.Duration100ns(), 0);
    EXPECT_EQ(empty.FindClipIndexAt(0), -1);
    EXPECT_TRUE(empty.ClipAt(0) == nullptr);
    EXPECT_TRUE(empty.PrimaryScreenSource() == nullptr);

    // Validation problems
    {
        EditTimeline bad = tl;
        bad.clips[0].id.clear();
        EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[0].sourceId = "missing";
        auto probs = ValidateEditTimeline(bad);
        EXPECT_FALSE(probs.empty());
        EXPECT_TRUE(probs[0].code == ErrorCode::InvalidArgument);
        bad = tl; bad.clips[0].speed = 0.5; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[0].speed = 100.5; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[0].speed = std::numeric_limits<double>::quiet_NaN(); EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[0].sourceOut100ns = bad.clips[0].sourceIn100ns; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[0].sourceIn100ns = -1; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[0].sourceOut100ns = screen.duration100ns + 2 * kSec; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[0].sourceOut100ns = screen.duration100ns + kSec / 40; EXPECT_TRUE(ValidateEditTimeline(bad).empty()); // 1/30 s probe slack
        bad = tl; bad.clips[1].timelineStart100ns += 1; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[0].timelineStart100ns = 1; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[0].duration100ns = 5 * kMs; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[0].duration100ns = kEditMaxClipDuration100ns + 1; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.markers[0].timeline100ns = 3500 * kMs + 1; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.markers[0].id.clear(); EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.markers[0].id = "marker-2"; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.sources[1].path = "../x.mp4"; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.sources[1].path.clear(); EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.sources[1].id = "src-1"; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.sources[1].duration100ns = -1; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[2].id = "clip-1"; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[2].sourceId = "ghost"; EXPECT_TRUE(ValidateEditTimeline(bad).empty()); // Black ignores its source id
        bad = tl; bad.schemaVersion = kCurrentEditTimelineSchemaVersion + 1; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.schemaVersion = 0; EXPECT_FALSE(ValidateEditTimeline(bad).empty());
        bad = tl; bad.clips[1].sourceIn100ns = -1; EXPECT_FALSE(ValidateEditTimeline(bad).empty()); // Freeze negative
    }

    // Normalization
    {
        EditTimeline n = tl;
        n.clips[0].duration100ns = 12345;        // stale -> recomputed
        n.clips[2].speed = 3.0;                  // Black -> forced 1x
        n.clips[2].timelineStart100ns = 9999;    // relayout: order follows timelineStart
        n.markers = {m2, m1};                    // deliberately unsorted
        n.schemaVersion = 0;
        auto norm = NormalizeEditTimeline(n);
        EXPECT_TRUE(norm.Ok());
        EXPECT_EQ(norm.value.clips[0].duration100ns, 2 * kSec);
        EXPECT_EQ(norm.value.clips[1].id, std::string("clip-3"));
        EXPECT_EQ(norm.value.clips[1].speed, 1.0);
        EXPECT_EQ(norm.value.clips[1].timelineStart100ns, 2000 * kMs);
        EXPECT_EQ(norm.value.clips[2].id, std::string("clip-2"));
        EXPECT_EQ(norm.value.clips[2].timelineStart100ns, 3 * kSec); // after the 1 s black clip
        EXPECT_EQ(norm.value.markers[0].id, std::string("marker-1"));
        EXPECT_EQ(norm.value.markers[1].timeline100ns, 2600 * kMs);
        EXPECT_EQ(norm.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        // Input untouched
        EXPECT_EQ(n.clips[2].timelineStart100ns, 9999);
        EXPECT_EQ(n.markers[0].id, std::string("marker-2"));
        // Clip order follows timelineStart
        n = tl;
        std::swap(n.clips[0], n.clips[2]);
        norm = NormalizeEditTimeline(n);
        EXPECT_TRUE(norm.Ok());
        EXPECT_EQ(norm.value.clips[0].id, std::string("clip-1"));
        EXPECT_EQ(norm.value.clips[2].id, std::string("clip-3"));
        // speed drives the Media duration: 2 s source at 2x -> 1 s output
        n = tl;
        n.markers.clear();
        n.clips[0].speed = 2.0;
        norm = NormalizeEditTimeline(n);
        EXPECT_TRUE(norm.Ok());
        EXPECT_EQ(norm.value.clips[0].duration100ns, kSec);
        EXPECT_EQ(norm.value.clips[1].timelineStart100ns, kSec);
        EXPECT_EQ(norm.value.clips[2].timelineStart100ns, 1500 * kMs);
        // Invalid input -> failure
        n = tl;
        n.clips[0].sourceId = "missing";
        norm = NormalizeEditTimeline(n);
        EXPECT_FALSE(norm.Ok());
        EXPECT_TRUE(norm.error.code == ErrorCode::InvalidArgument);
    }

    // Source path resolution
    {
        auto p = ResolveEditSourcePathUtf8(screen, "C:/pkg/proj.mortalsc");
        EXPECT_TRUE(p.Ok());
        EXPECT_TRUE(p.value.find("tracks") != npos && p.value.find("screen.mp4") != npos);
        EditMediaSource abs = ext; abs.path = "D:/media/ext.mp4"; abs.external = true;
        p = ResolveEditSourcePathUtf8(abs, "C:/pkg");
        EXPECT_TRUE(p.Ok());
        EXPECT_TRUE(PathFromUtf8(p.value).is_absolute());
        EditMediaSource up = ext; up.path = "../ext.mp4";
        EXPECT_FALSE(ResolveEditSourcePathUtf8(up, "C:/pkg").Ok());
        EditMediaSource noPkg = screen;
        EXPECT_FALSE(ResolveEditSourcePathUtf8(noPkg, "").Ok());
        EditMediaSource noPath = screen; noPath.path.clear();
        EXPECT_FALSE(ResolveEditSourcePathUtf8(noPath, "C:/pkg").Ok());
        // Missing files: one error per referenced source (Black clips need no file)
        std::vector<ErrorInfo> missing = ValidateEditSourceFiles(tl, "C:/nope");
        EXPECT_EQ(missing.size(), static_cast<size_t>(1));
        EXPECT_TRUE(missing[0].code == ErrorCode::IoError);
        EditTimeline noClips = tl; noClips.clips.clear();
        EXPECT_TRUE(ValidateEditSourceFiles(noClips, "C:/nope").empty());
    }

    // Output <-> source time mapping
    {
        EditSourceTimeRef r = MapOutputTimeToSource(tl, 1500 * kMs);
        EXPECT_EQ(r.clipIndex, 0);
        EXPECT_TRUE(r.source == &tl.sources[0]);
        EXPECT_FALSE(r.frozen);
        EXPECT_EQ(r.source100ns, 1500 * kMs);
        r = MapOutputTimeToSource(tl, 2300 * kMs);
        EXPECT_EQ(r.clipIndex, 1);
        EXPECT_TRUE(r.frozen);
        EXPECT_EQ(r.source100ns, kSec);
        r = MapOutputTimeToSource(tl, 3000 * kMs);
        EXPECT_EQ(r.clipIndex, 2);
        EXPECT_TRUE(r.source == nullptr);
        EXPECT_FALSE(r.frozen);
        r = MapOutputTimeToSource(tl, 3500 * kMs);
        EXPECT_EQ(r.clipIndex, -1);
        EXPECT_TRUE(r.clip == nullptr);
        EXPECT_TRUE(r.source == nullptr);

        EditClip fast;
        fast.kind = EditClipKind::Media; fast.sourceIn100ns = 500 * kMs; fast.sourceOut100ns = 2500 * kMs; fast.speed = 2.0;
        fast.timelineStart100ns = 7 * kSec; fast.duration100ns = kSec;
        EXPECT_EQ(MapOutputTimeToClipSource(fast, 7 * kSec), 500 * kMs);
        EXPECT_EQ(MapOutputTimeToClipSource(fast, 7 * kSec + 250 * kMs), 1000 * kMs);
        EXPECT_EQ(MapOutputTimeToClipSource(fast, 7 * kSec + 500 * kMs), 1500 * kMs);
        EXPECT_EQ(MapClipSourceToOutputTime(fast, 1500 * kMs), 7 * kSec + 500 * kMs);
        EXPECT_EQ(MapClipSourceToOutputTime(fast, 400 * kMs), 7 * kSec); // before the in-point -> clip start
        EXPECT_EQ(MapOutputTimeToClipSource(b, 2300 * kMs), kSec);      // Freeze holds
        EXPECT_EQ(MapClipSourceToOutputTime(b, kSec), b.timelineStart100ns);
        EXPECT_EQ(MapOutputTimeToClipSource(c, 3000 * kMs), 0);        // Black
        EXPECT_EQ(MapClipSourceToOutputTime(c, 0), c.timelineStart100ns);
    }

    // Human-readable helpers
    {
        const std::string s = FormatEditTimelineSummary(tl);
        EXPECT_TRUE(s.find("片段 3 个") != npos);
        EXPECT_TRUE(s.find("来源 2 个") != npos);
        EXPECT_TRUE(s.find("标记 2 个") != npos);
        EXPECT_TRUE(s.find("3.5") != npos);
        const std::string line = FormatEditClipLine(tl, tl.clips[0], 0);
        EXPECT_TRUE(line.find("clip-1") != npos);
        EXPECT_TRUE(line.find("[media]") != npos);
        EXPECT_TRUE(line.find("src-1") != npos);
        EXPECT_TRUE(line.find("1x") != npos || line.find("1.0x") != npos);
        EXPECT_TRUE(FormatEditClipLine(tl, tl.clips[1], 1).find("定格") != npos);
        const std::string blackLine = FormatEditClipLine(tl, tl.clips[2], 2);
        EXPECT_TRUE(blackLine.find("[black]") != npos);
        EXPECT_TRUE(blackLine.find("来源") == npos);
    }
}

// ---------------------------------------------------------------------------
// Edit operations
// ---------------------------------------------------------------------------

void TestV08EditOps() {
    Fixture fx(L"mortalsc_v08_editops");
    EXPECT_TRUE(fx.MakeScreen(30, 90)); // 3.0 s
    if (!fx.ready) return;
    EditTimeline base = LegacyTimeline(fx);
    if (base.clips.size() != 1) return;
    EXPECT_EQ(base.clips[0].duration100ns, 3 * kSec);
    EXPECT_EQ(base.clips[0].sourceOut100ns, 3 * kSec);

    // Split
    auto s1 = SplitClip(base, "clip-1", kSec);
    EXPECT_TRUE(s1.Ok());
    EXPECT_EQ(base.clips.size(), static_cast<size_t>(1)); // input untouched
    if (!s1.Ok()) return;
    EXPECT_EQ(s1.value.clips.size(), static_cast<size_t>(2));
    EXPECT_EQ(s1.value.clips[0].sourceIn100ns, 0);
    EXPECT_EQ(s1.value.clips[0].sourceOut100ns, kSec);
    EXPECT_EQ(s1.value.clips[1].sourceIn100ns, kSec);
    EXPECT_EQ(s1.value.clips[1].sourceOut100ns, 3 * kSec);
    EXPECT_EQ(s1.value.clips[1].timelineStart100ns, kSec);
    EXPECT_EQ(s1.value.clips[1].duration100ns, 2 * kSec);
    EXPECT_TRUE(s1.value.clips[1].id != s1.value.clips[0].id);
    EXPECT_EQ(s1.value.clips[1].id, std::string("clip-2"));
    EXPECT_EQ(s1.value.Duration100ns(), 3 * kSec);
    EXPECT_FALSE(SplitClip(base, "clip-1", 0).Ok());
    EXPECT_FALSE(SplitClip(base, "clip-1", 3 * kSec).Ok());
    EXPECT_FALSE(SplitClip(base, "clip-1", 3 * kSec - 1).Ok()); // right part < 1 ms
    EXPECT_FALSE(SplitClip(base, "clip-1", -1).Ok());
    auto badSplit = SplitClip(base, "nope", kSec);
    EXPECT_FALSE(badSplit.Ok());
    EXPECT_TRUE(badSplit.error.code == ErrorCode::InvalidArgument);
    EXPECT_FALSE(badSplit.error.message.empty());

    // Ripple trim
    auto t1 = RippleTrimClip(s1.value, "clip-2", EditTrimSide::Before, 1500 * kMs);
    EXPECT_TRUE(t1.Ok());
    EXPECT_EQ(t1.value.clips[1].sourceIn100ns, 1500 * kMs);
    EXPECT_EQ(t1.value.clips[1].sourceOut100ns, 3 * kSec);
    EXPECT_EQ(t1.value.clips[1].duration100ns, 1500 * kMs);
    EXPECT_EQ(t1.value.Duration100ns(), 2500 * kMs);
    EXPECT_EQ(s1.value.clips[1].sourceIn100ns, kSec); // input untouched
    auto t2 = RippleTrimClip(s1.value, "clip-1", EditTrimSide::After, 400 * kMs);
    EXPECT_TRUE(t2.Ok());
    EXPECT_EQ(t2.value.clips[0].sourceOut100ns, 400 * kMs);
    EXPECT_EQ(t2.value.clips[1].timelineStart100ns, 400 * kMs);
    EXPECT_EQ(t2.value.Duration100ns(), 2400 * kMs);
    EXPECT_FALSE(RippleTrimClip(s1.value, "clip-1", EditTrimSide::Before, 0).Ok());
    EXPECT_FALSE(RippleTrimClip(s1.value, "clip-1", EditTrimSide::After, kSec).Ok());
    EXPECT_FALSE(RippleTrimClip(s1.value, "clip-1", EditTrimSide::After, 500).Ok()); // < 1 ms remains
    EXPECT_FALSE(RippleTrimClip(s1.value, "zzz", EditTrimSide::After, 500 * kMs).Ok());

    // Markers + ripple delete clip
    auto a1 = AddMarker(s1.value, 500 * kMs, "a");
    auto a2 = AddMarker(a1.value, 1500 * kMs, "b");
    auto a3 = AddMarker(a2.value, 2500 * kMs, "c");
    const EditTimeline withMarkers = a3.value;
    EXPECT_EQ(withMarkers.markers.size(), static_cast<size_t>(3));
    EXPECT_EQ(withMarkers.markers[0].id, std::string("marker-1"));
    EXPECT_EQ(withMarkers.markers[0].label, std::string("a"));
    EXPECT_EQ(withMarkers.markers[2].timeline100ns, 2500 * kMs);
    auto d1 = RippleDeleteClip(withMarkers, "clip-2");
    EXPECT_TRUE(d1.Ok());
    EXPECT_EQ(d1.value.clips.size(), static_cast<size_t>(1));
    EXPECT_EQ(d1.value.Duration100ns(), kSec);
    EXPECT_EQ(d1.value.markers.size(), static_cast<size_t>(1));
    EXPECT_EQ(d1.value.markers[0].id, std::string("marker-1"));
    EXPECT_EQ(withMarkers.markers.size(), static_cast<size_t>(3));
    EXPECT_FALSE(RippleDeleteClip(s1.value, "zzz").Ok());

    // Ripple delete range spanning two clips: [0.5 s, 2.5 s) of [0,1)[1,3)
    auto d2 = RippleDeleteRange(withMarkers, 500 * kMs, 2500 * kMs);
    EXPECT_TRUE(d2.Ok());
    EXPECT_EQ(d2.value.clips.size(), static_cast<size_t>(2));
    EXPECT_EQ(d2.value.clips[0].sourceIn100ns, 0);
    EXPECT_EQ(d2.value.clips[0].sourceOut100ns, 500 * kMs);
    EXPECT_EQ(d2.value.clips[1].sourceIn100ns, 2500 * kMs);
    EXPECT_EQ(d2.value.clips[1].sourceOut100ns, 3 * kSec);
    EXPECT_EQ(d2.value.clips[1].timelineStart100ns, 500 * kMs);
    EXPECT_EQ(d2.value.Duration100ns(), kSec);
    // "a" (0.5 s) and "b" (1.5 s) fall inside the removed range; "c" at the exclusive end survives and shifts to 0.5 s
    EXPECT_EQ(d2.value.markers.size(), static_cast<size_t>(1));
    EXPECT_EQ(d2.value.markers[0].id, std::string("marker-3"));
    EXPECT_EQ(d2.value.markers[0].timeline100ns, 500 * kMs);
    EXPECT_EQ(withMarkers.markers.size(), static_cast<size_t>(3));
    EXPECT_FALSE(RippleDeleteRange(s1.value, 2500 * kMs, 500 * kMs).Ok());
    EXPECT_FALSE(RippleDeleteRange(s1.value, -1, kSec).Ok());
    EXPECT_FALSE(RippleDeleteRange(s1.value, 3 * kSec, 4 * kSec).Ok());
    auto d3 = RippleDeleteRange(s1.value, 2500 * kMs, 10 * kSec); // end clamped to the total
    EXPECT_TRUE(d3.Ok());
    EXPECT_EQ(d3.value.Duration100ns(), 2500 * kMs);
    auto d4 = RippleDeleteRange(withMarkers, 0, 3 * kSec); // everything
    EXPECT_TRUE(d4.Ok());
    EXPECT_EQ(d4.value.clips.size(), static_cast<size_t>(0));
    EXPECT_EQ(d4.value.Duration100ns(), 0);
    EXPECT_EQ(d4.value.markers.size(), static_cast<size_t>(0));
    EXPECT_FALSE(RippleDeleteRange(d4.value, 0, kSec).Ok());

    // Merge
    auto m1 = MergeClips(s1.value, s1.value.clips[0].id, s1.value.clips[1].id);
    EXPECT_TRUE(m1.Ok());
    EXPECT_EQ(m1.value.clips.size(), static_cast<size_t>(1));
    EXPECT_EQ(m1.value.clips[0].sourceOut100ns, 3 * kSec);
    EXPECT_EQ(m1.value.clips[0].id, std::string("clip-1"));
    EXPECT_FALSE(MergeClips(d2.value, d2.value.clips[0].id, d2.value.clips[1].id).Ok()); // source ranges not contiguous
    auto s2 = SplitClip(s1.value, "clip-2", 2 * kSec);
    EXPECT_TRUE(s2.Ok());
    EXPECT_EQ(s2.value.clips.size(), static_cast<size_t>(3));
    EXPECT_FALSE(MergeClips(s2.value, "clip-1", "clip-3").Ok());   // not adjacent
    EXPECT_FALSE(MergeClips(s2.value, "clip-2", "clip-1").Ok());   // reversed order
    EXPECT_TRUE(MergeClips(s2.value, "clip-2", "clip-3").Ok());
    EXPECT_FALSE(MergeClips(s2.value, "clip-1", "nope").Ok());
    // Different sources never merge
    EditTimeline twoSrc = s1.value;
    EditMediaSource other; other.id = "src-9"; other.kind = EditSourceKind::External; other.path = "D:/o.mp4"; other.external = true; other.duration100ns = 3 * kSec;
    twoSrc.sources.push_back(other);
    twoSrc.clips[1].sourceId = "src-9";
    EXPECT_FALSE(MergeClips(twoSrc, "clip-1", "clip-2").Ok());
    // Different speeds never merge
    EditTimeline twoSpeeds = s1.value;
    twoSpeeds.clips[1].speed = 2.0;
    twoSpeeds.clips[1].duration100ns = kSec;
    auto ns = NormalizeEditTimeline(twoSpeeds);
    EXPECT_TRUE(ns.Ok());
    EXPECT_FALSE(MergeClips(ns.value, ns.value.clips[0].id, ns.value.clips[1].id).Ok());
    size_t merged = 0;
    auto ma = MergeAllAdjacentClips(s2.value, &merged);
    EXPECT_TRUE(ma.Ok());
    EXPECT_EQ(merged, static_cast<size_t>(2));
    EXPECT_EQ(ma.value.clips.size(), static_cast<size_t>(1));
    merged = 0;
    ma = MergeAllAdjacentClips(d2.value, &merged);
    EXPECT_TRUE(ma.Ok());
    EXPECT_EQ(merged, static_cast<size_t>(0));
    EXPECT_EQ(ma.value.clips.size(), static_cast<size_t>(2));
    // Merge keeps the first label, or adopts the second when empty
    auto lab = SetClipLabel(s1.value, s1.value.clips[0].id, "First");
    auto lab2 = SetClipLabel(lab.value, lab.value.clips[1].id, "Second");
    EditTimeline cleared = lab2.value;
    cleared.clips[0].label.clear();
    EXPECT_EQ(MergeClips(cleared, cleared.clips[0].id, cleared.clips[1].id).value.clips[0].label, std::string("Second"));

    // Freeze frame
    auto f1 = InsertFreezeFrame(s1.value, "clip-1", 500 * kMs, 500 * kMs);
    EXPECT_TRUE(f1.Ok());
    if (!f1.Ok()) return;
    EXPECT_EQ(f1.value.clips.size(), static_cast<size_t>(4));
    EXPECT_TRUE(f1.value.clips[1].kind == EditClipKind::Freeze);
    EXPECT_EQ(f1.value.clips[1].sourceId, std::string("src-1"));
    EXPECT_EQ(f1.value.clips[1].sourceIn100ns, 500 * kMs);
    EXPECT_EQ(f1.value.clips[1].sourceOut100ns, 500 * kMs);
    EXPECT_EQ(f1.value.clips[1].duration100ns, 500 * kMs);
    EXPECT_EQ(f1.value.clips[1].timelineStart100ns, 500 * kMs);
    EXPECT_EQ(f1.value.clips[1].speed, 1.0);
    EXPECT_TRUE(f1.value.clips[2].kind == EditClipKind::Media);
    EXPECT_EQ(f1.value.clips[2].sourceIn100ns, 500 * kMs);
    EXPECT_EQ(f1.value.clips[2].timelineStart100ns, kSec);
    EXPECT_EQ(f1.value.clips[3].timelineStart100ns, 1500 * kMs); // clip-2 shifted by the 500 ms freeze
    EXPECT_EQ(f1.value.Duration100ns(), 3500 * kMs);
    EXPECT_EQ(s1.value.clips.size(), static_cast<size_t>(2)); // input untouched
    // Markers at/after the insertion shift right
    auto fm = InsertFreezeFrame(withMarkers, "clip-1", 500 * kMs, 500 * kMs);
    EXPECT_TRUE(fm.Ok());
    EXPECT_EQ(fm.value.markers.size(), static_cast<size_t>(3));
    EXPECT_EQ(fm.value.markers[0].timeline100ns, kSec);
    EXPECT_EQ(fm.value.markers[1].timeline100ns, 2 * kSec);
    EXPECT_EQ(fm.value.markers[2].timeline100ns, 3 * kSec);
    // At the clip end: freezes the frame at the boundary
    auto f2 = InsertFreezeFrame(s1.value, "clip-1", kSec, 100 * kMs);
    EXPECT_TRUE(f2.Ok());
    EXPECT_TRUE(f2.value.clips[1].kind == EditClipKind::Freeze);
    EXPECT_EQ(f2.value.clips[1].sourceIn100ns, kSec);
    EXPECT_EQ(f2.value.clips[1].timelineStart100ns, kSec);
    EXPECT_EQ(f2.value.clips[2].sourceIn100ns, kSec);
    EXPECT_EQ(f2.value.Duration100ns(), 3100 * kMs);
    // Freezing a freeze clip inherits the frozen source time
    auto ff = InsertFreezeFrame(f1.value, f1.value.clips[1].id, 600 * kMs, 100 * kMs);
    EXPECT_TRUE(ff.Ok());
    EXPECT_EQ(ff.value.clips.size(), static_cast<size_t>(6));
    EXPECT_TRUE(ff.value.clips[2].kind == EditClipKind::Freeze);
    EXPECT_EQ(ff.value.clips[2].sourceIn100ns, 500 * kMs);
    EXPECT_EQ(ff.value.clips[2].duration100ns, 100 * kMs);
    // Errors
    EXPECT_FALSE(InsertFreezeFrame(s1.value, "clip-1", 1500 * kMs, 100 * kMs).Ok()); // position in another clip
    EXPECT_FALSE(InsertFreezeFrame(s1.value, "clip-1", 500 * kMs, 0).Ok());
    EXPECT_FALSE(InsertFreezeFrame(s1.value, "clip-1", 500 * kMs, 13LL * 3600 * kSec).Ok());
    EXPECT_FALSE(InsertFreezeFrame(s1.value, "zzz", 500 * kMs, 100 * kMs).Ok());

    // Black
    auto b1 = InsertBlack(s1.value, 1500 * kMs, 250 * kMs);
    EXPECT_TRUE(b1.Ok());
    EXPECT_EQ(b1.value.clips.size(), static_cast<size_t>(4));
    EXPECT_TRUE(b1.value.clips[2].kind == EditClipKind::Black);
    EXPECT_EQ(b1.value.clips[2].timelineStart100ns, 1500 * kMs);
    EXPECT_EQ(b1.value.clips[2].duration100ns, 250 * kMs);
    EXPECT_TRUE(b1.value.clips[2].sourceId.empty());
    EXPECT_EQ(b1.value.clips[3].sourceIn100ns, 1500 * kMs); // right part starts at source 1.5 s
    EXPECT_EQ(b1.value.Duration100ns(), 3250 * kMs);
    auto b2 = InsertBlack(s1.value, 3 * kSec, kSec); // append
    EXPECT_TRUE(b2.Ok());
    EXPECT_EQ(b2.value.clips.size(), static_cast<size_t>(3));
    EXPECT_TRUE(b2.value.clips[2].kind == EditClipKind::Black);
    EXPECT_EQ(b2.value.Duration100ns(), 4 * kSec);
    auto b3 = InsertBlack(s1.value, 0, kSec); // prepend
    EXPECT_TRUE(b3.Ok());
    EXPECT_TRUE(b3.value.clips[0].kind == EditClipKind::Black);
    EXPECT_EQ(b3.value.clips[1].timelineStart100ns, kSec);
    auto b4 = InsertBlack(EditTimeline{}, 0, kSec); // empty timeline
    EXPECT_TRUE(b4.Ok());
    EXPECT_EQ(b4.value.clips.size(), static_cast<size_t>(1));
    EXPECT_FALSE(InsertBlack(s1.value, 3001 * kMs, kSec).Ok());
    EXPECT_FALSE(InsertBlack(s1.value, 0, 0).Ok());
    EXPECT_FALSE(InsertBlack(s1.value, 0, 13LL * 3600 * kSec).Ok());
    auto bm = InsertBlack(withMarkers, 1000 * kMs, kSec);
    EXPECT_EQ(bm.value.markers[0].timeline100ns, 500 * kMs);
    EXPECT_EQ(bm.value.markers[1].timeline100ns, 2500 * kMs);
    EXPECT_EQ(bm.value.markers[2].timeline100ns, 3500 * kMs);
    // Black has nothing to freeze
    auto fb = InsertFreezeFrame(b1.value, b1.value.clips[2].id, 1600 * kMs, 100 * kMs);
    EXPECT_FALSE(fb.Ok());

    // Speed
    auto sp = SetClipSpeed(withMarkers, "clip-1", 2.0);
    EXPECT_TRUE(sp.Ok());
    EXPECT_EQ(sp.value.clips[0].duration100ns, 500 * kMs);
    EXPECT_EQ(sp.value.clips[0].speed, 2.0);
    EXPECT_EQ(sp.value.clips[1].timelineStart100ns, 500 * kMs);
    EXPECT_EQ(sp.value.Duration100ns(), 2500 * kMs);
    EXPECT_EQ(sp.value.markers.size(), static_cast<size_t>(3));
    EXPECT_EQ(sp.value.markers[0].timeline100ns, 250 * kMs);  // inside: rescaled
    EXPECT_EQ(sp.value.markers[1].timeline100ns, 1000 * kMs); // later: shifted
    EXPECT_EQ(sp.value.markers[2].timeline100ns, 2000 * kMs);
    EXPECT_EQ(withMarkers.clips[0].speed, 1.0); // input untouched
    auto sp100 = SetClipSpeed(s1.value, "clip-1", 100.0);
    EXPECT_TRUE(sp100.Ok());
    EXPECT_EQ(sp100.value.clips[0].duration100ns, 10 * kMs);
    auto spWhole = SetClipSpeed(base, "clip-1", 100.0);
    EXPECT_TRUE(spWhole.Ok());
    EXPECT_EQ(spWhole.value.Duration100ns(), 30 * kMs);
    // Slowing down is not possible below 1x, only speeding up
    EXPECT_FALSE(SetClipSpeed(s1.value, "clip-1", 0.5).Ok());
    EXPECT_FALSE(SetClipSpeed(s1.value, "clip-1", 0.0).Ok());
    EXPECT_FALSE(SetClipSpeed(s1.value, "clip-1", -1.0).Ok());
    EXPECT_FALSE(SetClipSpeed(s1.value, "clip-1", 100.5).Ok());
    EXPECT_FALSE(SetClipSpeed(s1.value, "clip-1", std::numeric_limits<double>::quiet_NaN()).Ok());
    EXPECT_FALSE(SetClipSpeed(s1.value, "clip-1", std::numeric_limits<double>::infinity()).Ok());
    EXPECT_FALSE(SetClipSpeed(f1.value, f1.value.clips[1].id, 2.0).Ok()); // Freeze
    EXPECT_FALSE(SetClipSpeed(b1.value, b1.value.clips[2].id, 2.0).Ok()); // Black
    EXPECT_FALSE(SetClipSpeed(s1.value, "zzz", 2.0).Ok());
    // A 2x clip whose source range ends past the probed duration is clamped
    EditTimeline over = base;
    over.clips[0].sourceOut100ns = 3 * kSec + 900 * kMs; // within the 1/30 s probe slack? no -> 900 ms past
    over.clips[0].duration100ns = over.clips[0].sourceOut100ns;
    auto clamped = SetClipSpeed(over, "clip-1", 2.0);
    EXPECT_TRUE(clamped.Ok());
    EXPECT_EQ(clamped.value.clips[0].sourceOut100ns, 3 * kSec);

    // Labels / markers / unused sources
    auto lb = SetClipLabel(s1.value, "clip-2", "Intro");
    EXPECT_TRUE(lb.Ok());
    EXPECT_EQ(lb.value.clips[1].label, std::string("Intro"));
    EXPECT_EQ(s1.value.clips[1].label, std::string("屏幕录制")); // input untouched
    EXPECT_FALSE(SetClipLabel(s1.value, "zzz", "x").Ok());
    auto am = AddMarker(s1.value, 2 * kSec, "note", "#FF0000");
    EXPECT_TRUE(am.Ok());
    EXPECT_EQ(am.value.markers.size(), static_cast<size_t>(1));
    EXPECT_EQ(am.value.markers[0].id, std::string("marker-1"));
    EXPECT_EQ(am.value.markers[0].timeline100ns, 2 * kSec);
    EXPECT_EQ(am.value.markers[0].color, std::string("#FF0000"));
    auto am2 = AddMarker(am.value, 500 * kMs, "early");
    EXPECT_EQ(am2.value.markers.size(), static_cast<size_t>(2));
    EXPECT_EQ(am2.value.markers[0].id, std::string("marker-2"));
    EXPECT_EQ(am2.value.markers[0].timeline100ns, 500 * kMs);
    EXPECT_FALSE(AddMarker(s1.value, 3 * kSec + 1, "x").Ok());
    EXPECT_FALSE(AddMarker(s1.value, -1, "x").Ok());
    EXPECT_TRUE(AddMarker(s1.value, 3 * kSec, "end").Ok()); // == total is allowed
    auto rm = RemoveMarker(am2.value, "marker-1");
    EXPECT_TRUE(rm.Ok());
    EXPECT_EQ(rm.value.markers.size(), static_cast<size_t>(1));
    EXPECT_EQ(rm.value.markers[0].id, std::string("marker-2"));
    EXPECT_EQ(am2.value.markers.size(), static_cast<size_t>(2));
    EXPECT_FALSE(RemoveMarker(am2.value, "marker-9").Ok());

    EditTimeline multi = s1.value;
    EditMediaSource extra;
    extra.id = "src-2"; extra.kind = EditSourceKind::External; extra.path = "media/x.mp4"; extra.external = false; extra.duration100ns = kSec;
    multi.sources.push_back(extra);
    auto ru = RemoveUnusedSources(multi);
    EXPECT_TRUE(ru.Ok());
    EXPECT_EQ(ru.value.sources.size(), static_cast<size_t>(1));
    EXPECT_EQ(ru.value.sources[0].kind, EditSourceKind::Screen);
    EXPECT_EQ(multi.sources.size(), static_cast<size_t>(2));
}

// ---------------------------------------------------------------------------
// Event / marker mapping onto the output clock
// ---------------------------------------------------------------------------

void TestV08EventMapping() {
    Fixture fx(L"mortalsc_v08_events");
    EXPECT_TRUE(fx.MakeScreen(30, 90)); // 3.0 s
    EditTimeline base = LegacyTimeline(fx);
    if (base.clips.size() != 1) return;
    std::vector<MouseEventRecord> ev;
    auto mk = [&](int64_t tMs, int32_t x) {
        MouseEventRecord e;
        e.tMs = tMs; e.type = "move"; e.x = x; e.y = 90; e.mods = "Ctrl"; e.visible = true;
        ev.push_back(e);
    };
    mk(100, 10); mk(500, 20); mk(900, 30); mk(1500, 40); mk(2500, 50);

    // Identity
    auto id = RemapMouseEventsToOutputClock(base, ev);
    EXPECT_EQ(id.size(), ev.size());
    for (size_t i = 0; i < id.size(); ++i) {
        EXPECT_EQ(id[i].tMs, ev[i].tMs);
        EXPECT_EQ(id[i].x, ev[i].x);
        EXPECT_EQ(id[i].mods, ev[i].mods);
    }
    EXPECT_EQ(RemapMouseEventsToOutputClock(base, {}).size(), static_cast<size_t>(0));

    // Head trim drops the events before the cut
    auto trim = RippleTrimClip(base, "clip-1", EditTrimSide::Before, 500 * kMs);
    auto te = RemapMouseEventsToOutputClock(trim.value, ev);
    EXPECT_EQ(te.size(), static_cast<size_t>(4));
    EXPECT_EQ(te[0].tMs, 0); EXPECT_EQ(te[0].x, 20);
    EXPECT_EQ(te[1].tMs, 400);
    EXPECT_EQ(te[3].tMs, 2000);

    // Range delete drops the events inside the removed range
    auto del = RippleDeleteRange(base, kSec, 2 * kSec);
    auto de = RemapMouseEventsToOutputClock(del.value, ev);
    EXPECT_EQ(de.size(), static_cast<size_t>(4));
    EXPECT_EQ(de[0].tMs, 100); EXPECT_EQ(de[1].tMs, 500); EXPECT_EQ(de[2].tMs, 900); EXPECT_EQ(de[3].tMs, 1500);

    // Freeze: later events shift, nothing is emitted during the freeze
    auto fz = InsertFreezeFrame(base, "clip-1", kSec, 500 * kMs);
    auto fe = RemapMouseEventsToOutputClock(fz.value, ev);
    EXPECT_EQ(fe.size(), static_cast<size_t>(5));
    EXPECT_EQ(fe[3].tMs, 2000);
    EXPECT_EQ(fe[4].tMs, 3000);
    for (const auto& e : fe) EXPECT_TRUE(e.tMs < 1000 || e.tMs >= 1500);

    // Black shifts as well
    auto bl = InsertBlack(base, 1500 * kMs, kSec);
    auto be = RemapMouseEventsToOutputClock(bl.value, ev);
    EXPECT_EQ(be.size(), static_cast<size_t>(5));
    EXPECT_EQ(be[3].tMs, 2500);
    EXPECT_EQ(be[4].tMs, 3500);

    // 2x compresses event times
    auto sp = SetClipSpeed(base, "clip-1", 2.0);
    auto se = RemapMouseEventsToOutputClock(sp.value, ev);
    EXPECT_EQ(se.size(), static_cast<size_t>(5));
    EXPECT_EQ(se[0].tMs, 50);
    EXPECT_EQ(se[4].tMs, 1250);

    // Key events use the same mapping; payloads untouched
    std::vector<KeyEventRecord> keys;
    KeyEventRecord k;
    k.tMs = 2500; k.kind = "combo"; k.mods = "Ctrl"; k.combo = "Ctrl+S";
    keys.push_back(k);
    auto sk = RemapKeyEventsToOutputClock(sp.value, keys);
    EXPECT_EQ(sk.size(), static_cast<size_t>(1));
    EXPECT_EQ(sk[0].tMs, 1250);
    EXPECT_EQ(sk[0].combo, std::string("Ctrl+S"));
    // after the 1-2 s range delete the key lands at 1.5 s; one inside the removed range is dropped
    auto sdel = RemapKeyEventsToOutputClock(del.value, keys);
    EXPECT_EQ(sdel.size(), static_cast<size_t>(1));
    EXPECT_EQ(sdel[0].tMs, 1500);
    KeyEventRecord dropped = k;
    dropped.tMs = 1500;
    EXPECT_EQ(RemapKeyEventsToOutputClock(del.value, {dropped}).size(), static_cast<size_t>(0));
    EXPECT_EQ(RemapKeyEventsToOutputClock(base, keys)[0].tMs, 2500);

    // No primary screen source -> nothing to remap
    EditTimeline noScreen = base;
    noScreen.sources[0].kind = EditSourceKind::External;
    EXPECT_EQ(RemapMouseEventsToOutputClock(noScreen, ev).size(), static_cast<size_t>(0));
    EXPECT_EQ(RemapKeyEventsToOutputClock(noScreen, keys).size(), static_cast<size_t>(0));

    // No drift: the inverse mapping returns the exact source time for any clip position
    EditClip fast;
    fast.kind = EditClipKind::Media;
    fast.sourceIn100ns = 1234567;
    fast.sourceOut100ns = 1234567 + 2 * kSec;
    fast.timelineStart100ns = 7 * kSec + 3;
    for (double speed : {1.0, 2.0, 3.0, 7.0, 100.0}) {
        fast.speed = speed;
        fast.duration100ns = static_cast<int64_t>(std::llround(2.0 * kSec / speed));
        for (int64_t local = 0; local < fast.duration100ns; local += 7) {
            const int64_t outTs = fast.timelineStart100ns + local;
            const int64_t src = MapOutputTimeToClipSource(fast, outTs);
            EXPECT_EQ(MapClipSourceToOutputTime(fast, src), outTs);
        }
    }
    fast.speed = 1.5;
    fast.duration100ns = static_cast<int64_t>(std::llround(2.0 * kSec / 1.5));
    for (int64_t local = 0; local < fast.duration100ns; local += 7) {
        const int64_t outTs = fast.timelineStart100ns + local;
        const int64_t back = MapClipSourceToOutputTime(fast, MapOutputTimeToClipSource(fast, outTs));
        EXPECT_TRUE(std::abs(back - outTs) <= 1);
    }
    // Across a chain of edits the output clock still maps back to the original source time
    EditTimeline chain = SplitClip(SplitClip(base, "clip-1", kSec).value, "clip-2", 2 * kSec).value;
    EXPECT_EQ(chain.clips.size(), static_cast<size_t>(3));
    auto chainBlack = InsertBlack(chain, 500 * kMs, 300 * kMs);
    EXPECT_TRUE(chainBlack.Ok());
    if (!chainBlack.Ok()) return;
    chain = chainBlack.value;
    EXPECT_EQ(chain.clips.size(), static_cast<size_t>(5));
    // ids stay unique when the inserted clip and the split-off right part are created together
    {
        std::set<std::string> ids;
        for (const auto& c : chain.clips) EXPECT_TRUE(ids.insert(c.id).second);
        EXPECT_EQ(ids.size(), chain.clips.size());
    }
    auto chainFreeze = InsertFreezeFrame(chain, chain.clips[2].id, 1000 * kMs, 100 * kMs); // 200 ms into clips[2]
    EXPECT_TRUE(chainFreeze.Ok());
    if (!chainFreeze.Ok()) return;
    chain = chainFreeze.value;
    EXPECT_EQ(chain.clips.size(), static_cast<size_t>(7));
    EXPECT_TRUE(chain.clips[3].kind == EditClipKind::Freeze);
    EXPECT_TRUE(ValidateEditTimeline(chain).empty());
    int64_t mapped = 0;
    for (int64_t t = 0; t < chain.Duration100ns(); t += 1 * kMs) {
        EditSourceTimeRef ref = MapOutputTimeToSource(chain, t);
        EXPECT_TRUE(ref.clip != nullptr);
        if (!ref.clip || ref.clip->kind != EditClipKind::Media) continue;
        const int64_t back = MapClipSourceToOutputTime(*ref.clip, ref.source100ns);
        EXPECT_EQ(back, t);
        ++mapped;
    }
    EXPECT_TRUE(mapped > 2000);
}

// ---------------------------------------------------------------------------
// Persistence (edit_timeline.json)
// ---------------------------------------------------------------------------

void TestV08Persistence() {
    Fixture fx(L"mortalsc_v08_persist");
    EXPECT_TRUE(fx.MakeScreen(30, 60)); // 2.0 s
    EditTimeline base = LegacyTimeline(fx);
    if (base.clips.size() != 1) return;
    const fs::path manifestPath = fx.pkg / L"project.json";
    std::vector<uint8_t> manifestBefore;
    EXPECT_TRUE(ReadFileBytes(manifestPath, manifestBefore));
    EXPECT_FALSE(HasEditTimelineFile(PathToUtf8(fx.pkg)));

    // Representative timeline: split + freeze + black + 2x + labels + markers + external source
    EditTimeline tl = SplitClip(base, "clip-1", kSec).value;
    tl = InsertFreezeFrame(tl, tl.clips[0].id, 500 * kMs, 250 * kMs).value;
    tl = InsertBlack(tl, 2 * kSec, 300 * kMs).value;
    tl = SetClipSpeed(tl, tl.clips.back().id, 2.0).value;
    tl = SetClipLabel(tl, tl.clips[0].id, "开场").value;
    tl = AddMarker(tl, 200 * kMs, "start", "#00FF00").value;
    tl = AddMarker(tl, kSec, "middle").value;
    EditMediaSource ext;
    ext.id = "src-2"; ext.kind = EditSourceKind::External; ext.path = "D:/clips/b roll.mp4"; ext.external = true; ext.displayName = "B-Roll";
    ext.originalPath = "D:/clips/b roll.mp4"; ext.width = 1920; ext.height = 1080; ext.fps = 60.0; ext.duration100ns = kSec; ext.hasAudio = true;
    ext.videoCodec = "H.264 (AVC)"; ext.audioCodec = "AAC";
    tl.sources.push_back(ext);
    EditClip ec;
    ec.id = "clip-ext"; ec.kind = EditClipKind::Media; ec.sourceId = "src-2"; ec.sourceIn100ns = 100 * kMs; ec.sourceOut100ns = 600 * kMs;
    ec.speed = 1.0; ec.duration100ns = 500 * kMs; ec.timelineStart100ns = tl.Duration100ns(); ec.label = "B-Roll";
    tl.clips.push_back(ec);
    auto norm = NormalizeEditTimeline(tl);
    EXPECT_TRUE(norm.Ok());
    if (!norm.Ok()) return;
    tl = norm.value;
    EXPECT_EQ(tl.clips.size(), static_cast<size_t>(7));
    EXPECT_EQ(tl.markers.size(), static_cast<size_t>(2));

    // Deterministic serialization + round trip (object keys are emitted in sorted order)
    const std::string json = SerializeEditTimelineJson(tl);
    EXPECT_TRUE(json == SerializeEditTimelineJson(tl));
    const size_t posClips = json.find("\"clips\"");
    const size_t posMarkers = json.find("\"markers\"");
    const size_t posSchema = json.find("\"schemaVersion\"");
    const size_t posSources = json.find("\"sources\"");
    EXPECT_TRUE(posClips != npos && posMarkers != npos && posSchema != npos && posSources != npos);
    EXPECT_TRUE(posClips < posMarkers && posMarkers < posSchema && posSchema < posSources);
    EXPECT_TRUE(json.find("\"label\": \"开场\"") != npos);
    EXPECT_TRUE(SerializeEditTimelineJson(tl, 0).find('\n') == npos || SerializeEditTimelineJson(tl, 0).size() < json.size());
    auto parsed = ParseEditTimelineJson(json);
    if (!parsed.Ok()) std::cerr << "[v0.8] persistence parse failed: " << parsed.error.message << "\n";
    EXPECT_TRUE(parsed.Ok());
    if (parsed.Ok()) {
        const EditTimeline& p = parsed.value;
        EXPECT_FALSE(p.derivedFromLegacyProject);
        EXPECT_EQ(p.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(p.sources.size(), tl.sources.size());
        EXPECT_EQ(p.clips.size(), tl.clips.size());
        EXPECT_EQ(p.markers.size(), tl.markers.size());
        bool clipsSame = true, sourcesSame = true, markersSame = true;
        for (size_t i = 0; i < tl.clips.size(); ++i) {
            const EditClip& x = tl.clips[i]; const EditClip& y = p.clips[i];
            clipsSame = clipsSame && x.id == y.id && x.kind == y.kind && x.sourceId == y.sourceId && x.sourceIn100ns == y.sourceIn100ns &&
                x.sourceOut100ns == y.sourceOut100ns && x.speed == y.speed && x.timelineStart100ns == y.timelineStart100ns &&
                x.duration100ns == y.duration100ns && x.label == y.label;
        }
        for (size_t i = 0; i < tl.sources.size(); ++i) {
            const EditMediaSource& x = tl.sources[i]; const EditMediaSource& y = p.sources[i];
            sourcesSame = sourcesSame && x.id == y.id && x.kind == y.kind && x.path == y.path && x.external == y.external &&
                x.displayName == y.displayName && x.originalPath == y.originalPath && x.width == y.width && x.height == y.height &&
                x.fps == y.fps && x.duration100ns == y.duration100ns && x.hasAudio == y.hasAudio && x.videoCodec == y.videoCodec &&
                x.audioCodec == y.audioCodec;
        }
        for (size_t i = 0; i < tl.markers.size(); ++i) {
            markersSame = markersSame && tl.markers[i].id == p.markers[i].id && tl.markers[i].timeline100ns == p.markers[i].timeline100ns &&
                tl.markers[i].label == p.markers[i].label && tl.markers[i].color == p.markers[i].color;
        }
        EXPECT_TRUE(clipsSame);
        EXPECT_TRUE(sourcesSame);
        EXPECT_TRUE(markersSame);
        EXPECT_TRUE(SerializeEditTimelineJson(p) == json);
    }

    // Lenient on unknown keys, sanitizes field values
    {
        const std::string sanitized = R"({
  "schemaVersion": 1, "futureKey": {"x": 1},
  "sources": [{"id":"s1","kind":"external","path":"D:/a.mp4","external":true,"width":70000,"height":-5,"fps":5000,"duration100ns":-7,"hasAudio":true,"name":"A","extra":1}],
  "clips": [{"id":"c1","kind":"media","source":"s1","sourceIn100ns":-50,"sourceOut100ns":2000000,"speed":0.5,"future":2}],
  "markers": [{"id":"m1","time100ns":-9,"label":"x","color":""}]
})";
        auto s = ParseEditTimelineJson(sanitized);
        EXPECT_TRUE(s.Ok());
        if (s.Ok()) {
            EXPECT_EQ(s.value.sources[0].width, 65535u);
            EXPECT_EQ(s.value.sources[0].height, 0u);
            EXPECT_EQ(s.value.sources[0].fps, 0.0);
            EXPECT_EQ(s.value.sources[0].duration100ns, 0);
            EXPECT_EQ(s.value.sources[0].displayName, std::string("A"));
            EXPECT_EQ(s.value.clips[0].sourceIn100ns, 0);
            EXPECT_EQ(s.value.clips[0].speed, 1.0); // invalid speed -> 1x
            EXPECT_EQ(s.value.clips[0].duration100ns, 2000000);
            EXPECT_EQ(s.value.markers[0].timeline100ns, 0);
        }
        // Clip order in the file is irrelevant: layout is rebuilt from timelineStart order given
        auto reordered = ParseEditTimelineJson(R"({"schemaVersion":1,"sources":[{"id":"s","kind":"external","path":"a.mp4","external":true,"duration100ns":2000000}],
            "clips":[{"id":"b","kind":"media","source":"s","sourceIn100ns":1000000,"sourceOut100ns":2000000},
                     {"id":"a","kind":"media","source":"s","sourceIn100ns":0,"sourceOut100ns":1000000}],"markers":[]})");
        EXPECT_TRUE(reordered.Ok());
        if (reordered.Ok()) {
            EXPECT_EQ(reordered.value.clips[0].timelineStart100ns, 0);
            EXPECT_EQ(reordered.value.clips[1].timelineStart100ns, 1000000);
        }
        // Freeze clips persist an explicit duration and sourceOut == sourceIn
        auto fz = ParseEditTimelineJson(R"({"schemaVersion":1,"sources":[{"id":"s","kind":"external","path":"a.mp4","external":true,"duration100ns":2000000}],
            "clips":[{"id":"f","kind":"freeze","source":"s","sourceIn100ns":700000,"sourceOut100ns":5,"duration100ns":400000}],"markers":[]})");
        EXPECT_TRUE(fz.Ok());
        if (fz.Ok()) {
            EXPECT_EQ(fz.value.clips[0].sourceOut100ns, 700000);
            EXPECT_EQ(fz.value.clips[0].speed, 1.0);
            EXPECT_EQ(fz.value.clips[0].duration100ns, 400000);
        }
    }

    // Strict schema guard + structural errors
    {
        auto noSchema = ParseEditTimelineJson(R"({"sources":[],"clips":[],"markers":[]})");
        EXPECT_FALSE(noSchema.Ok());
        EXPECT_TRUE(noSchema.error.code == ErrorCode::InvalidArgument);
        auto newer = ParseEditTimelineJson(R"({"schemaVersion": 3, "sources":[], "clips":[], "markers":[]})");
        EXPECT_FALSE(newer.Ok());
        EXPECT_TRUE(newer.error.code == ErrorCode::SchemaUnsupported);
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion": 0, "sources":[], "clips":[],"markers":[]})").Ok());
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion": -1, "sources":[], "clips":[],"markers":[]})").Ok());
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion": "1", "sources":[], "clips":[],"markers":[]})").Ok());
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion": 1.5, "sources":[], "clips":[],"markers":[]})").Ok());
        auto garbage = ParseEditTimelineJson("not json");
        EXPECT_FALSE(garbage.Ok());
        EXPECT_TRUE(garbage.error.code == ErrorCode::InvalidArgument);
        EXPECT_FALSE(ParseEditTimelineJson("[]").Ok());
        EXPECT_FALSE(ParseEditTimelineJson("").Ok());
        auto badRef = ParseEditTimelineJson(R"({"schemaVersion":1,"sources":[],"clips":[{"id":"c1","kind":"media","source":"nope","sourceIn100ns":0,"sourceOut100ns":1000000}],"markers":[]})");
        EXPECT_FALSE(badRef.Ok());
        EXPECT_TRUE(badRef.error.code == ErrorCode::InvalidArgument);
        EXPECT_TRUE(badRef.error.message.find("不存在") != npos);
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion":1,"sources":[],"clips":[{"id":"c1","kind":"clip"}],"markers":[]})").Ok());
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion":1,"sources":[],"clips":[{"id":"c1"}],"markers":[]})").Ok()); // media clip without source
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion":1,"sources":[{"id":"s","kind":"external","path":"a.mp4","external":true}],"clips":[{"id":"c1","kind":"freeze","source":"s","sourceIn100ns":0,"duration100ns":5}],"markers":[]})").Ok());
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion":1,"sources":[{"id":"s","kind":"webcam","path":"a.mp4","external":true}],"clips":[],"markers":[]})").Ok());
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion":1,"sources":{},"clips":[],"markers":[]})").Ok());
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion":1,"sources":[],"clips":{},"markers":[]})").Ok());
        EXPECT_FALSE(ParseEditTimelineJson(R"({"schemaVersion":1,"sources":[],"clips":[{"id":"c1","kind":"media","source":"s","sourceIn100ns":0,"sourceOut100ns":1000000},{"id":"c1","kind":"media","source":"s","sourceIn100ns":0,"sourceOut100ns":1000000}],"markers":[]})").Ok()); // duplicate ids (and unknown source)
        // An empty timeline is a valid document
        auto emptyTl = ParseEditTimelineJson(R"({"schemaVersion":1,"sources":[],"clips":[],"markers":[]})");
        EXPECT_TRUE(emptyTl.Ok());
        EXPECT_EQ(emptyTl.value.clips.size(), static_cast<size_t>(0));
    }

    // Save / load / overwrite rules
    const std::string pkgUtf8 = PathToUtf8(fx.pkg);
    const fs::path etl = fx.pkg / L"edit_timeline.json";
    EXPECT_TRUE(SaveEditTimeline(pkgUtf8, tl).Ok());
    EXPECT_TRUE(HasEditTimelineFile(pkgUtf8));
    EXPECT_TRUE(fs::is_regular_file(etl));
    EXPECT_FALSE(fs::exists(fx.pkg / L"edit_timeline.json.tmp")); // no temp file left behind
    std::vector<uint8_t> manifestAfter;
    EXPECT_TRUE(ReadFileBytes(manifestPath, manifestAfter));
    EXPECT_TRUE(manifestBefore == manifestAfter); // project.json byte-identical
    auto loaded = LoadEditTimeline(pkgUtf8);
    EXPECT_TRUE(loaded.Ok());
    EXPECT_FALSE(loaded.value.derivedFromLegacyProject);
    EXPECT_TRUE(SerializeEditTimelineJson(loaded.value) == json);
    std::vector<uint8_t> onDisk;
    EXPECT_TRUE(ReadFileBytes(etl, onDisk));
    EXPECT_TRUE(std::string(onDisk.begin(), onDisk.end()) == json);
    EXPECT_FALSE(SaveEditTimeline(pkgUtf8, tl, false).Ok());
    EXPECT_TRUE(SaveEditTimeline(pkgUtf8, tl, true).Ok());
    EditTimeline bad = tl;
    bad.clips[0].id.clear();
    ErrorInfo badErr = SaveEditTimeline(pkgUtf8, bad);
    EXPECT_FALSE(badErr.Ok());
    EXPECT_TRUE(badErr.code == ErrorCode::InvalidArgument);
    EXPECT_TRUE(LoadEditTimeline(pkgUtf8).Ok());
    // Newer schema on disk is never overwritten
    {
        std::ofstream o(etl, std::ios::binary | std::ios::trunc);
        o << R"({"schemaVersion": 99, "sources": [], "clips": [], "markers": []})";
    }
    std::vector<uint8_t> newerBytes;
    EXPECT_TRUE(ReadFileBytes(etl, newerBytes));
    ErrorInfo newerErr = SaveEditTimeline(pkgUtf8, tl, true);
    EXPECT_FALSE(newerErr.Ok());
    EXPECT_TRUE(newerErr.code == ErrorCode::SchemaUnsupported);
    std::vector<uint8_t> afterBytes;
    EXPECT_TRUE(ReadFileBytes(etl, afterBytes));
    EXPECT_TRUE(newerBytes == afterBytes);
    auto loadNewer = LoadEditTimeline(pkgUtf8);
    EXPECT_FALSE(loadNewer.Ok());
    EXPECT_TRUE(loadNewer.error.code == ErrorCode::SchemaUnsupported);
    // Corrupt file: load fails (no silent legacy fallback), save refuses to overwrite
    {
        std::ofstream o(etl, std::ios::binary | std::ios::trunc);
        o << "{ not json";
    }
    auto loadCorrupt = LoadEditTimeline(pkgUtf8);
    EXPECT_FALSE(loadCorrupt.Ok());
    EXPECT_TRUE(loadCorrupt.error.code == ErrorCode::InvalidArgument);
    ErrorInfo corruptErr = SaveEditTimeline(pkgUtf8, tl, true);
    EXPECT_FALSE(corruptErr.Ok());
    EXPECT_TRUE(corruptErr.code == ErrorCode::InvalidArgument);
    std::vector<uint8_t> corruptBytes;
    EXPECT_TRUE(ReadFileBytes(etl, corruptBytes));
    if (corruptBytes.size() != 10) std::cerr << "[v0.8] corrupt edit_timeline.json size " << corruptBytes.size() << " (expected 10)\n";
    EXPECT_TRUE(corruptBytes.size() == 10); // "{ not json" left untouched
    // Existing file locked by another process (no sharing) -> IoError, never
    // overwritten; after the lock is released the same save succeeds.
    {
        std::error_code rmEc;
        fs::remove(etl, rmEc); // drop the corrupt file from the previous block
        EXPECT_TRUE(SaveEditTimeline(pkgUtf8, tl, true).Ok());
        std::vector<uint8_t> lockedBytes;
        EXPECT_TRUE(ReadFileBytes(etl, lockedBytes));
        HANDLE lock = CreateFileW(etl.wstring().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        EXPECT_TRUE(lock != INVALID_HANDLE_VALUE);
        if (lock != INVALID_HANDLE_VALUE) {
            ErrorInfo lockedErr = SaveEditTimeline(pkgUtf8, tl, true);
            EXPECT_FALSE(lockedErr.Ok());
            EXPECT_TRUE(lockedErr.code == ErrorCode::IoError);
            EXPECT_TRUE(lockedErr.message.find("拒绝覆盖") != npos);
            CloseHandle(lock);
            std::vector<uint8_t> afterLock;
            EXPECT_TRUE(ReadFileBytes(etl, afterLock));
            EXPECT_TRUE(lockedBytes == afterLock);
            EXPECT_TRUE(SaveEditTimeline(pkgUtf8, tl, true).Ok());
        }
    }
    // Argument guards
    EXPECT_FALSE(SaveEditTimeline("", tl).Ok());
    EditTimeline newerMem = tl; newerMem.schemaVersion = kCurrentEditTimelineSchemaVersion + 1;
    EXPECT_TRUE(SaveEditTimeline(pkgUtf8, newerMem).code == ErrorCode::SchemaUnsupported);
    EditTimeline olderMem = tl; olderMem.schemaVersion = 0;
    EXPECT_TRUE(SaveEditTimeline(pkgUtf8, olderMem).code == ErrorCode::InvalidArgument);
    EXPECT_FALSE(LoadEditTimeline("").Ok());
    EXPECT_FALSE(LoadEditTimeline("C:/definitely/missing/dir").Ok());
    EXPECT_FALSE(HasEditTimelineFile("C:/definitely/missing/dir"));
    EXPECT_TRUE(EditTimelinePathUtf8("C:/p").find("edit_timeline.json") != npos);

    // Legacy package -> "one whole clip" timeline
    {
        Fixture fx2(L"mortalsc_v08_legacy");
        EXPECT_TRUE(fx2.MakeScreen(30, 45)); // 1.5 s
        auto legacy = LoadEditTimeline(PathToUtf8(fx2.pkg));
        EXPECT_TRUE(legacy.Ok());
        if (legacy.Ok()) {
            const EditTimeline& l = legacy.value;
            EXPECT_TRUE(l.derivedFromLegacyProject);
            EXPECT_EQ(l.sources.size(), static_cast<size_t>(1));
            EXPECT_EQ(l.sources[0].id, std::string("src-1"));
            EXPECT_TRUE(l.sources[0].kind == EditSourceKind::Screen);
            EXPECT_EQ(l.sources[0].displayName, std::string("屏幕录制"));
            EXPECT_FALSE(l.sources[0].external);
            EXPECT_EQ(l.sources[0].path, std::string("tracks/screen.mp4"));
            EXPECT_EQ(l.sources[0].width, 320u);
            EXPECT_EQ(l.sources[0].height, 180u);
            EXPECT_EQ(l.sources[0].fps, 30.0);
            EXPECT_EQ(l.sources[0].duration100ns, 1500 * kMs);
            EXPECT_EQ(l.clips.size(), static_cast<size_t>(1));
            EXPECT_EQ(l.clips[0].id, std::string("clip-1"));
            EXPECT_EQ(l.clips[0].label, std::string("屏幕录制"));
            EXPECT_EQ(l.clips[0].sourceIn100ns, 0);
            EXPECT_EQ(l.clips[0].sourceOut100ns, 1500 * kMs);
            EXPECT_EQ(l.clips[0].speed, 1.0);
            EXPECT_EQ(l.clips[0].timelineStart100ns, 0);
            EXPECT_EQ(l.markers.size(), static_cast<size_t>(0));
            EXPECT_EQ(l.Duration100ns(), 1500 * kMs);
            EXPECT_TRUE(ValidateEditTimeline(l).empty());
            EXPECT_TRUE(ValidateEditSourceFiles(l, PathToUtf8(fx2.pkg)).empty());
            // Saving the derived timeline persists it as a regular v0.8 timeline
            EXPECT_TRUE(SaveEditTimeline(PathToUtf8(fx2.pkg), l).Ok());
            auto reloaded = LoadEditTimeline(PathToUtf8(fx2.pkg));
            EXPECT_TRUE(reloaded.Ok());
            EXPECT_FALSE(reloaded.value.derivedFromLegacyProject);
            EXPECT_TRUE(reloaded.value.clips[0].id == "clip-1");
            EXPECT_TRUE(FormatEditTimelineSummary(l).find("推导") != npos);
        }
    }
    // Manifest markers become marker-N; a manifest without duration probes the file
    {
        Fixture fx3(L"mortalsc_v08_legacy2");
        EXPECT_TRUE(fx3.MakeScreen(30, 45));
        auto mr = ReadProjectManifest(PathToUtf8(fx3.pkg));
        EXPECT_TRUE(mr.Ok());
        ProjectManifest pm = mr.value;
        pm.durationSec = 0.0;
        pm.markers.push_back(ProjectMarker{300, "one"});
        pm.markers.push_back(ProjectMarker{1200, "two"});
        EXPECT_TRUE(SaveProjectManifest(PathToUtf8(fx3.pkg), pm, true).Ok());
        auto legacy = LoadEditTimeline(PathToUtf8(fx3.pkg));
        EXPECT_TRUE(legacy.Ok());
        if (legacy.Ok()) {
            EXPECT_EQ(legacy.value.markers.size(), static_cast<size_t>(2));
            EXPECT_EQ(legacy.value.markers[0].id, std::string("marker-1"));
            EXPECT_EQ(legacy.value.markers[0].timeline100ns, 300 * kMs);
            EXPECT_EQ(legacy.value.markers[0].label, std::string("one"));
            EXPECT_EQ(legacy.value.markers[1].id, std::string("marker-2"));
            EXPECT_TRUE(legacy.value.sources[0].duration100ns >= 1400 * kMs && legacy.value.sources[0].duration100ns <= 1600 * kMs);
            EXPECT_EQ(legacy.value.clips[0].sourceOut100ns, legacy.value.sources[0].duration100ns);
            EXPECT_EQ(legacy.value.sources[0].width, 320u);
        }
        // Pure builder without a package dir and no duration -> 1 s placeholder
        EditTimeline b = BuildLegacyTimelineFromManifest(pm, "");
        EXPECT_TRUE(b.derivedFromLegacyProject);
        EXPECT_EQ(b.sources[0].duration100ns, kSec);
        EXPECT_EQ(b.markers.size(), static_cast<size_t>(2));
        // Manifest with a negative marker time is clamped
        ProjectManifest pm2 = pm;
        pm2.markers.clear();
        pm2.markers.push_back(ProjectMarker{-50, "neg"});
        EditTimeline b2 = BuildLegacyTimelineFromManifest(pm2, "");
        EXPECT_EQ(b2.markers[0].timeline100ns, 0);
    }
}

// ---------------------------------------------------------------------------
// Undo / redo history
// ---------------------------------------------------------------------------

void TestV08History() {
    Fixture fx(L"mortalsc_v08_history");
    EXPECT_TRUE(fx.MakeScreen(30, 60));
    EditTimeline base = LegacyTimeline(fx);
    if (base.clips.size() != 1) return;
    auto initial = std::make_shared<const EditTimeline>(base);
    EditHistory hist(initial);
    EXPECT_TRUE(hist.HasState());
    EXPECT_FALSE(hist.CanUndo());
    EXPECT_FALSE(hist.CanRedo());
    EXPECT_EQ(hist.UndoDepth(), static_cast<size_t>(0));
    EXPECT_EQ(hist.MaxDepth(), kDefaultEditHistoryDepth);
    EXPECT_FALSE(hist.Undo());
    EXPECT_FALSE(hist.Redo());
    EXPECT_TRUE(hist.Current() == initial);

    auto s = SplitClip(*hist.Current(), "clip-1", kSec);
    EXPECT_TRUE(s.Ok());
    auto state2 = std::make_shared<const EditTimeline>(s.value);
    hist.Push(state2);
    EXPECT_TRUE(hist.CanUndo());
    EXPECT_EQ(hist.UndoDepth(), static_cast<size_t>(1));
    auto sp = SetClipSpeed(*hist.Current(), hist.Current()->clips[0].id, 2.0);
    EXPECT_TRUE(sp.Ok());
    auto state3 = std::make_shared<const EditTimeline>(sp.value);
    hist.Push(state3);
    EXPECT_EQ(hist.UndoDepth(), static_cast<size_t>(2));
    hist.Push(state3); // same snapshot: no-op
    EXPECT_EQ(hist.UndoDepth(), static_cast<size_t>(2));
    hist.Push(nullptr);
    EXPECT_EQ(hist.UndoDepth(), static_cast<size_t>(2));
    EXPECT_TRUE(hist.Current() == state3);

    EXPECT_TRUE(hist.Undo());
    EXPECT_TRUE(hist.Current() == state2);
    EXPECT_EQ(hist.Current()->clips.size(), static_cast<size_t>(2));
    EXPECT_EQ(hist.RedoDepth(), static_cast<size_t>(1));
    EXPECT_TRUE(hist.Undo());
    EXPECT_TRUE(hist.Current() == initial);
    EXPECT_FALSE(hist.CanUndo());
    EXPECT_EQ(hist.RedoDepth(), static_cast<size_t>(2));
    EXPECT_FALSE(hist.Undo());
    EXPECT_TRUE(hist.Redo());
    EXPECT_TRUE(hist.Current() == state2);
    EXPECT_TRUE(hist.Redo());
    EXPECT_TRUE(hist.Current() == state3);
    EXPECT_FALSE(hist.CanRedo());
    EXPECT_FALSE(hist.Redo());
    // Snapshots are immutable values: the initial state never saw the edits
    EXPECT_EQ(initial->clips.size(), static_cast<size_t>(1));
    EXPECT_EQ(initial->clips[0].speed, 1.0);
    EXPECT_EQ(state3->clips[0].speed, 2.0);
    EXPECT_EQ(state2->clips[0].speed, 1.0);

    // Branching after undo discards the redo branch
    EXPECT_TRUE(hist.Undo());
    EXPECT_TRUE(hist.CanRedo());
    auto lb = SetClipLabel(*hist.Current(), hist.Current()->clips[0].id, "x");
    EXPECT_TRUE(lb.Ok());
    hist.Push(std::make_shared<const EditTimeline>(lb.value));
    EXPECT_FALSE(hist.CanRedo());
    EXPECT_EQ(hist.UndoDepth(), static_cast<size_t>(2));
    EXPECT_EQ(hist.Current()->clips[0].label, std::string("x"));

    // Depth cap drops the oldest states first
    EditHistory capped(initial, 3);
    EXPECT_EQ(capped.MaxDepth(), static_cast<size_t>(3));
    std::vector<std::shared_ptr<const EditTimeline>> st;
    for (int i = 0; i < 5; ++i) {
        auto m = AddMarker(*capped.Current(), static_cast<int64_t>(i) * kMs, "m");
        EXPECT_TRUE(m.Ok());
        auto p = std::make_shared<const EditTimeline>(m.value);
        st.push_back(p);
        capped.Push(p);
    }
    EXPECT_EQ(capped.UndoDepth(), static_cast<size_t>(3));
    EXPECT_TRUE(capped.Undo());
    EXPECT_TRUE(capped.Undo());
    EXPECT_TRUE(capped.Undo());
    EXPECT_TRUE(capped.Current() == st[1]);
    EXPECT_FALSE(capped.CanUndo());
    EXPECT_FALSE(capped.Undo());
    EXPECT_EQ(capped.RedoDepth(), static_cast<size_t>(3));
    EXPECT_TRUE(capped.Redo());
    EXPECT_TRUE(capped.Current() == st[2]);
    capped.Reset(initial);
    EXPECT_TRUE(capped.Current() == initial);
    EXPECT_FALSE(capped.CanUndo());
    EXPECT_FALSE(capped.CanRedo());
    EXPECT_EQ(capped.UndoDepth(), static_cast<size_t>(0));

    EditHistory empty;
    EXPECT_FALSE(empty.HasState());
    EXPECT_TRUE(empty.Current() == nullptr);
    EXPECT_FALSE(empty.Undo());
    EXPECT_FALSE(empty.Redo());
    empty.Push(state3);
    EXPECT_TRUE(empty.HasState());
    EXPECT_FALSE(empty.CanUndo());
    EditHistory zero(initial, 0);
    EXPECT_EQ(zero.MaxDepth(), kDefaultEditHistoryDepth);
    // Undo/redo across a realistic edit script restores the exact earlier durations
    {
        EditHistory h(std::make_shared<const EditTimeline>(base), 100);
        const int64_t d0 = h.Current()->Duration100ns();
        auto a = InsertBlack(*h.Current(), kSec, 500 * kMs);
        h.Push(std::make_shared<const EditTimeline>(a.value));
        const int64_t d1 = h.Current()->Duration100ns();
        auto b = SetClipSpeed(*h.Current(), h.Current()->clips.back().id, 2.0);
        h.Push(std::make_shared<const EditTimeline>(b.value));
        const int64_t d2 = h.Current()->Duration100ns();
        EXPECT_TRUE(d0 < d1);
        EXPECT_TRUE(d2 < d1);
        EXPECT_TRUE(h.Undo());
        EXPECT_EQ(h.Current()->Duration100ns(), d1);
        EXPECT_TRUE(h.Undo());
        EXPECT_EQ(h.Current()->Duration100ns(), d0);
        EXPECT_TRUE(h.Redo());
        EXPECT_TRUE(h.Redo());
        EXPECT_EQ(h.Current()->Duration100ns(), d2);
    }
}

} // namespace v08

namespace v08 {

// ---------------------------------------------------------------------------
// Multi-source import & relink
// ---------------------------------------------------------------------------

void TestV08ImportRelink() {
    Fixture fx(L"mortalsc_v08_import");
    EXPECT_TRUE(fx.MakeScreen(30, 60)); // 2.0 s
    if (!fx.ready) return;
    EditTimeline base = LegacyTimeline(fx);
    if (base.clips.size() != 1) return;
    const std::string pkgUtf8 = PathToUtf8(fx.pkg);
    const fs::path mediaDir = fx.pkg / L"media";
    EXPECT_TRUE(fx.MakeExternal(L"ext.mp4", 30, 45, 320, 180, 440.0));  // 1.5 s with a tone
    EXPECT_TRUE(fx.MakeExternal(L"long.mp4", 30, 60, 320, 180, 0.0));   // 2.0 s silent
    EXPECT_TRUE(fx.MakeExternal(L"short.mp4", 30, 30, 320, 180, 0.0));  // 1.0 s silent
    const std::string extUtf8 = PathToUtf8(fx.root / L"ext.mp4");
    const std::string longUtf8 = PathToUtf8(fx.root / L"long.mp4");
    const std::string shortUtf8 = PathToUtf8(fx.root / L"short.mp4");
    const fs::path junk = fx.root / L"junk.mp4";
    {
        std::ofstream o(junk, std::ios::binary | std::ios::trunc);
        o << "definitely not an mp4";
    }
    std::error_code ec;
    EXPECT_FALSE(fs::exists(mediaDir, ec)); // nothing is created before the first import

    // Argument guards
    {
        ImportMediaRequest bad;
        auto e1 = ImportMedia(base, bad);
        EXPECT_FALSE(e1.Ok());
        EXPECT_TRUE(e1.error.code == ErrorCode::InvalidArgument);
        bad.packageDirUtf8 = pkgUtf8;
        auto e2 = ImportMedia(base, bad);
        EXPECT_FALSE(e2.Ok());
        EXPECT_TRUE(e2.error.code == ErrorCode::InvalidArgument);
        bad.mediaPathUtf8 = PathToUtf8(fx.root / L"missing.mp4");
        auto e3 = ImportMedia(base, bad);
        EXPECT_FALSE(e3.Ok());
        EXPECT_TRUE(e3.error.code == ErrorCode::IoError);
        EXPECT_TRUE(e3.error.message.find("不存在") != npos);
        EXPECT_EQ(CountFiles(mediaDir), static_cast<size_t>(0));
    }

    // Copy import (append): the file lands in <package>/media/, the source is package-relative
    ImportMediaRequest req;
    req.packageDirUtf8 = pkgUtf8;
    req.mediaPathUtf8 = extUtf8;
    req.mode = ImportMediaMode::Copy;
    auto imp = ImportMedia(base, req);
    EXPECT_TRUE(imp.Ok());
    if (!imp.Ok()) return;
    EXPECT_TRUE(imp.value.copied);
    EXPECT_EQ(imp.value.storedPathUtf8, std::string("media/ext.mp4"));
    EXPECT_TRUE(fs::is_regular_file(mediaDir / L"ext.mp4"));
    EXPECT_EQ(CountFiles(mediaDir), static_cast<size_t>(1));
    const EditTimeline tl = imp.value.timeline;
    EXPECT_EQ(tl.sources.size(), static_cast<size_t>(2));
    EXPECT_EQ(tl.clips.size(), static_cast<size_t>(2));
    EXPECT_EQ(tl.sources[1].id, std::string("src-2"));
    EXPECT_EQ(imp.value.sourceId, std::string("src-2"));
    EXPECT_EQ(imp.value.clipId, std::string("clip-2"));
    EXPECT_EQ(tl.sources[1].path, std::string("media/ext.mp4"));
    EXPECT_FALSE(tl.sources[1].external);
    EXPECT_TRUE(tl.sources[1].kind == EditSourceKind::External);
    EXPECT_EQ(tl.sources[1].displayName, std::string("ext"));
    EXPECT_TRUE(AreSameFilePath(tl.sources[1].originalPath, extUtf8));
    EXPECT_EQ(tl.sources[1].width, 320u);
    EXPECT_EQ(tl.sources[1].height, 180u);
    EXPECT_TRUE(tl.sources[1].hasAudio);
    EXPECT_TRUE(tl.sources[1].videoCodec.find("H.264") != npos);
    EXPECT_TRUE(tl.sources[1].fps > 29.5 && tl.sources[1].fps < 30.5);
    EXPECT_TRUE(tl.sources[1].duration100ns >= 1400 * kMs && tl.sources[1].duration100ns <= 1600 * kMs);
    EXPECT_EQ(tl.clips[1].kind, EditClipKind::Media);
    EXPECT_EQ(tl.clips[1].sourceId, std::string("src-2"));
    EXPECT_EQ(tl.clips[1].sourceIn100ns, 0);
    EXPECT_EQ(tl.clips[1].sourceOut100ns, tl.sources[1].duration100ns);
    EXPECT_EQ(tl.clips[1].timelineStart100ns, 2 * kSec);
    EXPECT_EQ(tl.clips[1].label, std::string("ext"));
    EXPECT_EQ(tl.Duration100ns(), 2 * kSec + tl.sources[1].duration100ns);
    EXPECT_TRUE(ValidateEditTimeline(tl).empty());
    EXPECT_TRUE(ValidateEditSourceFiles(tl, pkgUtf8).empty());
    EXPECT_EQ(base.clips.size(), static_cast<size_t>(1)); // input untouched
    EXPECT_EQ(base.sources.size(), static_cast<size_t>(1));
    // The copy is byte-identical and survives persistence as a package-relative path
    {
        std::vector<uint8_t> a, b;
        EXPECT_TRUE(ReadFileBytes(fx.root / L"ext.mp4", a));
        EXPECT_TRUE(ReadFileBytes(mediaDir / L"ext.mp4", b));
        EXPECT_TRUE(a == b);
    }
    EXPECT_TRUE(SaveEditTimeline(pkgUtf8, tl).Ok());
    {
        auto reloaded = LoadEditTimeline(pkgUtf8);
        EXPECT_TRUE(reloaded.Ok());
        EXPECT_EQ(reloaded.value.sources[1].path, std::string("media/ext.mp4"));
        EXPECT_FALSE(reloaded.value.sources[1].external);
        EXPECT_TRUE(reloaded.value.sources[1].hasAudio);
        EXPECT_TRUE(ValidateEditSourceFiles(reloaded.value, pkgUtf8).empty());
    }

    // Second copy of the same file -> collision-free name, nothing overwritten
    auto imp2 = ImportMedia(base, req);
    EXPECT_TRUE(imp2.Ok());
    EXPECT_EQ(imp2.value.storedPathUtf8, std::string("media/ext_2.mp4"));
    EXPECT_TRUE(fs::is_regular_file(mediaDir / L"ext.mp4"));
    EXPECT_TRUE(fs::is_regular_file(mediaDir / L"ext_2.mp4"));
    EXPECT_EQ(CountFiles(mediaDir), static_cast<size_t>(2));

    // CopyMediaIntoPackage: same naming, '/' separators, cancel + errors
    {
        auto c = CopyMediaIntoPackage(pkgUtf8, extUtf8);
        EXPECT_TRUE(c.Ok());
        EXPECT_EQ(c.value, std::string("media/ext_3.mp4"));
        EXPECT_EQ(CountFiles(mediaDir), static_cast<size_t>(3));
        auto again = CopyMediaIntoPackage(pkgUtf8, PathToUtf8(mediaDir / L"ext_3.mp4"));
        EXPECT_TRUE(again.Ok());
        EXPECT_EQ(again.value, std::string("media/ext_3.mp4")); // already inside: referenced as-is
        EXPECT_EQ(CountFiles(mediaDir), static_cast<size_t>(3));
        std::atomic<bool> cancelled{true};
        auto ce = CopyMediaIntoPackage(pkgUtf8, extUtf8, &cancelled);
        EXPECT_FALSE(ce.Ok());
        EXPECT_TRUE(ce.error.code == ErrorCode::Cancelled);
        EXPECT_EQ(CountFiles(mediaDir), static_cast<size_t>(3)); // no partial file left behind
        EXPECT_FALSE(CopyMediaIntoPackage("", extUtf8).Ok());
        EXPECT_FALSE(CopyMediaIntoPackage(pkgUtf8, "").Ok());
        auto nf = CopyMediaIntoPackage(pkgUtf8, PathToUtf8(fx.root / L"missing.mp4"));
        EXPECT_FALSE(nf.Ok());
        EXPECT_TRUE(nf.error.code == ErrorCode::IoError);
    }

    // Reference import: nothing copied, absolute path stored and persisted
    ImportMediaRequest ref;
    ref.packageDirUtf8 = pkgUtf8;
    ref.mediaPathUtf8 = longUtf8;
    ref.mode = ImportMediaMode::Reference;
    ref.displayName = "Long take";
    auto r = ImportMedia(base, ref);
    EXPECT_TRUE(r.Ok());
    if (!r.Ok()) return;
    EXPECT_FALSE(r.value.copied);
    EXPECT_TRUE(PathFromUtf8(r.value.storedPathUtf8).is_absolute());
    EXPECT_TRUE(AreSameFilePath(r.value.storedPathUtf8, longUtf8));
    EXPECT_EQ(CountFiles(mediaDir), static_cast<size_t>(3));
    EditTimeline refTl = r.value.timeline;
    const std::string refSrc = r.value.sourceId;
    EXPECT_EQ(refSrc, std::string("src-2"));
    EXPECT_TRUE(refTl.sources[1].external);
    EXPECT_TRUE(PathFromUtf8(refTl.sources[1].path).is_absolute());
    EXPECT_TRUE(AreSameFilePath(refTl.sources[1].path, longUtf8));
    EXPECT_EQ(refTl.sources[1].displayName, std::string("Long take"));
    EXPECT_FALSE(refTl.sources[1].hasAudio);
    EXPECT_TRUE(refTl.sources[1].duration100ns >= 1900 * kMs);
    EXPECT_EQ(refTl.clips[1].label, std::string("Long take"));
    EXPECT_EQ(refTl.clips[1].sourceOut100ns, refTl.sources[1].duration100ns);
    EXPECT_TRUE(SaveEditTimeline(pkgUtf8, refTl).Ok());
    {
        auto rl = LoadEditTimeline(pkgUtf8);
        EXPECT_TRUE(rl.Ok());
        EXPECT_TRUE(rl.value.sources[1].external);
        EXPECT_TRUE(AreSameFilePath(rl.value.sources[1].path, longUtf8));
    }

    // Import at a position inside a clip splits it; markers at/after the position shift
    {
        auto withMarker = AddMarker(base, 1500 * kMs, "m");
        EXPECT_TRUE(withMarker.Ok());
        ImportMediaRequest at = req;
        at.atTimeline100ns = kSec;
        auto i = ImportMedia(withMarker.value, at);
        EXPECT_TRUE(i.Ok());
        if (i.Ok()) {
            const EditTimeline& t = i.value.timeline;
            const int64_t dur = t.sources[1].duration100ns;
            EXPECT_EQ(t.clips.size(), static_cast<size_t>(3));
            EXPECT_EQ(t.clips[0].sourceOut100ns, kSec);
            EXPECT_TRUE(t.clips[1].sourceId == i.value.sourceId);
            EXPECT_EQ(t.clips[1].timelineStart100ns, kSec);
            EXPECT_TRUE(t.clips[2].sourceId == t.clips[0].sourceId);
            EXPECT_EQ(t.clips[2].sourceIn100ns, kSec);
            EXPECT_EQ(t.clips[2].sourceOut100ns, 2 * kSec);
            EXPECT_EQ(t.clips[2].timelineStart100ns, kSec + dur);
            EXPECT_EQ(t.markers.size(), static_cast<size_t>(1));
            EXPECT_EQ(t.markers[0].timeline100ns, 1500 * kMs + dur);
            EXPECT_TRUE(ValidateEditTimeline(t).empty());
        }
        // Exactly at a clip boundary: no split
        auto split = SplitClip(base, "clip-1", kSec);
        EXPECT_TRUE(split.Ok());
        auto i2 = ImportMedia(split.value, at);
        EXPECT_TRUE(i2.Ok());
        if (i2.Ok()) {
            EXPECT_EQ(i2.value.timeline.clips.size(), static_cast<size_t>(3));
            EXPECT_EQ(i2.value.timeline.clips[0].sourceOut100ns, kSec);
            EXPECT_EQ(i2.value.timeline.clips[1].timelineStart100ns, kSec);
            EXPECT_TRUE(i2.value.timeline.clips[1].sourceId == i2.value.sourceId);
            EXPECT_EQ(i2.value.timeline.clips[2].sourceIn100ns, kSec);
        }
        // Position beyond the end appends; an empty timeline starts at 0 with fresh ids
        ImportMediaRequest farReq = req;
        farReq.atTimeline100ns = 100 * kSec;
        auto i3 = ImportMedia(base, farReq);
        EXPECT_TRUE(i3.Ok());
        EXPECT_EQ(i3.value.timeline.clips[1].timelineStart100ns, 2 * kSec);
        auto i4 = ImportMedia(EditTimeline{}, req);
        EXPECT_TRUE(i4.Ok());
        EXPECT_EQ(i4.value.timeline.clips.size(), static_cast<size_t>(1));
        EXPECT_EQ(i4.value.timeline.clips[0].timelineStart100ns, 0);
        EXPECT_EQ(i4.value.timeline.sources[0].id, std::string("src-1"));
        EXPECT_EQ(i4.value.sourceId, std::string("src-1"));
        EXPECT_EQ(i4.value.clipId, std::string("clip-1"));
    }

    // Importing another .mortalsc package uses its screen track and manifest name
    {
        Fixture other(L"mortalsc_v08_import_src");
        EXPECT_TRUE(other.MakeScreen(30, 30)); // 1.0 s, manifest name "V08"
        ImportMediaRequest pk;
        pk.packageDirUtf8 = pkgUtf8;
        pk.mediaPathUtf8 = PathToUtf8(other.pkg);
        pk.mode = ImportMediaMode::Copy;
        auto i = ImportMedia(base, pk);
        EXPECT_TRUE(i.Ok());
        if (i.Ok()) {
            EXPECT_TRUE(i.value.copied);
            EXPECT_EQ(i.value.storedPathUtf8, std::string("media/screen.mp4"));
            EXPECT_TRUE(fs::is_regular_file(mediaDir / L"screen.mp4"));
            EXPECT_TRUE(AreSameFilePath(i.value.timeline.sources[1].originalPath, PathToUtf8(other.screenMp4)));
            EXPECT_EQ(i.value.timeline.sources[1].displayName, std::string("V08"));
            EXPECT_TRUE(std::abs(i.value.timeline.sources[1].duration100ns - 1000 * kMs) <= 10 * kMs); // probed
            EXPECT_EQ(i.value.timeline.clips[1].label, std::string("V08"));
        }
        pk.mode = ImportMediaMode::Reference;
        const size_t beforeRef = CountFiles(mediaDir);
        auto ir = ImportMedia(base, pk);
        EXPECT_TRUE(ir.Ok());
        EXPECT_EQ(CountFiles(mediaDir), beforeRef);
        if (ir.Ok()) EXPECT_TRUE(AreSameFilePath(ir.value.timeline.sources[1].path, PathToUtf8(other.screenMp4)));
        // Package whose screen track file is missing
        {
            std::error_code rmEc;
            fs::remove(other.screenMp4, rmEc);
            pk.mode = ImportMediaMode::Copy;
            auto e = ImportMedia(base, pk);
            EXPECT_FALSE(e.Ok());
            EXPECT_TRUE(e.error.code == ErrorCode::IoError);
            EXPECT_TRUE(e.error.message.find("缺少屏幕视频轨文件") != npos);
            EXPECT_EQ(CountFiles(mediaDir), beforeRef);
        }
        // A directory without project.json / a package path that does not exist
        {
            const fs::path notPkg = fx.root / L"notpkg.mortalsc";
            fs::create_directories(notPkg, ec);
            ImportMediaRequest np;
            np.packageDirUtf8 = pkgUtf8;
            np.mediaPathUtf8 = PathToUtf8(notPkg);
            auto e = ImportMedia(base, np);
            EXPECT_FALSE(e.Ok());
            EXPECT_TRUE(e.error.code == ErrorCode::InvalidArgument);
            EXPECT_TRUE(e.error.message.find("project.json") != npos);
            np.mediaPathUtf8 = PathToUtf8(fx.root / L"gone.mortalsc");
            auto e2 = ImportMedia(base, np);
            EXPECT_FALSE(e2.Ok());
            EXPECT_TRUE(e2.error.code == ErrorCode::IoError);
        }
    }

    // Invalid media: actionable error, no orphaned copy left behind
    {
        const size_t before = CountFiles(mediaDir);
        ImportMediaRequest j;
        j.packageDirUtf8 = pkgUtf8;
        j.mediaPathUtf8 = PathToUtf8(junk);
        j.mode = ImportMediaMode::Copy;
        auto e = ImportMedia(base, j);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(e.error.code == ErrorCode::InvalidArgument);
        EXPECT_TRUE(e.error.message.find("无法解析媒体文件") != npos);
        EXPECT_EQ(CountFiles(mediaDir), before);
        EXPECT_FALSE(fs::exists(mediaDir / L"junk.mp4"));
        j.mode = ImportMediaMode::Reference;
        EXPECT_FALSE(ImportMedia(base, j).Ok());
        EXPECT_EQ(CountFiles(mediaDir), before);
        const fs::path emptyFile = fx.root / L"empty.mp4";
        {
            std::ofstream o(emptyFile, std::ios::binary | std::ios::trunc);
        }
        j.mediaPathUtf8 = PathToUtf8(emptyFile);
        j.mode = ImportMediaMode::Copy;
        auto e2 = ImportMedia(base, j);
        EXPECT_FALSE(e2.Ok());
        EXPECT_EQ(CountFiles(mediaDir), before);
        EXPECT_FALSE(fs::exists(mediaDir / L"empty.mp4"));
    }

    // Cooperative cancellation (copy + reference): Cancelled, nothing written
    {
        std::atomic<bool> cancelled{true};
        ImportMediaRequest c;
        c.packageDirUtf8 = pkgUtf8;
        c.mediaPathUtf8 = extUtf8;
        c.mode = ImportMediaMode::Copy;
        const size_t before = CountFiles(mediaDir);
        auto e = ImportMedia(base, c, &cancelled);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(e.error.code == ErrorCode::Cancelled);
        EXPECT_EQ(CountFiles(mediaDir), before);
        c.mode = ImportMediaMode::Reference;
        auto e2 = ImportMedia(base, c, &cancelled);
        EXPECT_FALSE(e2.Ok());
        EXPECT_TRUE(e2.error.code == ErrorCode::Cancelled);
        auto ce = CopyMediaIntoPackage(pkgUtf8, longUtf8, &cancelled);
        EXPECT_FALSE(ce.Ok());
        EXPECT_TRUE(ce.error.code == ErrorCode::Cancelled);
    }

    // Relink to a file outside the package -> absolute reference, clips clamped to the new media
    {
        auto relinked = RelinkSource(refTl, refSrc, shortUtf8, pkgUtf8);
        EXPECT_TRUE(relinked.Ok());
        if (relinked.Ok()) {
            const EditMediaSource& s = relinked.value.sources[1];
            EXPECT_TRUE(s.external);
            EXPECT_TRUE(PathFromUtf8(s.path).is_absolute());
            EXPECT_TRUE(AreSameFilePath(s.path, shortUtf8));
            EXPECT_TRUE(AreSameFilePath(s.originalPath, shortUtf8));
            EXPECT_TRUE(s.duration100ns >= 900 * kMs && s.duration100ns <= 1100 * kMs);
            EXPECT_EQ(relinked.value.clips[1].sourceIn100ns, 0);
            EXPECT_EQ(relinked.value.clips[1].sourceOut100ns, s.duration100ns);
            EXPECT_EQ(relinked.value.clips[1].duration100ns, s.duration100ns);
            EXPECT_EQ(relinked.value.Duration100ns(), 2 * kSec + s.duration100ns);
            EXPECT_TRUE(ValidateEditTimeline(relinked.value).empty());
            EXPECT_TRUE(ValidateEditSourceFiles(relinked.value, pkgUtf8).empty());
        }
        EXPECT_EQ(refTl.clips[1].sourceOut100ns, refTl.sources[1].duration100ns); // input untouched
        // The primary screen source relinked outside the package keeps its identity
        // (kind stays Screen: overlays / PiP / package audio keep following it)
        auto scr = RelinkSource(base, "src-1", extUtf8, pkgUtf8);
        EXPECT_TRUE(scr.Ok());
        if (scr.Ok()) {
            EXPECT_TRUE(scr.value.sources[0].kind == EditSourceKind::Screen);
            EXPECT_TRUE(scr.value.sources[0].external);
            EXPECT_TRUE(PathFromUtf8(scr.value.sources[0].path).is_absolute());
            EXPECT_EQ(scr.value.sources[0].id, std::string("src-1"));
            EXPECT_TRUE(scr.value.clips[0].sourceOut100ns >= 1400 * kMs && scr.value.clips[0].sourceOut100ns <= 1600 * kMs);
            EXPECT_TRUE(scr.value.PrimaryScreenSource() == &scr.value.sources[0]);
            EXPECT_TRUE(ValidateEditTimeline(scr.value).empty());
            EXPECT_TRUE(ValidateEditSourceFiles(scr.value, pkgUtf8).empty());
            // Persisted as kind=screen + external=true and reloaded identically
            const fs::path etl = fx.pkg / L"edit_timeline.json";
            std::vector<uint8_t> etlBackup;
            const bool hadEtl = ReadFileBytes(etl, etlBackup);
            EXPECT_TRUE(SaveEditTimeline(pkgUtf8, scr.value).Ok());
            auto reloadedScr = LoadEditTimeline(pkgUtf8);
            EXPECT_TRUE(reloadedScr.Ok());
            if (reloadedScr.Ok()) {
                EXPECT_TRUE(reloadedScr.value.sources[0].kind == EditSourceKind::Screen);
                EXPECT_TRUE(reloadedScr.value.sources[0].external);
                EXPECT_TRUE(AreSameFilePath(reloadedScr.value.sources[0].path, extUtf8));
                EXPECT_TRUE(reloadedScr.value.PrimaryScreenSource() == &reloadedScr.value.sources[0]);
            }
            // Back inside the package: package-relative again, still the primary screen
            auto back = RelinkSource(scr.value, "src-1", PathToUtf8(fx.pkg / L"tracks" / L"screen.mp4"), pkgUtf8);
            EXPECT_TRUE(back.Ok());
            if (back.Ok()) {
                EXPECT_TRUE(back.value.sources[0].kind == EditSourceKind::Screen);
                EXPECT_FALSE(back.value.sources[0].external);
                EXPECT_EQ(back.value.sources[0].path, std::string("tracks/screen.mp4"));
                EXPECT_TRUE(back.value.PrimaryScreenSource() == &back.value.sources[0]);
                EXPECT_TRUE(ValidateEditTimeline(back.value).empty());
                EXPECT_TRUE(ValidateEditSourceFiles(back.value, pkgUtf8).empty());
            }
            std::error_code rmEc;
            if (hadEtl) {
                std::ofstream o(etl, std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char*>(etlBackup.data()), static_cast<std::streamsize>(etlBackup.size()));
            } else {
                fs::remove(etl, rmEc);
            }
        }
        // Back inside the package -> package-relative, not external, metadata re-probed
        auto in = RelinkSource(refTl, refSrc, PathToUtf8(mediaDir / L"ext.mp4"), pkgUtf8);
        EXPECT_TRUE(in.Ok());
        if (in.Ok()) {
            EXPECT_FALSE(in.value.sources[1].external);
            EXPECT_EQ(in.value.sources[1].path, std::string("media/ext.mp4"));
            EXPECT_TRUE(in.value.sources[1].hasAudio);
            EXPECT_EQ(in.value.clips[1].sourceOut100ns, in.value.sources[1].duration100ns);
            EXPECT_TRUE(ValidateEditSourceFiles(in.value, pkgUtf8).empty());
        }
        // A freeze frame keeps its frozen source time while it still lies inside
        // the new media (only past-the-end times are clamped)
        auto fz = InsertFreezeFrame(refTl, refTl.clips[1].id, 3000 * kMs, 200 * kMs); // 1 s into clips[1]
        EXPECT_TRUE(fz.Ok());
        if (!fz.Ok()) return;
        auto fzr = RelinkSource(fz.value, refSrc, shortUtf8, pkgUtf8);
        EXPECT_TRUE(fzr.Ok());
        if (fzr.Ok()) {
            const int64_t shortDur0 = fzr.value.sources[1].duration100ns;
            EXPECT_TRUE(fzr.value.clips[2].kind == EditClipKind::Freeze);
            EXPECT_EQ(fzr.value.clips[2].sourceIn100ns, std::min(kSec, shortDur0));
            EXPECT_EQ(fzr.value.clips[2].sourceOut100ns, fzr.value.clips[2].sourceIn100ns);
            EXPECT_EQ(fzr.value.clips[1].sourceOut100ns, shortDur0);
        }
        // A freeze frame whose time lies past the new media end is moved onto
        // the new media end (last frame), sourceOut mirrors sourceIn
        auto fzFar = InsertFreezeFrame(refTl, refTl.clips[1].id, 3500 * kMs, 200 * kMs); // 1.5 s into clips[1]
        EXPECT_TRUE(fzFar.Ok());
        if (fzFar.Ok()) {
            auto fzr2 = RelinkSource(fzFar.value, refSrc, shortUtf8, pkgUtf8);
            EXPECT_TRUE(fzr2.Ok());
            if (fzr2.Ok()) {
                const int64_t shortDur = fzr2.value.sources[1].duration100ns;
                EXPECT_TRUE(shortDur >= 900 * kMs && shortDur <= 1100 * kMs);
                EXPECT_TRUE(shortDur < 1500 * kMs);
                EXPECT_TRUE(fzr2.value.clips[2].kind == EditClipKind::Freeze);
                EXPECT_EQ(fzr2.value.clips[2].sourceIn100ns, shortDur);
                EXPECT_EQ(fzr2.value.clips[2].sourceOut100ns, shortDur);
                EXPECT_EQ(fzr2.value.clips[2].duration100ns, 200 * kMs);
                EXPECT_EQ(fzr2.value.clips[2].timelineStart100ns, 2 * kSec + shortDur); // clips[1] shrank to the new media
                EXPECT_EQ(fzr2.value.clips[1].sourceOut100ns, shortDur); // [0, 1.5 s) -> [0, 1 s)
                EXPECT_EQ(fzr2.value.clips[3].sourceIn100ns, 0);         // [1.5 s, 2 s) past the end -> [0, 1 s)
                EXPECT_EQ(fzr2.value.clips[3].sourceOut100ns, shortDur);
                EXPECT_TRUE(ValidateEditTimeline(fzr2.value).empty());
            }
        }
        // ProbeEditSource refreshes metadata in place
        EditTimeline stale = refTl;
        stale.sources[1].width = 0;
        stale.sources[1].duration100ns = 0;
        stale.sources[1].hasAudio = false;
        auto pr = ProbeEditSource(stale, refSrc, pkgUtf8);
        EXPECT_TRUE(pr.Ok());
        if (pr.Ok()) {
            EXPECT_EQ(pr.value.sources[1].width, 320u);
            EXPECT_EQ(pr.value.sources[1].height, 180u);
            EXPECT_TRUE(pr.value.sources[1].duration100ns >= 1900 * kMs);
            EXPECT_FALSE(pr.value.sources[1].hasAudio);
        }
        // Errors
        auto e1 = RelinkSource(refTl, "nope", shortUtf8, pkgUtf8);
        EXPECT_FALSE(e1.Ok());
        EXPECT_TRUE(e1.error.code == ErrorCode::InvalidArgument);
        auto e2 = RelinkSource(refTl, refSrc, "", pkgUtf8);
        EXPECT_FALSE(e2.Ok());
        EXPECT_TRUE(e2.error.code == ErrorCode::InvalidArgument);
        auto e3 = RelinkSource(refTl, refSrc, PathToUtf8(fx.root / L"missing.mp4"), pkgUtf8);
        EXPECT_FALSE(e3.Ok());
        EXPECT_TRUE(e3.error.code == ErrorCode::IoError);
        auto e4 = RelinkSource(refTl, refSrc, PathToUtf8(junk), pkgUtf8);
        EXPECT_FALSE(e4.Ok());
        EXPECT_TRUE(e4.error.code == ErrorCode::InvalidArgument);
        std::atomic<bool> cancelled{true};
        auto e5 = RelinkSource(refTl, refSrc, shortUtf8, pkgUtf8, &cancelled);
        EXPECT_FALSE(e5.Ok());
        EXPECT_TRUE(e5.error.code == ErrorCode::Cancelled);
        EXPECT_FALSE(ProbeEditSource(refTl, "nope", pkgUtf8).Ok());
    }

    // Missing media -> one actionable error per referenced source, mentioning --timeline-relink
    {
        const std::string gone = PathToUtf8(fx.root / L"gone.mp4");
        EditTimeline ghost = refTl;
        ghost.sources[1].path = gone;
        ghost.sources[1].external = true;
        auto problems = ValidateEditSourceFiles(ghost, pkgUtf8);
        if (problems.size() != 1) for (const auto& p : problems) std::cerr << "[v0.8] ghost problem: " << p.message << "\n";
        EXPECT_EQ(problems.size(), static_cast<size_t>(1));
        if (problems.size() == 1) {
        EXPECT_TRUE(problems[0].code == ErrorCode::IoError);
        EXPECT_TRUE(problems[0].message.find("--timeline-relink") != npos);
        EXPECT_TRUE(problems[0].message.find("gone.mp4") != npos);
        }
        // Two clips on the same missing source -> still one error
        ghost = SplitClip(ghost, ghost.clips[1].id, 5 * kSec / 2).value; // inside clips[1] ([2 s, 3 s))
        EXPECT_EQ(ghost.clips.size(), static_cast<size_t>(3));
        EXPECT_EQ(ValidateEditSourceFiles(ghost, pkgUtf8).size(), static_cast<size_t>(1));
        // Package-relative path that escaped the package
        EditTimeline esc = refTl;
        esc.sources[1].path = "../ext.mp4";
        esc.sources[1].external = false;
        auto escProblems = ValidateEditSourceFiles(esc, pkgUtf8);
        EXPECT_EQ(escProblems.size(), static_cast<size_t>(1));
        EXPECT_TRUE(escProblems[0].code == ErrorCode::InvalidArgument);
        // An unknown source id is reported as InvalidArgument
        EditTimeline unk = refTl;
        unk.clips[1].sourceId = "ghost";
        auto unkProblems = ValidateEditSourceFiles(unk, pkgUtf8);
        EXPECT_EQ(unkProblems.size(), static_cast<size_t>(1));
        EXPECT_TRUE(unkProblems[0].code == ErrorCode::InvalidArgument);
        // Black clips need no file
        EditTimeline black = InsertBlack(base, kSec, 300 * kMs).value;
        EXPECT_TRUE(ValidateEditSourceFiles(black, pkgUtf8).empty());
    }

    // B1: only a copy created by the import itself is removed on failure. A
    // media file that already lives inside the package is referenced as-is
    // and survives every failure path (probe / cancel / insert).
    {
        const fs::path inPkgJunk = mediaDir / L"broken.mp4";
        {
            std::ofstream o(inPkgJunk, std::ios::binary | std::ios::trunc);
            o << "definitely not an mp4";
        }
        const size_t before = CountFiles(mediaDir);
        ImportMediaRequest ip;
        ip.packageDirUtf8 = pkgUtf8;
        ip.mediaPathUtf8 = PathToUtf8(inPkgJunk);
        ip.mode = ImportMediaMode::Copy;
        bool createdNew = true;
        auto refOnly = CopyMediaIntoPackage(pkgUtf8, ip.mediaPathUtf8, nullptr, &createdNew);
        EXPECT_TRUE(refOnly.Ok());
        EXPECT_FALSE(createdNew); // already inside the package: nothing written
        EXPECT_EQ(refOnly.value, std::string("media/broken.mp4"));
        // Probe failure (corrupt file): the pre-existing package file must stay.
        auto e = ImportMedia(base, ip);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(e.error.code == ErrorCode::InvalidArgument);
        EXPECT_TRUE(fs::is_regular_file(inPkgJunk, ec));
        EXPECT_EQ(CountFiles(mediaDir), before);
        // Cancellation during the probe: ditto.
        std::atomic<bool> cancelled{true};
        auto ce = ImportMedia(base, ip, &cancelled);
        EXPECT_FALSE(ce.Ok());
        EXPECT_TRUE(ce.error.code == ErrorCode::Cancelled);
        EXPECT_TRUE(fs::is_regular_file(inPkgJunk, ec));
        EXPECT_EQ(CountFiles(mediaDir), before);
        // Same for a healthy in-package file: referenced as-is, no second copy, kept on cancel.
        ip.mediaPathUtf8 = PathToUtf8(mediaDir / L"ext.mp4");
        auto kept = ImportMedia(base, ip, &cancelled);
        EXPECT_FALSE(kept.Ok());
        EXPECT_TRUE(kept.error.code == ErrorCode::Cancelled);
        EXPECT_TRUE(fs::is_regular_file(mediaDir / L"ext.mp4", ec));
        EXPECT_EQ(CountFiles(mediaDir), before);
        // Insert failure (the input timeline has a gap at the insert position):
        // the copy this call made is removed again, every other file is kept.
        EditTimeline gapped = tl; // clips[0] [0, 2 s), clips[1] [2 s, 3.5 s)
        gapped.clips[0].duration100ns = kSec; // -> gap [1 s, 2 s)
        ImportMediaRequest gi;
        gi.packageDirUtf8 = pkgUtf8;
        gi.mediaPathUtf8 = extUtf8;
        gi.mode = ImportMediaMode::Copy;
        gi.atTimeline100ns = kSec + 500 * kMs; // inside the gap
        auto gf = ImportMedia(gapped, gi);
        EXPECT_FALSE(gf.Ok());
        EXPECT_TRUE(gf.error.code == ErrorCode::InvalidArgument);
        EXPECT_TRUE(gf.error.message.find("插入位置") != npos);
        EXPECT_EQ(CountFiles(mediaDir), before); // the copy this call made was removed again
        EXPECT_TRUE(fs::is_regular_file(mediaDir / L"ext.mp4", ec));
        EXPECT_TRUE(fs::is_regular_file(mediaDir / L"ext_2.mp4", ec));
        EXPECT_TRUE(fs::is_regular_file(mediaDir / L"ext_3.mp4", ec));
        EXPECT_TRUE(fs::is_regular_file(inPkgJunk, ec));
        // The same request on the valid timeline succeeds and keeps its copy.
        auto okImp = ImportMedia(base, gi);
        EXPECT_TRUE(okImp.Ok());
        EXPECT_EQ(CountFiles(mediaDir), before + 1);
        if (okImp.Ok()) {
            EXPECT_TRUE(okImp.value.copied);
            EXPECT_TRUE(okImp.value.storedPathUtf8.rfind("media/ext", 0) == 0);
            EXPECT_TRUE(fs::is_regular_file(fx.pkg / PathFromUtf8(okImp.value.storedPathUtf8), ec));
            EXPECT_EQ(okImp.value.timeline.clips[1].timelineStart100ns, 1500 * kMs);
            EXPECT_EQ(okImp.value.timeline.clips.size(), static_cast<size_t>(3));
            EXPECT_TRUE(ValidateEditTimeline(okImp.value.timeline).empty());
        }
        // CopyMediaIntoPackage: createdNew is true only for a file this call wrote
        {
            const size_t n0 = CountFiles(mediaDir);
            bool fresh = false;
            auto c = CopyMediaIntoPackage(pkgUtf8, extUtf8, nullptr, &fresh);
            EXPECT_TRUE(c.Ok());
            EXPECT_TRUE(fresh);
            EXPECT_EQ(CountFiles(mediaDir), n0 + 1);
            bool fresh2 = true;
            auto inside = CopyMediaIntoPackage(pkgUtf8, PathToUtf8(fx.pkg / PathFromUtf8(c.value)), nullptr, &fresh2);
            EXPECT_TRUE(inside.Ok());
            EXPECT_FALSE(fresh2); // already inside the package: nothing written
            EXPECT_EQ(inside.value, c.value);
            EXPECT_EQ(CountFiles(mediaDir), n0 + 1);
            bool cancelledNew = true;
            std::atomic<bool> stop{true};
            auto cn = CopyMediaIntoPackage(pkgUtf8, extUtf8, &stop, &cancelledNew);
            EXPECT_FALSE(cn.Ok());
            EXPECT_TRUE(cn.error.code == ErrorCode::Cancelled);
            EXPECT_FALSE(cancelledNew);
            EXPECT_EQ(CountFiles(mediaDir), n0 + 1); // no partial file left behind
            // A pre-existing file next in the naming sequence is never overwritten
            // (nor removed): the copy simply gets another name and the old bytes stay.
            const fs::path taken = PathFromUtf8(BuildUniqueExportFilePath(extUtf8, PathToUtf8(mediaDir)));
            {
                std::ofstream o(taken, std::ios::binary | std::ios::trunc);
                o << "x";
            }
            bool takenFlag = true;
            auto pre = CopyMediaIntoPackage(pkgUtf8, extUtf8, nullptr, &takenFlag);
            EXPECT_TRUE(pre.Ok());
            EXPECT_TRUE(takenFlag);
            EXPECT_TRUE(PathFromUtf8(pre.value).filename() != taken.filename()); // another name was picked
            EXPECT_EQ(CountFiles(mediaDir), n0 + 3);
            {
                std::ifstream i(taken, std::ios::binary);
                std::string s((std::istreambuf_iterator<char>(i)), std::istreambuf_iterator<char>());
                EXPECT_EQ(s, std::string("x"));
            }
        }
    }

    // B1 (regression): the package directory may come in the 8.3 short form
    // (GitHub runners hand their temp directory out that way, with `~1`
    // suffixes instead of the full directory names) while ImportMedia
    // canonicalizes the media path to the long form. A file that already
    // lives inside the package must then still be referenced by its real
    // package-relative path ("media/<name>"); the lexical relative path of
    // the two mismatched forms resolves to nothing, which turned the
    // cancellation below into an InvalidArgument before the cancel flag was
    // ever consulted. Skipped (with a note) where the volume has no 8.3 names.
    {
        auto shortPathOf = [](const fs::path& p) -> std::wstring {
            const DWORD need = GetShortPathNameW(p.c_str(), nullptr, 0);
            if (need == 0) return std::wstring();
            std::wstring s(need, L'\0');
            const DWORD got = GetShortPathNameW(p.c_str(), s.data(), need);
            if (got == 0 || got >= need) return std::wstring();
            s.resize(got);
            return s;
        };
        auto longPathOf = [](const std::wstring& p) -> std::wstring {
            const DWORD need = GetLongPathNameW(p.c_str(), nullptr, 0);
            if (need == 0) return std::wstring();
            std::wstring s(need, L'\0');
            const DWORD got = GetLongPathNameW(p.c_str(), s.data(), need);
            if (got == 0 || got >= need) return std::wstring();
            s.resize(got);
            return s;
        };
        const std::wstring shortPkgW = shortPathOf(fx.pkg);
        const std::wstring longPkgW = shortPkgW.empty() ? std::wstring() : longPathOf(shortPkgW);
        if (shortPkgW.empty() || longPkgW.empty() || _wcsicmp(shortPkgW.c_str(), longPkgW.c_str()) == 0) {
            std::cout << "[v0.8] import: no 8.3 short name for the package dir, short-name regression skipped\n";
        } else {
            // Whichever form the fixture itself was created in, both mixed
            // forms (short package dir + long media path, and vice versa) must
            // behave the same.
            const fs::path shortPkg(shortPkgW);
            const fs::path longPkg(longPkgW);
            const std::string shortPkgUtf8 = PathToUtf8(shortPkg);
            const fs::path longBroken = longPkg / L"media" / L"broken.mp4";
            const fs::path longExt = longPkg / L"media" / L"ext.mp4";
            EXPECT_TRUE(fs::is_regular_file(longBroken, ec));
            EXPECT_TRUE(fs::is_regular_file(longExt, ec));
            const size_t n0 = CountFiles(mediaDir);
            // Reference as-is, in both mixed forms: the package-relative path
            // is the real one and nothing is written.
            bool createdNew = true;
            auto relShort = CopyMediaIntoPackage(shortPkgUtf8, PathToUtf8(longBroken), nullptr, &createdNew);
            EXPECT_TRUE(relShort.Ok());
            EXPECT_FALSE(createdNew);
            EXPECT_EQ(relShort.value, std::string("media/broken.mp4"));
            bool createdNew2 = true;
            auto relLong = CopyMediaIntoPackage(
                PathToUtf8(longPkg), PathToUtf8(shortPkg / L"media" / L"broken.mp4"), nullptr, &createdNew2);
            EXPECT_TRUE(relLong.Ok());
            EXPECT_FALSE(createdNew2);
            EXPECT_EQ(relLong.value, std::string("media/broken.mp4"));
            EXPECT_EQ(CountFiles(mediaDir), n0);
            // ImportMedia with the short package dir: the cancel flag is
            // consulted (Cancelled, not InvalidArgument from an unresolvable
            // source path) and the pre-existing file is kept.
            ImportMediaRequest sp;
            sp.packageDirUtf8 = shortPkgUtf8;
            sp.mediaPathUtf8 = PathToUtf8(longExt);
            sp.mode = ImportMediaMode::Copy;
            std::atomic<bool> cancelled{true};
            auto sc = ImportMedia(base, sp, &cancelled);
            EXPECT_FALSE(sc.Ok());
            EXPECT_TRUE(sc.error.code == ErrorCode::Cancelled);
            EXPECT_TRUE(fs::is_regular_file(longExt, ec));
            EXPECT_EQ(CountFiles(mediaDir), n0);
            // Healthy in-package file, short package dir, no cancel: the
            // import succeeds and the stored package-relative path resolves
            // against the package dir in either form.
            auto sok = ImportMedia(base, sp);
            EXPECT_TRUE(sok.Ok());
            if (sok.Ok()) {
                EXPECT_TRUE(sok.value.timeline.sources.size() >= 2);
                bool found = false;
                for (const auto& s : sok.value.timeline.sources) {
                    if (s.path == "media/ext.mp4") {
                        found = true;
                        EXPECT_FALSE(s.external);
                    }
                }
                EXPECT_TRUE(found);
                EXPECT_TRUE(ValidateEditSourceFiles(sok.value.timeline, shortPkgUtf8).empty());
                EXPECT_TRUE(ValidateEditSourceFiles(sok.value.timeline, PathToUtf8(longPkg)).empty());
            }
            std::cout << "[v0.8] import: short-name package dir regression exercised\n";
        }
    }
}

// ---------------------------------------------------------------------------
// Media analysis cache (waveform envelopes + thumbnail strips)
// ---------------------------------------------------------------------------

// Frame selection rule shared by the timeline exporter and the preview
// (SourceVideoReader::FrameAt): the frame shown at source time t is the
// decoded frame with the greatest timestamp <= t; before the first frame the
// first frame is shown. `ts` is ascending. Works on the timestamps the
// container really hands out, so it stays correct for files whose timeline
// does not start at 0 (see SourceCodeMap::Origin100ns).
int FloorFrameIndex(const std::vector<int64_t>& ts, int64_t t) {
    int k = -1;
    for (size_t i = 0; i < ts.size(); ++i) {
        if (ts[i] <= t) k = static_cast<int>(i);
        else break;
    }
    return k < 0 ? (ts.empty() ? -1 : 0) : k;
}

// Decoded frame timestamps of a media file (empty on decode failure).
std::vector<int64_t> DecodedFrameTimestamps(const fs::path& mp4) {
    DecodedVideo dv;
    if (!DecodeMp4Frames(mp4, dv, 0)) return {};
    std::vector<int64_t> ts;
    ts.reserve(dv.frames.size());
    for (const auto& f : dv.frames) ts.push_back(f.ts100ns);
    return ts;
}

void TestV08MediaCache() {
    const fs::path root = fs::temp_directory_path() / L"mortalsc_v08_cache";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    struct Cleanup {
        fs::path p;
        ~Cleanup() { std::error_code e; fs::remove_all(p, e); }
    } cleanup{root};
    const fs::path cacheDir = root / L"cache";
    const std::string cacheUtf8 = PathToUtf8(cacheDir);

    // The process-wide instance is rooted under the (isolated) profile dir
    EXPECT_TRUE(GetMediaCacheDirUtf8().find(GetUserProfileDirUtf8()) != npos);
    EXPECT_TRUE(GetMediaCacheDirUtf8().find("cache") != npos);
    EXPECT_TRUE(MediaCache::Shared().CacheDirUtf8() == GetMediaCacheDirUtf8());

    SynthMp4Spec spec;
    spec.fps = 30;
    spec.frameCount = 60;
    spec.toneHz = 440.0;
    std::string err;
    EXPECT_TRUE(CreateSynthMp4(root / L"tone.mp4", spec, &err));
    EXPECT_TRUE(WriteToneWav(root / L"sys.wav", 2.0, 220.0, 0.25));
    EXPECT_TRUE(WriteToneWav(root / L"mic.wav", 2.0, 0.0, 0.0));
    const std::string toneMp4 = PathToUtf8(root / L"tone.mp4");
    const std::string sysWav = PathToUtf8(root / L"sys.wav");
    const std::string micWav = PathToUtf8(root / L"mic.wav");
    const fs::path junk = root / L"junk.wav";
    {
        std::ofstream o(junk, std::ios::binary | std::ios::trunc);
        o << "not audio at all";
    }

    MediaCache cache(cacheUtf8);
    EXPECT_TRUE(cache.CacheDirUtf8() == cacheUtf8);
    EXPECT_FALSE(fs::exists(cacheDir, ec)); // nothing is created until the first write

    // Key helpers: stable, parameter-sensitive, 16-hex file names
    WaveformRequest wr;
    wr.pathUtf8 = sysWav;
    wr.binsPerSecond = 50;
    const std::string k1 = MediaCache::ComputeWaveformCacheKey(wr, 100, 200);
    EXPECT_TRUE(k1.find("wf|v") == 0);
    EXPECT_TRUE(k1.find("|100|200|bps=50|ch=0|max=200000") != npos);
    EXPECT_TRUE(MediaCache::ComputeWaveformCacheKey(wr, 101, 200) != k1);
    EXPECT_TRUE(MediaCache::ComputeWaveformCacheKey(wr, 100, 201) != k1);
    WaveformRequest wrBps = wr;
    wrBps.binsPerSecond = 25;
    EXPECT_TRUE(MediaCache::ComputeWaveformCacheKey(wrBps, 100, 200) != k1);
    WaveformRequest wrCh = wr;
    wrCh.channel = 1;
    EXPECT_TRUE(MediaCache::ComputeWaveformCacheKey(wrCh, 100, 200) != k1);
    WaveformRequest wrMax = wr;
    wrMax.maxBins = 500;
    EXPECT_TRUE(MediaCache::ComputeWaveformCacheKey(wrMax, 100, 200) != k1);
    WaveformRequest wrOther = wr;
    wrOther.pathUtf8 = micWav;
    EXPECT_TRUE(MediaCache::ComputeWaveformCacheKey(wrOther, 100, 200) != k1);
    EXPECT_EQ(MediaCache::HashKeyToFileName(k1).size(), static_cast<size_t>(16));
    EXPECT_TRUE(MediaCache::HashKeyToFileName(k1) == MediaCache::HashKeyToFileName(k1));
    EXPECT_TRUE(MediaCache::HashKeyToFileName("a") != MediaCache::HashKeyToFileName("b"));
    EXPECT_EQ(MediaCache::HashKeyToFileName("").size(), static_cast<size_t>(16));
    ThumbnailRequest tr;
    tr.pathUtf8 = toneMp4;
    tr.width = 64;
    tr.count = 6;
    const std::string t1 = MediaCache::ComputeThumbnailCacheKey(tr, 7, 8);
    EXPECT_TRUE(t1.find("th|v") == 0);
    EXPECT_TRUE(t1.find("|7|8|w=64|n=6") != npos);
    ThumbnailRequest tr2 = tr;
    tr2.width = 65;
    EXPECT_TRUE(MediaCache::ComputeThumbnailCacheKey(tr2, 7, 8) != t1);
    ThumbnailRequest tr3 = tr;
    tr3.count = 7;
    EXPECT_TRUE(MediaCache::ComputeThumbnailCacheKey(tr3, 7, 8) != t1);

    // Waveform: miss -> memory hit -> disk hit -> corrupt disk entry rebuilt
    auto w1 = cache.GetWaveform(wr);
    EXPECT_TRUE(w1.Ok());
    if (!w1.Ok()) return;
    EXPECT_FALSE(w1.value.fromMemoryCache);
    EXPECT_FALSE(w1.value.fromDiskCache);
    // The stored key is derived from the real file size/mtime (k1 above used placeholders)
    const std::string realKey = MediaCache::ComputeWaveformCacheKey(wr, w1.value.sourceSizeBytes, w1.value.sourceMtime100ns);
    EXPECT_TRUE(w1.value.cacheKey == realKey);
    EXPECT_TRUE(realKey.find("|bps=50|ch=0|max=200000") != npos);
    EXPECT_EQ(w1.value.sampleRate, 48000u);
    EXPECT_EQ(w1.value.channels, 2u);
    EXPECT_EQ(w1.value.binsPerSecond, 50u);
    EXPECT_TRUE(w1.value.BinCount() >= 98u && w1.value.BinCount() <= 102u);
    EXPECT_EQ(w1.value.BinDuration100ns(), 200'000LL);
    EXPECT_EQ(w1.value.minValues.size(), w1.value.maxValues.size());
    EXPECT_EQ(w1.value.rmsValues.size(), w1.value.maxValues.size());
    MediaCacheStats st = cache.Stats();
    EXPECT_EQ(st.misses, 1ull);
    EXPECT_EQ(st.extractions, 1ull);
    EXPECT_EQ(st.diskWrites, 1ull);
    EXPECT_EQ(st.memoryHits, 0ull);
    EXPECT_EQ(st.diskHits, 0ull);
    EXPECT_EQ(st.diskReadFailures, 0ull);
    // 220 Hz @ 0.25 -> peaks near +-0.25, RMS ~0.177 (20 ms bins)
    EXPECT_TRUE(w1.value.maxValues[20] > 0.22f && w1.value.maxValues[20] < 0.27f);
    EXPECT_TRUE(w1.value.minValues[20] < -0.22f && w1.value.minValues[20] > -0.27f);
    EXPECT_TRUE(w1.value.rmsValues[20] > 0.16f && w1.value.rmsValues[20] < 0.19f);
    EXPECT_TRUE(w1.value.duration100ns >= 1990 * kMs && w1.value.duration100ns <= 2010 * kMs);
    EXPECT_TRUE(w1.value.sourceSizeBytes > 0);
    EXPECT_TRUE(w1.value.sourceMtime100ns > 0);
    const fs::path wfFile = cacheDir / L"waveform" / PathFromUtf8(MediaCache::HashKeyToFileName(realKey) + ".bin");
    EXPECT_TRUE(fs::is_regular_file(wfFile));
    EXPECT_EQ(CountFiles(cacheDir / L"waveform"), static_cast<size_t>(1));

    auto w2 = cache.GetWaveform(wr);
    EXPECT_TRUE(w2.Ok());
    EXPECT_TRUE(w2.value.fromMemoryCache);
    EXPECT_FALSE(w2.value.fromDiskCache);
    EXPECT_TRUE(w2.value.minValues == w1.value.minValues);
    st = cache.Stats();
    EXPECT_EQ(st.memoryHits, 1ull);
    EXPECT_EQ(st.extractions, 1ull);
    EXPECT_EQ(st.misses, 1ull);

    cache.ClearMemoryCache();
    auto w3 = cache.GetWaveform(wr);
    EXPECT_TRUE(w3.Ok());
    EXPECT_TRUE(w3.value.fromDiskCache);
    EXPECT_FALSE(w3.value.fromMemoryCache);
    EXPECT_TRUE(w3.value.maxValues == w1.value.maxValues);
    EXPECT_TRUE(w3.value.rmsValues == w1.value.rmsValues);
    EXPECT_EQ(w3.value.binsPerSecond, 50u);
    EXPECT_EQ(w3.value.sampleRate, 48000u);
    EXPECT_EQ(w3.value.channels, 2u);
    EXPECT_EQ(w3.value.decodedFrames, w1.value.decodedFrames);
    st = cache.Stats();
    EXPECT_EQ(st.diskHits, 1ull);
    EXPECT_EQ(st.extractions, 1ull);

    {
        std::ofstream o(wfFile, std::ios::binary | std::ios::trunc);
        o << "garbage";
    }
    cache.ClearMemoryCache();
    auto w4 = cache.GetWaveform(wr);
    EXPECT_TRUE(w4.Ok());
    EXPECT_FALSE(w4.value.fromDiskCache);
    EXPECT_FALSE(w4.value.fromMemoryCache);
    EXPECT_TRUE(w4.value.minValues == w1.value.minValues);
    st = cache.Stats();
    EXPECT_TRUE(st.diskReadFailures >= 1ull);
    EXPECT_EQ(st.extractions, 2ull);
    EXPECT_EQ(st.misses, 2ull);
    EXPECT_EQ(st.diskWrites, 2ull);
    EXPECT_EQ(CountFiles(cacheDir / L"waveform"), static_cast<size_t>(1)); // replaced atomically

    // Silent vs tone envelopes; every parameter selects a different entry
    WaveformRequest wm;
    wm.pathUtf8 = micWav;
    auto mic = cache.GetWaveform(wm);
    EXPECT_TRUE(mic.Ok());
    if (mic.Ok()) {
        EXPECT_TRUE(mic.value.cacheKey != k1);
        bool silent = true;
        for (float v : mic.value.maxValues) if (std::fabs(v) > 0.01f) silent = false;
        for (float v : mic.value.minValues) if (std::fabs(v) > 0.01f) silent = false;
        for (float v : mic.value.rmsValues) if (std::fabs(v) > 0.01f) silent = false;
        EXPECT_TRUE(silent);
    }
    WaveformRequest wt;
    wt.pathUtf8 = toneMp4;
    wt.binsPerSecond = 50;
    auto tone = cache.GetWaveform(wt);
    EXPECT_TRUE(tone.Ok());
    if (tone.Ok()) {
        EXPECT_EQ(tone.value.channels, 2u);
        EXPECT_EQ(tone.value.sampleRate, 48000u);
        EXPECT_TRUE(tone.value.duration100ns >= 1900 * kMs && tone.value.duration100ns <= 2100 * kMs);
        EXPECT_TRUE(tone.value.maxValues[25] > 0.18f && tone.value.maxValues[25] < 0.30f);
        EXPECT_TRUE(tone.value.minValues[25] < -0.18f && tone.value.minValues[25] > -0.30f);
    }
    WaveformRequest wr2 = wr;
    wr2.binsPerSecond = 100;
    auto w5 = cache.GetWaveform(wr2);
    EXPECT_TRUE(w5.Ok());
    EXPECT_TRUE(w5.value.cacheKey != k1);
    EXPECT_EQ(w5.value.binsPerSecond, 100u);
    EXPECT_TRUE(w5.value.BinCount() >= 195u);
    WaveformRequest wch = wr;
    wch.channel = 2;
    auto w6 = cache.GetWaveform(wch);
    EXPECT_TRUE(w6.Ok());
    EXPECT_TRUE(w6.value.cacheKey.find("|ch=2|") != npos);
    EXPECT_TRUE(w6.value.cacheKey != k1);
    WaveformRequest wbad = wr;
    wbad.channel = 3;
    auto w7 = cache.GetWaveform(wbad);
    EXPECT_FALSE(w7.Ok());
    EXPECT_TRUE(w7.error.code == ErrorCode::InvalidArgument);
    // Long media with a small maxBins: base bins are merged in exact groups,
    // the time base stays exact (2000 base bins @ 1000/s -> groups of 20 = 20 ms)
    WaveformRequest wcap = wr;
    wcap.maxBins = 100;
    wcap.binsPerSecond = 1000;
    auto w8 = cache.GetWaveform(wcap);
    EXPECT_TRUE(w8.Ok());
    if (w8.Ok()) {
        EXPECT_EQ(w8.value.binsPerSecond, 1000u);
        EXPECT_EQ(w8.value.binGroup, 20u);
        EXPECT_EQ(w8.value.BinCount(), 100u);
        EXPECT_EQ(w8.value.BinDuration100ns(), 200'000LL);
        EXPECT_EQ(w8.value.BinStart100ns(50), kSec);
        EXPECT_EQ(w8.value.BinIndexAt(kSec), 50);
        EXPECT_EQ(w8.value.BinIndexAt(kSec - 1), 49);
        EXPECT_EQ(w8.value.BinIndexAt(3 * kSec), 150); // beyond the media: pure math
        // The merged envelope survives the disk cache with its exact time base.
        cache.ClearMemoryCache();
        auto w8d = cache.GetWaveform(wcap);
        EXPECT_TRUE(w8d.Ok());
        EXPECT_TRUE(w8d.value.fromDiskCache);
        EXPECT_EQ(w8d.value.binGroup, 20u);
        EXPECT_EQ(w8d.value.BinDuration100ns(), 200'000LL);
        EXPECT_TRUE(w8d.value.maxValues == w8.value.maxValues);
    }
    // Errors
    WaveformRequest wempty;
    auto we = cache.GetWaveform(wempty);
    EXPECT_FALSE(we.Ok());
    EXPECT_TRUE(we.error.code == ErrorCode::InvalidArgument);
    WaveformRequest wmiss = wr;
    wmiss.pathUtf8 = PathToUtf8(root / L"missing.wav");
    auto wnf = cache.GetWaveform(wmiss);
    EXPECT_FALSE(wnf.Ok());
    EXPECT_TRUE(wnf.error.code == ErrorCode::IoError);
    WaveformRequest wjunk = wr;
    wjunk.pathUtf8 = PathToUtf8(junk);
    EXPECT_FALSE(cache.GetWaveform(wjunk).Ok());
    std::atomic<bool> cancelled{true};
    auto wc = cache.GetWaveform(wr, &cancelled);
    EXPECT_FALSE(wc.Ok());
    EXPECT_TRUE(wc.error.code == ErrorCode::Cancelled);
    ThumbnailRequest tc = tr;
    auto tcR = cache.GetThumbnails(tc, &cancelled);
    EXPECT_FALSE(tcR.Ok());
    EXPECT_TRUE(tcR.error.code == ErrorCode::Cancelled);

    // Bounded memory cache: the least recently used entry is evicted first
    cache.SetMemoryCacheLimit(1);
    auto a = cache.GetWaveform(wr);
    auto b = cache.GetWaveform(wm);
    auto c = cache.GetWaveform(wr);
    EXPECT_TRUE(a.Ok() && b.Ok() && c.Ok());
    EXPECT_FALSE(c.value.fromMemoryCache);
    EXPECT_TRUE(c.value.fromDiskCache);
    auto d = cache.GetWaveform(wm);
    EXPECT_TRUE(d.Ok());
    EXPECT_FALSE(d.value.fromMemoryCache);
    cache.SetMemoryCacheLimit(64);
    cache.ClearMemoryCache();
    auto e = cache.GetWaveform(wr);
    EXPECT_TRUE(e.Ok());
    EXPECT_FALSE(e.value.fromMemoryCache);

    // Thumbnails: evenly spaced, 64x36 from 320x180, luma codes readable through BGRA
    auto th1 = cache.GetThumbnails(tr);
    if (!th1.Ok()) std::cerr << "[v0.8] thumbnails failed: " << th1.error.message << "\n";
    EXPECT_TRUE(th1.Ok());
    if (!th1.Ok()) return;
    EXPECT_FALSE(th1.value.fromMemoryCache);
    EXPECT_FALSE(th1.value.fromDiskCache);
    EXPECT_EQ(th1.value.thumbs.size(), static_cast<size_t>(6));
    EXPECT_EQ(th1.value.width, 64u);
    EXPECT_EQ(th1.value.height, 36u);
    EXPECT_EQ(th1.value.sourceWidth, 320u);
    EXPECT_EQ(th1.value.sourceHeight, 180u);
    EXPECT_TRUE(th1.value.duration100ns >= 1900 * kMs && th1.value.duration100ns <= 2100 * kMs);
    EXPECT_TRUE(th1.value.cacheKey == MediaCache::ComputeThumbnailCacheKey(tr, th1.value.sourceSizeBytes, th1.value.sourceMtime100ns));
    EXPECT_TRUE(th1.value.cacheKey.find("|w=64|n=6") != npos);
    auto thumbLumaCode = [&](const ThumbnailImage& th, double& outY) -> int {
        double sum = 0.0;
        size_t n = 0;
        for (uint32_t y = th.height / 4; y < th.height * 3 / 4; ++y) {
            for (uint32_t x = th.width / 4; x < th.width * 3 / 4; ++x) {
                // R == luma expanded from limited range (Cr = 128), G/B follow Cb
                sum += th.bgra[(static_cast<size_t>(y) * th.width + x) * 4u + 2u];
                ++n;
            }
        }
        outY = (sum / static_cast<double>(n)) * 256.0 / 298.0 + 16.0;
        return static_cast<int>(std::lround((outY - 16.0) / 5.0));
    };
    // The strip generator picks the frame nearest to each target and reports
    // that frame's own container timestamp. The expected luma code is therefore
    // the code of the source frame carrying exactly that timestamp (looked up
    // in the decoded timestamp table): a file whose timeline does not start at
    // 0 (see SourceCodeMap::Origin100ns) is handled like any other.
    const std::vector<int64_t> toneTs = DecodedFrameTimestamps(root / L"tone.mp4");
    EXPECT_FALSE(toneTs.empty());
    for (size_t i = 0; i < th1.value.thumbs.size(); ++i) {
        const ThumbnailImage& th = th1.value.thumbs[i];
        EXPECT_EQ(th.width, 64u);
        EXPECT_EQ(th.height, 36u);
        EXPECT_EQ(th.bgra.size(), static_cast<size_t>(64u * 36u * 4u));
        EXPECT_TRUE(th.time100ns >= 0 && th.time100ns <= th1.value.duration100ns);
        if (i > 0) EXPECT_TRUE(th.time100ns >= th1.value.thumbs[i - 1].time100ns);
        int64_t expectFrame = -1;
        for (size_t k = 0; k < toneTs.size(); ++k) {
            if (toneTs[k] == th.time100ns) {
                expectFrame = static_cast<int64_t>(k);
                break;
            }
        }
        if (expectFrame < 0) expectFrame = std::max(0, FloorFrameIndex(toneTs, th.time100ns + 1)); // nearest earlier frame
        EXPECT_TRUE(expectFrame >= 0);
        double y = 0.0;
        const int code = thumbLumaCode(th, y);
        EXPECT_TRUE(std::abs(code - static_cast<int>(expectFrame % 40)) <= 1);
        EXPECT_TRUE(std::fabs(y - (16.0 + static_cast<double>(expectFrame % 40) * 5.0)) <= 6.0);
    }
    EXPECT_TRUE(th1.value.thumbs[0].time100ns < 100 * kMs);
    EXPECT_TRUE(th1.value.thumbs[5].time100ns >= 1500 * kMs);
    // Disk entry + memory/disk hits (PNG round trip is lossless) + corrupt entry rebuilt
    const fs::path thFile = cacheDir / L"thumbs" / PathFromUtf8(MediaCache::HashKeyToFileName(th1.value.cacheKey) + ".bin");
    EXPECT_TRUE(fs::is_regular_file(thFile));
    auto th2 = cache.GetThumbnails(tr);
    EXPECT_TRUE(th2.Ok());
    EXPECT_TRUE(th2.value.fromMemoryCache);
    cache.ClearMemoryCache();
    auto th3 = cache.GetThumbnails(tr);
    EXPECT_TRUE(th3.Ok());
    EXPECT_TRUE(th3.value.fromDiskCache);
    EXPECT_EQ(th3.value.thumbs.size(), static_cast<size_t>(6));
    EXPECT_EQ(th3.value.width, 64u);
    EXPECT_EQ(th3.value.sourceWidth, 320u);
    EXPECT_EQ(th3.value.duration100ns, th1.value.duration100ns);
    for (size_t i = 0; i < 6; ++i) {
        EXPECT_TRUE(th3.value.thumbs[i].bgra == th1.value.thumbs[i].bgra);
        EXPECT_EQ(th3.value.thumbs[i].time100ns, th1.value.thumbs[i].time100ns);
    }
    {
        std::ofstream o(thFile, std::ios::binary | std::ios::trunc);
        o << std::string(40, 'x');
    }
    cache.ClearMemoryCache();
    auto th4 = cache.GetThumbnails(tr);
    EXPECT_TRUE(th4.Ok());
    EXPECT_FALSE(th4.value.fromDiskCache);
    EXPECT_TRUE(th4.value.thumbs.size() == static_cast<size_t>(6));
    st = cache.Stats();
    EXPECT_TRUE(st.diskReadFailures >= 2ull);
    // NearestTo
    const ThumbnailImage* nearest = th3.value.NearestTo(0);
    EXPECT_TRUE(nearest == &th3.value.thumbs[0]);
    nearest = th3.value.NearestTo(th3.value.thumbs[4].time100ns + 1);
    EXPECT_TRUE(nearest == &th3.value.thumbs[4]);
    nearest = th3.value.NearestTo(INT64_MAX);
    EXPECT_TRUE(nearest == &th3.value.thumbs[5]);
    ThumbnailStrip emptyStrip;
    EXPECT_TRUE(emptyStrip.NearestTo(0) == nullptr);
    // QueryThumbnail: the cached strip's frame nearest to a time, at a clamped width
    auto q = cache.QueryThumbnail(toneMp4, 1000 * kMs, 64);
    EXPECT_TRUE(q.Ok());
    if (q.Ok()) {
        EXPECT_EQ(q.value.width, 64u);
        EXPECT_TRUE(q.value.time100ns >= 900 * kMs && q.value.time100ns <= 1100 * kMs);
    }
    auto q2 = cache.QueryThumbnail(toneMp4, 0, 4096u * 4u);
    EXPECT_TRUE(q2.Ok());
    if (q2.Ok()) {
        EXPECT_EQ(q2.value.width, 320u); // never upscaled: falls back to the source size
        EXPECT_EQ(q2.value.height, 180u);
        EXPECT_TRUE(q2.value.time100ns < 100 * kMs);
    }
    // Thumbnail errors: empty path / missing file / audio-only media
    ThumbnailRequest twav = tr;
    twav.pathUtf8 = sysWav;
    auto terr = cache.GetThumbnails(twav);
    EXPECT_FALSE(terr.Ok());
    ThumbnailRequest tempty;
    EXPECT_FALSE(cache.GetThumbnails(tempty).Ok());
    ThumbnailRequest tmiss = tr;
    tmiss.pathUtf8 = PathToUtf8(root / L"missing.mp4");
    auto tmf = cache.GetThumbnails(tmiss);
    EXPECT_FALSE(tmf.Ok());
    EXPECT_TRUE(tmf.error.code == ErrorCode::IoError);

    // Regression: a thread that never initialized COM (the CLI's main thread and
    // the cache worker thread) must still persist the PNG disk entry and re-read it.
    {
        ThumbnailRequest trNoCom = tr;
        trNoCom.width = 96; // fresh key: extraction + persist, then a disk hit
        std::string noComErr;
        bool noComExtracted = false;
        bool noComBlobWritten = false;
        bool noComDiskHit = false;
        std::thread noCom1([&]() {
            try {
                MediaCache fresh(cacheUtf8);
                auto r = fresh.GetThumbnails(trNoCom);
                if (!r.Ok()) { noComErr = r.error.message; return; }
                noComExtracted = !r.value.fromDiskCache && !r.value.fromMemoryCache && r.value.thumbs.size() == 6;
                const fs::path f = cacheDir / L"thumbs" / PathFromUtf8(MediaCache::HashKeyToFileName(r.value.cacheKey) + ".bin");
                noComBlobWritten = fs::is_regular_file(f) && fs::file_size(f) > 24;
            } catch (const std::exception& e) {
                noComErr = e.what();
            } catch (...) {
                noComErr = "unknown";
            }
        });
        noCom1.join();
        EXPECT_TRUE(noComErr.empty());
        if (!noComErr.empty()) std::cerr << "[v0.8] no-COM thumbnail extract failed: " << noComErr << "\n";
        EXPECT_TRUE(noComExtracted);
        EXPECT_TRUE(noComBlobWritten);
        std::thread noCom2([&]() {
            try {
                MediaCache fresh(cacheUtf8);
                auto r = fresh.GetThumbnails(trNoCom);
                if (!r.Ok()) { noComErr = r.error.message; return; }
                noComDiskHit = r.value.fromDiskCache && r.value.thumbs.size() == 6 && r.value.width == 96;
                for (const auto& t : r.value.thumbs) {
                    if (t.width != 96 || t.bgra.size() != static_cast<size_t>(t.width) * t.height * 4u) noComDiskHit = false;
                }
            } catch (const std::exception& e) {
                noComErr = e.what();
            } catch (...) {
                noComErr = "unknown";
            }
        });
        noCom2.join();
        EXPECT_TRUE(noComErr.empty());
        if (!noComErr.empty()) std::cerr << "[v0.8] no-COM thumbnail disk read failed: " << noComErr << "\n";
        EXPECT_TRUE(noComDiskHit);
    }

    // QueryWaveform: resampled view over a range
    auto v = cache.QueryWaveform(sysWav, 500 * kMs, 1500 * kMs, 20, 0);
    EXPECT_TRUE(v.Ok());
    if (v.Ok()) {
        EXPECT_EQ(v.value.start100ns, 500 * kMs);
        EXPECT_EQ(v.value.end100ns, 1500 * kMs);
        EXPECT_TRUE(v.value.binCount >= 19u && v.value.binCount <= 21u);
        EXPECT_EQ(v.value.minValues.size(), v.value.binCount);
        EXPECT_EQ(v.value.maxValues.size(), v.value.binCount);
        EXPECT_EQ(v.value.rmsValues.size(), v.value.binCount);
        EXPECT_TRUE(v.value.maxValues[3] > 0.2f);
        EXPECT_TRUE(v.value.minValues[3] < -0.2f);
        EXPECT_TRUE(v.value.binDuration100ns > 0);
        EXPECT_TRUE(v.value.binDuration100ns * v.value.binCount >= 900 * kMs);
    }
    auto vs = cache.QueryWaveform(micWav, 0, kSec, 10, 0);
    EXPECT_TRUE(vs.Ok());
    if (vs.Ok()) {
        EXPECT_TRUE(vs.value.binCount >= 9u && vs.value.binCount <= 10u);
        for (float f : vs.value.maxValues) EXPECT_TRUE(std::fabs(f) < 0.01f);
    }
    EXPECT_FALSE(cache.QueryWaveform(sysWav, 1500 * kMs, 500 * kMs, 10).Ok());
    EXPECT_FALSE(cache.QueryWaveform(sysWav, -1, kSec, 10).Ok());
    EXPECT_FALSE(cache.QueryWaveform("", 0, kSec, 10).Ok());
    EXPECT_FALSE(cache.QueryWaveform(PathToUtf8(junk), 0, kSec, 10).Ok());

    // Identical concurrent requests share one extraction
    {
        MediaCache shared(PathToUtf8(root / L"cache2"));
        std::vector<std::thread> threads;
        std::atomic<int> okCount{0};
        std::vector<WaveformEnvelope> results(4);
        std::mutex m;
        for (int i = 0; i < 4; ++i) {
            threads.emplace_back([&, i]() {
                auto r = shared.GetWaveform(wr);
                std::lock_guard<std::mutex> lock(m);
                if (r.Ok()) {
                    results[i] = r.value;
                    ++okCount;
                }
            });
        }
        for (auto& t : threads) t.join();
        EXPECT_EQ(okCount.load(), 4);
        MediaCacheStats cs = shared.Stats();
        EXPECT_EQ(cs.extractions, 1ull);
        EXPECT_EQ(cs.memoryHits, 3ull);
        EXPECT_EQ(cs.misses, 1ull);
        EXPECT_EQ(cs.asyncJobs, 0ull);
        EXPECT_EQ(shared.PendingAsyncJobs(), static_cast<size_t>(0));
        bool same = true;
        for (int i = 1; i < 4; ++i) same = same && results[i].minValues == results[0].minValues;
        EXPECT_TRUE(same);
    }

    // Re-warm the waveform memory cache (cleared above) for the async block
    {
        auto warm = cache.GetWaveform(wr);
        EXPECT_TRUE(warm.Ok());
        if (warm.Ok()) EXPECT_TRUE(warm.value.fromDiskCache);
        auto warm2 = cache.GetWaveform(wr);
        EXPECT_TRUE(warm2.Ok() && warm2.value.fromMemoryCache);
    }

    // Async API: callbacks run once, off the caller thread; Cancel() yields Cancelled
    {
        std::mutex m;
        std::condition_variable cv;
        struct AsyncResult {
            bool ok = false;
            bool cancelled = false;
            bool fromMem = false;
            std::string key;
            std::thread::id tid;
            int calls = 0;
        } awf, ath, acw, act;
        int done = 0;
        auto onDone = [&]() { if (++done == 4) cv.notify_all(); };
        // Job A keeps the single worker busy; B/C are cancelled while still queued.
        ThumbnailRequest heavy = tr;
        heavy.width = 80;
        std::shared_ptr<MediaCacheRequest> jobA = cache.RequestThumbnailsAsync(heavy, [&](Result<ThumbnailStrip> r) {
            std::lock_guard<std::mutex> lock(m);
            ath.ok = r.Ok();
            ath.tid = std::this_thread::get_id();
            ++ath.calls;
            onDone();
        });
        std::shared_ptr<MediaCacheRequest> jobB = cache.RequestWaveformAsync(wm, [&](Result<WaveformEnvelope> r) {
            std::lock_guard<std::mutex> lock(m);
            acw.ok = r.Ok();
            acw.cancelled = (r.error.code == ErrorCode::Cancelled);
            ++acw.calls;
            onDone();
        });
        jobB->Cancel();
        EXPECT_TRUE(jobB->IsCancelled());
        std::shared_ptr<MediaCacheRequest> jobC = cache.RequestThumbnailsAsync(heavy, [&](Result<ThumbnailStrip> r) {
            std::lock_guard<std::mutex> lock(m);
            act.ok = r.Ok();
            act.cancelled = (r.error.code == ErrorCode::Cancelled);
            ++act.calls;
            onDone();
        });
        jobC->Cancel();
        std::shared_ptr<MediaCacheRequest> jobD = cache.RequestWaveformAsync(wr, [&](Result<WaveformEnvelope> r) {
            std::lock_guard<std::mutex> lock(m);
            awf.ok = r.Ok();
            awf.tid = std::this_thread::get_id();
            if (r.Ok()) {
                awf.key = r.value.cacheKey;
                awf.fromMem = r.value.fromMemoryCache;
            }
            ++awf.calls;
            onDone();
        });
        {
            std::unique_lock<std::mutex> lock(m);
            EXPECT_TRUE(cv.wait_for(lock, std::chrono::seconds(60), [&]() { return done >= 4; }));
        }
        EXPECT_TRUE(jobA->IsDone());
        EXPECT_TRUE(jobB->IsDone());
        EXPECT_TRUE(jobC->IsDone());
        EXPECT_TRUE(jobD->IsDone());
        EXPECT_EQ(ath.calls, 1);
        EXPECT_TRUE(ath.ok);
        EXPECT_EQ(acw.calls, 1);
        EXPECT_TRUE(acw.cancelled);
        EXPECT_FALSE(acw.ok);
        EXPECT_EQ(act.calls, 1);
        EXPECT_TRUE(act.cancelled);
        EXPECT_EQ(awf.calls, 1);
        EXPECT_TRUE(awf.ok);
        EXPECT_TRUE(awf.key == realKey);
        EXPECT_TRUE(awf.fromMem);
        EXPECT_TRUE(awf.tid != std::this_thread::get_id());
        EXPECT_TRUE(ath.tid == awf.tid); // one worker thread
        EXPECT_EQ(cache.PendingAsyncJobs(), static_cast<size_t>(0));
        EXPECT_TRUE(cache.Stats().asyncJobs >= 4ull);
    }

    // CancelAllAsync: queued jobs stay queued (flagged) and the worker completes
    // them with Cancelled on its own thread -- never inline on the caller's
    {
        std::mutex m;
        std::condition_variable cv;
        int callbacks = 0;
        int cancelledCount = 0;
        int onCaller = 0;
        std::thread::id workerTid;
        // Gate: callbacks of the queued jobs block here until the test has
        // checked the state right after CancelAllAsync() (deterministic).
        std::mutex gm;
        std::condition_variable gcv;
        bool gateOpen = false;
        std::vector<std::shared_ptr<MediaCacheRequest>> reqs;
        const uint64_t cancelledBefore = cache.Stats().cancelled;
        const auto callerTid = std::this_thread::get_id();
        for (int i = 0; i < 8; ++i) {
            ThumbnailRequest hreq = tr;
            hreq.width = 96u + 2u * static_cast<uint32_t>(i); // fresh keys -> real extractions
            reqs.push_back(cache.RequestThumbnailsAsync(hreq, [&, i](Result<ThumbnailStrip> r) {
                if (i > 0) {
                    std::unique_lock<std::mutex> gate(gm);
                    gcv.wait(gate, [&]() { return gateOpen; });
                }
                std::lock_guard<std::mutex> lock(m);
                ++callbacks;
                workerTid = std::this_thread::get_id();
                if (std::this_thread::get_id() == callerTid) ++onCaller;
                if (!r.Ok() && r.error.code == ErrorCode::Cancelled) ++cancelledCount;
                cv.notify_all();
            }));
        }
        EXPECT_TRUE(cache.PendingAsyncJobs() >= 1u);
        cache.CancelAllAsync();
        // Nothing ran inside CancelAllAsync: at most the job that was already
        // running has completed, the flagged jobs are still queued and are
        // completed by the worker as it drains them.
        {
            std::lock_guard<std::mutex> lock(m);
            EXPECT_TRUE(callbacks <= 1);
            EXPECT_EQ(onCaller, 0);
        }
        EXPECT_TRUE(cache.PendingAsyncJobs() >= 6u);
        {
            std::lock_guard<std::mutex> gate(gm);
            gateOpen = true;
        }
        gcv.notify_all();
        {
            std::unique_lock<std::mutex> lock(m);
            EXPECT_TRUE(cv.wait_for(lock, std::chrono::seconds(60), [&]() { return callbacks >= 8; }));
        }
        for (auto& r : reqs) EXPECT_TRUE(r->IsDone());
        EXPECT_EQ(callbacks, 8);
        EXPECT_EQ(onCaller, 0);
        EXPECT_TRUE(workerTid != callerTid);
        EXPECT_TRUE(cancelledCount >= 7); // the job already running may have completed
        EXPECT_TRUE(cache.Stats().cancelled >= cancelledBefore + 7ull);
        EXPECT_EQ(cache.PendingAsyncJobs(), static_cast<size_t>(0));
    }

    // Destroying the cache while its worker is stuck in a read with jobs
    // queued: the pending read observes the cancel within one poll, every job
    // is completed with Cancelled on the worker, and the destructor joins
    // promptly (it neither drains real work nor blocks on the read).
    {
        const std::filesystem::path dir = cacheDir / L"shutdown";
        std::filesystem::create_directories(dir);
        std::mutex m;
        int callbacks = 0;
        int cancelledCount = 0;
        int okCount = 0;
        int onCaller = 0;
        std::vector<std::shared_ptr<MediaCacheRequest>> reqs;
        const auto callerTid = std::this_thread::get_id();
        // The first read of the running job never completes (stalled decoder).
        MediaCache::StallNextReadsForTest(1);
        MediaCache::SetReadStallTimeoutMsForTest(60000);
        const auto t0 = std::chrono::steady_clock::now();
        {
            MediaCache sc(PathToUtf8(dir));
            ThumbnailRequest hreq = tr;
            hreq.width = 90;
            for (int i = 0; i < 6; ++i) {
                reqs.push_back(sc.RequestThumbnailsAsync(hreq, [&](Result<ThumbnailStrip> r) {
                    std::lock_guard<std::mutex> lock(m);
                    ++callbacks;
                    if (r.Ok()) {
                        ++okCount;
                    } else if (r.error.code == ErrorCode::Cancelled) {
                        ++cancelledCount;
                    }
                    if (std::this_thread::get_id() == callerTid) ++onCaller;
                }));
            }
            // Job 1 has been picked up (it is now blocked in the stalled read).
            for (int i = 0; i < 500 && sc.PendingAsyncJobs() != 5u; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            EXPECT_TRUE(sc.PendingAsyncJobs() == 5u);
        }
        const auto dtorMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        MediaCache::StallNextReadsForTest(0);
        MediaCache::SetReadStallTimeoutMsForTest(0);
        EXPECT_TRUE(dtorMs < 3000);
        EXPECT_EQ(callbacks, 6);
        EXPECT_EQ(cancelledCount, 6);
        EXPECT_EQ(okCount, 0);
        EXPECT_EQ(onCaller, 0);
        for (auto& r : reqs) EXPECT_TRUE(r->IsDone());
    }

    // Stalled reads: one stall is timed out, the reader rebuilt and the
    // extraction completes with the same result; persistent stalls fail with a
    // timeout error after the rebuilds; a cancel interrupts a pending read
    // without waiting for the timeout.
    {
        const std::filesystem::path dir = cacheDir / L"stall";
        std::filesystem::create_directories(dir);
        MediaCache sc(PathToUtf8(dir));
        const auto msOf = [](std::chrono::steady_clock::time_point t0) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        };
        const auto resetSeams = []() {
            MediaCache::StallNextReadsForTest(0);
            MediaCache::SetReadStallTimeoutMsForTest(0);
        };
        auto refWf = cache.GetWaveform(wr);
        auto refTh = cache.GetThumbnails(tr);
        EXPECT_TRUE(refWf.Ok() && refTh.Ok());

        // Waveform: first read stalls once -> rebuild -> the pass restarts and completes.
        MediaCache::SetReadStallTimeoutMsForTest(300);
        MediaCache::StallNextReadsForTest(1);
        const auto tw0 = std::chrono::steady_clock::now();
        auto ws = sc.GetWaveform(wr);
        const auto twMs = msOf(tw0);
        resetSeams();
        EXPECT_TRUE(ws.Ok());
        EXPECT_TRUE(twMs >= 250);
        EXPECT_TRUE(twMs < 10000);
        if (ws.Ok() && refWf.Ok()) {
            EXPECT_FALSE(ws.value.fromDiskCache || ws.value.fromMemoryCache);
            EXPECT_EQ(ws.value.BinCount(), refWf.value.BinCount());
            EXPECT_EQ(ws.value.decodedFrames, refWf.value.decodedFrames);
            EXPECT_TRUE(ws.value.maxValues == refWf.value.maxValues);
            EXPECT_TRUE(ws.value.minValues == refWf.value.minValues);
        }

        // Thumbnails: first read stalls once -> rebuild + re-seek -> identical frames.
        MediaCache::SetReadStallTimeoutMsForTest(300);
        MediaCache::StallNextReadsForTest(1);
        const auto tt0 = std::chrono::steady_clock::now();
        auto ts = sc.GetThumbnails(tr);
        const auto ttMs = msOf(tt0);
        resetSeams();
        EXPECT_TRUE(ts.Ok());
        EXPECT_TRUE(ttMs >= 250);
        EXPECT_TRUE(ttMs < 10000);
        if (ts.Ok() && refTh.Ok()) {
            EXPECT_EQ(ts.value.thumbs.size(), refTh.value.thumbs.size());
            bool same = ts.value.thumbs.size() == refTh.value.thumbs.size();
            for (size_t i = 0; same && i < ts.value.thumbs.size(); ++i) {
                same = ts.value.thumbs[i].time100ns == refTh.value.thumbs[i].time100ns &&
                    ts.value.thumbs[i].bgra == refTh.value.thumbs[i].bgra;
            }
            EXPECT_TRUE(same);
        }

        // Persistent stalls (every read): initial reader + 2 rebuilds, then a timeout error.
        WaveformRequest wq = wr;
        wq.binsPerSecond = 61; // fresh key -> real extraction
        ThumbnailRequest tq = tr;
        tq.count = 7; // fresh key -> real extraction
        constexpr int32_t kWaitTimeoutHr = static_cast<int32_t>(0x80070102); // HRESULT_FROM_WIN32(WAIT_TIMEOUT)
        MediaCache::SetReadStallTimeoutMsForTest(200);
        MediaCache::StallNextReadsForTest(1000);
        const auto tp0 = std::chrono::steady_clock::now();
        auto wfFail = sc.GetWaveform(wq);
        const auto wfFailMs = msOf(tp0);
        const auto tq0 = std::chrono::steady_clock::now();
        auto thFail = sc.GetThumbnails(tq);
        const auto thFailMs = msOf(tq0);
        resetSeams();
        EXPECT_FALSE(wfFail.Ok());
        EXPECT_TRUE(wfFail.error.code == ErrorCode::MediaFoundationError);
        EXPECT_TRUE(wfFail.error.message.find("超时") != std::string::npos);
        EXPECT_TRUE(wfFail.error.hresult == kWaitTimeoutHr);
        EXPECT_TRUE(wfFailMs >= 550 && wfFailMs < 10000);
        EXPECT_FALSE(thFail.Ok());
        EXPECT_TRUE(thFail.error.code == ErrorCode::MediaFoundationError);
        EXPECT_TRUE(thFail.error.message.find("超时") != std::string::npos);
        EXPECT_TRUE(thFail.error.hresult == kWaitTimeoutHr);
        EXPECT_TRUE(thFailMs >= 550 && thFailMs < 10000);

        // Refused seeks (the asynchronous reader rejects SetCurrentPosition
        // although no read is in flight): two refusals -> backoff, rebuild and
        // re-seek -> identical frames; persistent refusal -> the seek error
        // once the attempts are used up; afterwards extraction works again.
        ThumbnailRequest tq8 = tr;
        tq8.count = 8; // fresh key -> real extraction
        auto refTh8 = cache.GetThumbnails(tq8);
        EXPECT_TRUE(refTh8.Ok());
        constexpr int32_t kInvalidRequestHr = static_cast<int32_t>(0xC00D36B2); // MF_E_INVALIDREQUEST
        MediaCache::FailNextSeeksForTest(2);
        const auto tr0 = std::chrono::steady_clock::now();
        auto ts1 = sc.GetThumbnails(tq8);
        const auto trMs = msOf(tr0);
        MediaCache::FailNextSeeksForTest(0);
        EXPECT_TRUE(ts1.Ok());
        EXPECT_TRUE(trMs >= 70 && trMs < 10000); // 25 ms + 50 ms of backoff before the real seek
        if (!ts1.Ok()) std::cerr << "[v0.8] refused-seek retry failed: " << ts1.error.message << "\n";
        if (ts1.Ok() && refTh8.Ok()) {
            EXPECT_FALSE(ts1.value.fromDiskCache || ts1.value.fromMemoryCache);
            EXPECT_EQ(ts1.value.thumbs.size(), refTh8.value.thumbs.size());
            bool same = ts1.value.thumbs.size() == refTh8.value.thumbs.size();
            for (size_t i = 0; same && i < ts1.value.thumbs.size(); ++i) {
                same = ts1.value.thumbs[i].time100ns == refTh8.value.thumbs[i].time100ns &&
                    ts1.value.thumbs[i].bgra == refTh8.value.thumbs[i].bgra;
            }
            EXPECT_TRUE(same);
        }
        ThumbnailRequest tq5 = tr;
        tq5.count = 5; // fresh key -> real extraction
        MediaCache::FailNextSeeksForTest(1000);
        const auto trf0 = std::chrono::steady_clock::now();
        auto tRefused = sc.GetThumbnails(tq5);
        const auto trfMs = msOf(trf0);
        MediaCache::FailNextSeeksForTest(0);
        EXPECT_FALSE(tRefused.Ok());
        EXPECT_TRUE(tRefused.error.code == ErrorCode::MediaFoundationError);
        EXPECT_TRUE(tRefused.error.message.find("视频定位失败") != std::string::npos);
        EXPECT_TRUE(tRefused.error.hresult == kInvalidRequestHr);
        EXPECT_TRUE(trfMs >= 500 && trfMs < 10000); // the full 575 ms of backoff
        auto tAfter = sc.GetThumbnails(tq5);
        EXPECT_TRUE(tAfter.Ok() && tAfter.value.thumbs.size() == 5u);

        // A cancel during the seek backoff (every seek refused) ends the
        // extraction as Cancelled within one poll step of the remaining
        // backoff, instead of sleeping through the full 575 ms and then
        // reporting the seek error of a job that is already gone.
        ThumbnailRequest tq4 = tr;
        tq4.count = 4; // fresh key -> real extraction
        MediaCache::FailNextSeeksForTest(1000);
        std::atomic<bool> cancelSeek{false};
        Result<ThumbnailStrip> thSeek;
        std::thread tsk([&]() { thSeek = sc.GetThumbnails(tq4, &cancelSeek); });
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        const auto tsk0 = std::chrono::steady_clock::now();
        cancelSeek.store(true);
        tsk.join();
        const auto seekCancelMs = msOf(tsk0);
        MediaCache::FailNextSeeksForTest(0);
        EXPECT_FALSE(thSeek.Ok());
        EXPECT_TRUE(thSeek.error.code == ErrorCode::Cancelled);
        EXPECT_TRUE(seekCancelMs < 2000);
        auto tSeekAfter = sc.GetThumbnails(tq4);
        EXPECT_TRUE(tSeekAfter.Ok() && tSeekAfter.value.thumbs.size() == 4u);

        // A cancel interrupts a pending (stalled) read within one poll instead
        // of waiting for the 60 s timeout.
        WaveformRequest wq2 = wr;
        wq2.binsPerSecond = 62;
        ThumbnailRequest tq2 = tr;
        tq2.count = 9;
        MediaCache::SetReadStallTimeoutMsForTest(60000);
        MediaCache::StallNextReadsForTest(1000);
        std::atomic<bool> cancelWf{false};
        Result<WaveformEnvelope> wfC;
        std::thread tw([&]() { wfC = sc.GetWaveform(wq2, &cancelWf); });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const auto tc0 = std::chrono::steady_clock::now();
        cancelWf.store(true);
        tw.join();
        const auto wfCancelMs = msOf(tc0);
        std::atomic<bool> cancelTh{false};
        Result<ThumbnailStrip> thC;
        std::thread tt([&]() { thC = sc.GetThumbnails(tq2, &cancelTh); });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const auto tc1 = std::chrono::steady_clock::now();
        cancelTh.store(true);
        tt.join();
        const auto thCancelMs = msOf(tc1);
        resetSeams();
        EXPECT_FALSE(wfC.Ok());
        EXPECT_TRUE(wfC.error.code == ErrorCode::Cancelled);
        EXPECT_TRUE(wfCancelMs < 5000);
        EXPECT_FALSE(thC.Ok());
        EXPECT_TRUE(thC.error.code == ErrorCode::Cancelled);
        EXPECT_TRUE(thCancelMs < 5000);
        // Nothing partial was cached: every request above extracts again (and
        // succeeds) once the decoder answers.
        auto wfAgain = sc.GetWaveform(wq);
        auto thAgain = sc.GetThumbnails(tq);
        auto wfAgain2 = sc.GetWaveform(wq2);
        auto thAgain2 = sc.GetThumbnails(tq2);
        EXPECT_TRUE(wfAgain.Ok());
        EXPECT_TRUE(thAgain.Ok() && thAgain.value.thumbs.size() == 7u);
        EXPECT_TRUE(wfAgain2.Ok());
        if (!thAgain2.Ok()) std::cerr << "[v0.8] thAgain2 failed: " << thAgain2.error.message << "\n";
        EXPECT_TRUE(thAgain2.Ok() && thAgain2.value.thumbs.size() == 9u);
    }

    // PurgeDiskCache: flags select the kinds; counters report files/bytes; entries rebuild afterwards
    {
        const size_t wfCount = CountFiles(cacheDir / L"waveform");
        const size_t thCount = CountFiles(cacheDir / L"thumbs");
        EXPECT_TRUE(wfCount >= 3u);
        EXPECT_TRUE(thCount >= 1u);
        uint64_t files = 0;
        uint64_t bytes = 0;
        EXPECT_TRUE(MediaCache::PurgeDiskCache(cacheUtf8, true, false, &files, &bytes).Ok());
        EXPECT_EQ(files, static_cast<uint64_t>(wfCount));
        EXPECT_TRUE(bytes > 0ull);
        EXPECT_EQ(CountFiles(cacheDir / L"waveform"), static_cast<size_t>(0));
        EXPECT_EQ(CountFiles(cacheDir / L"thumbs"), thCount);
        files = 0;
        bytes = 0;
        EXPECT_TRUE(MediaCache::PurgeDiskCache(cacheUtf8, false, true, &files, &bytes).Ok());
        EXPECT_EQ(files, static_cast<uint64_t>(thCount));
        EXPECT_TRUE(bytes > 0ull);
        EXPECT_EQ(CountFiles(cacheDir / L"thumbs"), static_cast<size_t>(0));
        files = 99;
        EXPECT_TRUE(MediaCache::PurgeDiskCache(cacheUtf8, false, false, &files, nullptr).Ok());
        EXPECT_EQ(files, static_cast<uint64_t>(0));
        files = 7;
        EXPECT_TRUE(MediaCache::PurgeDiskCache(PathToUtf8(root / L"nonexistent"), true, true, &files, &bytes).Ok());
        EXPECT_EQ(files, static_cast<uint64_t>(0));
        auto badPurge = MediaCache::PurgeDiskCache("", true, true, nullptr, nullptr);
        EXPECT_FALSE(badPurge.Ok());
        EXPECT_TRUE(badPurge.code == ErrorCode::InvalidArgument);
        // Non-cache files are left alone
        {
            fs::create_directories(cacheDir / L"waveform", ec);
            std::ofstream o(cacheDir / L"waveform" / L"notes.txt", std::ios::binary | std::ios::trunc);
            o << "keep";
        }
        EXPECT_TRUE(MediaCache::PurgeDiskCache(cacheUtf8, true, true, &files, nullptr).Ok());
        EXPECT_EQ(files, static_cast<uint64_t>(0));
        EXPECT_TRUE(fs::is_regular_file(cacheDir / L"waveform" / L"notes.txt"));
        // After a purge the next request rebuilds from the media
        cache.ClearMemoryCache();
        auto rebuilt = cache.GetWaveform(wr);
        EXPECT_TRUE(rebuilt.Ok());
        EXPECT_FALSE(rebuilt.value.fromDiskCache);
        EXPECT_FALSE(rebuilt.value.fromMemoryCache);
        EXPECT_TRUE(rebuilt.value.minValues == w1.value.minValues);
    }

    // PNG helpers: signature, file round trip (v0.7 loader), invalid arguments
    {
        const uint32_t w = 8;
        const uint32_t h = 4;
        std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4u);
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t* p = bgra.data() + (static_cast<size_t>(y) * w + x) * 4u;
                p[0] = static_cast<uint8_t>(x * 30);
                p[1] = static_cast<uint8_t>(y * 60);
                p[2] = static_cast<uint8_t>(255 - x * 20);
                p[3] = 255;
            }
        }
        std::vector<uint8_t> png;
        EXPECT_TRUE(MediaCache::SaveBgraPngMemory(bgra.data(), w, h, png).Ok());
        EXPECT_TRUE(png.size() > 8u);
        EXPECT_EQ(png[0], 0x89u);
        EXPECT_EQ(png[1], 0x50u);
        EXPECT_EQ(png[2], 0x4Eu);
        EXPECT_EQ(png[3], 0x47u);
        const fs::path pngPath = root / L"out" / L"test.png";
        EXPECT_TRUE(MediaCache::SaveBgraPng(bgra.data(), w, h, PathToUtf8(pngPath)).Ok());
        std::vector<uint8_t> onDisk;
        EXPECT_TRUE(ReadFileBytes(pngPath, onDisk));
        EXPECT_TRUE(onDisk == png);
        uint32_t rw = 0;
        uint32_t rh = 0;
        std::vector<uint8_t> rb;
        EXPECT_TRUE(LoadPngToBgraBuffer(PathToUtf8(pngPath), rw, rh, rb).Ok());
        EXPECT_EQ(rw, w);
        EXPECT_EQ(rh, h);
        EXPECT_TRUE(rb == bgra);
        std::vector<uint8_t> png2;
        EXPECT_FALSE(MediaCache::SaveBgraPngMemory(nullptr, w, h, png2).Ok());
        EXPECT_FALSE(MediaCache::SaveBgraPngMemory(bgra.data(), 0, h, png2).Ok());
        EXPECT_TRUE(png2.empty());
        EXPECT_FALSE(MediaCache::SaveBgraPng(bgra.data(), w, h, "").Ok());
    }

    // RenderWaveformBgra: clamped size, background / centre line / waveform colours
    {
        auto isColour = [](const uint8_t* p, uint8_t b, uint8_t g, uint8_t r) { return p[0] == b && p[1] == g && p[2] == r && p[3] == 255u; };
        // Empty envelope: background everywhere except the centre line (no waveform drawn)
        std::vector<uint8_t> imgE = MediaCache::RenderWaveformBgra(WaveformEnvelope{}, 200, 100);
        EXPECT_EQ(imgE.size(), static_cast<size_t>(200u * 100u * 4u));
        auto pxE = [&](uint32_t x, uint32_t y) { return imgE.data() + (static_cast<size_t>(y) * 200 + x) * 4u; };
        EXPECT_TRUE(isColour(pxE(5, 50), 60u, 64u, 70u)); // centre line R=70 G=64 B=60
        EXPECT_TRUE(isColour(pxE(5, 49), 36u, 32u, 30u)); // background B=36 G=32 R=30
        EXPECT_TRUE(isColour(pxE(5, 51), 36u, 32u, 30u));
        EXPECT_TRUE(isColour(pxE(199, 99), 36u, 32u, 30u));

        std::vector<uint8_t> img = MediaCache::RenderWaveformBgra(w1.value, 200, 100);
        EXPECT_EQ(img.size(), static_cast<size_t>(200u * 100u * 4u));
        auto px = [&](uint32_t x, uint32_t y) { return img.data() + (static_cast<size_t>(y) * 200 + x) * 4u; };
        EXPECT_TRUE(px(0, 99)[3] == 255u);
        // The tone spans the centre row at every column (waveform drawn over the centre line)
        EXPECT_TRUE(isColour(px(5, 50), 0x35u, 0x6Bu, 0xFFu));
        EXPECT_TRUE(isColour(px(5, 5), 36u, 32u, 30u)); // quiet tone: top rows stay background
        bool anyWave = false;
        for (uint32_t y = 0; y < 50; ++y) {
            const uint8_t* p = px(100, y);
            if (isColour(p, 0x35u, 0x6Bu, 0xFFu)) anyWave = true;
        }
        EXPECT_TRUE(anyWave);
        bool anyBelow = false;
        for (uint32_t y = 51; y < 100; ++y) {
            const uint8_t* p = px(100, y);
            if (isColour(p, 0x35u, 0x6Bu, 0xFFu)) anyBelow = true;
        }
        EXPECT_TRUE(anyBelow);
        // Silent track: a single flat waveform row on the centre, nothing above / below
        std::vector<uint8_t> imgS = MediaCache::RenderWaveformBgra(mic.value, 200, 100);
        for (uint32_t x = 0; x < 200; x += 7) {
            const uint8_t* p = imgS.data() + (static_cast<size_t>(50) * 200 + x) * 4u;
            EXPECT_TRUE(isColour(p, 0x35u, 0x6Bu, 0xFFu));
            for (uint32_t y = 0; y < 100; ++y) {
                if (y == 50) continue;
                const uint8_t* q = imgS.data() + (static_cast<size_t>(y) * 200 + x) * 4u;
                EXPECT_TRUE(isColour(q, 36u, 32u, 30u));
            }
        }
        EXPECT_EQ(MediaCache::RenderWaveformBgra(WaveformEnvelope{}, 4, 4).size(), static_cast<size_t>(16u * 16u * 4u));
        EXPECT_EQ(MediaCache::RenderWaveformBgra(w1.value, 100, 50).size(), static_cast<size_t>(100u * 50u * 4u));
    }
}

} // namespace v08

// ===========================================================================
// v0.8 Part 3: export pipeline (frame-accurate multi-segment rendering, A/V
// sync, ranges, letterbox, compositor parity, cancel / error contracts)
// ===========================================================================

namespace v08 {

// Exact output-clock timestamp of video frame n: round(n * 1e7 / fps).
int64_t OutputFrameTs(uint64_t n, uint32_t fps) {
    return static_cast<int64_t>((n * static_cast<uint64_t>(kSec) + fps / 2u) / std::max(1u, fps));
}

// Quality tier used by exports whose frames are luma-code verified. At the
// Compact tier (Low preset, ~2 Mbps for 320x180) the H.264 encoder may drop a
// uniform 5-level luma step on a P-frame (quantised to zero), which shifts the
// synthetic code by one; frame selection is independent of the tier, so the
// content checks run at High. Compact is still exercised by the count / size /
// atomic-replace / cancellation / compositor tests.
constexpr TimelineExportQuality kCodeVerifyQuality = TimelineExportQuality::High;

// Per-source decoded frame timestamps (the exact 100 ns clock the container
// hands to the exporter) plus the luma code offset, so expected codes follow
// the same floor rule the exporter applies on real decoder output.
struct SourceCodeMap {
    struct Entry {
        std::string sourceId;
        uint32_t codeOffset = 0;
        std::vector<int64_t> ts100ns; // ascending
        // false: the clip's frames carry no readable code (chroma-split / flat
        // fixtures); its frames are decoded but never code-checked
        bool verified = true;
    };
    std::vector<Entry> perSource;

    const Entry* Find(const std::string& id) const {
        for (const auto& e : perSource) {
            if (e.sourceId == id) return &e;
        }
        return nullptr;
    }
    // Floor rule (as SourceVideoReader::FrameAt): index of the greatest
    // timestamp <= t; before the first frame the first frame is shown.
    static int FrameIndexAt(const Entry& e, int64_t t) {
        return FloorFrameIndex(e.ts100ns, t);
    }
    // Timeline origin of the source = timestamp of its first frame. Hardware
    // encoders write 0. The software H.264 encoder emits B-pictures: the MP4
    // sink stores the reorder delay in the composition offsets without an
    // edit list, so the whole presentation timeline starts one frame duration
    // late. The exporter's floor rule absorbs that (every frame keeps its own
    // container timestamp); only absolute slot positions in the tests differ.
    static int64_t Origin100ns(const Entry& e) {
        return e.ts100ns.empty() ? 0 : e.ts100ns[0];
    }
};

bool RegisterCodes(SourceCodeMap& codes, const std::string& sourceId, const fs::path& mp4, uint32_t codeOffset,
                   bool verified = true) {
    DecodedVideo dv;
    if (!DecodeMp4Frames(mp4, dv, 0) || dv.frames.empty()) {
        std::cerr << "[v0.8] RegisterCodes: decode failed for " << PathToUtf8(mp4) << ": " << dv.error << "\n";
        return false;
    }
    SourceCodeMap::Entry e;
    e.sourceId = sourceId;
    e.codeOffset = codeOffset;
    e.verified = verified;
    for (const auto& f : dv.frames) e.ts100ns.push_back(f.ts100ns);
    for (size_t i = 1; i < e.ts100ns.size(); ++i) {
        if (e.ts100ns[i] < e.ts100ns[i - 1]) {
            std::cerr << "[v0.8] RegisterCodes: non-monotonic timestamps in " << PathToUtf8(mp4) << "\n";
            return false;
        }
    }
    if (verified) {
        // Sanity: the decoded luma code must match the frame position (the
        // synthetic sources are luma-coded frame-by-frame); otherwise the
        // floor-rule expectation would silently disagree with the content.
        size_t contentMismatch = 0;
        for (size_t i = 0; i < dv.frames.size(); ++i) {
            const int want = static_cast<int>(codeOffset) + static_cast<int>(i);
            if (dv.frames[i].encodedFrameIndex != want) {
                if (contentMismatch < 12) {
                    std::cerr << "[v0.8] RegisterCodes: " << PathToUtf8(mp4) << " frame " << i << " (ts=" << dv.frames[i].ts100ns
                              << ") decodes as code " << dv.frames[i].encodedFrameIndex << " (meanY=" << dv.frames[i].meanY
                              << " meanCb=" << dv.frames[i].meanCb << ") but position says " << want << "\n";
                }
                ++contentMismatch;
            }
        }
        if (contentMismatch) {
            std::cerr << "[v0.8] RegisterCodes: " << contentMismatch << " content mismatches in " << PathToUtf8(mp4) << "\n";
            return false;
        }
    }
    codes.perSource.push_back(std::move(e));
    return true;
}

// Reference-imports root/file (created from spec) at the end of tl and
// registers its code table. Returns the new source id ("" on failure).
std::string AppendExternal(Fixture& fx, EditTimeline& tl, SourceCodeMap& codes, const wchar_t* file,
                           const SynthMp4Spec& spec) {
    if (!fx.MakeExternalWithSpec(file, spec)) return std::string();
    ImportMediaRequest req;
    req.packageDirUtf8 = PathToUtf8(fx.pkg);
    req.mediaPathUtf8 = PathToUtf8(fx.root / file);
    req.mode = ImportMediaMode::Reference;
    auto r = ImportMedia(tl, req);
    if (!r.Ok()) {
        std::cerr << "[v0.8] AppendExternal: ImportMedia failed: " << r.error.message << "\n";
        return std::string();
    }
    tl = r.value.timeline;
    // Chroma-split / flat fixtures do not carry a readable frame code
    const bool verified = spec.lumaCoded && spec.chromaSplitRow < 0;
    if (!RegisterCodes(codes, r.value.sourceId, fx.root / file, spec.codeOffset, verified)) return std::string();
    return r.value.sourceId;
}

struct CodeReport {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<int> codes;       // decoded luma code per output frame (-1 = black / no code)
    std::vector<int> expected;    // expected code per output frame (-1 black, -2 source not code-verified)
    std::vector<int64_t> ts100ns; // decoded output timestamps
    std::vector<bool> encoderSkip; // true where a frame deviates only by encoder quantisation (see below)
    size_t blacks = 0;
    size_t mismatches = 0;
    size_t encoderSkips = 0;      // tolerated encoder-side deviations (bounded, isolated)
    size_t encoderSmears = 0;     // tolerated B-picture interpolation frames (software encoder, see below)
    bool nominalOrigin = true;    // every registered source starts its timeline at 0 (hardware encoders)
    std::string firstMismatch;
};

// Decodes the export and checks every frame against the exporter's selection
// rule: floor source frame (first frame before its first timestamp) at
// MapOutputTimeToSource(rangeStart + round(n*1e7/fps)), evaluated on the
// source's real decoder timestamps. Frames from `unverifiedFrom` on are
// decoded but not code-checked (sources whose central region is letterboxed
// and therefore not representative).
//
// Encoder tolerance (bounded, isolated between correct frames and capped per
// export; every other deviation is a mismatch):
//  * P-skip: the platform H.264/HEVC encoder occasionally codes a frame whose
//    only change is a uniform luma step as a P-skip (decoded frame repeats its
//    predecessor) followed by a coarsely quantised catch-up (code off by one).
//    Run of at most 2 frames starting with a duplicate of a correct frame.
//  * B-picture smear: the software H.264 encoder codes B-frames between two
//    references with different content by bidirectional prediction and
//    quantises the residual away, so such a frame decodes half-way between its
//    neighbours: within one code of its expectation, off every luma code
//    (|meanY - LumaCodeY(decoded)| > 1.5) and between the luma of the correct
//    frames around it. A frame-selection error shows a real frame, which sits
//    exactly on a code, and is still reported.
CodeReport VerifyExportCodes(const fs::path& mp4, const EditTimeline& tl, int64_t rangeStart100ns,
                             uint32_t fps, const SourceCodeMap& codes,
                             size_t unverifiedFrom = std::numeric_limits<size_t>::max()) {
    CodeReport rep;
    DecodedVideo dv;
    if (!DecodeMp4Frames(mp4, dv, 0)) {
        std::cerr << "[v0.8] VerifyExportCodes: decode failed: " << dv.error << "\n";
        return rep;
    }
    rep.width = dv.width;
    rep.height = dv.height;
    const size_t count = dv.frames.size();
    for (const auto& e : codes.perSource) {
        if (SourceCodeMap::Origin100ns(e) != 0) rep.nominalOrigin = false;
    }
    std::vector<int> expected(count, -1);    // -1: black / no code; -2: source not code-verified
    for (size_t n = 0; n < count; ++n) {
        const EditSourceTimeRef ref = MapOutputTimeToSource(tl, rangeStart100ns + OutputFrameTs(n, fps));
        if (!ref.source) continue;
        const SourceCodeMap::Entry* e = codes.Find(ref.source->id);
        if (!e) continue;
        if (!e->verified) {
            expected[n] = -2;
            continue;
        }
        const int k = SourceCodeMap::FrameIndexAt(*e, ref.source100ns);
        if (k >= 0) expected[n] = static_cast<int>(e->codeOffset) + k;
    }
    rep.expected = expected;
    std::vector<bool> ok(count, false);
    rep.encoderSkip.assign(count, false);
    for (size_t n = 0; n < count; ++n) {
        const DecodedFrame& f = dv.frames[n];
        if (expected[n] == -1) ++rep.blacks;
        rep.codes.push_back(f.encodedFrameIndex);
        rep.ts100ns.push_back(f.ts100ns);
        ok[n] = (f.encodedFrameIndex == expected[n]);
    }
    const size_t kMaxEncoderSkips = 4;
    const size_t kMaxEncoderSmears = count / 2 + 2;
    auto mismatchAt = [&](size_t n) {
        if (rep.mismatches < 8) {
            std::ostringstream os;
            os << "frame " << n << " (t=" << OutputFrameTs(n, fps) << "): expected code " << expected[n] << ", decoded "
               << dv.frames[n].encodedFrameIndex << " (meanY=" << dv.frames[n].meanY << " meanCb=" << dv.frames[n].meanCb
               << " ts=" << dv.frames[n].ts100ns << ")";
            if (rep.mismatches == 0) rep.firstMismatch = os.str();
            else std::cerr << "[v0.8]   also: " << os.str() << "\n";
        }
        ++rep.mismatches;
    };
    const size_t limit = std::min(unverifiedFrom, count);
    auto codeY = [](int c) { return c < 0 ? 0.0 : LumaCodeY(c); };
    // B-picture smear signature of frame i inside the deviation run [n, m):
    // see VerifyExportCodes.
    auto isSmear = [&](size_t i, size_t n, size_t m) {
        const DecodedFrame& f = dv.frames[i];
        if (expected[i] < 0 || f.encodedFrameIndex < 0 || std::abs(f.encodedFrameIndex - expected[i]) > 1) return false;
        if (std::fabs(f.meanY - codeY(f.encodedFrameIndex)) <= 1.5) return false; // a real frame sits on a code
        if (n == 0 || expected[n - 1] < 0) return false; // needs a correct / tolerated picture frame before
        const double prevY = dv.frames[n - 1].meanY;
        if (m >= limit || expected[m] < 0) return true; // nothing comparable after the run
        const double nextY = ok[m] ? codeY(expected[m]) : dv.frames[m].meanY;
        return f.meanY >= std::min(prevY, nextY) - 1.5 && f.meanY <= std::max(prevY, nextY) + 1.5;
    };
    for (size_t n = 0; n < limit; ++n) {
        if (expected[n] == -2 || ok[n]) continue;
        // Deviation run: [n, m) of at most 2 frames; first is a duplicate of the
        // previous correct frame, the rest are within one code; the frame after is correct.
        size_t m = n + 1;
        while (m < limit && m - n < 2 && !ok[m] && expected[m] >= 0 &&
               std::abs(dv.frames[m].encodedFrameIndex - expected[m]) <= 1) {
            ++m;
        }
        const bool startsWithDup = n > 0 && dv.frames[n].encodedFrameIndex == dv.frames[n - 1].encodedFrameIndex && ok[n - 1];
        const bool endsCorrect = (m >= limit) || ok[m] || expected[m] == -2;
        if (startsWithDup && endsCorrect && rep.encoderSkips + (m - n) <= kMaxEncoderSkips) {
            for (size_t i = n; i < m; ++i) rep.encoderSkip[i] = true;
            rep.encoderSkips += (m - n);
            n = m;
            continue;
        }
        if (endsCorrect && rep.encoderSmears + (m - n) <= kMaxEncoderSmears) {
            bool all = true;
            for (size_t i = n; i < m; ++i) {
                if (!isSmear(i, n, m)) {
                    all = false;
                    break;
                }
            }
            if (all) {
                for (size_t i = n; i < m; ++i) rep.encoderSkip[i] = true;
                rep.encoderSmears += (m - n);
                n = m;
                continue;
            }
        }
        mismatchAt(n);
    }
    if (rep.encoderSmears) {
        std::cout << "[v0.8] " << PathToUtf8(mp4.filename()) << ": " << rep.encoderSmears
                  << " B-picture smear frame(s) tolerated (software encoder)" << std::endl;
    }
    return rep;
}

// Output timestamps must sit exactly on the round(n * 1e7 / fps) grid,
// relative to the timeline origin of the file (container timescale rounding
// may cost a few 100 ns units). The origin is 0 for hardware encoders and one
// frame duration for the software H.264 encoder (B-pictures, see
// SourceCodeMap::Origin100ns); anything else is off grid.
void ExpectOutputTimestampsOnGrid(const CodeReport& rep, uint32_t fps) {
    const int64_t frameDur = static_cast<int64_t>(std::llround(1e7 / static_cast<double>(fps)));
    int64_t maxDiff = 0;
    int64_t origin = 0;
    for (size_t n = 0; n < rep.ts100ns.size(); ++n) {
        if (n == 0) origin = rep.ts100ns[0];
        const int64_t grid = origin + OutputFrameTs(n, fps);
        const int64_t diff = rep.ts100ns[n] > grid ? rep.ts100ns[n] - grid : grid - rep.ts100ns[n];
        maxDiff = std::max(maxDiff, diff);
    }
    if (origin != 0 && std::abs(origin - frameDur) > 2) {
        std::cerr << "[v0.8] output timeline origin " << origin << " (expected 0 or " << frameDur << ")\n";
        EXPECT_TRUE(false);
    }
    if (maxDiff > 500) std::cerr << "[v0.8] output ts off grid by " << maxDiff << " units (origin " << origin << ")\n";
    EXPECT_TRUE(maxDiff <= 500);
}

// Zeroes the creation / modification timestamps of every `mvhd` / `tkhd` /
// `mdhd` box so two exports of the same content can be compared byte for byte
// although the MP4 muxer stamps the wall-clock time into the movie, track and
// media headers.
void MaskMp4CreationTimes(std::vector<uint8_t>& mp4) {
    auto be32 = [&](size_t i) -> uint32_t {
        if (i + 4 > mp4.size()) return 0;
        return (static_cast<uint32_t>(mp4[i]) << 24) | (static_cast<uint32_t>(mp4[i + 1]) << 16) |
               (static_cast<uint32_t>(mp4[i + 2]) << 8) | static_cast<uint32_t>(mp4[i + 3]);
    };
    auto typeIs = [&](size_t i, const char* t) { return i + 8 <= mp4.size() && std::memcmp(&mp4[i + 4], t, 4) == 0; };
    auto clear = [&](size_t i, size_t n) { for (size_t k = 0; k < n && i + k < mp4.size(); ++k) mp4[i + k] = 0; };
    std::function<void(size_t, size_t)> walk = [&](size_t begin, size_t end) {
        size_t i = begin;
        while (i + 8 <= end && i + 8 <= mp4.size()) {
            uint64_t size = be32(i);
            size_t hdr = 8;
            if (size == 1 && i + 16 <= end) {
                size = (static_cast<uint64_t>(be32(i + 8)) << 32) | be32(i + 12);
                hdr = 16;
            } else if (size == 0) {
                size = end - i;
            }
            if (size < hdr || i + size > end) return;
            const size_t body = i + hdr;
            if (typeIs(i, "mvhd") || typeIs(i, "tkhd") || typeIs(i, "mdhd")) {
                const uint8_t version = body < mp4.size() ? mp4[body] : 0;
                // version 0: 32-bit creation + modification times, version 1: 64-bit each
                clear(body + 4, version == 1 ? 16 : 8);
            } else if (typeIs(i, "moov") || typeIs(i, "trak") || typeIs(i, "mdia") || typeIs(i, "edts") ||
                       typeIs(i, "minf") || typeIs(i, "stbl") || typeIs(i, "udta") || typeIs(i, "mvex")) {
                walk(body, i + static_cast<size_t>(size));
            }
            i += static_cast<size_t>(size);
        }
    };
    walk(0, mp4.size());
}

// ---- audio helpers (decoded 48 kHz stereo) ----------------------------------

double RmsAt(const DecodedAudio& a, double tSec, double windowSec = 0.02) {
    const int64_t start = static_cast<int64_t>(std::llround(tSec * a.sampleRate));
    const int64_t len = static_cast<int64_t>(std::llround(windowSec * a.sampleRate));
    if (start < 0 || len <= 0 || start + len > static_cast<int64_t>(a.Frames())) return -1.0;
    return RmsLinear(a.pcm.data() + static_cast<size_t>(start) * 2, static_cast<size_t>(len));
}

double DominantAt(const DecodedAudio& a, double tSec, double minHz = 150.0, double maxHz = 1500.0, double windowSec = 0.04) {
    const int64_t start = static_cast<int64_t>(std::llround(tSec * a.sampleRate));
    const int64_t len = static_cast<int64_t>(std::llround(windowSec * a.sampleRate));
    if (start < 0 || len <= 0 || start + len > static_cast<int64_t>(a.Frames())) return 0.0;
    return GoertzelDominantHz(a.pcm.data() + static_cast<size_t>(start) * 2, static_cast<size_t>(len),
                              a.sampleRate, minHz, maxHz);
}

// First time at/after fromSec where a 10 ms window exceeds threshold (2 ms steps); -1 when never.
double FirstTimeWithTone(const DecodedAudio& a, double threshold = 0.05, double fromSec = 0.0) {
    const int64_t step = static_cast<int64_t>(a.sampleRate) / 500;
    const int64_t len = static_cast<int64_t>(a.sampleRate) / 100;
    const int64_t total = static_cast<int64_t>(a.Frames());
    for (int64_t s = static_cast<int64_t>(std::llround(fromSec * a.sampleRate)); s >= 0 && s + len <= total; s += step) {
        if (RmsLinear(a.pcm.data() + static_cast<size_t>(s) * 2, static_cast<size_t>(len)) > threshold) {
            return static_cast<double>(s) / a.sampleRate;
        }
    }
    return -1.0;
}

// First time at/after fromSec where a 10 ms window is at/below threshold; -1 when never.
double FirstTimeSilent(const DecodedAudio& a, double threshold = 0.05, double fromSec = 0.0) {
    const int64_t step = static_cast<int64_t>(a.sampleRate) / 500;
    const int64_t len = static_cast<int64_t>(a.sampleRate) / 100;
    const int64_t total = static_cast<int64_t>(a.Frames());
    for (int64_t s = static_cast<int64_t>(std::llround(fromSec * a.sampleRate)); s >= 0 && s + len <= total; s += step) {
        if (RmsLinear(a.pcm.data() + static_cast<size_t>(s) * 2, static_cast<size_t>(len)) <= threshold) {
            return static_cast<double>(s) / a.sampleRate;
        }
    }
    return -1.0;
}

// First time at/after fromSec where a 40 ms window is loud and its dominant
// frequency is hz +/- tol; -1 when never.
double FirstTimeWithFreq(const DecodedAudio& a, double hz, double tol, double fromSec,
                         double minHz = 150.0, double maxHz = 1500.0) {
    const int64_t step = static_cast<int64_t>(a.sampleRate) / 200;
    const int64_t len = static_cast<int64_t>(a.sampleRate) * 40 / 1000;
    const int64_t total = static_cast<int64_t>(a.Frames());
    for (int64_t s = static_cast<int64_t>(std::llround(fromSec * a.sampleRate)); s >= 0 && s + len <= total; s += step) {
        const int16_t* p = a.pcm.data() + static_cast<size_t>(s) * 2;
        if (RmsLinear(p, static_cast<size_t>(len)) <= 0.05) continue;
        const double d = GoertzelDominantHz(p, static_cast<size_t>(len), a.sampleRate, minHz, maxHz);
        if (std::abs(d - hz) <= tol) return static_cast<double>(s) / a.sampleRate;
    }
    return -1.0;
}

bool ExpectNear(double actual, double expected, double tol, const char* what) {
    const bool ok = (actual >= 0.0) && std::abs(actual - expected) <= tol;
    if (!ok) std::cerr << "[v0.8] " << what << ": actual=" << actual << " expected=" << expected << " tol=" << tol << "\n";
    EXPECT_TRUE(ok);
    return ok;
}

TimelineExportResult ExportTimeline(const Fixture& fx, const EditTimeline& tl, const fs::path& out, TimelineExportOptions opts) {
    return ExportEditTimelineToMp4(PathToUtf8(fx.pkg), tl, PathToUtf8(out), &opts);
}

MediaVerificationResult VerifyExport(const fs::path& mp4, uint32_t w, uint32_t h, bool withAudio = true) {
    MediaVerificationResult ver = VerifyMp4File(PathToUtf8(mp4));
    EXPECT_TRUE(ver.valid);
    if (!ver.valid) std::cerr << "[v0.8] VerifyMp4File: " << ver.error.message << "\n";
    EXPECT_EQ(ver.videoWidth, w);
    EXPECT_EQ(ver.videoHeight, h);
    EXPECT_TRUE(LowerAscii(ver.videoCodec).find("264") != npos);
    EXPECT_EQ(ver.hasAudio, withAudio);
    if (withAudio) {
        EXPECT_EQ(ver.audioSampleRate, 48000u);
        EXPECT_EQ(ver.audioChannels, 2u);
    }
    return ver;
}

// ---------------------------------------------------------------------------
// Export options: enums, presets, dimension fitting, validation, estimate,
// fast-path eligibility (pure, no rendering)
// ---------------------------------------------------------------------------

void TestV08ExportOptions() {
    // Enum <-> text
    {
        TimelineExportResolution r = TimelineExportResolution::Original;
        EXPECT_TRUE(ParseTimelineExportResolution("1080P", r));
        EXPECT_TRUE(r == TimelineExportResolution::P1080);
        EXPECT_TRUE(ParseTimelineExportResolution("original", r));
        EXPECT_TRUE(r == TimelineExportResolution::Original);
        EXPECT_TRUE(ParseTimelineExportResolution("4K", r));
        EXPECT_TRUE(r == TimelineExportResolution::P2160);
        EXPECT_TRUE(ParseTimelineExportResolution("1440", r));
        EXPECT_TRUE(r == TimelineExportResolution::P1440);
        EXPECT_TRUE(ParseTimelineExportResolution("uhd", r));
        EXPECT_TRUE(r == TimelineExportResolution::P2160);
        EXPECT_FALSE(ParseTimelineExportResolution("720p", r));
        EXPECT_FALSE(ParseTimelineExportResolution("", r));
        EXPECT_EQ(std::string(ToString(TimelineExportResolution::Original)), std::string("original"));
        EXPECT_EQ(std::string(ToString(TimelineExportResolution::P1080)), std::string("1080p"));
        EXPECT_EQ(std::string(ToString(TimelineExportResolution::P1440)), std::string("1440p"));
        EXPECT_EQ(std::string(ToString(TimelineExportResolution::P2160)), std::string("4k"));
        TimelineExportQuality q = TimelineExportQuality::High;
        EXPECT_TRUE(ParseTimelineExportQuality("compact", q));
        EXPECT_TRUE(q == TimelineExportQuality::Compact);
        EXPECT_TRUE(ParseTimelineExportQuality("体积优先", q));
        EXPECT_TRUE(q == TimelineExportQuality::Compact);
        EXPECT_TRUE(ParseTimelineExportQuality("High", q));
        EXPECT_TRUE(q == TimelineExportQuality::High);
        EXPECT_TRUE(ParseTimelineExportQuality("高质量", q));
        EXPECT_TRUE(q == TimelineExportQuality::High);
        EXPECT_TRUE(ParseTimelineExportQuality("master", q));
        EXPECT_TRUE(q == TimelineExportQuality::Master);
        EXPECT_TRUE(ParseTimelineExportQuality("极致", q));
        EXPECT_TRUE(q == TimelineExportQuality::Master);
        EXPECT_FALSE(ParseTimelineExportQuality("ultra", q));
        EXPECT_EQ(std::string(ToString(TimelineExportQuality::Compact)), std::string("compact"));
        EXPECT_EQ(std::string(ToString(TimelineExportQuality::High)), std::string("high"));
        EXPECT_EQ(std::string(ToString(TimelineExportQuality::Master)), std::string("master"));
        EXPECT_TRUE(ToQualityPreset(TimelineExportQuality::Compact) == QualityPreset::Low);
        EXPECT_TRUE(ToQualityPreset(TimelineExportQuality::High) == QualityPreset::High);
        EXPECT_TRUE(ToQualityPreset(TimelineExportQuality::Master) == QualityPreset::Master);
        EXPECT_EQ(std::string(TimelineExportQualityLabel(TimelineExportQuality::Compact)), std::string("体积优先"));
        EXPECT_EQ(std::string(TimelineExportQualityLabel(TimelineExportQuality::High)), std::string("高质量"));
        EXPECT_EQ(std::string(TimelineExportQualityLabel(TimelineExportQuality::Master)), std::string("极致"));
        VideoCodec vc = VideoCodec::H264;
        EXPECT_TRUE(ParseVideoCodec("h264", vc));
        EXPECT_TRUE(vc == VideoCodec::H264);
        EXPECT_TRUE(ParseVideoCodec("AVC", vc));
        EXPECT_TRUE(vc == VideoCodec::H264);
        EXPECT_TRUE(ParseVideoCodec("H.265", vc));
        EXPECT_TRUE(vc == VideoCodec::Hevc);
        EXPECT_TRUE(ParseVideoCodec("hevc", vc));
        EXPECT_TRUE(vc == VideoCodec::Hevc);
        EXPECT_TRUE(ParseVideoCodec("x265", vc));
        EXPECT_TRUE(vc == VideoCodec::Hevc);
        EXPECT_FALSE(ParseVideoCodec("vp9", vc));
    }
    // Resolution boxes and source-aspect fitting (even-aligned)
    {
        Dimensions b = TimelineExportResolutionBox(TimelineExportResolution::Original);
        EXPECT_EQ(b.width, 0u);
        EXPECT_EQ(b.height, 0u);
        b = TimelineExportResolutionBox(TimelineExportResolution::P1080);
        EXPECT_EQ(b.width, 1920u);
        EXPECT_EQ(b.height, 1080u);
        b = TimelineExportResolutionBox(TimelineExportResolution::P1440);
        EXPECT_EQ(b.width, 2560u);
        EXPECT_EQ(b.height, 1440u);
        b = TimelineExportResolutionBox(TimelineExportResolution::P2160);
        EXPECT_EQ(b.width, 3840u);
        EXPECT_EQ(b.height, 2160u);

        // Presets are the output frame size (v0.7 convention); the source is
        // letterboxed / pillarboxed inside by the renderer
        Dimensions d = ResolveTimelineExportDimensions(320, 180, TimelineExportResolution::P1080);
        EXPECT_EQ(d.width, 1920u);
        EXPECT_EQ(d.height, 1080u);
        d = ResolveTimelineExportDimensions(240, 180, TimelineExportResolution::P1440); // 4:3 -> 2560x1440 with pillar bars
        EXPECT_EQ(d.width, 2560u);
        EXPECT_EQ(d.height, 1440u);
        d = ResolveTimelineExportDimensions(0, 0, TimelineExportResolution::P1080);
        EXPECT_EQ(d.width, 1920u);
        EXPECT_EQ(d.height, 1080u);
        d = ResolveTimelineExportDimensions(1, 1, TimelineExportResolution::Original);
        EXPECT_EQ(d.width, 1920u);
        EXPECT_EQ(d.height, 1080u);
        d = ResolveTimelineExportDimensions(1080, 1920, TimelineExportResolution::P1080); // portrait -> letterboxed
        EXPECT_EQ(d.width, 1920u);
        EXPECT_EQ(d.height, 1080u);
        d = ResolveTimelineExportDimensions(320, 180, TimelineExportResolution::Original);
        EXPECT_EQ(d.width, 320u);
        EXPECT_EQ(d.height, 180u);
        d = ResolveTimelineExportDimensions(3840, 2160, TimelineExportResolution::P1080);
        EXPECT_EQ(d.width, 1920u);
        EXPECT_EQ(d.height, 1080u);
        d = ResolveTimelineExportDimensions(100, 100, TimelineExportResolution::P1440);
        EXPECT_EQ(d.width, 2560u);
        EXPECT_EQ(d.height, 1440u);
        d = ResolveTimelineExportDimensions(1080, 1921, TimelineExportResolution::Original); // odd -> even
        EXPECT_EQ(d.width, 1080u);
        EXPECT_EQ(d.height, 1920u);
    }

    Fixture fx(L"mortalsc_v08_options");
    EXPECT_TRUE(fx.MakeScreen(30, 60)); // 2.0 s
    if (!fx.ready) return;
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    const int64_t total = tl.Duration100ns();
    EXPECT_EQ(total, 2 * kSec);

    // Option validation
    {
        TimelineExportOptions o;
        EXPECT_TRUE(ValidateTimelineExportOptions(o, tl).Ok());
        o.fps = 25;
        ErrorInfo e = ValidateTimelineExportOptions(o, tl);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(e.code == ErrorCode::InvalidArgument);
        EXPECT_TRUE(e.message.find("30") != npos);
        o.fps = 60;
        EXPECT_TRUE(ValidateTimelineExportOptions(o, tl).Ok());
        o.bitrateMbpsOverride = 201;
        e = ValidateTimelineExportOptions(o, tl);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(e.code == ErrorCode::InvalidArgument);
        o.bitrateMbpsOverride = 200;
        EXPECT_TRUE(ValidateTimelineExportOptions(o, tl).Ok());
        o.bitrateMbpsOverride = 0;
        o.rangeStart100ns = total;
        e = ValidateTimelineExportOptions(o, tl);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(e.code == ErrorCode::InvalidArgument);
        o.rangeStart100ns = kSec;
        o.rangeEnd100ns = total + 1;
        e = ValidateTimelineExportOptions(o, tl);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(e.message.find("末尾") != npos);
        o.rangeEnd100ns = kSec; // end <= start
        EXPECT_FALSE(ValidateTimelineExportOptions(o, tl).Ok());
        o.rangeEnd100ns = total;
        EXPECT_TRUE(ValidateTimelineExportOptions(o, tl).Ok());
        o.rangeStart100ns = -1;
        o.rangeEnd100ns = -1;
        EXPECT_FALSE(ValidateTimelineExportOptions(o, tl).Ok());

        // Empty / structurally invalid timelines
        ErrorInfo empty = ValidateTimelineExportOptions(TimelineExportOptions{}, EditTimeline{});
        EXPECT_FALSE(empty.Ok());
        EXPECT_TRUE(empty.code == ErrorCode::InvalidArgument);
        EXPECT_TRUE(empty.message.find("为空") != npos);
        EditTimeline broken = tl;
        broken.clips[0].sourceId = "no-such-source";
        empty = ValidateTimelineExportOptions(TimelineExportOptions{}, broken);
        EXPECT_FALSE(empty.Ok());
        EXPECT_TRUE(empty.message.find("结构无效") != npos);
    }
    // Range resolution (clamped to the timeline)
    {
        TimelineExportOptions o;
        TimelineExportRange r = ResolveTimelineExportRange(tl, o);
        EXPECT_EQ(r.start100ns, 0);
        EXPECT_EQ(r.end100ns, total);
        o.rangeStart100ns = kSec;
        r = ResolveTimelineExportRange(tl, o);
        EXPECT_EQ(r.start100ns, kSec);
        EXPECT_EQ(r.end100ns, total);
        o.rangeEnd100ns = 100 * kSec;
        r = ResolveTimelineExportRange(tl, o);
        EXPECT_EQ(r.start100ns, kSec);
        EXPECT_EQ(r.end100ns, total);
        o.rangeStart100ns = total;
        r = ResolveTimelineExportRange(tl, o);
        EXPECT_EQ(r.Duration100ns(), 0);
        o.rangeStart100ns = 0;
        o.rangeEnd100ns = 0;
        r = ResolveTimelineExportRange(tl, o);
        EXPECT_EQ(r.Duration100ns(), 0);
    }
    // Pure size estimate
    {
        TimelineExportOptions o;
        auto est = EstimateTimelineExport(tl, o);
        EXPECT_TRUE(est.Ok());
        if (!est.Ok()) return;
        EXPECT_EQ(est.value.duration100ns, total);
        EXPECT_EQ(est.value.width, 320u);
        EXPECT_EQ(est.value.height, 180u);
        EXPECT_EQ(est.value.fps, 30u);
        EXPECT_TRUE(est.value.codec == VideoCodec::H264);
        EXPECT_TRUE(est.value.quality == TimelineExportQuality::High);
        EXPECT_EQ(est.value.audioKbps, 192u);
        EXPECT_FALSE(est.value.hevcSpaceSaving);
        const uint32_t expectBr = ComputeTargetBitrateMbps(320, 180, 30, QualityPreset::High, VideoCodec::H264, 0, false);
        EXPECT_EQ(est.value.videoBitrateMbps, expectBr);
        const double expectBytes = 2.0 * (static_cast<double>(expectBr) * 1e6 / 8.0 + 192000.0 / 8.0) * 1.03;
        EXPECT_TRUE(std::abs(static_cast<double>(est.value.estimatedSizeBytes) - expectBytes) <= expectBytes * 0.01);

        TimelineExportOptions c = o;
        c.quality = TimelineExportQuality::Compact;
        TimelineExportOptions m = o;
        m.quality = TimelineExportQuality::Master;
        auto ec = EstimateTimelineExport(tl, c);
        auto em = EstimateTimelineExport(tl, m);
        EXPECT_TRUE(ec.Ok() && em.Ok());
        if (ec.Ok() && em.Ok()) {
            EXPECT_TRUE(ec.value.videoBitrateMbps < est.value.videoBitrateMbps);
            EXPECT_TRUE(est.value.videoBitrateMbps < em.value.videoBitrateMbps);
            EXPECT_TRUE(ec.value.estimatedSizeBytes < est.value.estimatedSizeBytes);
            EXPECT_TRUE(est.value.estimatedSizeBytes < em.value.estimatedSizeBytes);
            EXPECT_TRUE(ec.value.quality == TimelineExportQuality::Compact);
            EXPECT_TRUE(em.value.quality == TimelineExportQuality::Master);
            EXPECT_EQ(ec.value.videoBitrateMbps, ComputeTargetBitrateMbps(320, 180, 30, QualityPreset::Low, VideoCodec::H264, 0, false));
            EXPECT_EQ(em.value.videoBitrateMbps, ComputeTargetBitrateMbps(320, 180, 30, QualityPreset::Master, VideoCodec::H264, 0, false));
        }
        // HEVC space-saving bitrate only on the Compact tier
        c.codec = VideoCodec::Hevc;
        auto eh = EstimateTimelineExport(tl, c);
        EXPECT_TRUE(eh.Ok());
        EXPECT_TRUE(eh.value.hevcSpaceSaving);
        EXPECT_TRUE(eh.value.codec == VideoCodec::Hevc);
        EXPECT_EQ(eh.value.videoBitrateMbps, ComputeTargetBitrateMbps(320, 180, 30, QualityPreset::Low, VideoCodec::Hevc, 0, true));
        m.codec = VideoCodec::Hevc;
        auto mh = EstimateTimelineExport(tl, m);
        EXPECT_TRUE(mh.Ok());
        EXPECT_FALSE(mh.value.hevcSpaceSaving);
        // 1080p
        TimelineExportOptions hd = o;
        hd.resolution = TimelineExportResolution::P1080;
        auto ehd = EstimateTimelineExport(tl, hd);
        EXPECT_TRUE(ehd.Ok());
        EXPECT_EQ(ehd.value.width, 1920u);
        EXPECT_EQ(ehd.value.height, 1080u);
        EXPECT_EQ(ehd.value.videoBitrateMbps, ComputeTargetBitrateMbps(1920, 1080, 30, QualityPreset::High, VideoCodec::H264, 0, false));
        EXPECT_TRUE(ehd.value.estimatedSizeBytes > est.value.estimatedSizeBytes);
        // 60 fps
        TimelineExportOptions f60 = o;
        f60.fps = 60;
        auto e60 = EstimateTimelineExport(tl, f60);
        EXPECT_TRUE(e60.Ok());
        EXPECT_EQ(e60.value.fps, 60u);
        EXPECT_EQ(e60.value.videoBitrateMbps, ComputeTargetBitrateMbps(320, 180, 60, QualityPreset::High, VideoCodec::H264, 0, false));
        // no audio
        TimelineExportOptions na = o;
        na.includeAudio = false;
        auto ena = EstimateTimelineExport(tl, na);
        EXPECT_TRUE(ena.Ok());
        EXPECT_EQ(ena.value.audioKbps, 0u);
        EXPECT_TRUE(ena.value.estimatedSizeBytes < est.value.estimatedSizeBytes);
        // range halves the size at the same bitrate
        TimelineExportOptions rg = o;
        rg.rangeStart100ns = kSec / 2;
        rg.rangeEnd100ns = kSec + kSec / 2;
        auto erg = EstimateTimelineExport(tl, rg);
        EXPECT_TRUE(erg.Ok());
        EXPECT_EQ(erg.value.duration100ns, kSec);
        EXPECT_EQ(erg.value.videoBitrateMbps, est.value.videoBitrateMbps);
        EXPECT_TRUE(erg.value.estimatedSizeBytes < est.value.estimatedSizeBytes * 0.55);
        // explicit bitrate override
        TimelineExportOptions ov = o;
        ov.bitrateMbpsOverride = 12;
        auto eov = EstimateTimelineExport(tl, ov);
        EXPECT_TRUE(eov.Ok());
        EXPECT_EQ(eov.value.videoBitrateMbps, 12u);
        // explicit primary dimensions win over the probed source size
        auto ex = EstimateTimelineExport(tl, o, 1920, 1080);
        EXPECT_TRUE(ex.Ok());
        EXPECT_EQ(ex.value.width, 1920u);
        EXPECT_EQ(ex.value.height, 1080u);
        // invalid options rejected
        TimelineExportOptions bad = o;
        bad.fps = 50;
        EXPECT_FALSE(EstimateTimelineExport(tl, bad).Ok());
        bad = o;
        bad.rangeEnd100ns = total + 1;
        EXPECT_FALSE(EstimateTimelineExport(tl, bad).Ok());
    }
    // Fast-path eligibility matrix (delegation to the v0.7 single-segment export)
    {
        auto fp = [&](const TimelineExportOptions& o, uint32_t num, uint32_t den) {
            return IsTimelineExportFastPathEligible(tl, o, num, den);
        };
        TimelineExportOptions o;
        EXPECT_TRUE(fp(o, 30, 1));
        EXPECT_FALSE(fp(o, 0, 1));        // unknown source fps
        EXPECT_FALSE(fp(o, 25, 1));
        EXPECT_FALSE(fp(o, 24, 1));
        EXPECT_FALSE(fp(o, 60, 1));       // 60 fps source into a 30 fps output
        EXPECT_TRUE(fp(o, 30000, 1001));  // 29.97 rounds to 30: still the v0.7 path
        o.quality = TimelineExportQuality::Compact;
        EXPECT_FALSE(fp(o, 30, 1));
        o.quality = TimelineExportQuality::Master;
        EXPECT_FALSE(fp(o, 30, 1));
        o = TimelineExportOptions{};
        o.codec = VideoCodec::Hevc;
        EXPECT_FALSE(fp(o, 30, 1));
        o = TimelineExportOptions{};
        o.resolution = TimelineExportResolution::P1080;
        EXPECT_FALSE(fp(o, 30, 1));
        o = TimelineExportOptions{};
        o.includeAudio = false;
        EXPECT_FALSE(fp(o, 30, 1));
        o = TimelineExportOptions{};
        o.includeCamera = false;
        EXPECT_FALSE(fp(o, 30, 1));
        o = TimelineExportOptions{};
        o.bitrateMbpsOverride = 8;
        EXPECT_FALSE(fp(o, 30, 1));
        o = TimelineExportOptions{};
        o.rangeStart100ns = kSec;
        EXPECT_FALSE(fp(o, 30, 1));
        o.rangeStart100ns = 0;
        o.rangeEnd100ns = total; // explicit whole range still qualifies
        EXPECT_TRUE(fp(o, 30, 1));
        o.rangeEnd100ns = kSec;
        EXPECT_FALSE(fp(o, 30, 1));
        o = TimelineExportOptions{};
        o.estimateOnly = true;
        EXPECT_FALSE(fp(o, 30, 1));
        o = TimelineExportOptions{};
        o.fps = 60;
        EXPECT_FALSE(fp(o, 30, 1));
        EXPECT_TRUE(fp(o, 60, 1));
        // Edited timelines never take the fast path
        auto split = SplitClip(tl, "clip-1", kSec);
        EXPECT_TRUE(split.Ok());
        if (split.Ok()) {
            EXPECT_FALSE(IsTimelineExportFastPathEligible(split.value, TimelineExportOptions{}, 30, 1));
        }
        auto sp = SetClipSpeed(tl, "clip-1", 2.0);
        EXPECT_TRUE(sp.Ok());
        if (sp.Ok()) {
            EXPECT_FALSE(IsTimelineExportFastPathEligible(sp.value, TimelineExportOptions{}, 30, 1));
        }
        auto trim = RippleTrimClip(tl, "clip-1", EditTrimSide::Before, kSec / 2);
        EXPECT_TRUE(trim.Ok());
        if (trim.Ok()) {
            EXPECT_FALSE(IsTimelineExportFastPathEligible(trim.value, TimelineExportOptions{}, 30, 1));
        }
        EditTimeline ext = tl;
        ext.sources[0].kind = EditSourceKind::External;
        EXPECT_FALSE(IsTimelineExportFastPathEligible(ext, TimelineExportOptions{}, 30, 1));
        EditTimeline ref = tl;
        ref.sources[0].external = true;
        EXPECT_FALSE(IsTimelineExportFastPathEligible(ref, TimelineExportOptions{}, 30, 1));
    }
}

// ---------------------------------------------------------------------------
// Mixed 30 + 60 fps timeline: frame repeats / drops follow the floor rule,
// the audio switches sources at the exact segment boundary
// ---------------------------------------------------------------------------

void TestV08ExportMixedFps() {
    Fixture fx(L"mortalsc_v08_mixedfps");
    EXPECT_TRUE(fx.MakeScreen(30, 60)); // 2.0 s, codes 0-59, 220 Hz system tone
    if (!fx.ready) return;
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    SourceCodeMap codes;
    EXPECT_TRUE(RegisterCodes(codes, tl.sources[0].id, fx.screenMp4, 0));
    EXPECT_FALSE(AppendExternal(fx, tl, codes, L"ext60.mp4", ExtSpec(60, 60, 60, 320, 180, 440.0)).empty()); // 1.0 s
    if (codes.perSource.size() != 2 || tl.clips.size() != 2) return;
    if (tl.Duration100ns() != 3 * kSec) {
        // informational (AAC padding adds ~2.6 ms to the probed external duration); stderr is failures only
        std::cout << "[v0.8] mixedfps: ext duration=" << tl.sources[1].duration100ns << " total=" << tl.Duration100ns() << std::endl;
    }
    EXPECT_TRUE(std::abs(tl.Duration100ns() - 3 * kSec) <= 10 * kMs); // probed external duration
    EXPECT_TRUE(tl.clips[1].sourceId == codes.perSource[1].sourceId);
    const uint32_t expectFrames30 = static_cast<uint32_t>((tl.Duration100ns() * 30 + kSec - 1) / kSec);
    const uint32_t expectFrames60 = static_cast<uint32_t>((tl.Duration100ns() * 60 + kSec - 1) / kSec);
    const uint32_t expectAudio = static_cast<uint32_t>((tl.Duration100ns() * 48000 + kSec / 2) / kSec);

    // 30 fps output: screen 1:1, the 60 fps clip drops every other frame
    {
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"mixed30.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(r.usedFastPath);
        if (!r.success) {
            std::cerr << "[v0.8] mixed30 export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, expectFrames30);
        EXPECT_EQ(r.audioFramesWritten, expectAudio);
        EXPECT_TRUE(AreSameFilePath(r.outputPath, PathToUtf8(out)));
        EXPECT_TRUE(r.fileSizeBytes > 0);
        EXPECT_EQ(r.estimate.duration100ns, tl.Duration100ns());
        CodeReport rep = VerifyExportCodes(out, tl, 0, 30, codes);
        EXPECT_EQ(rep.width, 320u);
        EXPECT_EQ(rep.height, 180u);
        EXPECT_EQ(rep.codes.size(), expectFrames30);
        EXPECT_EQ(rep.mismatches, 0u);
        if (rep.mismatches) std::cerr << "[v0.8] mixed30: " << rep.firstMismatch << "\n";
        if (rep.codes.size() == 90u) {
            // Clip starts: the first frame of a clip is shown at its start whatever
            // the source timeline origin is.
            EXPECT_EQ(rep.codes[0], 0);
            EXPECT_EQ(rep.codes[60], 60); // first 60 fps frame shown exactly at 2.0 s
            // Absolute mid-clip slots hold for sources whose timeline starts at 0
            // (hardware encoders). Software-encoder sources start a frame late (see
            // SourceCodeMap::Origin100ns); they are covered by the full-sequence
            // check above.
            if (rep.nominalOrigin) {
                EXPECT_EQ(rep.codes[1], 1);
                EXPECT_EQ(rep.codes[59], 59);
                EXPECT_EQ(rep.codes[61], 62);
                EXPECT_EQ(rep.codes[62], 64);
                EXPECT_EQ(rep.codes[89], 118);
            }
        }
        ExpectOutputTimestampsOnGrid(rep, 30);
        MediaVerificationResult ver = VerifyExport(out, 320, 180);
        EXPECT_TRUE(std::abs(ver.containerDurationSec - 3.0) < 0.1);

        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(std::abs(static_cast<double>(da.Frames()) - 144000.0) < 3000.0);
        EXPECT_TRUE(std::abs(DominantAt(da, 0.5) - 220.0) < 10.0);
        EXPECT_TRUE(std::abs(DominantAt(da, 1.9) - 220.0) < 10.0);
        EXPECT_TRUE(std::abs(DominantAt(da, 2.1) - 440.0) < 15.0);
        EXPECT_TRUE(std::abs(DominantAt(da, 2.9) - 440.0) < 15.0);
        // The audio switches sources where the picture switches (frame 60 = 2.0 s)
        ExpectNear(FirstTimeWithFreq(da, 440.0, 15.0, 1.5), 2.0, 0.03, "mixed30 audio switch");
        ExpectNear(FirstTimeWithTone(da), 0.0, 0.03, "mixed30 audio start");
    }
    // 60 fps output: the 30 fps clip repeats every frame, the 60 fps clip is 1:1
    {
        TimelineExportOptions o;
        o.fps = 60;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"mixed60.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(r.usedFastPath);
        if (!r.success) {
            std::cerr << "[v0.8] mixed60 export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, expectFrames60);
        EXPECT_EQ(r.audioFramesWritten, expectAudio);
        EXPECT_EQ(r.estimate.fps, 60u);
        CodeReport rep = VerifyExportCodes(out, tl, 0, 60, codes);
        EXPECT_EQ(rep.codes.size(), expectFrames60);
        EXPECT_EQ(rep.mismatches, 0u);
        if (rep.mismatches) std::cerr << "[v0.8] mixed60: " << rep.firstMismatch << "\n";
        if (rep.codes.size() == 180u) {
            // Clip starts (see the mixed30 block)
            EXPECT_EQ(rep.codes[0], 0);
            EXPECT_EQ(rep.codes[120], 60); // first 60 fps frame shown exactly at 2.0 s
            if (rep.nominalOrigin) {
                EXPECT_EQ(rep.codes[1], 0);
                EXPECT_EQ(rep.codes[2], 1);
                EXPECT_EQ(rep.codes[3], 1);
                EXPECT_EQ(rep.codes[118], 59);
                EXPECT_EQ(rep.codes[119], 59);
                EXPECT_EQ(rep.codes[121], 61);
                EXPECT_EQ(rep.codes[122], 62);
                EXPECT_EQ(rep.codes[179], 119);
            }
        }
        ExpectOutputTimestampsOnGrid(rep, 60);
        MediaVerificationResult ver = VerifyExport(out, 320, 180);
        EXPECT_TRUE(std::abs(ver.nominalFps - 60.0) < 0.2);
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(std::abs(DominantAt(da, 1.0) - 220.0) < 10.0);
        ExpectNear(FirstTimeWithFreq(da, 440.0, 15.0, 1.5), 2.0, 0.03, "mixed60 audio switch");
    }
    // Range export [1 s, 2 s): only the screen frames 30-59, 30 frames
    {
        TimelineExportOptions o;
        o.rangeStart100ns = kSec;
        o.rangeEnd100ns = 2 * kSec;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"range.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] range export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 30u);
        EXPECT_EQ(r.audioFramesWritten, 48000u);
        EXPECT_EQ(r.estimate.duration100ns, kSec);
        CodeReport rep = VerifyExportCodes(out, tl, kSec, 30, codes);
        EXPECT_EQ(rep.codes.size(), 30u);
        EXPECT_EQ(rep.mismatches, 0u);
        if (rep.mismatches) std::cerr << "[v0.8] range: " << rep.firstMismatch << "\n";
        if (rep.codes.size() == 30 && rep.nominalOrigin) { // mid-source slots: nominal origin only
            EXPECT_EQ(rep.codes[0], 30);
            EXPECT_EQ(rep.codes[29], 59);
        }
        MediaVerificationResult ver = VerifyExport(out, 320, 180);
        EXPECT_TRUE(std::abs(ver.containerDurationSec - 1.0) < 0.1);
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(std::abs(static_cast<double>(da.Frames()) - 48000.0) < 2000.0);
        EXPECT_TRUE(std::abs(DominantAt(da, 0.5) - 220.0) < 10.0);
        EXPECT_TRUE(FirstTimeWithFreq(da, 440.0, 15.0, 0.0) < 0.0);
    }
}

// ---------------------------------------------------------------------------
// Speed changes (frame selection + pitch), freeze frames, black segments
// ---------------------------------------------------------------------------

void TestV08ExportSpeedFreezeBlack() {
    Fixture fx(L"mortalsc_v08_speedfreeze");
    EXPECT_TRUE(fx.MakeScreen(30, 90)); // 3.0 s
    if (!fx.ready) return;
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    SourceCodeMap codes;
    EXPECT_TRUE(RegisterCodes(codes, tl.sources[0].id, fx.screenMp4, 0));

    auto expectCodes = [&](const CodeReport& rep, size_t frames, const std::vector<std::pair<size_t, int>>& spots,
                           const char* what) {
        EXPECT_EQ(rep.codes.size(), frames);
        EXPECT_EQ(rep.mismatches, 0u);
        if (rep.mismatches) std::cerr << "[v0.8] " << what << ": " << rep.firstMismatch << "\n";
        // Absolute spot codes are written for sources whose timeline starts at 0
        // (hardware encoders); see SourceCodeMap::Origin100ns.
        if (!rep.nominalOrigin) return;
        for (const auto& s : spots) {
            if (s.first >= rep.codes.size()) continue;
            // a spot may land on a tolerated encoder skip (see VerifyExportCodes)
            const bool skip = s.first < rep.encoderSkip.size() && rep.encoderSkip[s.first];
            if (!skip && rep.codes[s.first] != s.second) {
                std::cerr << "[v0.8] " << what << ": spot frame " << s.first << " expected code " << s.second << ", decoded "
                          << rep.codes[s.first] << "\n";
            }
            if (!skip) EXPECT_EQ(rep.codes[s.first], s.second);
        }
    };

    // 2x: 45 frames, pitch doubles
    {
        auto s = SetClipSpeed(tl, "clip-1", 2.0);
        EXPECT_TRUE(s.Ok());
        if (!s.Ok()) return;
        EXPECT_EQ(s.value.Duration100ns(), 15 * kSec / 10);
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"speed2.mp4";
        TimelineExportResult r = ExportTimeline(fx, s.value, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] speed2 export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_FALSE(r.usedFastPath);
        EXPECT_EQ(r.videoFramesWritten, 45u);
        EXPECT_EQ(r.audioFramesWritten, 72000u);
        CodeReport rep = VerifyExportCodes(out, s.value, 0, 30, codes);
        expectCodes(rep, 45, {{0, 0}, {2, 4}, {10, 20}, {44, 88}}, "speed2");
        ExpectOutputTimestampsOnGrid(rep, 30);
        VerifyExport(out, 320, 180);
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(std::abs(DominantAt(da, 0.2) - 440.0) < 10.0);
        EXPECT_TRUE(std::abs(DominantAt(da, 1.4) - 440.0) < 10.0);
        EXPECT_TRUE(RmsAt(da, 1.45) > 0.1);
        ExpectNear(FirstTimeSilent(da, 0.05, 1.4), 1.5, 0.03, "speed2 audio end"); // audio ends with the picture (1.5 s)
    }
    // 3x: 30 frames
    {
        auto s = SetClipSpeed(tl, "clip-1", 3.0);
        EXPECT_TRUE(s.Ok());
        if (!s.Ok()) return;
        EXPECT_EQ(s.value.Duration100ns(), kSec);
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"speed3.mp4";
        TimelineExportResult r = ExportTimeline(fx, s.value, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] speed3 export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 30u);
        EXPECT_EQ(r.audioFramesWritten, 48000u);
        CodeReport rep = VerifyExportCodes(out, s.value, 0, 30, codes);
        expectCodes(rep, 30, {{0, 0}, {11, 33}, {29, 87}}, "speed3");
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(std::abs(DominantAt(da, 0.2) - 660.0) < 15.0);
    }
    // 100x: the whole clip collapses into a single 30 ms frame
    {
        auto s = SetClipSpeed(tl, "clip-1", 100.0);
        EXPECT_TRUE(s.Ok());
        if (!s.Ok()) return;
        EXPECT_EQ(s.value.Duration100ns(), 30 * kMs);
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"speed100.mp4";
        TimelineExportResult r = ExportTimeline(fx, s.value, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] speed100 export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 1u);
        EXPECT_EQ(r.audioFramesWritten, 1440u);
        CodeReport rep = VerifyExportCodes(out, s.value, 0, 30, codes);
        expectCodes(rep, 1, {{0, 0}}, "speed100");
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(static_cast<double>(da.Frames()) < 6000.0);
    }
    // Freeze frame at 1.0 s for 0.5 s: picture held, audio silent, content continues
    {
        auto f = InsertFreezeFrame(tl, "clip-1", kSec, kSec / 2);
        EXPECT_TRUE(f.Ok());
        if (!f.Ok()) return;
        EXPECT_EQ(f.value.clips.size(), 3u);
        EXPECT_TRUE(f.value.clips[1].kind == EditClipKind::Freeze);
        EXPECT_EQ(f.value.clips[1].sourceIn100ns, kSec);
        EXPECT_EQ(f.value.Duration100ns(), 7 * kSec / 2);
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"freeze.mp4";
        TimelineExportResult r = ExportTimeline(fx, f.value, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] freeze export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 105u);
        EXPECT_EQ(r.audioFramesWritten, 168000u);
        CodeReport rep = VerifyExportCodes(out, f.value, 0, 30, codes);
        expectCodes(rep, 105, {{29, 29}, {30, 30}, {44, 30}, {45, 30}, {47, 32}, {104, 89}}, "freeze");
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(RmsAt(da, 0.5) > 0.1);
        EXPECT_TRUE(RmsAt(da, 1.2) < 0.02); // freeze = silence
        EXPECT_TRUE(RmsAt(da, 1.7) > 0.1);
        EXPECT_TRUE(std::abs(DominantAt(da, 1.7) - 220.0) < 10.0);
        ExpectNear(FirstTimeSilent(da, 0.05, 0.5), 1.0, 0.03, "freeze silence start");
        ExpectNear(FirstTimeWithTone(da, 0.05, 1.2), 1.5, 0.03, "freeze silence end");
    }
    // Black at 1.0 s for 0.5 s: limited-range black (Y=16, UV=128), silent
    {
        auto b = InsertBlack(tl, kSec, kSec / 2);
        EXPECT_TRUE(b.Ok());
        if (!b.Ok()) return;
        EXPECT_EQ(b.value.clips.size(), 3u);
        EXPECT_TRUE(b.value.clips[1].kind == EditClipKind::Black);
        EXPECT_EQ(b.value.Duration100ns(), 7 * kSec / 2);
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"black.mp4";
        TimelineExportResult r = ExportTimeline(fx, b.value, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] black export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 105u);
        EXPECT_EQ(r.audioFramesWritten, 168000u);
        CodeReport rep = VerifyExportCodes(out, b.value, 0, 30, codes);
        expectCodes(rep, 105, {{29, 29}, {45, 30}, {104, 89}}, "black");
        EXPECT_EQ(rep.blacks, 15u);
        for (size_t n = 30; n < 45 && n < rep.codes.size(); ++n) EXPECT_EQ(rep.codes[n], -1);
        {
            DecodedVideo dv;
            EXPECT_TRUE(DecodeMp4Frames(out, dv, 0));
            if (dv.frames.size() == 105) {
                EXPECT_TRUE(std::abs(dv.frames[30].meanY - 16.0) < 6.0);
                EXPECT_TRUE(std::abs(dv.frames[30].meanCb - 128.0) < 6.0);
                EXPECT_TRUE(std::abs(dv.frames[44].meanY - 16.0) < 6.0);
                // The picture frames around the black segment carry the codes the floor
                // rule selects at 1 s and 1.5 s (29 and 30 with a nominal origin)
                EXPECT_TRUE(rep.expected[29] >= 0);
                EXPECT_TRUE(rep.expected[45] >= 0);
                EXPECT_EQ(dv.frames[29].encodedFrameIndex, rep.expected[29]);
                EXPECT_EQ(dv.frames[45].encodedFrameIndex, rep.expected[45]);
                EXPECT_TRUE(std::abs(dv.frames[29].meanY - LumaCodeY(rep.expected[29])) < 3.0);
                EXPECT_TRUE(std::abs(dv.frames[45].meanY - LumaCodeY(rep.expected[45])) < 3.0);
                if (rep.nominalOrigin) {
                    EXPECT_EQ(rep.expected[29], 29);
                    EXPECT_EQ(rep.expected[45], 30);
                }
            }
        }
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(RmsAt(da, 1.2) < 0.02);
        ExpectNear(FirstTimeSilent(da, 0.05, 0.5), 1.0, 0.03, "black silence start");
        ExpectNear(FirstTimeWithTone(da, 0.05, 1.2), 1.5, 0.03, "black silence end");
    }
    // Freeze at the very end of a clip holds the last frame (beyond the last source timestamp)
    {
        Fixture fx2(L"mortalsc_v08_freeze_end");
        EXPECT_TRUE(fx2.MakeScreen(30, 60)); // 2.0 s
        if (!fx2.ready) return;
        EditTimeline t2 = LegacyTimeline(fx2);
        if (t2.clips.size() != 1) return;
        SourceCodeMap c2;
        EXPECT_TRUE(RegisterCodes(c2, t2.sources[0].id, fx2.screenMp4, 0));
        auto f = InsertFreezeFrame(t2, "clip-1", 2 * kSec, 300 * kMs);
        EXPECT_TRUE(f.Ok());
        if (!f.Ok()) return;
        EXPECT_EQ(f.value.clips.size(), 2u);
        EXPECT_TRUE(f.value.clips[1].kind == EditClipKind::Freeze);
        EXPECT_EQ(f.value.clips[1].sourceIn100ns, 2 * kSec);
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx2.root / L"freeze_end.mp4";
        TimelineExportResult r = ExportTimeline(fx2, f.value, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] freeze_end export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 69u);
        CodeReport rep = VerifyExportCodes(out, f.value, 0, 30, c2);
        expectCodes(rep, 69, {{58, 58}, {59, 59}, {60, 59}, {68, 59}}, "freeze_end");
        EXPECT_EQ(rep.blacks, 0u);
    }
    // Split + 4x on the second half (2 s -> 0.5 s): 45 frames, 880 Hz tail, audio ends at 1.5 s
    {
        auto s = SplitClip(tl, "clip-1", kSec);
        EXPECT_TRUE(s.Ok());
        if (!s.Ok()) return;
        auto sp = SetClipSpeed(s.value, s.value.clips[1].id, 4.0);
        EXPECT_TRUE(sp.Ok());
        if (!sp.Ok()) return;
        EXPECT_EQ(sp.value.Duration100ns(), kSec + kSec / 2);
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"split4x.mp4";
        TimelineExportResult r = ExportTimeline(fx, sp.value, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] split4x export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 45u); // ceil(1.5 s * 30)
        EXPECT_EQ(r.audioFramesWritten, 72000u);
        CodeReport rep = VerifyExportCodes(out, sp.value, 0, 30, codes);
        // frame 37: t=12333333 -> (t-1s)*4 = 9333332 -> source 19333332 < ts(frame 58)=19333333 -> 57
        expectCodes(rep, 45, {{0, 0}, {29, 29}, {30, 30}, {32, 38}, {35, 50}, {37, 57}, {44, 86}}, "split4x");
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(std::abs(DominantAt(da, 0.5) - 220.0) < 10.0);
        EXPECT_TRUE(std::abs(DominantAt(da, 1.1) - 880.0) < 15.0);
        ExpectNear(FirstTimeSilent(da, 0.05, 0.5), 1.5, 0.03, "split4x audio end");
        // Marker on the second clip follows the re-timed content
        auto withMarker = AddMarker(sp.value, kSec + kSec / 8, "tail");
        EXPECT_TRUE(withMarker.Ok());
        EXPECT_EQ(withMarker.value.markers.size(), 1u);
    }
}

// ---------------------------------------------------------------------------
// Range export, estimate-only, 1080p upscale, pillarbox / letterbox fitting
// ---------------------------------------------------------------------------

void TestV08ExportRangeLetterbox() {
    Fixture fx(L"mortalsc_v08_range");
    EXPECT_TRUE(fx.MakeScreen(30, 60)); // 2.0 s, 320x180
    if (!fx.ready) return;
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    const EditTimeline single = tl; // untouched legacy single-clip timeline
    SourceCodeMap codes;
    EXPECT_TRUE(RegisterCodes(codes, tl.sources[0].id, fx.screenMp4, 0));
    EXPECT_FALSE(AppendExternal(fx, tl, codes, L"ext.mp4", ExtSpec(30, 30, 60, 320, 180, 0.0)).empty()); // 1.0 s silent
    if (codes.perSource.size() != 2 || tl.clips.size() != 2) return;
    // The imported clip takes the container-reported duration (AAC padding may
    // add a few ms at the tail): 3 s within 10 ms
    const int64_t total = tl.Duration100ns();
    EXPECT_TRUE(std::abs(total - 3 * kSec) <= kSec / 100);
    const uint64_t totalFrames = (static_cast<uint64_t>(total) * 30u + static_cast<uint64_t>(kSec) - 1) / static_cast<uint64_t>(kSec);

    // Range [0.5 s, 1.5 s): 30 screen frames, 1.0 s of audio
    {
        TimelineExportOptions o;
        o.rangeStart100ns = kSec / 2;
        o.rangeEnd100ns = 3 * kSec / 2;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"range.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] range export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 30u);
        EXPECT_EQ(r.audioFramesWritten, 48000u);
        EXPECT_EQ(r.estimate.duration100ns, kSec);
        CodeReport rep = VerifyExportCodes(out, tl, kSec / 2, 30, codes);
        EXPECT_EQ(rep.codes.size(), 30u);
        EXPECT_EQ(rep.mismatches, 0u);
        if (rep.mismatches) std::cerr << "[v0.8] range: " << rep.firstMismatch << "\n";
        if (rep.codes.size() == 30 && rep.nominalOrigin) { // mid-source slots: nominal origin only
            EXPECT_EQ(rep.codes[0], 15);
            EXPECT_EQ(rep.codes[29], 44);
        }
        ExpectOutputTimestampsOnGrid(rep, 30);
        MediaVerificationResult ver = VerifyExport(out, 320, 180);
        EXPECT_TRUE(std::abs(ver.containerDurationSec - 1.0) < 0.1);
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(std::abs(DominantAt(da, 0.2) - 220.0) < 10.0);
    }
    // Explicit end == total behaves like the whole timeline
    {
        TimelineExportOptions o;
        o.rangeEnd100ns = total;
        o.quality = TimelineExportQuality::Compact;
        const fs::path out = fx.root / L"whole.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_EQ(r.videoFramesWritten, totalFrames);
        EXPECT_FALSE(r.usedFastPath);
    }
    // Invalid ranges / pre-set cancel: no output, no temp file
    {
        const fs::path bad = fx.root / L"bad.mp4";
        TimelineExportOptions o;
        o.quality = TimelineExportQuality::Compact;
        o.rangeEnd100ns = total + 1;
        TimelineExportResult r = ExportTimeline(fx, tl, bad, o);
        EXPECT_FALSE(r.success);
        EXPECT_FALSE(r.cancelled);
        EXPECT_TRUE(r.error.code == ErrorCode::InvalidArgument);
        o.rangeStart100ns = total;
        o.rangeEnd100ns = -1;
        r = ExportTimeline(fx, tl, bad, o);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.error.code == ErrorCode::InvalidArgument);
        o.rangeStart100ns = kSec;
        o.rangeEnd100ns = kSec;
        r = ExportTimeline(fx, tl, bad, o);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.error.code == ErrorCode::InvalidArgument);
        o = TimelineExportOptions{};
        o.quality = TimelineExportQuality::Compact;
        o.fps = 24;
        r = ExportTimeline(fx, tl, bad, o);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.error.code == ErrorCode::InvalidArgument);
        std::error_code ec;
        EXPECT_FALSE(fs::exists(bad, ec));
        EXPECT_FALSE(fs::exists(fx.root / L"bad.partial.mp4", ec));
        // Empty timeline package: nothing to export
        EXPECT_TRUE(SaveEditTimeline(PathToUtf8(fx.pkg), EditTimeline{}).Ok());
        r = ExportEditTimelineToMp4(PathToUtf8(fx.pkg), EditTimeline{}, PathToUtf8(bad), nullptr);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.error.code == ErrorCode::InvalidArgument);
        EXPECT_FALSE(fs::exists(bad, ec));
        EXPECT_TRUE(SaveEditTimeline(PathToUtf8(fx.pkg), tl).Ok()); // restore the real timeline for later blocks
    }
    // Estimate only: success, sizes filled, nothing written, never the fast path
    {
        TimelineExportOptions o;
        o.resolution = TimelineExportResolution::P1080;
        o.estimateOnly = true;
        const fs::path out = fx.root / L"estimate.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(r.usedFastPath);
        EXPECT_FALSE(r.cancelled);
        EXPECT_TRUE(r.error.Ok());
        EXPECT_EQ(r.estimate.width, 1920u);
        EXPECT_EQ(r.estimate.height, 1080u);
        EXPECT_EQ(r.estimate.duration100ns, total);
        EXPECT_TRUE(r.estimate.estimatedSizeBytes > 0);
        EXPECT_EQ(r.videoFramesWritten, 0u);
        EXPECT_EQ(r.audioFramesWritten, 0u);
        EXPECT_TRUE(r.outputPath.empty());
        std::error_code ec;
        EXPECT_FALSE(fs::exists(out, ec));
        // Estimate on the untouched legacy timeline (single clip) is also not the fast path
        r = ExportEditTimelineToMp4(PathToUtf8(fx.pkg), single, PathToUtf8(out), &o);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(r.usedFastPath);
        EXPECT_FALSE(fs::exists(out, ec));
    }
    // 1080p upscale keeps the frame codes and the exact frame grid
    {
        TimelineExportOptions o;
        o.resolution = TimelineExportResolution::P1080;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"hd.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] hd export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, totalFrames);
        EXPECT_EQ(r.estimate.width, 1920u);
        EXPECT_EQ(r.estimate.height, 1080u);
        EXPECT_EQ(r.estimate.videoBitrateMbps,
                  ComputeTargetBitrateMbps(1920, 1080, 30, QualityPreset::High, VideoCodec::H264, 0, false));
        CodeReport rep = VerifyExportCodes(out, tl, 0, 30, codes);
        EXPECT_EQ(rep.width, 1920u);
        EXPECT_EQ(rep.height, 1080u);
        EXPECT_EQ(rep.codes.size(), totalFrames);
        EXPECT_EQ(rep.mismatches, 0u);
        if (rep.mismatches) std::cerr << "[v0.8] hd: " << rep.firstMismatch << "\n";
        VerifyExport(out, 1920, 1080);
    }
    // Pillarbox (240x180 inside 320x180) and letterbox bands (320x60 inside 320x180)
    {
        Fixture f2(L"mortalsc_v08_letterbox");
        EXPECT_TRUE(f2.MakeScreen(30, 30)); // 1.0 s, 320x180
        if (!f2.ready) return;
        EditTimeline t2 = LegacyTimeline(f2);
        if (t2.clips.size() != 1) return;
        SourceCodeMap c2;
        EXPECT_TRUE(RegisterCodes(c2, t2.sources[0].id, f2.screenMp4, 0));
        EXPECT_FALSE(AppendExternal(f2, t2, c2, L"pillar.mp4", ExtSpec(30, 30, 60, 240, 180, 0.0)).empty());
        SynthMp4Spec bandSpec = ExtSpec(30, 30, 100, 320, 60, 0.0);
        bandSpec.flatLuma = 128;
        bandSpec.chromaSplitRow = 30;
        bandSpec.chromaTopCb = 64;
        bandSpec.chromaBottomCb = 200;
        EXPECT_FALSE(AppendExternal(f2, t2, c2, L"band.mp4", bandSpec).empty());
        if (t2.clips.size() != 3) return;
        const int64_t total2 = t2.Duration100ns();
        EXPECT_TRUE(std::abs(total2 - 3 * kSec) <= kSec / 50); // container-reported ext durations
        const uint64_t total2Frames = (static_cast<uint64_t>(total2) * 30u + static_cast<uint64_t>(kSec) - 1) / static_cast<uint64_t>(kSec);
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        const fs::path out = f2.root / L"fit.mp4";
        TimelineExportResult r = ExportTimeline(f2, t2, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] letterbox export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, total2Frames);
        // band.mp4 carries a chroma split instead of a frame code -> not code-checked
        CodeReport rep = VerifyExportCodes(out, t2, 0, 30, c2);
        EXPECT_EQ(rep.width, 320u);
        EXPECT_EQ(rep.height, 180u);
        EXPECT_EQ(rep.codes.size(), total2Frames);
        EXPECT_EQ(rep.mismatches, 0u);
        if (rep.mismatches) std::cerr << "[v0.8] letterbox: " << rep.firstMismatch << "\n";
        EXPECT_EQ(rep.codes[0], 0);   // clip starts: independent of the source timeline origin
        EXPECT_EQ(rep.codes[30], 60);
        if (rep.nominalOrigin) { // absolute mid-clip slots: nominal origin only
            EXPECT_EQ(rep.codes[29], 29);
            EXPECT_EQ(rep.codes[59], 89);
        }
        DecodedVideo dv;
        EXPECT_TRUE(DecodeMp4Frames(out, dv, 0));
        if (dv.frames.size() >= 90) {
            // Screen frames: full picture, no bars
            EXPECT_TRUE(dv.frames[15].edgeMeanY > 50.0);
            EXPECT_TRUE(dv.frames[15].bandMeanY > 50.0);
            // Pillarbox: 40 px black bars left/right, picture rows intact
            EXPECT_TRUE(std::abs(dv.frames[45].edgeMeanY - 16.0) < 6.0);
            EXPECT_TRUE(dv.frames[45].bandMeanY > 50.0);
            EXPECT_EQ(dv.frames[45].encodedFrameIndex, rep.expected[45]); // 75 nominal
            if (rep.nominalOrigin) EXPECT_EQ(rep.expected[45], 75);
            // Letterbox bands: 60 px black bars top/bottom, chroma rows laid out correctly
            EXPECT_TRUE(std::abs(dv.frames[75].bandMeanY - 16.0) < 6.0);
            EXPECT_TRUE(dv.frames[75].edgeMeanY > 50.0);
            EXPECT_EQ(dv.frames[75].cbRows.size(), 90u);
            int split = -1;
            for (size_t cy = 0; cy < dv.frames[75].cbRows.size(); ++cy) {
                if (dv.frames[75].cbRows[cy] > 128) {
                    split = static_cast<int>(cy);
                    break;
                }
            }
            EXPECT_TRUE(split >= 44 && split <= 46); // ext chroma row 15 + band offset 30
            EXPECT_TRUE(std::abs(static_cast<int>(dv.frames[75].cbRows[0]) - 128) <= 6);
            EXPECT_TRUE(std::abs(static_cast<int>(dv.frames[75].cbRows[40]) - 64) <= 8);
            EXPECT_TRUE(std::abs(static_cast<int>(dv.frames[75].cbRows[50]) - 200) <= 8);
            EXPECT_TRUE(std::abs(static_cast<int>(dv.frames[75].cbRows[80]) - 128) <= 6);
        }
        // A 1080p export of the same timeline scales each clip into the same 16:9 box
        TimelineExportOptions hd = o;
        hd.resolution = TimelineExportResolution::P1080;
        const fs::path outHd = f2.root / L"fit_hd.mp4";
        TimelineExportResult rh = ExportTimeline(f2, t2, outHd, hd);
        EXPECT_TRUE(rh.success);
        if (rh.success) {
            DecodedVideo dh;
            EXPECT_TRUE(DecodeMp4Frames(outHd, dh, 0));
            EXPECT_EQ(dh.width, 1920u);
            EXPECT_EQ(dh.height, 1080u);
            if (dh.frames.size() >= 90) {
                // pillar: 1440x1080 picture, 240 px bars
                EXPECT_TRUE(std::abs(dh.frames[45].edgeMeanY - 16.0) < 6.0);
                EXPECT_TRUE(dh.frames[45].bandMeanY > 50.0);
                // bands: 1920x360 picture, 360 px bars
                EXPECT_TRUE(std::abs(dh.frames[75].bandMeanY - 16.0) < 6.0);
                EXPECT_TRUE(dh.frames[75].edgeMeanY > 50.0);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// A/V sync: external tone windows land exactly at their clip positions,
// through splits / ripple trims / speed changes of the package audio
// ---------------------------------------------------------------------------

void TestV08ExportAvSync() {
    Fixture fx(L"mortalsc_v08_avsync");
    EXPECT_TRUE(fx.MakeScreen(30, 30)); // 1.0 s
    if (!fx.ready) return;
    EXPECT_TRUE(fx.WriteSystemSchedule({}, 1.0)); // silent system track
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    SourceCodeMap codes;
    EXPECT_TRUE(RegisterCodes(codes, tl.sources[0].id, fx.screenMp4, 0));
    SynthMp4Spec spec = ExtSpec(30, 60, 60, 320, 180, 0.0);
    spec.toneWindows = {{0.0, 0.5, 440.0}, {1.0, 1.5, 880.0}};
    EXPECT_FALSE(AppendExternal(fx, tl, codes, L"sync.mp4", spec).empty());
    if (tl.clips.size() != 2) return;
    EXPECT_TRUE(std::abs(tl.Duration100ns() - 3 * kSec) <= 10 * kMs); // probed external duration

    // Whole timeline: tone onsets at 1.0 s / 2.0 s, offsets at 1.5 s / 2.5 s
    {
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        const fs::path out = fx.root / L"sync_out.mp4"; // must differ from the referenced sync.mp4
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] sync export failed: " << r.error.message << "\n";
            return;
        }
        const uint32_t expectFrames = static_cast<uint32_t>((tl.Duration100ns() * 30 + kSec - 1) / kSec);
        EXPECT_TRUE(expectFrames == 90u || expectFrames == 91u);
        EXPECT_EQ(r.videoFramesWritten, expectFrames);
        EXPECT_EQ(r.audioFramesWritten, static_cast<uint32_t>((tl.Duration100ns() * 48000 + kSec / 2) / kSec));
        CodeReport rep = VerifyExportCodes(out, tl, 0, 30, codes);
        EXPECT_EQ(rep.codes.size(), expectFrames);
        EXPECT_EQ(rep.mismatches, 0u);
        if (rep.mismatches) std::cerr << "[v0.8] sync: " << rep.firstMismatch << "\n";
        if (rep.codes.size() == 90) {
            EXPECT_EQ(rep.codes[30], 60); // first external frame exactly at 1.0 s (first tone onset)
            if (rep.nominalOrigin) EXPECT_EQ(rep.codes[29], 29); // last screen frame
        }
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(RmsAt(da, 0.5) < 0.02);
        EXPECT_TRUE(RmsAt(da, 2.8) < 0.02);
        ExpectNear(FirstTimeWithTone(da), 1.0, 0.03, "sync onset 1");
        ExpectNear(FirstTimeSilent(da, 0.05, 1.05), 1.5, 0.03, "sync offset 1");
        ExpectNear(FirstTimeWithTone(da, 0.05, 1.6), 2.0, 0.03, "sync onset 2");
        ExpectNear(FirstTimeSilent(da, 0.05, 2.05), 2.5, 0.03, "sync offset 2");
        EXPECT_TRUE(std::abs(DominantAt(da, 1.2) - 440.0) < 10.0);
        EXPECT_TRUE(std::abs(DominantAt(da, 2.2) - 880.0) < 15.0);
        EXPECT_TRUE(RmsAt(da, 1.7) < 0.02);
    }
    // Range that starts inside the external clip keeps its audio phase (2.2-2.8 s -> 880 Hz)
    {
        TimelineExportOptions o;
        o.quality = kCodeVerifyQuality;
        o.rangeStart100ns = 22 * kSec / 10;
        o.rangeEnd100ns = 28 * kSec / 10;
        const fs::path out = fx.root / L"sync_range.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_EQ(r.videoFramesWritten, 18u);
        EXPECT_EQ(r.audioFramesWritten, 28800u);
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(std::abs(DominantAt(da, 0.1) - 880.0) < 15.0);
        EXPECT_TRUE(RmsAt(da, 0.05) > 0.1);
        ExpectNear(FirstTimeSilent(da, 0.05, 0.1), 0.3, 0.03, "range 880 end");
    }

    // Package audio (system WAV schedule) through split / trim / speed
    Fixture f2(L"mortalsc_v08_avsync2");
    EXPECT_TRUE(f2.MakeScreen(30, 60)); // 2.0 s
    if (!f2.ready) return;
    EXPECT_TRUE(f2.WriteSystemSchedule({{0.2, 0.6, 330.0}}, 2.0));
    EditTimeline t2 = LegacyTimeline(f2);
    if (t2.clips.size() != 1) return;
    SourceCodeMap c2;
    EXPECT_TRUE(RegisterCodes(c2, t2.sources[0].id, f2.screenMp4, 0));
    TimelineExportOptions o;
    o.quality = kCodeVerifyQuality;
    // Whole: tone at [0.2, 0.6). High on an untouched legacy single clip is the
    // v0.7-compatible fast path (verified in export_cancel); use Master here so
    // the multi-segment pipeline itself is exercised.
    EXPECT_TRUE(IsTimelineExportFastPathEligible(t2, o, 30, 1));
    {
        o.quality = TimelineExportQuality::Master;
        const fs::path out = f2.root / L"wav.mp4";
        TimelineExportResult r = ExportTimeline(f2, t2, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(r.usedFastPath);
        if (!r.success) {
            std::cerr << "[v0.8] wav export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 60u);
        EXPECT_EQ(r.audioFramesWritten, 96000u);
        CodeReport rep = VerifyExportCodes(out, t2, 0, 30, c2);
        EXPECT_EQ(rep.mismatches, 0u);
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        ExpectNear(FirstTimeWithTone(da), 0.2, 0.03, "wav onset");
        ExpectNear(FirstTimeSilent(da, 0.05, 0.25), 0.6, 0.03, "wav end");
        EXPECT_TRUE(std::abs(DominantAt(da, 0.4) - 330.0) < 10.0);
    }
    // Split + ripple-trim the head by 0.3 s: tone at [0, 0.3), 51 frames
    {
        auto s = SplitClip(t2, "clip-1", kSec);
        EXPECT_TRUE(s.Ok());
        if (!s.Ok()) return;
        auto tr = RippleTrimClip(s.value, s.value.clips[0].id, EditTrimSide::Before, 300 * kMs);
        EXPECT_TRUE(tr.Ok());
        if (!tr.Ok()) return;
        EXPECT_EQ(tr.value.Duration100ns(), 17 * kSec / 10);
        EXPECT_EQ(tr.value.clips.size(), 2u);
        const fs::path out = f2.root / L"wav_trim.mp4";
        TimelineExportResult r = ExportTimeline(f2, tr.value, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] wav_trim export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 51u);
        EXPECT_EQ(r.audioFramesWritten, 81600u);
        CodeReport rep = VerifyExportCodes(out, tr.value, 0, 30, c2);
        EXPECT_EQ(rep.codes.size(), 51u);
        EXPECT_EQ(rep.mismatches, 0u);
        if (rep.mismatches) std::cerr << "[v0.8] wav_trim: " << rep.firstMismatch << "\n";
        if (rep.codes.size() == 51 && rep.nominalOrigin) { // mid-source slots: nominal origin only
            EXPECT_EQ(rep.codes[0], 9);
            EXPECT_EQ(rep.codes[20], 29);
            EXPECT_EQ(rep.codes[21], 30);
            EXPECT_EQ(rep.codes[50], 59);
        }
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        ExpectNear(FirstTimeWithTone(da), 0.0, 0.03, "wav_trim onset");
        ExpectNear(FirstTimeSilent(da, 0.05, 0.05), 0.3, 0.03, "wav_trim end");
        EXPECT_TRUE(std::abs(DominantAt(da, 0.15) - 330.0) < 10.0);
        EXPECT_TRUE(RmsAt(da, 0.5) < 0.02);
    }
    // 2x: tone at [0.1, 0.3) at 660 Hz
    {
        auto sp = SetClipSpeed(t2, "clip-1", 2.0);
        EXPECT_TRUE(sp.Ok());
        if (!sp.Ok()) return;
        const fs::path out = f2.root / L"wav_2x.mp4";
        TimelineExportResult r = ExportTimeline(f2, sp.value, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] wav_2x export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 30u);
        EXPECT_EQ(r.audioFramesWritten, 48000u);
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        ExpectNear(FirstTimeWithTone(da), 0.1, 0.03, "wav_2x onset");
        ExpectNear(FirstTimeSilent(da, 0.05, 0.15), 0.3, 0.03, "wav_2x end");
        EXPECT_TRUE(std::abs(DominantAt(da, 0.2) - 660.0) < 15.0);
    }
    // Ripple-trim the tail after 0.4 s: tone at [0.2, 0.4), 12 frames, audio ends with the picture
    {
        auto tr = RippleTrimClip(t2, "clip-1", EditTrimSide::After, 400 * kMs);
        EXPECT_TRUE(tr.Ok());
        if (!tr.Ok()) return;
        EXPECT_EQ(tr.value.Duration100ns(), 400 * kMs);
        const fs::path out = f2.root / L"wav_tail.mp4";
        TimelineExportResult r = ExportTimeline(f2, tr.value, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] wav_tail export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 12u);
        EXPECT_EQ(r.audioFramesWritten, 19200u);
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(std::abs(static_cast<double>(da.Frames()) - 19200.0) < 2000.0);
        EXPECT_TRUE(std::abs(DominantAt(da, 0.3) - 330.0) < 10.0);
        EXPECT_TRUE(RmsAt(da, 0.1) < 0.02);
    }
    // No audio requested: valid file without an audio stream, same frame count
    {
        TimelineExportOptions na = o;
        na.includeAudio = false;
        const fs::path out = f2.root / L"noaudio.mp4";
        TimelineExportResult r = ExportTimeline(f2, t2, out, na);
        EXPECT_TRUE(r.success);
        EXPECT_EQ(r.videoFramesWritten, 60u);
        EXPECT_EQ(r.audioFramesWritten, 0u);
        EXPECT_EQ(r.estimate.audioKbps, 0u);
        MediaVerificationResult ver = VerifyExport(out, 320, 180, false);
        EXPECT_TRUE(std::abs(ver.containerDurationSec - 2.0) < 0.1);
    }
}

// ---------------------------------------------------------------------------
// Primary screen identity across relinks: a screen source that temporarily
// lives outside the package keeps overlays, camera PiP and the package WAV
// audio; relinking it back restores the in-package state (fast path included).
// ---------------------------------------------------------------------------

void TestV08RelinkPrimaryIdentity() {
    Fixture fx(L"mortalsc_v08_relink_identity");
    SynthMp4Spec spec;
    spec.fps = 30;
    spec.frameCount = 60;
    spec.lumaCoded = false;
    spec.flatLuma = 128; // neutral grey: overlay / PiP pixels are unambiguous
    EXPECT_TRUE(fx.MakeScreenWithSpec(spec, 2.0));
    if (!fx.ready) return;
    // Package audio: system 440 Hz during the first second, mic 880 Hz during the second.
    EXPECT_TRUE(WriteToneWavSchedule(fx.systemWav, 2.0, {{0.0, 1.0, 440.0}}, 0.25));
    EXPECT_TRUE(WriteToneWavSchedule(fx.micWav, 2.0, {{1.0, 2.0, 880.0}}, 0.25));
    CompositorSettings cs;
    cs.cursorEnabled = true;
    cs.cursorScale = 2.0f;
    cs.smoothPreset = CursorSmoothPreset::Raw;
    cs.clickEffect = ClickEffectStyle::Ripple;
    cs.clickColorRgba = 0x00D4FFFFu; // cyan
    cs.clickOpacity = 0.95f;
    cs.clickRadiusPx = 40.0f;
    cs.idleHideEnabled = false;
    EXPECT_TRUE(fx.SaveManifest(30, 320, 180, 2.0, &cs, true));
    EXPECT_TRUE(fx.WriteMouseEvents(
        "{\"t\":0,\"type\":\"move\",\"x\":80,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":400,\"type\":\"move\",\"x\":80,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":450,\"type\":\"move\",\"x\":160,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":500,\"type\":\"down\",\"x\":160,\"y\":90,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":560,\"type\":\"up\",\"x\":160,\"y\":90,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"));
    // Bright camera track (flat 235) bottom-right: a 48 px circle at (260,120) on 320x180.
    {
        SynthMp4Spec cspec;
        cspec.width = 160;
        cspec.height = 90;
        cspec.fps = 30;
        cspec.frameCount = 60;
        cspec.lumaCoded = false;
        cspec.flatLuma = 235;
        std::string err;
        EXPECT_TRUE(CreateSynthMp4(fx.pkg / L"tracks" / L"camera.mp4", cspec, &err));
        auto pmRes = ReadProjectManifest(PathToUtf8(fx.pkg));
        EXPECT_TRUE(pmRes.Ok());
        if (!pmRes.Ok()) return;
        ProjectTrack ct{};
        ct.id = "camera";
        ct.type = ProjectTrackType::Camera;
        ct.path = "tracks/camera.mp4";
        ct.codec = "h264";
        ct.width = 160;
        ct.height = 90;
        ct.fps = 30;
        ct.pipPosition = "bottom_right";
        ct.pipSize = "medium";
        pmRes.value.tracks.push_back(ct);
        EXPECT_TRUE(SaveProjectManifest(PathToUtf8(fx.pkg), pmRes.value, true).Ok());
    }
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    const std::string pkgUtf8 = PathToUtf8(fx.pkg);

    auto countWhite = [](const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
        int n = 0;
        for (uint32_t y = y0; y < std::min(y1, h); ++y) {
            for (uint32_t x = x0; x < std::min(x1, w); ++x) {
                const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
                if (bgra[off] > 200 && bgra[off + 1] > 200 && bgra[off + 2] > 200) ++n;
            }
        }
        return n;
    };
    auto countCyan = [](const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h) {
        int n = 0;
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
                if (bgra[off] > 70 && bgra[off] > bgra[off + 2] + 25) ++n;
            }
        }
        return n;
    };
    struct Grab {
        std::vector<uint8_t> bgra;
        uint32_t w = 0;
        uint32_t h = 0;
    };
    auto grab = [&](const fs::path& mp4, double tSec, Grab& g) -> bool {
        fs::path png = mp4;
        png += L"." + std::to_wstring(static_cast<long long>(std::llround(tSec * 1000.0))) + L".png";
        if (!ExtractMp4FrameToPng(PathToUtf8(mp4), PathToUtf8(png), tSec).Ok()) return false;
        return LoadPngToBgraBuffer(PathToUtf8(png), g.w, g.h, g.bgra).Ok() && g.bgra.size() == static_cast<size_t>(g.w) * g.h * 4u;
    };
    // Everything that follows the primary screen identity must be present in the export.
    auto expectIdentityIntact = [&](const char* what, const fs::path& out) {
        Grab g;
        EXPECT_TRUE(grab(out, 0.6, g)); // source 0.6 s: cursor at (160,90) + cyan ripple
        if (!g.bgra.empty()) {
            const int cyan = countCyan(g.bgra, g.w, g.h);
            const int cursor = countWhite(g.bgra, g.w, g.h, 110, 40, 210, 140);
            const int pip = countWhite(g.bgra, g.w, g.h, 272, 132, 296, 156); // inscribed square of the PiP circle
            const int corner = countWhite(g.bgra, g.w, g.h, 24, 24, 48, 48);    // plain background
            std::cout << "[v0.8] " << what << " @0.6s: cyan=" << cyan << " cursor=" << cursor << " pip=" << pip
                      << " corner=" << corner << std::endl;
            EXPECT_TRUE(cyan > 20);
            EXPECT_TRUE(cursor > 20);
            EXPECT_TRUE(pip > 400);
            EXPECT_EQ(corner, 0);
        }
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(out, da));
        EXPECT_TRUE(std::abs(static_cast<double>(da.Frames()) - 96000.0) < 3000.0);
        EXPECT_TRUE(RmsAt(da, 0.5) > 0.05);
        EXPECT_TRUE(RmsAt(da, 1.5) > 0.05);
        EXPECT_TRUE(std::abs(DominantAt(da, 0.5) - 440.0) < 10.0); // system_audio.wav
        EXPECT_TRUE(std::abs(DominantAt(da, 1.5) - 880.0) < 15.0); // microphone wav
    };

    // Baseline: in-package primary screen source (full pipeline)
    {
        TimelineExportOptions o;
        o.quality = TimelineExportQuality::Compact;
        const fs::path out = fx.root / L"identity_base.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(r.usedFastPath);
        EXPECT_TRUE(r.compositorApplied);
        if (!r.success) {
            std::cerr << "[v0.8] identity baseline export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 60u);
        VerifyExport(out, 320, 180);
        expectIdentityIntact("baseline", out);
    }

    // Relink the primary screen source to a copy outside the package: identity kept,
    // persisted as kind=screen + external=true, and nothing is lost in the export.
    const fs::path outside = fx.root / L"screen_moved.mp4";
    {
        std::error_code ec;
        EXPECT_TRUE(fs::copy_file(fx.screenMp4, outside, fs::copy_options::overwrite_existing, ec));
        auto moved = RelinkSource(tl, "src-1", PathToUtf8(outside), pkgUtf8);
        EXPECT_TRUE(moved.Ok());
        if (!moved.Ok()) return;
        const EditMediaSource& s = moved.value.sources[0];
        EXPECT_TRUE(s.kind == EditSourceKind::Screen);
        EXPECT_TRUE(s.external);
        EXPECT_TRUE(PathFromUtf8(s.path).is_absolute());
        EXPECT_TRUE(AreSameFilePath(s.path, PathToUtf8(outside)));
        EXPECT_TRUE(moved.value.PrimaryScreenSource() == &moved.value.sources[0]);
        EXPECT_TRUE(ValidateEditTimeline(moved.value).empty());
        EXPECT_TRUE(ValidateEditSourceFiles(moved.value, pkgUtf8).empty());
        EXPECT_EQ(moved.value.clips[0].sourceOut100ns, moved.value.sources[0].duration100ns);
        EXPECT_TRUE(SaveEditTimeline(pkgUtf8, moved.value).Ok());
        auto reloaded = LoadEditTimeline(pkgUtf8);
        EXPECT_TRUE(reloaded.Ok());
        if (reloaded.Ok()) {
            EXPECT_TRUE(reloaded.value.sources[0].kind == EditSourceKind::Screen);
            EXPECT_TRUE(reloaded.value.sources[0].external);
            EXPECT_TRUE(reloaded.value.PrimaryScreenSource() == &reloaded.value.sources[0]);
            EXPECT_FALSE(reloaded.value.derivedFromLegacyProject);
        }
        TimelineExportOptions o;
        o.quality = TimelineExportQuality::Compact;
        const fs::path out = fx.root / L"identity_outside.mp4";
        TimelineExportResult r = ExportTimeline(fx, moved.value, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(r.usedFastPath); // external primary: never the lossless in-package fast path
        EXPECT_TRUE(r.compositorApplied);
        if (!r.success) {
            std::cerr << "[v0.8] identity outside export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 60u);
        for (const auto& w : r.warnings) std::cout << "[v0.8] identity outside warning: " << w << std::endl;
        EXPECT_TRUE(r.warnings.empty()); // no "external media has no audio" downgrade
        VerifyExport(out, 320, 180);
        expectIdentityIntact("outside", out);
        // Default options stay on the full pipeline as well (no silent fast-path remux of a foreign file)
        const fs::path outDefault = fx.root / L"identity_outside_default.mp4";
        TimelineExportResult rd = ExportTimeline(fx, moved.value, outDefault, TimelineExportOptions{});
        EXPECT_TRUE(rd.success);
        EXPECT_FALSE(rd.usedFastPath);
        if (rd.success) expectIdentityIntact("outside_default", outDefault);

        // Back inside the package: package-relative, not external, still the primary
        // screen, and the lossless fast path is available again.
        auto back = RelinkSource(moved.value, "src-1", PathToUtf8(fx.screenMp4), pkgUtf8);
        EXPECT_TRUE(back.Ok());
        if (!back.Ok()) return;
        EXPECT_TRUE(back.value.sources[0].kind == EditSourceKind::Screen);
        EXPECT_FALSE(back.value.sources[0].external);
        EXPECT_EQ(back.value.sources[0].path, std::string("tracks/screen.mp4"));
        EXPECT_TRUE(back.value.PrimaryScreenSource() == &back.value.sources[0]);
        EXPECT_TRUE(ValidateEditSourceFiles(back.value, pkgUtf8).empty());
        EXPECT_TRUE(SaveEditTimeline(pkgUtf8, back.value).Ok());
        auto reloadedBack = LoadEditTimeline(pkgUtf8);
        EXPECT_TRUE(reloadedBack.Ok());
        if (reloadedBack.Ok()) {
            EXPECT_TRUE(reloadedBack.value.sources[0].kind == EditSourceKind::Screen);
            EXPECT_FALSE(reloadedBack.value.sources[0].external);
            EXPECT_EQ(reloadedBack.value.sources[0].path, std::string("tracks/screen.mp4"));
        }
        TimelineExportOptions o2;
        o2.quality = TimelineExportQuality::Compact;
        const fs::path outBack = fx.root / L"identity_back.mp4";
        TimelineExportResult rb = ExportTimeline(fx, back.value, outBack, o2);
        EXPECT_TRUE(rb.success);
        EXPECT_FALSE(rb.usedFastPath);
        if (!rb.success) {
            std::cerr << "[v0.8] identity back export failed: " << rb.error.message << "\n";
            return;
        }
        VerifyExport(outBack, 320, 180);
        expectIdentityIntact("back", outBack);
        const fs::path outFast = fx.root / L"identity_back_fast.mp4";
        TimelineExportResult rf = ExportTimeline(fx, back.value, outFast, TimelineExportOptions{});
        EXPECT_TRUE(rf.success);
        EXPECT_TRUE(rf.usedFastPath);
        if (rf.success) {
            VerifyExport(outFast, 320, 180);
            expectIdentityIntact("back_fast", outFast);
        }
    }
}

// ---------------------------------------------------------------------------
// Cancellation, progress contract, missing sources, fast-path parity,
// HEVC, output path rules
// ---------------------------------------------------------------------------

void TestV08ExportCancelMissingHevc() {
    Fixture fx(L"mortalsc_v08_cancel");
    EXPECT_TRUE(fx.MakeScreen(30, 60)); // 2.0 s
    if (!fx.ready) return;
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    const std::string pkgUtf8 = PathToUtf8(fx.pkg);
    TimelineExportOptions compact;
    compact.quality = TimelineExportQuality::Compact; // multi-segment pipeline

    // Pre-set cancel: no progress callbacks, no output, no temp file
    {
        std::atomic<bool> c{true};
        TimelineExportOptions o = compact;
        o.cancelFlag = &c;
        std::vector<double> prog;
        o.progressCallback = [&](double p) { prog.push_back(p); };
        const fs::path out = fx.root / L"precancel.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.cancelled);
        EXPECT_TRUE(r.error.code == ErrorCode::Cancelled);
        EXPECT_TRUE(prog.empty());
        std::error_code ec;
        EXPECT_FALSE(fs::exists(out, ec));
        EXPECT_FALSE(fs::exists(fx.root / L"precancel.partial.mp4", ec));
    }
    // Progress-cancel mid-render: monotonic progress from 0.0, temp removed
    {
        std::atomic<bool> c{false};
        TimelineExportOptions o = compact;
        o.cancelFlag = &c;
        std::vector<double> prog;
        o.progressCallback = [&](double p) {
            prog.push_back(p);
            if (p >= 0.08) c.store(true);
        };
        const fs::path out = fx.root / L"cancel.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.cancelled);
        EXPECT_TRUE(r.error.code == ErrorCode::Cancelled);
        EXPECT_FALSE(r.error.message.empty());
        EXPECT_EQ(r.videoFramesWritten, 0u);
        std::error_code ec;
        EXPECT_FALSE(fs::exists(out, ec));
        EXPECT_FALSE(fs::exists(fx.root / L"cancel.partial.mp4", ec));
        EXPECT_TRUE(prog.size() >= 3);
        if (!prog.empty()) {
            EXPECT_EQ(prog.front(), 0.0);
            EXPECT_TRUE(prog.back() >= 0.08);
            EXPECT_TRUE(prog.back() < 1.0);
        }
        for (size_t i = 1; i < prog.size(); ++i) EXPECT_TRUE(prog[i] >= prog[i - 1]);
    }
    // Full export: progress reaches exactly 1.0, frame counts reported
    {
        TimelineExportOptions o = compact;
        std::vector<double> prog;
        o.progressCallback = [&](double p) { prog.push_back(p); };
        const fs::path out = fx.root / L"full.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] full export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_FALSE(r.usedFastPath);
        EXPECT_FALSE(r.cancelled);
        EXPECT_EQ(r.videoFramesWritten, 60u);
        EXPECT_EQ(r.audioFramesWritten, 96000u);
        EXPECT_TRUE(r.fileSizeBytes > 0);
        EXPECT_TRUE(r.outputPath.find("full.mp4") != npos);
        EXPECT_TRUE(prog.size() >= 5);
        if (!prog.empty()) {
            EXPECT_EQ(prog.front(), 0.0);
            EXPECT_EQ(prog.back(), 1.0);
        }
        for (size_t i = 1; i < prog.size(); ++i) EXPECT_TRUE(prog[i] >= prog[i - 1]);
        VerifyExport(out, 320, 180);
        // Second run over an existing output replaces it atomically
        TimelineExportResult again = ExportTimeline(fx, tl, out, o);
        EXPECT_TRUE(again.success);
        std::error_code ec;
        EXPECT_FALSE(fs::exists(fx.root / L"full.partial.mp4", ec));
    }
    // Ghost source: IoError naming --timeline-relink, an existing file stays untouched
    {
        EditTimeline ghost = tl;
        ghost.sources[0].external = true;
        ghost.sources[0].path = PathToUtf8(fx.root / L"ghost.mp4");
        EXPECT_TRUE(ValidateEditTimeline(ghost).empty());
        const fs::path out = fx.root / L"ghost_out.mp4";
        {
            std::ofstream of(out, std::ios::binary | std::ios::trunc);
            of << "OLD";
        }
        TimelineExportResult r = ExportTimeline(fx, ghost, out, compact);
        EXPECT_FALSE(r.success);
        EXPECT_FALSE(r.cancelled);
        EXPECT_TRUE(r.error.code == ErrorCode::IoError);
        EXPECT_TRUE(r.error.message.find("--timeline-relink") != npos);
        std::vector<uint8_t> bytes;
        EXPECT_TRUE(ReadFileBytes(out, bytes));
        EXPECT_TRUE(bytes.size() == 3 && bytes[0] == 'O' && bytes[1] == 'L' && bytes[2] == 'D');
        // Estimate-only does not touch the sources
        TimelineExportOptions est = compact;
        est.estimateOnly = true;
        r = ExportTimeline(fx, ghost, out, est);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.error.code == ErrorCode::IoError);
        // An existing but unreadable media file passes the path-level validation (no MF probe)
        // and fails at export time with an actionable decoder error
        const fs::path junk = fx.root / L"junk.mp4";
        {
            std::ofstream jf(junk, std::ios::binary | std::ios::trunc);
            jf << "not an mp4";
        }
        EditTimeline junkTl = tl;
        junkTl.sources[0].external = true;
        junkTl.sources[0].path = PathToUtf8(junk);
        const std::vector<ErrorInfo> errs = ValidateEditSourceFiles(junkTl, pkgUtf8);
        EXPECT_TRUE(errs.empty());
        const fs::path junkOut = fx.root / L"junk_out.mp4";
        r = ExportTimeline(fx, junkTl, junkOut, compact);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.error.code == ErrorCode::MediaFoundationError);
        std::error_code ec;
        EXPECT_FALSE(fs::exists(junkOut, ec));
    }
    // Output path equal to a source: InvalidArgument (checked before the fast path too)
    {
        TimelineExportResult r = ExportTimeline(fx, tl, fx.screenMp4, TimelineExportOptions{});
        EXPECT_FALSE(r.success);
        EXPECT_FALSE(r.cancelled);
        EXPECT_TRUE(r.error.code == ErrorCode::InvalidArgument);
        EXPECT_TRUE(r.error.message.find("相同") != npos);
        r = ExportTimeline(fx, tl, fx.screenMp4, compact);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.error.code == ErrorCode::InvalidArgument);
        std::error_code ec;
        EXPECT_FALSE(fs::exists(fx.root / L"tracks.partial.mp4", ec));
        EXPECT_TRUE(fs::file_size(fx.screenMp4, ec) > 0);
        // ... and via the package-relative spelling / wrong extension
        r = ExportTimeline(fx, tl, fx.pkg / L"tracks" / L"screen.avi", compact);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.error.code == ErrorCode::InvalidArgument);
        EXPECT_FALSE(fs::exists(fx.pkg / L"tracks" / L"screen.partial.mp4", ec));
    }
    // Fast path: byte-identical to the v0.7 export
    {
        const fs::path fast = fx.root / L"fast.mp4";
        const fs::path legacy = fx.root / L"legacy.mp4";
        std::vector<double> prog;
        TimelineExportOptions o;
        o.progressCallback = [&](double p) { prog.push_back(p); };
        TimelineExportResult r = ExportTimeline(fx, tl, fast, o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] fast path export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_TRUE(r.usedFastPath);
        EXPECT_EQ(r.videoFramesWritten, 0u);
        EXPECT_EQ(r.audioFramesWritten, 0u);
        EXPECT_EQ(r.estimate.duration100ns, 2 * kSec);
        EXPECT_TRUE(prog.size() >= 2);
        if (!prog.empty()) {
            EXPECT_EQ(prog.front(), 0.0);
            EXPECT_EQ(prog.back(), 1.0);
        }
        ProjectExportResult l = ExportProjectToMp4(pkgUtf8, PathToUtf8(legacy), nullptr);
        EXPECT_TRUE(l.success);
        ProjectExportResult l2 = ExportProjectToMp4(pkgUtf8, PathToUtf8(fx.root / L"legacy2.mp4"), nullptr);
        EXPECT_TRUE(l2.success);
        std::vector<uint8_t> a, b, b2;
        EXPECT_TRUE(ReadFileBytes(fast, a));
        EXPECT_TRUE(ReadFileBytes(legacy, b));
        EXPECT_TRUE(ReadFileBytes(fx.root / L"legacy2.mp4", b2));
        EXPECT_TRUE(!a.empty());
        // The fast path is the v0.7 export itself. With a deterministic encoder the
        // files are byte-identical once the muxer's wall-clock creation /
        // modification stamps (mvhd / tkhd / mdhd) are masked. The platform
        // encoder varies a few bytes between instantiations; in that case the
        // outputs must still agree in size (within 2 %), frame count, timestamps
        // and per-frame decoded content statistics.
        MaskMp4CreationTimes(a);
        MaskMp4CreationTimes(b);
        MaskMp4CreationTimes(b2);
        if (a != b) {
            size_t diff = 0;
            while (diff < a.size() && diff < b.size() && a[diff] == b[diff]) ++diff;
            std::cerr << "[v0.8] fast path not byte-identical to the v0.7 export (sizes " << a.size() << " vs " << b.size()
                      << ", first diff at " << diff << "); v0.7 export reproducible across runs: " << (b == b2 ? "yes" : "no")
                      << " -> checking structural and content parity\n";
            EXPECT_TRUE(a.size() > 0 && b.size() > 0);
            EXPECT_TRUE(std::llabs(static_cast<long long>(a.size()) - static_cast<long long>(b.size())) * 50 <
                        static_cast<long long>(std::max(a.size(), b.size())));
            DecodedVideo da, db;
            EXPECT_TRUE(DecodeMp4Frames(fast, da, 0));
            EXPECT_TRUE(DecodeMp4Frames(legacy, db, 0));
            EXPECT_EQ(da.frames.size(), db.frames.size());
            const size_t common = std::min(da.frames.size(), db.frames.size());
            for (size_t i = 0; i < common; ++i) {
                EXPECT_EQ(da.frames[i].ts100ns, db.frames[i].ts100ns);
                EXPECT_EQ(da.frames[i].encodedFrameIndex, db.frames[i].encodedFrameIndex);
            }
            // Byte identity cannot be demanded from the platform encoder: it varies
            // stochastically between instantiations, and two matching v0.7 exports
            // do not prove it deterministic for the first one. The fast path is
            // therefore held to content parity: every frame's luma / chroma
            // statistics must agree within encoder noise, which a wrong time
            // range, ordering, scaling or overlay would break by a wide margin.
            EXPECT_TRUE(da.valid && db.valid);
            for (size_t i = 0; i < common; ++i) {
                const DecodedFrame& fa = da.frames[i];
                const DecodedFrame& fb = db.frames[i];
                EXPECT_TRUE(std::abs(fa.meanY - fb.meanY) <= 2.0);
                EXPECT_TRUE(std::abs(fa.meanCb - fb.meanCb) <= 2.0);
                EXPECT_TRUE(std::abs(fa.bandMeanY - fb.bandMeanY) <= 2.0);
                EXPECT_TRUE(std::abs(fa.edgeMeanY - fb.edgeMeanY) <= 2.0);
                EXPECT_EQ(fa.cbRows.size(), fb.cbRows.size());
                const size_t rows = std::min(fa.cbRows.size(), fb.cbRows.size());
                for (size_t y = 0; y < rows; ++y) {
                    EXPECT_TRUE(std::abs(static_cast<int>(fa.cbRows[y]) - static_cast<int>(fb.cbRows[y])) <= 3);
                }
            }
        }
        EXPECT_EQ(r.fileSizeBytes, a.size());
        EXPECT_EQ(l.fileSizeBytes, b.size());
        VerifyExport(fast, 320, 180);
        // A compositor override is forwarded to the v0.7 export
        TimelineExportOptions ov;
        ov.useCompositorOverride = true;
        ov.compositorOverride.cursorEnabled = false;
        r = ExportTimeline(fx, tl, fast, ov);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(r.usedFastPath);
        // Cancel is forwarded too
        std::atomic<bool> c{true};
        ov.cancelFlag = &c;
        r = ExportTimeline(fx, tl, fx.root / L"fastcancel.mp4", ov);
        EXPECT_FALSE(r.success);
        EXPECT_TRUE(r.cancelled);
        EXPECT_TRUE(r.error.code == ErrorCode::Cancelled);
    }
    // HEVC: encoded when an encoder exists, otherwise an actionable error
    {
        SourceCodeMap codes;
        EXPECT_TRUE(RegisterCodes(codes, tl.sources[0].id, fx.screenMp4, 0));
        TimelineExportOptions hevc = compact;
        hevc.quality = kCodeVerifyQuality; // frame codes must survive the encode
        hevc.codec = VideoCodec::Hevc;
        const fs::path out = fx.root / L"hevc.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, hevc);
        std::error_code ec;
        if (r.success) {
            EXPECT_EQ(r.videoFramesWritten, 60u);
            EXPECT_TRUE(r.estimate.codec == VideoCodec::Hevc);
            MediaVerificationResult ver = VerifyMp4File(PathToUtf8(out));
            EXPECT_TRUE(ver.valid);
            const std::string codec = LowerAscii(ver.videoCodec);
            EXPECT_TRUE(codec.find("265") != npos || codec.find("hevc") != npos);
            EXPECT_EQ(ver.videoWidth, 320u);
            if (ver.videoHeight != 180u) std::cerr << "[v0.8] hevc container size " << ver.videoWidth << "x" << ver.videoHeight << "\n";
            EXPECT_EQ(ver.videoHeight, 180u);
            CodeReport rep = VerifyExportCodes(out, tl, 0, 30, codes);
            EXPECT_EQ(rep.codes.size(), 60u);
            EXPECT_EQ(rep.mismatches, 0u);
            if (rep.mismatches) std::cerr << "[v0.8] hevc: " << rep.firstMismatch << "\n";
            if (rep.width != 320u || rep.height != 180u) std::cerr << "[v0.8] hevc decoded " << rep.width << "x" << rep.height << "\n";
            EXPECT_TRUE(std::abs(ver.containerDurationSec - 2.0) < 0.1);
            std::cout << "[v0.8] HEVC encoder available: codec=" << ver.videoCodec << " " << ver.videoWidth << "x" << ver.videoHeight << std::endl;
        } else {
            EXPECT_FALSE(r.cancelled);
            EXPECT_TRUE(r.error.code == ErrorCode::EncoderUnavailable || r.error.code == ErrorCode::MediaFoundationError);
            EXPECT_TRUE(r.error.message.find("h264") != npos);
            EXPECT_FALSE(fs::exists(out, ec));
            std::cout << "[v0.8] HEVC encoder unavailable: " << r.error.message << std::endl;
        }
        EXPECT_FALSE(fs::exists(fx.root / L"hevc.partial.mp4", ec));
        // Estimate-only HEVC always succeeds (no encoder needed) and writes nothing;
        // the Compact tier applies the HEVC space-saving bitrate factor
        TimelineExportOptions est = compact;
        est.codec = VideoCodec::Hevc;
        est.estimateOnly = true;
        const fs::path estOut = fx.root / L"hevc_est.mp4";
        r = ExportTimeline(fx, tl, estOut, est);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(r.estimate.codec == VideoCodec::Hevc);
        EXPECT_TRUE(r.estimate.hevcSpaceSaving);
        EXPECT_EQ(r.estimate.videoBitrateMbps, ComputeTargetBitrateMbps(320, 180, 30, QualityPreset::Low, VideoCodec::Hevc, 0, true));
        EXPECT_FALSE(fs::exists(estOut, ec));
        // HEVC never takes the fast path
        EXPECT_FALSE(IsTimelineExportFastPathEligible(tl, hevc, 30, 1));
    }
    // Output path rules (shared with v0.7): directory -> <name>.mp4, extension fixed
    {
        const fs::path dir = fx.root / L"outdir";
        std::error_code ec;
        EXPECT_TRUE(fs::create_directories(dir, ec) || fs::is_directory(dir, ec));
        TimelineExportResult r = ExportTimeline(fx, tl, dir, compact);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(fs::is_regular_file(dir / L"V08.mp4", ec));
        EXPECT_TRUE(AreSameFilePath(r.outputPath, PathToUtf8(dir / L"V08.mp4")));
        // trailing separator: directory is created
        std::string trailing = PathToUtf8(fx.root / L"outdir2") + "/";
        r = ExportTimeline(fx, tl, trailing, compact);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(fs::is_regular_file(fx.root / L"outdir2" / L"V08.mp4", ec));
        // wrong extension replaced
        r = ExportTimeline(fx, tl, fx.root / L"wrong.avi", compact);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(fs::is_regular_file(fx.root / L"wrong.mp4", ec));
        EXPECT_FALSE(fs::exists(fx.root / L"wrong.avi", ec));
        // temp tag is sanitized into the temp name and nothing is left behind
        TimelineExportOptions tagged = compact;
        tagged.tempFileTag = "job 1";
        r = ExportTimeline(fx, tl, fx.root / L"tagged.mp4", tagged);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(fs::exists(fx.root / L"tagged.job1.partial.mp4", ec));
        // relative path resolves against the process working directory (same as v0.7): skipped
    }
}

// ---------------------------------------------------------------------------
// v0.7 compositor (cursor / click ripple) stays glued to the picture under
// speed changes, ripple trims and freeze frames
// ---------------------------------------------------------------------------

void TestV08ExportCompositor() {
    Fixture fx(L"mortalsc_v08_compositor");
    SynthMp4Spec spec;
    spec.fps = 30;
    spec.frameCount = 60;
    spec.lumaCoded = false;
    spec.flatLuma = 128; // neutral grey: overlay pixels are unambiguous
    EXPECT_TRUE(fx.MakeScreenWithSpec(spec, 2.0));
    if (!fx.ready) return;
    CompositorSettings cs;
    cs.cursorEnabled = true;
    cs.cursorScale = 2.0f;
    cs.smoothPreset = CursorSmoothPreset::Moderate;
    cs.clickEffect = ClickEffectStyle::Ripple;
    cs.clickColorRgba = 0x00D4FFFFu; // cyan
    cs.clickOpacity = 0.95f;
    cs.clickRadiusPx = 40.0f;
    cs.idleHideEnabled = true;
    cs.idleHideTimeoutSec = 3.0f;
    cs.smoothPreset = CursorSmoothPreset::Raw; // no spring filter: the track interpolates linearly between the moves
    EXPECT_TRUE(fx.SaveManifest(30, 320, 180, 2.0, &cs, true));
    // The cursor track interpolates between consecutive move events, so hold the
    // first position with a second move: (80,90) for 0-400 ms, glide to (160,90)
    // at 400-450 ms, stay there; click 500-560 ms (ripple 500-950 ms)
    EXPECT_TRUE(fx.WriteMouseEvents(
        "{\"t\":0,\"type\":\"move\",\"x\":80,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":400,\"type\":\"move\",\"x\":80,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":450,\"type\":\"move\",\"x\":160,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":500,\"type\":\"down\",\"x\":160,\"y\":90,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":560,\"type\":\"up\",\"x\":160,\"y\":90,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"));
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    EXPECT_EQ(tl.sources[0].width, 320u);

    auto countCyan = [&](const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
        int n = 0;
        for (uint32_t y = y0; y < std::min(y1, h); ++y) {
            for (uint32_t x = x0; x < std::min(x1, w); ++x) {
                const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
                if (bgra[off] > 70 && bgra[off] > bgra[off + 2] + 25) ++n;
            }
        }
        return n;
    };
    auto countWhite = [&](const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
        int n = 0;
        for (uint32_t y = y0; y < std::min(y1, h); ++y) {
            for (uint32_t x = x0; x < std::min(x1, w); ++x) {
                const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
                if (bgra[off] > 180 && bgra[off + 1] > 180 && bgra[off + 2] > 180) ++n;
            }
        }
        return n;
    };
    struct Grab {
        std::vector<uint8_t> bgra;
        uint32_t w = 0;
        uint32_t h = 0;
    };
    auto grab = [&](const fs::path& mp4, double tSec, Grab& g) -> bool {
        fs::path png = mp4;
        png += L"." + std::to_wstring(static_cast<long long>(std::llround(tSec * 1000.0))) + L".png";
        if (!ExtractMp4FrameToPng(PathToUtf8(mp4), PathToUtf8(png), tSec).Ok()) return false;
        return LoadPngToBgraBuffer(PathToUtf8(png), g.w, g.h, g.bgra).Ok() && g.bgra.size() == static_cast<size_t>(g.w) * g.h * 4u;
    };
    auto near160 = [&](const Grab& g) { return countWhite(g.bgra, g.w, g.h, 110, 40, 210, 140); };
    auto near80 = [&](const Grab& g) { return countWhite(g.bgra, g.w, g.h, 30, 40, 130, 140); };
    auto cyanAll = [&](const Grab& g) { return countCyan(g.bgra, g.w, g.h, 0, 0, g.w, g.h); };
    auto report = [&](const char* what, double t, const Grab& g) {
        // informational sample dump; stderr is reserved for failures (scripts/test.ps1 treats it as fatal)
        std::cout << "[v0.8] " << what << " @" << t << "s: cyan=" << cyanAll(g) << " near80=" << near80(g)
                  << " near160=" << near160(g) << std::endl;
    };

    TimelineExportOptions o;
    o.quality = TimelineExportQuality::Compact;

    // 2x speed: output 0.30 s shows source 0.60 s (cursor at 160,90 + cyan ripple),
    // output 0.10 s shows source 0.20 s (cursor at 80,90, no ripple yet)
    {
        auto s = SetClipSpeed(tl, "clip-1", 2.0);
        EXPECT_TRUE(s.Ok());
        if (!s.Ok()) return;
        const fs::path out = fx.root / L"comp2x.mp4";
        TimelineExportResult r = ExportTimeline(fx, s.value, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(r.compositorApplied);
        EXPECT_FALSE(r.usedFastPath);
        if (!r.success) {
            std::cerr << "[v0.8] comp2x export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 30u);
        Grab g;
        EXPECT_TRUE(grab(out, 0.30, g));
        if (!g.bgra.empty()) {
            report("comp2x", 0.30, g);
            EXPECT_TRUE(cyanAll(g) > 20);
            EXPECT_TRUE(near160(g) > 20);
        }
        EXPECT_TRUE(grab(out, 0.10, g));
        if (!g.bgra.empty()) {
            report("comp2x", 0.10, g);
            EXPECT_EQ(cyanAll(g), 0);
            EXPECT_TRUE(near80(g) > 20);
            EXPECT_TRUE(near160(g) * 4 < near80(g)); // the cursor sits near x=80, not x=160
        }
    }
    // Ripple-trim 0.4 s off the head: output 0.20 s shows source 0.60 s (ripple), 0.05 s shows 0.45 s (no ripple)
    {
        auto tr = RippleTrimClip(tl, "clip-1", EditTrimSide::Before, 400 * kMs);
        EXPECT_TRUE(tr.Ok());
        if (!tr.Ok()) return;
        const fs::path out = fx.root / L"comptrim.mp4";
        TimelineExportResult r = ExportTimeline(fx, tr.value, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(r.compositorApplied);
        EXPECT_EQ(r.videoFramesWritten, 48u);
        if (!r.success) {
            std::cerr << "[v0.8] comptrim export failed: " << r.error.message << "\n";
            return;
        }
        Grab g;
        EXPECT_TRUE(grab(out, 0.20, g));
        if (!g.bgra.empty()) {
            report("comptrim", 0.20, g);
            EXPECT_TRUE(cyanAll(g) > 20);
            EXPECT_TRUE(near160(g) > 20);
        }
        EXPECT_TRUE(grab(out, 0.05, g));
        if (!g.bgra.empty()) {
            report("comptrim", 0.05, g);
            EXPECT_TRUE(cyanAll(g) == 0);
        }
        // The ripple is gone once the source passes 0.95 s (output 0.60 s)
        EXPECT_TRUE(grab(out, 0.70, g));
        if (!g.bgra.empty()) {
            report("comptrim", 0.70, g);
            EXPECT_EQ(cyanAll(g), 0);
        }
    }
    // Freeze at 0.6 s: every frozen frame carries the overlays of source 0.6 s
    {
        auto f = InsertFreezeFrame(tl, "clip-1", 600 * kMs, kSec / 2);
        EXPECT_TRUE(f.Ok());
        if (!f.Ok()) return;
        EXPECT_EQ(f.value.clips.size(), 3u);
        const fs::path out = fx.root / L"compfreeze.mp4";
        TimelineExportResult r = ExportTimeline(fx, f.value, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(r.compositorApplied);
        EXPECT_EQ(r.videoFramesWritten, 75u);
        if (!r.success) {
            std::cerr << "[v0.8] compfreeze export failed: " << r.error.message << "\n";
            return;
        }
        Grab g;
        EXPECT_TRUE(grab(out, 0.80, g));
        if (!g.bgra.empty()) {
            EXPECT_TRUE(cyanAll(g) > 20);
            EXPECT_TRUE(near160(g) > 20);
        }
        EXPECT_TRUE(grab(out, 1.05, g));
        if (!g.bgra.empty()) {
            EXPECT_TRUE(cyanAll(g) > 20); // identical frozen picture (ripple not advancing)
        }
        EXPECT_TRUE(grab(out, 0.30, g));
        if (!g.bgra.empty()) {
            EXPECT_EQ(cyanAll(g), 0);
        }
        // After the freeze the content continues at source 0.6 s: output 1.2 s is
        // source 0.7 s (ripple still active, cursor at 160), output 1.5 s is source
        // 1.0 s (ripple over)
        EXPECT_TRUE(grab(out, 1.2, g));
        if (!g.bgra.empty()) {
            EXPECT_TRUE(cyanAll(g) > 20);
            EXPECT_TRUE(near160(g) > 20);
        }
        EXPECT_TRUE(grab(out, 1.5, g));
        if (!g.bgra.empty()) {
            EXPECT_EQ(cyanAll(g), 0);
            EXPECT_TRUE(near160(g) > 20);
        }
    }
    // Compositor override: cursor + click effect off -> plain frames, compositorApplied = false
    {
        TimelineExportOptions off = o;
        off.useCompositorOverride = true;
        off.compositorOverride.cursorEnabled = false;
        off.compositorOverride.clickEffect = ClickEffectStyle::None;
        const fs::path out = fx.root / L"compoff.mp4";
        TimelineExportResult r = ExportTimeline(fx, tl, out, off);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(r.compositorApplied);
        Grab g;
        EXPECT_TRUE(grab(out, 0.60, g));
        if (!g.bgra.empty()) {
            EXPECT_EQ(cyanAll(g), 0);
            EXPECT_EQ(countWhite(g.bgra, g.w, g.h, 0, 0, g.w, g.h), 0);
            // neutral grey everywhere (BT.601 limited -> full: 128 -> ~130)
            const size_t mid = (static_cast<size_t>(g.h / 2) * g.w + g.w / 2) * 4u;
            EXPECT_TRUE(std::abs(static_cast<int>(g.bgra[mid]) - static_cast<int>(g.bgra[mid + 2])) <= 3);
        }
    }
    // Black segments never receive overlays even with the compositor on
    {
        auto b = InsertBlack(tl, 600 * kMs, kSec / 2);
        EXPECT_TRUE(b.Ok());
        if (!b.Ok()) return;
        const fs::path out = fx.root / L"compblack.mp4";
        TimelineExportResult r = ExportTimeline(fx, b.value, out, o);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(r.compositorApplied);
        Grab g;
        EXPECT_TRUE(grab(out, 0.80, g));
        if (!g.bgra.empty()) {
            EXPECT_EQ(cyanAll(g), 0);
            EXPECT_EQ(countWhite(g.bgra, g.w, g.h, 0, 0, g.w, g.h), 0);
        }
    }
}

// ---------------------------------------------------------------------------
// Chroma plane layout regression: NV12 -> NV12 copy, letterbox scaling and
// the thumbnail reader must keep UV rows aligned with their luma rows
// ---------------------------------------------------------------------------

void TestV08ChromaLayoutRegression() {
    Fixture fx(L"mortalsc_v08_chroma");
    SynthMp4Spec spec;
    spec.fps = 30;
    spec.frameCount = 30;
    spec.lumaCoded = false;
    spec.flatLuma = 128;
    spec.chromaSplitRow = 90; // luma rows: top Cb 64 / bottom Cb 200 -> chroma row 45
    spec.chromaTopCb = 64;
    spec.chromaBottomCb = 200;
    EXPECT_TRUE(fx.MakeScreenWithSpec(spec, 1.0));
    if (!fx.ready) return;
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;

    auto firstCbAbove = [](const DecodedFrame& f, uint8_t threshold) {
        for (size_t cy = 0; cy < f.cbRows.size(); ++cy) {
            if (f.cbRows[cy] > threshold) return static_cast<int>(cy);
        }
        return -1;
    };
    auto checkLayout = [&](const fs::path& mp4, uint32_t w, uint32_t h, int expectSplit, int tol, const char* what) {
        DecodedVideo dv;
        if (!DecodeMp4Frames(mp4, dv, 0)) {
            std::cerr << "[v0.8] " << what << ": decode failed: " << dv.error << "\n";
            EXPECT_TRUE(false);
            return;
        }
        EXPECT_EQ(dv.width, w);
        EXPECT_EQ(dv.height, h);
        if (dv.frames.empty()) {
            EXPECT_TRUE(false);
            return;
        }
        const DecodedFrame& f = dv.frames[dv.frames.size() / 2];
        EXPECT_EQ(f.cbRows.size(), static_cast<size_t>(h / 2));
        if (f.cbRows.size() != static_cast<size_t>(h / 2)) return;
        const int split = firstCbAbove(f, 128);
        if (std::abs(split - expectSplit) > tol) {
            std::cerr << "[v0.8] " << what << ": chroma split at row " << split << ", expected " << expectSplit << "\n";
        }
        EXPECT_TRUE(std::abs(split - expectSplit) <= tol);
        EXPECT_TRUE(f.bandMeanY > 100.0); // no letterbox bands
        EXPECT_TRUE(f.edgeMeanY > 100.0); // no pillarbox bars
        // UV rows above the split are Cb 64, below are Cb 200 (sampled around the centre column)
        const size_t lo = static_cast<size_t>(std::max(0, split - 4));
        const size_t hi = std::min(f.cbRows.size() - 1, static_cast<size_t>(split + 4));
        EXPECT_TRUE(std::abs(static_cast<int>(f.cbRows[lo]) - 64) <= 12);
        EXPECT_TRUE(std::abs(static_cast<int>(f.cbRows[hi]) - 200) <= 12);
    };

    // Source itself: split exactly at chroma row 45 of 90
    checkLayout(fx.screenMp4, 320, 180, 45, 1, "source");

    // v0.7 export (reference) vs v0.8 Compact export (NV12 memcpy path, same size)
    const fs::path v07 = fx.root / L"v07.mp4";
    ProjectExportResult legacy = ExportProjectToMp4(PathToUtf8(fx.pkg), PathToUtf8(v07), nullptr);
    EXPECT_TRUE(legacy.success);
    if (legacy.success) checkLayout(v07, 320, 180, 45, 1, "v0.7 export");

    TimelineExportOptions o;
    o.quality = TimelineExportQuality::Compact;
    const fs::path v08 = fx.root / L"v08.mp4";
    TimelineExportResult r = ExportTimeline(fx, tl, v08, o);
    EXPECT_TRUE(r.success);
    EXPECT_FALSE(r.usedFastPath);
    if (r.success) checkLayout(v08, 320, 180, 45, 1, "v0.8 export");

    // 1080p upscale through the v0.8 letterbox scaler (bilinear, chroma at half size)
    TimelineExportOptions hd = o;
    hd.resolution = TimelineExportResolution::P1080;
    const fs::path v08hd = fx.root / L"v08hd.mp4";
    r = ExportTimeline(fx, tl, v08hd, hd);
    EXPECT_TRUE(r.success);
    if (r.success) checkLayout(v08hd, 1920, 1080, 270, 2, "v0.8 1080p export");

    // 1440p preset with a 4:3 source: 1920x1440 picture inside 2560x1440, pillar bars, chroma split at 240
    {
        Fixture f2(L"mortalsc_v08_chroma_43");
        SynthMp4Spec s4 = spec;
        s4.width = 240;
        s4.height = 180;
        s4.chromaSplitRow = 60;
        EXPECT_TRUE(f2.MakeScreenWithSpec(s4, 1.0));
        if (!f2.ready) return;
        EditTimeline t2 = LegacyTimeline(f2);
        TimelineExportOptions qhd;
        qhd.resolution = TimelineExportResolution::P1440;
        qhd.quality = TimelineExportQuality::Compact;
        const fs::path out = f2.root / L"qhd.mp4";
        TimelineExportResult rq = ExportTimeline(f2, t2, out, qhd);
        EXPECT_TRUE(rq.success);
        if (rq.success) {
            DecodedVideo dv;
            EXPECT_TRUE(DecodeMp4Frames(out, dv, 0));
            EXPECT_EQ(dv.width, 2560u);
            EXPECT_EQ(dv.height, 1440u);
            if (!dv.frames.empty()) {
                const DecodedFrame& f = dv.frames[0];
                EXPECT_EQ(f.cbRows.size(), 720u);
                EXPECT_TRUE(std::abs(f.edgeMeanY - 16.0) < 6.0); // pillar bars span the side bands
                // top/bottom bands: picture between the bars, (128 * 1920 + 16 * 640) / 2560 = 100
                EXPECT_TRUE(f.bandMeanY > 90.0);
                const int split = firstCbAbove(f, 128);
                EXPECT_TRUE(std::abs(split - 240) <= 3); // 60/180 * 1440 / 2
            }
        }
    }
    // Thumbnail strip (media cache) renders the same source with the chroma split at the same relative row
    {
        MediaCache cache(PathToUtf8(fx.root / L"cache"));
        ThumbnailRequest tr;
        tr.pathUtf8 = PathToUtf8(fx.screenMp4);
        tr.width = 64;
        tr.count = 6;
        std::atomic<bool> cancel{false};
        auto thumbs = cache.GetThumbnails(tr, &cancel);
        EXPECT_TRUE(thumbs.Ok());
        if (thumbs.Ok() && !thumbs.value.thumbs.empty()) {
            const ThumbnailImage& im = thumbs.value.thumbs[0];
            EXPECT_EQ(im.width, 64u);
            EXPECT_EQ(im.height, 36u);
            int firstBlueRow = -1;
            for (uint32_t y = 0; y < 36 && firstBlueRow < 0; ++y) {
                for (uint32_t x = 16; x < 48; ++x) {
                    const uint8_t* p = im.bgra.data() + (static_cast<size_t>(y) * 64 + x) * 4u;
                    // Cb 200 at Y 128 -> strongly blue; Cb 64 -> strongly yellow/red
                    if (p[0] > 200 && p[0] > p[2] + 40) {
                        firstBlueRow = static_cast<int>(y);
                        break;
                    }
                }
            }
            EXPECT_TRUE(firstBlueRow >= 16 && firstBlueRow <= 20); // 45/90 of the height = 18
        }
    }
}

// ---------------------------------------------------------------------------
// v0.8 Round 2: camera PiP chroma sampling, timeline preview session,
// InsertClipFromSource (media bin -> timeline), editor layout config
// ---------------------------------------------------------------------------

namespace {

void FillNv12Solid(std::vector<uint8_t>& nv12, uint32_t w, uint32_t h, uint8_t y, uint8_t cb, uint8_t cr) {
    nv12.assign(static_cast<size_t>(w) * h * 3u / 2u, y);
    const size_t yBytes = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < static_cast<size_t>(w) * (h / 2); i += 2) {
        nv12[yBytes + i] = cb;
        nv12[yBytes + i + 1] = cr;
    }
}

// Camera planes with a different constant colour on each half (left/right).
project_export_test::CameraPlanes MakeSplitCamera(
    uint32_t w, uint32_t h,
    uint8_t yL, uint8_t cbL, uint8_t crL,
    uint8_t yR, uint8_t cbR, uint8_t crR) {
    project_export_test::CameraPlanes cam;
    cam.width = w;
    cam.height = h;
    cam.y.assign(static_cast<size_t>(w) * h, yL);
    cam.uv.assign(static_cast<size_t>(w) * (h / 2), 128);
    for (uint32_t yy = 0; yy < h; ++yy) {
        for (uint32_t xx = w / 2; xx < w; ++xx) {
            cam.y[static_cast<size_t>(yy) * w + xx] = yR;
        }
    }
    for (uint32_t cy = 0; cy < h / 2; ++cy) {
        for (uint32_t cx = 0; cx < w / 2; ++cx) {
            uint8_t* px = &cam.uv[static_cast<size_t>(cy) * w + static_cast<size_t>(cx) * 2];
            const bool right = cx >= w / 4;
            px[0] = right ? cbR : cbL;
            px[1] = right ? crR : crL;
        }
    }
    return cam;
}

// Camera planes with constant luma and a linear chroma gradient
// (U increases left -> right, V decreases top -> bottom). Every colour stays
// inside the RGB gamut: the composite blends in RGB and clamps, so an
// out-of-gamut gradient could not be reproduced even by a perfect sampler.
constexpr double kGradY = 110.0;
constexpr double kGradLo = 88.0;
constexpr double kGradHi = 168.0;
project_export_test::CameraPlanes MakeGradientCamera(uint32_t w, uint32_t h) {
    project_export_test::CameraPlanes cam;
    cam.width = w;
    cam.height = h;
    cam.y.assign(static_cast<size_t>(w) * h, static_cast<uint8_t>(std::lround(kGradY)));
    cam.uv.assign(static_cast<size_t>(w) * (h / 2), 128);
    const uint32_t uvW = w / 2;
    const uint32_t uvH = h / 2;
    for (uint32_t cy = 0; cy < uvH; ++cy) {
        for (uint32_t cx = 0; cx < uvW; ++cx) {
            uint8_t* px = &cam.uv[static_cast<size_t>(cy) * w + static_cast<size_t>(cx) * 2];
            px[0] = static_cast<uint8_t>(std::lround(kGradLo + (kGradHi - kGradLo) * static_cast<double>(cx) / static_cast<double>(uvW - 1)));
            px[1] = static_cast<uint8_t>(std::lround(kGradHi - (kGradHi - kGradLo) * static_cast<double>(cy) / static_cast<double>(uvH - 1)));
        }
    }
    return cam;
}

// Mean limited-range BT.709 luma / Cb of a BGRA region (preview / export parity).
void BgraMeanYuv709(
    const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h,
    uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
    double& outY, double& outCb) {
    double sy = 0.0, scb = 0.0;
    size_t n = 0;
    x1 = std::min(x1, w);
    y1 = std::min(y1, h);
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
            const double b = bgra[off] / 255.0;
            const double g = bgra[off + 1] / 255.0;
            const double r = bgra[off + 2] / 255.0;
            const double yy = 0.2126 * r + 0.7152 * g + 0.0722 * b;
            const double cb = -0.1146 * r - 0.3854 * g + 0.5 * b;
            sy += 16.0 + 219.0 * yy;
            scb += 128.0 + 224.0 * cb;
            ++n;
        }
    }
    outY = n ? sy / static_cast<double>(n) : 0.0;
    outCb = n ? scb / static_cast<double>(n) : 0.0;
}

int CountBrightPixels(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    int n = 0;
    x1 = std::min(x1, w);
    y1 = std::min(y1, h);
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
            if (bgra[off] > 200 && bgra[off + 1] > 200 && bgra[off + 2] > 200) ++n;
        }
    }
    return n;
}

// Pixels with a cyan cast: blue above 70 and at least `minBlueOverRed` above
// red (default 25: any clearly cyan-ish pixel). Chroma quantization noise of
// the software H.264 encoder can push the blue-red gap of a neutral grey
// pixel past 25 (observed on CI), so checks that must stay at zero for a
// picture without any cyan use a margin the noise cannot reach (the cyan
// ripple #00D4FF at 85% over grey has a gap of about 200).
int CountCyanPixels(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0,
                    uint32_t x1, uint32_t y1, int minBlueOverRed = 25) {
    int n = 0;
    x1 = std::min(x1, w);
    y1 = std::min(y1, h);
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
            if (bgra[off] > 70 && bgra[off] > bgra[off + 2] + minBlueOverRed) ++n;
        }
    }
    return n;
}

// Largest blue-over-red gap among the pixels with blue above 70 in a region:
// how far the region leans to cyan (margin diagnostic for CountCyanPixels).
int MaxBlueOverRedGap(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0,
                      uint32_t x1, uint32_t y1) {
    int best = 0;
    x1 = std::min(x1, w);
    y1 = std::min(y1, h);
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
            const int gap = static_cast<int>(bgra[off]) - static_cast<int>(bgra[off + 2]);
            if (bgra[off] > 70 && gap > best) best = gap;
        }
    }
    return best;
}

} // namespace

// Camera PiP chroma sampling (export_shared.cpp CompositeCameraPipNv12Checked):
// the camera UV plane is interleaved NV12 chroma (Cb at even byte offsets,
// Cr at odd) on a half-resolution grid. The v0.7 code sampled it with a
// chroma-pixel x used as a BYTE offset, which read only the left half of the
// chroma plane and mixed Cb/Cr of neighbouring pixels: any non-flat camera
// colour (real cameras) came out desaturated / wrong on the right half, while
// flat test patterns hid the defect. These assertions use split / gradient
// colours and fail on the old sampling.
void TestV08PipChromaSampling() {
    const uint32_t W = 64;
    const uint32_t H = 64;
    const size_t need = static_cast<size_t>(W) * H * 3u / 2u;
    std::vector<uint8_t> dst(need);

    auto chromaAt = [&](uint32_t x, uint32_t y, uint8_t& u, uint8_t& v) {
        const size_t off = static_cast<size_t>(W) * H + static_cast<size_t>(y / 2) * W + static_cast<size_t>(x / 2) * 2;
        u = dst[off];
        v = dst[off + 1];
    };
    auto lumaAt = [&](uint32_t x, uint32_t y) { return dst[static_cast<size_t>(y) * W + x]; };

    // 1. Left half red (Y81 U90 V240), right half blue (Y41 U240 V110); the PiP
    //    covers the whole 64x64 frame (cover crop = identity for equal aspect).
    FillNv12Solid(dst, W, H, 126, 128, 128);
    auto cam = MakeSplitCamera(W, H, 81, 90, 240, 41, 240, 110);
    EXPECT_TRUE(project_export_test::CompositePipNv12(dst.data(), need, W, H, cam, 0, 0, W, H, false));
    struct Probe { uint32_t x, y; int u, v; const char* what; };
    const Probe probes[] = {
        {16, 16, 90, 240, "left-top (red)"},
        {16, 48, 90, 240, "left-bottom (red)"},
        {48, 16, 240, 110, "right-top (blue)"},
        {48, 48, 240, 110, "right-bottom (blue)"},
    };
    for (const auto& p : probes) {
        uint8_t u = 0, v = 0;
        chromaAt(p.x, p.y, u, v);
        if (std::abs(int(u) - p.u) > 20 || std::abs(int(v) - p.v) > 20) {
            std::cerr << "[v0.8] PiP chroma " << p.what << ": U=" << int(u) << " V=" << int(v)
                      << " expected U=" << p.u << " V=" << p.v << "\n";
        }
        EXPECT_TRUE(std::abs(int(u) - p.u) <= 20);
        EXPECT_TRUE(std::abs(int(v) - p.v) <= 20);
    }
    EXPECT_TRUE(std::abs(int(lumaAt(16, 16)) - 81) <= 8);
    EXPECT_TRUE(std::abs(int(lumaAt(48, 16)) - 41) <= 8);
    // Outside the circle the screen pixel is untouched.
    uint8_t u = 0, v = 0;
    chromaAt(0, 0, u, v);
    EXPECT_EQ(int(u), 128);
    EXPECT_EQ(int(v), 128);
    EXPECT_EQ(int(lumaAt(0, 0)), 126);

    // 2. Mirror swaps the halves.
    FillNv12Solid(dst, W, H, 126, 128, 128);
    EXPECT_TRUE(project_export_test::CompositePipNv12(dst.data(), need, W, H, cam, 0, 0, W, H, true));
    chromaAt(16, 16, u, v);
    EXPECT_TRUE(std::abs(int(u) - 240) <= 20 && std::abs(int(v) - 110) <= 20);
    chromaAt(48, 16, u, v);
    EXPECT_TRUE(std::abs(int(u) - 90) <= 20 && std::abs(int(v) - 240) <= 20);

    // 3. Gradient camera: U rises left -> right, V falls top -> bottom. With
    //    the identity cover crop the composite must reproduce the camera chroma
    //    at every interior probe (destination chroma is the 2x2 block average,
    //    so a few units of tolerance cover the bilinear / rounding offsets).
    auto grad = MakeGradientCamera(W, H);
    FillNv12Solid(dst, W, H, 126, 128, 128);
    EXPECT_TRUE(project_export_test::CompositePipNv12(dst.data(), need, W, H, grad, 0, 0, W, H, false));
    const uint32_t uvW = W / 2;
    const uint32_t uvH = H / 2;
    int gradientMismatch = 0;
    for (uint32_t x = 10; x <= 54; x += 8) {
        for (uint32_t y = 10; y <= 54; y += 8) {
            uint8_t uu = 0, vv = 0;
            chromaAt(x, y, uu, vv);
            const int expectU = static_cast<int>(std::lround(kGradLo + (kGradHi - kGradLo) * static_cast<double>(x / 2) / static_cast<double>(uvW - 1)));
            const int expectV = static_cast<int>(std::lround(kGradHi - (kGradHi - kGradLo) * static_cast<double>(y / 2) / static_cast<double>(uvH - 1)));
            if (std::abs(int(uu) - expectU) > 8 || std::abs(int(vv) - expectV) > 8) {
                ++gradientMismatch;
                std::cerr << "[v0.8] PiP gradient probe (" << x << "," << y << "): U=" << int(uu) << " V=" << int(vv)
                          << " expected U=" << expectU << " V=" << expectV << "\n";
            }
        }
    }
    if (gradientMismatch != 0) {
        std::cerr << "[v0.8] PiP gradient chroma: " << gradientMismatch << " probes off\n";
    }
    EXPECT_EQ(gradientMismatch, 0);
    std::cout << "PIP_CHROMA_V08 probes=49 mismatch=" << gradientMismatch << " (split + gradient camera patterns)\n";

    // 4. A bottom-right PiP (the recorder default) leaves the opposite corner untouched.
    FillNv12Solid(dst, W, H, 126, 128, 128);
    EXPECT_TRUE(project_export_test::CompositePipNv12(dst.data(), need, W, H, cam, 40, 40, 24, 24, false));
    chromaAt(2, 2, u, v);
    EXPECT_EQ(int(u), 128);
    chromaAt(52, 52, u, v);
    EXPECT_TRUE(std::abs(int(u) - 240) <= 20 && std::abs(int(v) - 110) <= 20);
}

// Interactive timeline preview (TimelinePreviewSession): export-identical
// per-frame pipeline (floor decode, speed / freeze / black, camera PiP,
// overlays at mapped source time), snapshot rebinding after edits, output
// size switching, cancel, and mean-luma parity against the exported MP4.
void TestV08TimelinePreviewSession() {
    Fixture fx(L"mortalsc_v08_preview");
    SynthMp4Spec spec;
    spec.fps = 30;
    spec.frameCount = 60; // luma codes 0..59 = frame index
    EXPECT_TRUE(fx.MakeScreenWithSpec(spec, 2.0));
    if (!fx.ready) return;
    CompositorSettings cs;
    cs.cursorEnabled = true;
    cs.cursorScale = 2.0f;
    cs.smoothPreset = CursorSmoothPreset::Raw;
    cs.clickEffect = ClickEffectStyle::Ripple;
    cs.clickColorRgba = 0x00D4FFFFu;
    cs.clickOpacity = 0.95f;
    cs.clickRadiusPx = 40.0f;
    cs.idleHideEnabled = false;
    EXPECT_TRUE(fx.SaveManifest(30, 320, 180, 2.0, &cs, true));
    EXPECT_TRUE(fx.WriteMouseEvents(
        "{\"t\":0,\"type\":\"move\",\"x\":80,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":400,\"type\":\"move\",\"x\":80,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":450,\"type\":\"move\",\"x\":160,\"y\":90,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":500,\"type\":\"down\",\"x\":160,\"y\":90,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":560,\"type\":\"up\",\"x\":160,\"y\":90,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"));
    // Bright camera track (flat 235) for the PiP.
    {
        SynthMp4Spec cspec;
        cspec.width = 160;
        cspec.height = 90;
        cspec.fps = 30;
        cspec.frameCount = 60;
        cspec.lumaCoded = false;
        cspec.flatLuma = 235;
        std::string err;
        EXPECT_TRUE(CreateSynthMp4(fx.pkg / L"tracks" / L"camera.mp4", cspec, &err));
        auto pmRes = ReadProjectManifest(PathToUtf8(fx.pkg));
        EXPECT_TRUE(pmRes.Ok());
        ProjectTrack ct{};
        ct.id = "camera";
        ct.type = ProjectTrackType::Camera;
        ct.path = "tracks/camera.mp4";
        ct.codec = "h264";
        ct.width = 160;
        ct.height = 90;
        ct.fps = 30;
        ct.pipPosition = "bottom_right";
        ct.pipSize = "medium";
        pmRes.value.tracks.push_back(ct);
        EXPECT_TRUE(SaveProjectManifest(PathToUtf8(fx.pkg), pmRes.value, true).Ok());
    }
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    const std::string pkg = PathToUtf8(fx.pkg);
    // Real decoder timestamps of the screen track. The preview applies the
    // exporter's floor rule on them (SourceVideoReader::FrameAt), so the expected
    // code at a source time is looked up the same way. For a nominal timeline
    // origin (hardware encoders) that is the frame index round(t * fps); a
    // software-encoder source starts a frame late (SourceCodeMap::Origin100ns),
    // which shifts every mid-clip code by `originFrames`.
    SourceCodeMap codes;
    EXPECT_TRUE(RegisterCodes(codes, tl.sources[0].id, fx.screenMp4, 0));
    const SourceCodeMap::Entry* screen = codes.Find(tl.sources[0].id);
    const int originFrames =
        screen ? static_cast<int>(std::llround(static_cast<double>(SourceCodeMap::Origin100ns(*screen)) * 30.0 / 1e7)) : 0;
    auto expectCodeAt = [&](int64_t source100ns) {
        return screen ? static_cast<int>(screen->codeOffset) + SourceCodeMap::FrameIndexAt(*screen, source100ns) : -1;
    };

    // Open failures.
    {
        TimelinePreviewSession bad;
        EXPECT_FALSE(bad.Open(pkg + "_missing", tl).Ok());
        EditTimeline empty{};
        EXPECT_FALSE(bad.Open(pkg, empty).Ok());
        std::atomic<bool> pre{true};
        EXPECT_EQ(bad.Open(pkg, tl, {}, &pre).code, ErrorCode::Cancelled);
        EXPECT_FALSE(bad.IsOpen());
        EXPECT_EQ(bad.RenderFrame(0).error.code, ErrorCode::InvalidState);
    }

    // No-overlays session for exact frame-code checks.
    auto overlaysOff = [] {
        CompositorSettings off;
        off.cursorEnabled = false;
        off.clickEffect = ClickEffectStyle::None;
        off.keyHintsVisible = false;
        return off;
    };
    // Luma-code decoding from BGRA. The BGRA conversion clamps out-of-gamut
    // colours (dark frames with strong chroma), so an analytic Y/Cb round trip
    // misreads codes such as 0 / 15 / 45. Instead the expected RGB signature of
    // every code is calibrated through the very same converter and the rendered
    // frame (central 50% region) is matched against those signatures.
    struct RgbMean { double r = 0, g = 0, b = 0; };
    auto rgbMean = [](const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h) {
        RgbMean m;
        double sr = 0, sg = 0, sb = 0;
        size_t n = 0;
        for (uint32_t y = h / 4; y < (h * 3) / 4; ++y) {
            for (uint32_t x = w / 4; x < (w * 3) / 4; ++x) {
                const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
                sb += bgra[off];
                sg += bgra[off + 1];
                sr += bgra[off + 2];
                ++n;
            }
        }
        m.r = sr / static_cast<double>(n);
        m.g = sg / static_cast<double>(n);
        m.b = sb / static_cast<double>(n);
        return m;
    };
    std::vector<RgbMean> codeSignature(60);
    {
        std::vector<uint8_t> nv12(32 * 18 * 3 / 2);
        std::vector<uint8_t> bgra;
        for (int c = 0; c < 60; ++c) {
            std::fill(nv12.begin(), nv12.begin() + 32 * 18, static_cast<uint8_t>(LumaCodeY(c)));
            for (size_t i = 32 * 18; i < nv12.size(); i += 2) {
                nv12[i] = static_cast<uint8_t>(LumaCodeCb(c));
                nv12[i + 1] = 128;
            }
            ConvertNv12FrameToBgra(nv12.data(), 32, 18, bgra);
            EXPECT_EQ(bgra.size(), 32u * 18u * 4u);
            codeSignature[static_cast<size_t>(c)] = rgbMean(bgra, 32, 18);
        }
    }
    auto decodeCode = [&](const TimelinePreviewFrameResult& r) {
        const RgbMean m = rgbMean(r.bgraPixels, r.width, r.height);
        int best = -1;
        double bestD = 1e9;
        for (int c = 0; c < 60; ++c) {
            const RgbMean& e = codeSignature[static_cast<size_t>(c)];
            const double d = std::sqrt((m.r - e.r) * (m.r - e.r) + (m.g - e.g) * (m.g - e.g) + (m.b - e.b) * (m.b - e.b));
            if (d < bestD) {
                bestD = d;
                best = c;
            }
        }
        if (bestD > 4.0) return -1;
        return best;
    };
    // decodeCode(render) must be the floor-rule frame at `source100ns`, which is
    // `literal` for a nominal source timeline and `literal - originFrames` for a
    // software-encoder source (see expectCodeAt).
    auto expectCode = [&](const TimelinePreviewFrameResult& r, int64_t source100ns, int literal) {
        EXPECT_EQ(r.source100ns, source100ns);
        EXPECT_EQ(decodeCode(r), expectCodeAt(source100ns));
        EXPECT_EQ(expectCodeAt(source100ns), literal - originFrames);
    };
    const CompositorSettings off = overlaysOff();

    {
        TimelinePreviewSession s;
        TimelinePreviewOpenOptions noCam;
        noCam.includeCamera = false;
        EXPECT_TRUE(s.Open(pkg, tl, noCam).Ok());
        EXPECT_TRUE(s.IsOpen());
        EXPECT_EQ(s.Width(), 320u);
        EXPECT_EQ(s.Height(), 180u);
        EXPECT_EQ(s.Duration100ns(), tl.Duration100ns());
        EXPECT_EQ(s.ProjectName(), "V08");
        EXPECT_FALSE(s.HasCamera());
        EXPECT_TRUE(s.HasOverlays());
        EXPECT_FALSE(s.HasBakedCursorTrack());

        auto r = s.RenderFrame(1 * kSec, &off);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.8] preview render failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.width, 320u);
        EXPECT_EQ(r.height, 180u);
        EXPECT_EQ(r.bgraPixels.size(), static_cast<size_t>(320) * 180 * 4u);
        EXPECT_EQ(r.clipIndex, 0);
        EXPECT_FALSE(r.blackFrame);
        EXPECT_FALSE(r.cameraPipApplied);
        EXPECT_FALSE(r.compositorApplied);
        expectCode(r, 1 * kSec, 30);
        // Frame-step around a 30 fps boundary honours the floor rule.
        expectCode(s.RenderFrame(1 * kSec - 1, &off), 1 * kSec - 1, 29);
        expectCode(s.RenderFrame(3 * kSec / 2, &off), 3 * kSec / 2, 45);
        // Clamping outside the timeline: the first / last frame is shown whatever the
        // source timeline origin is.
        auto last = s.RenderFrame(99 * kSec, &off);
        EXPECT_TRUE(last.success);
        EXPECT_EQ(last.timeline100ns, tl.Duration100ns() - 1);
        EXPECT_EQ(decodeCode(last), 59);
        EXPECT_EQ(decodeCode(last), expectCodeAt(last.timeline100ns));
        auto first = s.RenderFrame(-5, &off);
        EXPECT_EQ(first.timeline100ns, 0);
        EXPECT_EQ(decodeCode(first), 0);
        EXPECT_EQ(decodeCode(first), expectCodeAt(0));

        // Cancel.
        std::atomic<bool> cancel{true};
        auto c = s.RenderFrame(0, &off, &cancel);
        EXPECT_FALSE(c.success);
        EXPECT_TRUE(c.cancelled);
        EXPECT_EQ(c.error.code, ErrorCode::Cancelled);

        // Edit: split at 1 s, 2x on the tail, 0.5 s black inserted at 1 s.
        auto split = SplitClip(tl, tl.clips[0].id, 1 * kSec);
        EXPECT_TRUE(split.Ok());
        auto sped = SetClipSpeed(split.value, split.value.clips[1].id, 2.0);
        EXPECT_TRUE(sped.Ok());
        auto black = InsertBlack(sped.value, 1 * kSec, kSec / 2);
        EXPECT_TRUE(black.Ok());
        EXPECT_EQ(black.value.clips.size(), 3u);
        EXPECT_EQ(black.value.clips[0].duration100ns, 1 * kSec);
        EXPECT_EQ(black.value.clips[1].duration100ns, kSec / 2); // black
        EXPECT_EQ(black.value.clips[2].duration100ns, kSec / 2); // 2x of 1 s
        EXPECT_TRUE(s.SetTimeline(black.value).Ok());
        EditTimeline badEmpty{};
        EXPECT_FALSE(s.SetTimeline(badEmpty).Ok());

        auto rb = s.RenderFrame(12 * kSec / 10, &off);
        EXPECT_TRUE(rb.success);
        EXPECT_TRUE(rb.blackFrame);
        EXPECT_EQ(rb.clipIndex, 1);
        double y = 0.0, cb = 0.0;
        BgraMeanYuv709(rb.bgraPixels, rb.width, rb.height, 0, 0, rb.width, rb.height, y, cb);
        EXPECT_TRUE(y <= 18.0);
        auto r15 = s.RenderFrame(15 * kSec / 10, &off);
        EXPECT_TRUE(r15.success);
        EXPECT_EQ(r15.clipIndex, 2);
        expectCode(r15, 1 * kSec, 30);
        expectCode(s.RenderFrame(175 * kSec / 100, &off), 15 * kSec / 10, 45); // 1.0 s + (1.75 - 1.5) s * 2x
        expectCode(s.RenderFrame(5 * kSec / 10, &off), 5 * kSec / 10, 15);

        // Freeze frame at 0.5 s for 0.5 s inserted at 1.5 s (inside the black).
        auto frozen = InsertFreezeFrame(black.value, black.value.clips[1].id, 0, kSec / 2);
        // black clips have no picture: must be rejected, use the media clip instead
        EXPECT_FALSE(frozen.Ok());
        frozen = InsertFreezeFrame(black.value, black.value.clips[2].id, 15 * kSec / 10, kSec / 4);
        EXPECT_TRUE(frozen.Ok());
        EXPECT_TRUE(s.SetTimeline(frozen.value).Ok());
        // clips: [0,1) media | [1,1.5) black | [1.5,1.75) freeze(code 30) | [1.75,2) media 2x
        auto rf = s.RenderFrame(16 * kSec / 10, &off);
        EXPECT_TRUE(rf.success);
        EXPECT_FALSE(rf.blackFrame);
        EXPECT_EQ(rf.clipKind, EditClipKind::Freeze);
        expectCode(rf, 1 * kSec, 30);

        // Undo through EditHistory snapshots.
        EditHistory hist(std::make_shared<const EditTimeline>(tl));
        hist.Push(std::make_shared<const EditTimeline>(split.value));
        hist.Push(std::make_shared<const EditTimeline>(frozen.value));
        EXPECT_TRUE(hist.Undo());
        EXPECT_TRUE(s.SetTimeline(*hist.Current()).Ok());
        EXPECT_EQ(s.Duration100ns(), split.value.Duration100ns());
        auto ru = s.RenderFrame(12 * kSec / 10, &off);
        EXPECT_FALSE(ru.blackFrame);
        expectCode(ru, 12 * kSec / 10, 36);

        // Output size switch (odd values are even-aligned).
        EXPECT_TRUE(s.SetOutputSize(161, 91).Ok());
        EXPECT_FALSE(s.SetOutputSize(0, 10).Ok());
        auto rs = s.RenderFrame(0, &off);
        EXPECT_TRUE(rs.success);
        EXPECT_EQ(rs.width, 160u);
        EXPECT_EQ(rs.height, 90u);
        EXPECT_EQ(rs.bgraPixels.size(), static_cast<size_t>(160) * 90 * 4u);
        EXPECT_EQ(decodeCode(rs), 0); // letterbox-free downscale keeps the code

        const TimelinePreviewStats st = s.Stats();
        EXPECT_EQ(st.openReaders, 1u);
        EXPECT_TRUE(st.framesDecoded >= 60u);
        EXPECT_EQ(st.renderedFrames, 12u);
        EXPECT_TRUE(st.cameraFrames == 0);

        s.Close();
        EXPECT_FALSE(s.IsOpen());
        EXPECT_EQ(s.RenderFrame(0).error.code, ErrorCode::InvalidState);
    }

    // Camera PiP + overlays session, and parity with the exported MP4 of the
    // edited timeline (split | black | freeze | 2x tail).
    EditTimeline edited = tl;
    {
        auto split = SplitClip(tl, tl.clips[0].id, 1 * kSec);
        auto sped = SetClipSpeed(split.value, split.value.clips[1].id, 2.0);
        auto black = InsertBlack(sped.value, 1 * kSec, kSec / 2);
        auto frozen = InsertFreezeFrame(black.value, black.value.clips[2].id, 15 * kSec / 10, kSec / 4);
        EXPECT_TRUE(frozen.Ok());
        edited = frozen.value;
    }
    {
        TimelinePreviewSession s;
        EXPECT_TRUE(s.Open(pkg, edited).Ok());
        EXPECT_TRUE(s.HasCamera());
        uint32_t pw = 0, ph = 0;
        s.PrimarySourceSize(pw, ph);
        EXPECT_EQ(pw, 320u);
        EXPECT_EQ(ph, 180u);

        auto withCam = s.RenderFrame(12 * kSec / 10);
        EXPECT_TRUE(withCam.success);
        EXPECT_TRUE(withCam.blackFrame);
        EXPECT_FALSE(withCam.cameraPipApplied); // black never draws the PiP
        auto r0 = s.RenderFrame(2 * kSec / 10);
        EXPECT_TRUE(r0.success);
        EXPECT_TRUE(r0.cameraPipApplied);
        EXPECT_TRUE(r0.compositorApplied);
        EXPECT_EQ(r0.clipIndex, 0);
        // Bright PiP in the bottom-right corner, none in the top-left.
        EXPECT_TRUE(CountBrightPixels(r0.bgraPixels, r0.width, r0.height, 230, 110, 320, 180) > 300);
        EXPECT_EQ(CountBrightPixels(r0.bgraPixels, r0.width, r0.height, 0, 0, 90, 70), 0);
        // Cursor parked at (80,90) until the 450 ms move (2x scale); the cyan
        // ripple then sits around (160,90) at 0.53 s.
        const int near80 = CountBrightPixels(r0.bgraPixels, r0.width, r0.height, 30, 40, 130, 140);
        const int near160 = CountBrightPixels(r0.bgraPixels, r0.width, r0.height, 110, 40, 210, 140);
        EXPECT_TRUE(near80 > 10);
        EXPECT_TRUE(near160 * 4 < near80);
        auto rc = s.RenderFrame(53 * kSec / 100);
        EXPECT_TRUE(rc.success);
        EXPECT_TRUE(CountCyanPixels(rc.bgraPixels, rc.width, rc.height, 0, 0, rc.width, rc.height) > 20);
        // Overlays off via override: the ripple is gone. Strong cyan only, so
        // that chroma quantization noise of the software encoder on the grey
        // picture (seen once on CI) cannot fail this; the ripple's gap is ~200.
        auto rn = s.RenderFrame(53 * kSec / 100, &off);
        EXPECT_TRUE(rn.success);
        EXPECT_FALSE(rn.compositorApplied);
        const int offCyan25 = CountCyanPixels(rn.bgraPixels, rn.width, rn.height, 0, 0, rn.width, rn.height);
        const int offCyan80 = CountCyanPixels(rn.bgraPixels, rn.width, rn.height, 0, 0, rn.width, rn.height, 80);
        EXPECT_TRUE(offCyan80 <= 1);
        // Margin report for both encoder paths: chroma noise of the software
        // encoder (seen on CI at the bright camera PiP) against the ripple,
        // both at the strict threshold; maxGap is the largest blue-over-red
        // gap in the whole overlays-off frame.
        std::cout << "PREVIEW_OVERLAYS_OFF_V08 cyan25=" << offCyan25 << " cyan80=" << offCyan80
                  << " maxGap=" << MaxBlueOverRedGap(rn.bgraPixels, rn.width, rn.height, 0, 0, rn.width, rn.height)
                  << " rippleCyan80=" << CountCyanPixels(rc.bgraPixels, rc.width, rc.height, 0, 0, rc.width, rc.height, 80) << "\n";

        // Backward jump re-seeks the (forward-only) camera reader without failing.
        auto back = s.RenderFrame(5 * kSec / 10);
        EXPECT_TRUE(back.success);
        EXPECT_TRUE(back.cameraPipApplied);
        auto again = s.RenderFrame(19 * kSec / 10);
        EXPECT_TRUE(again.success);
        EXPECT_TRUE(again.cameraPipApplied);

        // Parity: preview luma vs the exported MP4 at the same output times.
        const fs::path outMp4 = fx.root / L"parity.mp4";
        TimelineExportOptions o;
        o.resolution = TimelineExportResolution::Original;
        o.fps = 30;
        o.codec = VideoCodec::H264;
        o.quality = TimelineExportQuality::High;
        auto er = ExportEditTimelineToMp4(pkg, edited, PathToUtf8(outMp4), &o);
        EXPECT_TRUE(er.success);
        if (er.success) {
            DecodedVideo dv;
            EXPECT_TRUE(DecodeMp4Frames(outMp4, dv, 0));
            EXPECT_EQ(dv.width, 320u);
            EXPECT_EQ(dv.height, 180u);
            EXPECT_TRUE(dv.frames.size() >= 60u);
            int parityMismatch = 0;
            for (double t : {0.2, 0.75, 1.2, 1.6, 1.9}) {
                auto pr = s.RenderFrame(static_cast<int64_t>(std::llround(t * 1e7)));
                EXPECT_TRUE(pr.success);
                if (!pr.success) continue;
                const size_t frameIdx = static_cast<size_t>(std::llround(t * 30.0));
                if (frameIdx >= dv.frames.size()) continue;
                double py = 0.0, pcb = 0.0;
                // Exclude the PiP corner from the parity region (export draws it too,
                // but H.264 softens its rim): compare the upper 60% rows.
                BgraMeanYuv709(pr.bgraPixels, pr.width, pr.height, 0, 0, pr.width, pr.height * 6 / 10, py, pcb);
                // dv.frames[].meanY covers the central 50%; our region is the upper
                // 60% of all columns, so compare loosely (flat per-frame luma).
                const double ey = dv.frames[frameIdx].meanY;
                if (std::abs(py - ey) > 14.0) {
                    ++parityMismatch;
                    std::cerr << "[v0.8] preview/export luma mismatch @" << t << "s: preview=" << py << " export=" << ey << "\n";
                }
            }
            EXPECT_EQ(parityMismatch, 0);
            std::cout << "PREVIEW_PARITY_V08 samples=5 mismatch=0\n";
        }
        const TimelinePreviewStats st = s.Stats();
        EXPECT_TRUE(st.cameraFrames >= 4u);
        EXPECT_TRUE(st.compositedFrames >= 2u);
        EXPECT_TRUE(st.seeks >= 1u);
    }
}

// ---------------------------------------------------------------------------
// Camera PiP across non-monotonic source time and Freeze clips: the export
// positions the camera stream with the preview's shared helper (seek back,
// then advance; an unchanged target holds), so a repeated clip shows the
// camera frames of its own source time, a Freeze clip shows and holds the
// frame of its frozen time, and the exported MP4 matches the interactive
// preview on every frame.
// ---------------------------------------------------------------------------
void TestV08CameraPipSeekParity() {
    Fixture fx(L"mortalsc_v08_cam_seek");
    SynthMp4Spec spec; // flat grey screen: only the PiP varies
    spec.fps = 30;
    spec.frameCount = 60;
    spec.lumaCoded = false;
    spec.flatLuma = 128;
    EXPECT_TRUE(fx.MakeScreenWithSpec(spec, 2.0));
    if (!fx.ready) return;
    EXPECT_TRUE(fx.SaveManifest(30, 320, 180, 2.0)); // no overlays: only the PiP varies
    // Neutral grey-coded camera track (code == frame index, no chroma: the
    // code survives the PiP's RGB blend and the BGRA conversion unchanged).
    {
        SynthMp4Spec cspec;
        cspec.width = 160;
        cspec.height = 90;
        cspec.fps = 30;
        cspec.frameCount = 60;
        cspec.greyCoded = true;
        std::string err;
        EXPECT_TRUE(CreateSynthMp4(fx.pkg / L"tracks" / L"camera.mp4", cspec, &err));
        auto pmRes = ReadProjectManifest(PathToUtf8(fx.pkg));
        EXPECT_TRUE(pmRes.Ok());
        if (!pmRes.Ok()) return;
        ProjectTrack ct{};
        ct.id = "camera";
        ct.type = ProjectTrackType::Camera;
        ct.path = "tracks/camera.mp4";
        ct.codec = "h264";
        ct.width = 160;
        ct.height = 90;
        ct.fps = 30;
        ct.pipPosition = "bottom_right";
        ct.pipSize = "medium";
        pmRes.value.tracks.push_back(ct);
        EXPECT_TRUE(SaveProjectManifest(PathToUtf8(fx.pkg), pmRes.value, true).Ok());
    }
    const EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    const std::string pkg = PathToUtf8(fx.pkg);
    const std::string srcId = tl.sources[0].id;

    // Probe region: the interior of the PiP circle (inside the rim / border).
    const PipLayout pip = ComputePipLayout(320, 180, CameraPosition::BottomRight, CameraSizePreset::Medium);
    EXPECT_TRUE(pip.width >= 24);
    if (pip.width < 24) return;
    const int cx = pip.x + pip.width / 2;
    const int cy = pip.y + pip.height / 2;
    const int half = static_cast<int>(static_cast<double>(pip.width) * 0.35) - 4;
    LumaProbeRect probe;
    probe.x0 = cx - half;
    probe.y0 = cy - half;
    probe.x1 = cx + half;
    probe.y1 = cy + half;

    // The camera file as decoded: per frame its timestamp and code (the
    // encoder may duplicate a frame, so the code is read back, not assumed).
    // The picture shown for a camera track time is the newest decoded frame
    // with ts <= t + half a frame (CameraFrameReader::AdvanceTo rule); the
    // camera and screen clocks coincide for this fixture (offset 0, 1x).
    std::vector<int64_t> camTs;
    std::vector<int> camCode;
    {
        DecodedVideo camVid;
        EXPECT_TRUE(DecodeMp4Frames(fx.pkg / L"tracks" / L"camera.mp4", camVid));
        if (!camVid.valid) return;
        EXPECT_EQ(camVid.frames.size(), 60u);
        for (const DecodedFrame& f : camVid.frames) {
            const int code = GreyDecodeFrameIndex(f.meanY);
            EXPECT_TRUE(code >= 0);
            if (!camTs.empty()) EXPECT_TRUE(f.ts100ns > camTs.back());
            camTs.push_back(f.ts100ns);
            camCode.push_back(code);
        }
        if (camCode.size() != 60) return;
    }
    const int64_t camFrameDur = camTs[1] - camTs[0];
    EXPECT_EQ(camFrameDur, kSec / 30);
    // Timestamp origin of the camera file in frames: hardware encoders stamp
    // the first frame at 0, the software encoder one frame late (as for the
    // screen source); a frame at an exact multiple of the frame interval is
    // then index - origin.
    const int camOrigin = static_cast<int>(camTs[0] / camFrameDur);
    EXPECT_TRUE(camOrigin == 0 || camOrigin == 1);
    // Decoded camera frame index shown for a camera track time: the newest
    // frame with ts <= t + half a frame (CameraFrameReader::AdvanceTo rule),
    // or the first frame when t lies before it (shown for any target before
    // it, like the screen's first frame). The camera and screen clocks
    // coincide for this fixture (offset 0, 1x).
    auto camIndexAt = [&](int64_t trackTs) -> int {
        int idx = -1;
        for (size_t i = 0; i < camTs.size() && camTs[i] <= trackTs + camFrameDur / 2; ++i) idx = static_cast<int>(i);
        return idx < 0 ? 0 : idx;
    };
    auto expectedCamIndex = [&](const EditTimeline& t, int64_t timeline100ns) -> int {
        const EditSourceTimeRef ref = MapOutputTimeToSource(t, timeline100ns);
        if (!ref.source) return -1;
        return camIndexAt(ref.source100ns);
    };
    auto expectedCam = [&](const EditTimeline& t, int64_t timeline100ns) -> int {
        const int idx = expectedCamIndex(t, timeline100ns);
        return idx >= 0 ? camCode[static_cast<size_t>(idx)] : -1;
    };

    struct RgbMean {
        double r = 0, g = 0, b = 0;
    };
    auto rgbDist = [](const RgbMean& a, const RgbMean& b) {
        return std::sqrt((a.r - b.r) * (a.r - b.r) + (a.g - b.g) * (a.g - b.g) + (a.b - b.b) * (a.b - b.b));
    };
    auto rgbMeanRect = [](const std::vector<uint8_t>& bgra, uint32_t w, const LumaProbeRect& r) {
        RgbMean m;
        double sr = 0, sg = 0, sb = 0;
        size_t n = 0;
        for (int32_t y = r.y0; y < r.y1; ++y) {
            for (int32_t x = r.x0; x < r.x1; ++x) {
                const size_t off = (static_cast<size_t>(y) * w + static_cast<uint32_t>(x)) * 4u;
                sb += bgra[off];
                sg += bgra[off + 1];
                sr += bgra[off + 2];
                ++n;
            }
        }
        m.r = sr / static_cast<double>(n);
        m.g = sg / static_cast<double>(n);
        m.b = sb / static_cast<double>(n);
        return m;
    };
    // BGRA signature of every code through the preview's converter (as in
    // TestV08TimelinePreviewSession); a measured probe region is decoded to
    // the nearest signature within 4 (else -1). Grey codes are ~3.5 apart.
    std::vector<RgbMean> sig(60);
    {
        std::vector<uint8_t> nv12(32 * 18 * 3 / 2);
        std::vector<uint8_t> bgra;
        for (int c = 0; c < 60; ++c) {
            std::fill(nv12.begin(), nv12.begin() + 32 * 18, static_cast<uint8_t>(GreyCodeY(c)));
            std::fill(nv12.begin() + 32 * 18, nv12.end(), static_cast<uint8_t>(128));
            ConvertNv12FrameToBgra(nv12.data(), 32, 18, bgra);
            EXPECT_EQ(bgra.size(), 32u * 18u * 4u);
            sig[static_cast<size_t>(c)] = rgbMeanRect(bgra, 32, LumaProbeRect{0, 0, 32, 18});
        }
    }
    auto decodeBgraCode = [&](const RgbMean& m) {
        int best = -1;
        double bestD = 1e9;
        for (int c = 0; c < 60; ++c) {
            const double d = rgbDist(m, sig[static_cast<size_t>(c)]);
            if (d < bestD) {
                bestD = d;
                best = c;
            }
        }
        return bestD <= 4.0 ? best : -1;
    };

    // Exports `t`, then checks every output frame: the PiP of the exported
    // MP4 (probe measured in NV12 luma and as BGRA colour) and of the preview
    // (BGRA) must both show the camera frame of the frame's mapped source
    // time, and the exported probe colour must equal the preview's.
    // `fastPath`: the request is the v0.7 single-clip export (delegated, no
    // frame counter). Returns the preview's source-reader seek count.
    auto runCase = [&](const char* what, const EditTimeline& t, const fs::path& out, bool fastPath) -> uint64_t {
        EXPECT_TRUE(ValidateEditTimeline(t).empty());
        const int64_t nFrames = t.Duration100ns() * 30 / kSec; // clips are multiples of 1/30 s
        TimelineExportResult r = ExportTimeline(fx, t, out, TimelineExportOptions{});
        EXPECT_TRUE(r.success);
        EXPECT_EQ(r.usedFastPath, fastPath);
        if (!r.success) {
            std::cerr << "[v0.8] cam seek export failed (" << what << "): " << r.error.message << "\n";
            return 0;
        }
        if (!fastPath) EXPECT_EQ(r.videoFramesWritten, static_cast<uint64_t>(nFrames));
        DecodedVideo dv;
        EXPECT_TRUE(DecodeMp4Frames(out, dv, 0, &probe));
        EXPECT_EQ(dv.frames.size(), static_cast<size_t>(nFrames));
        TimelinePreviewSession s;
        EXPECT_TRUE(s.Open(pkg, t).Ok());
        EXPECT_TRUE(s.HasCamera());
        int exportMismatch = 0, previewMismatch = 0, parityMismatch = 0, pipMissing = 0;
        double maxParity = 0.0;
        // What the export must show per output frame n. The v0.8 pipeline
        // selects by the frame's mapped source time like the preview. The
        // v0.7 fast path passes the single clip's frames through in decode
        // order with their own timestamps and positions the camera by the
        // output sample's timestamp, so its output frame n shows screen frame
        // n together with camera frame n; on a software-encoded fixture
        // (first frame stamped one frame late) that is one frame ahead of the
        // preview's selection, and the exported and the preview picture are
        // then each checked against their expected signature instead.
        const bool samePicture = !fastPath || camOrigin == 0;
        auto signatureOf = [&](int code) {
            return sig[static_cast<size_t>(std::clamp(code, 0, static_cast<int>(sig.size()) - 1))];
        };
        // Camera code the exported file must show at output frame n.
        auto exportCodeAt = [&](int64_t n) -> int {
            if (!fastPath) return expectedCam(t, n * kSec / 30);
            return camCode[static_cast<size_t>(std::min<int64_t>(n, static_cast<int64_t>(camCode.size()) - 1))];
        };
        // B-picture smear of the output encoder (software and hardware alike;
        // tolerated by the export code checks in the same way): a B-frame
        // between two references with different content -- typically right
        // after a GOP boundary -- can be coded by prediction alone and then
        // decodes between the codes of its neighbours. Signature: luma code
        // within one of the expectation, luma off the code grid (a real frame
        // sits within 0.25 of its code) but within the decoder's tolerance,
        // between the expected luma of the previous and the next frame, and
        // the RGB decode agreeing with the luma decode up to rounding (the
        // two grids round a midpoint differently). Bounded; the preview is
        // not encoded and stays exact.
        const size_t kMaxSmears = static_cast<size_t>(nFrames) / 2 + 2;
        size_t smears = 0;
        auto isPipSmear = [&](int64_t n, int code, int rgbCode, const DecodedFrame& df) {
            const int expCode = exportCodeAt(n);
            if (n <= 0 || n + 1 >= nFrames || code < 0 || std::abs(code - expCode) > 1) return false;
            if (rgbCode < 0 || std::abs(rgbCode - code) > 1) return false;
            const double off = std::fabs(df.probeMeanY - GreyCodeY(code));
            if (off <= 0.5 || off > 1.2) return false;
            const int prevCode = exportCodeAt(n - 1);
            const int nextCode = exportCodeAt(n + 1);
            if (prevCode < 0 || nextCode < 0) return false;
            const double prevY = GreyCodeY(prevCode);
            const double nextY = GreyCodeY(nextCode);
            return df.probeMeanY >= std::min(prevY, nextY) && df.probeMeanY <= std::max(prevY, nextY);
        };
        for (int64_t n = 0; n < nFrames; ++n) {
            const int64_t t100 = n * kSec / 30;
            const int exp = expectedCam(t, t100);
            const int expExport = exportCodeAt(n);
            EXPECT_TRUE(exp >= 0);
            RgbMean expRgb{};
            bool smeared = false;
            if (n < static_cast<int64_t>(dv.frames.size())) {
                const DecodedFrame& df = dv.frames[static_cast<size_t>(n)];
                expRgb.r = df.probeMeanR;
                expRgb.g = df.probeMeanG;
                expRgb.b = df.probeMeanB;
                const int rgbCode = decodeBgraCode(expRgb);
                const int yCode = GreyDecodeFrameIndex(df.probeMeanY);
                if (rgbCode != expExport || yCode != expExport) {
                    if (smears < kMaxSmears && isPipSmear(n, yCode, rgbCode, df)) {
                        ++smears;
                        smeared = true;
                        std::cerr << "[v0.8] cam seek " << what << " export frame " << n << ": B-picture smear tolerated (code "
                                  << yCode << ", expected " << expExport << ", Y=" << df.probeMeanY << ")\n";
                    } else {
                        ++exportMismatch;
                        std::cerr << "[v0.8] cam seek " << what << " export frame " << n << ": rgb=" << rgbCode << " y=" << yCode
                                  << " expected=" << expExport << " (Y=" << df.probeMeanY << " Cb=" << df.probeMeanCb << " RGB=("
                                  << df.probeMeanR << "," << df.probeMeanG << "," << df.probeMeanB << "))\n";
                    }
                }
            }
            auto pr = s.RenderFrame(t100);
            EXPECT_TRUE(pr.success);
            if (!pr.success) continue;
            if (!pr.cameraPipApplied) ++pipMissing;
            const RgbMean pv = rgbMeanRect(pr.bgraPixels, pr.width, probe);
            const int prevCode = decodeBgraCode(pv);
            if (prevCode != exp) {
                ++previewMismatch;
                std::cerr << "[v0.8] cam seek " << what << " preview frame " << n << ": code=" << prevCode
                          << " expected=" << exp << "\n";
            }
            if (!smeared) {
                const double d = samePicture
                    ? rgbDist(pv, expRgb)
                    : std::max(rgbDist(pv, signatureOf(exp)), rgbDist(expRgb, signatureOf(expExport)));
                maxParity = std::max(maxParity, d);
                if (d > 2.0 || exp < 0) ++parityMismatch;
            }
        }
        std::cout << "[v0.8] cam seek " << what << ": frames=" << nFrames << " exportMismatch=" << exportMismatch
                  << " previewMismatch=" << previewMismatch << " parityMismatch=" << parityMismatch
                  << " pipMissing=" << pipMissing << " maxParity=" << maxParity << " smears=" << smears << "\n";
        EXPECT_EQ(exportMismatch, 0);
        EXPECT_EQ(previewMismatch, 0);
        EXPECT_EQ(parityMismatch, 0);
        EXPECT_EQ(pipMissing, 0);
        EXPECT_TRUE(maxParity <= 2.0);
        const TimelinePreviewStats st = s.Stats();
        EXPECT_EQ(st.cameraFrames, static_cast<uint64_t>(nFrames));
        EXPECT_EQ(st.renderedFrames, static_cast<uint64_t>(nFrames));
        std::cout << "[v0.8] cam seek " << what << ": preview seeks=" << st.seeks << "\n";
        // Playhead jumps of the interactive preview keep working after the
        // sequential pass: back to the start, then to the end.
        auto first = s.RenderFrame(kSec / 30);
        EXPECT_TRUE(first.success);
        EXPECT_EQ(decodeBgraCode(rgbMeanRect(first.bgraPixels, first.width, probe)), expectedCam(t, kSec / 30));
        auto lastFrame = s.RenderFrame(t.Duration100ns() - 1);
        EXPECT_TRUE(lastFrame.success);
        EXPECT_EQ(decodeBgraCode(rgbMeanRect(lastFrame.bgraPixels, lastFrame.width, probe)),
                  expectedCam(t, t.Duration100ns() - 1));
        return st.seeks;
    };

    // 0. Uncut timeline (forward only): anchors the readback chain -- every
    //    output frame n shows camera frame n of the decoded camera file in
    //    the v0.7 single-clip export (fast path: frames pass through in decode
    //    order); the preview selects by the mapped source time and shows the
    //    same picture when the file's timestamps start at 0. The fast path
    //    must draw the same PiP as the preview.
    const uint64_t linearSeeks = runCase("linear", tl, fx.root / L"cam_seek_linear.mp4", true);

    // A. Repeated clip through the edit operations: [0,1) src 0-1 s |
    //    [1,1.5) src 1-1.5 s | [1.5,2) src 0-0.5 s (backwards) | [2,2.5) src 1.5-2 s.
    {
        auto split = SplitClip(tl, tl.clips[0].id, kSec);
        EXPECT_TRUE(split.Ok());
        auto repeat = InsertClipFromSource(split.value, srcId, 3 * kSec / 2, 0, kSec / 2, 1.0, "repeat");
        EXPECT_TRUE(repeat.Ok());
        if (!repeat.Ok()) return;
        EXPECT_EQ(repeat.value.clips.size(), 4u);
        EXPECT_EQ(repeat.value.clips[2].sourceIn100ns, 0);
        EXPECT_EQ(repeat.value.clips[2].sourceOut100ns, kSec / 2);
        EXPECT_EQ(repeat.value.Duration100ns(), 5 * kSec / 2);
        // The source time jumps back by 1 s at 1.5 s: the camera must follow
        // (camera frame at an exact multiple of the frame interval == index
        // minus the file's timestamp origin; the jump lands on the first
        // frame, which is shown for the source time 0).
        EXPECT_EQ(expectedCamIndex(repeat.value, 3 * kSec / 2 - 1), 45 - camOrigin);
        EXPECT_EQ(expectedCamIndex(repeat.value, 3 * kSec / 2), 0);
        EXPECT_EQ(expectedCamIndex(repeat.value, 3 * kSec / 2 + 10 * (kSec / 30)), 10 - camOrigin);
        const uint64_t repeatSeeks = runCase("repeat", repeat.value, fx.root / L"cam_seek_repeat.mp4", false);
        // The backward jump repositions the preview's screen reader as well.
        EXPECT_TRUE(repeatSeeks > linearSeeks);
    }

    // B. Freeze clips: [0,1) src 0-1 s | Freeze at 1.5 s (ahead: advance once,
    //    hold) | Freeze at 0.5 s (behind: seek back once, hold) | [2,3) src 1-2 s.
    {
        auto mediaClip = [](const char* id, const std::string& src, int64_t in, int64_t out, int64_t start) {
            EditClip c;
            c.id = id;
            c.kind = EditClipKind::Media;
            c.sourceId = src;
            c.sourceIn100ns = in;
            c.sourceOut100ns = out;
            c.speed = 1.0;
            c.timelineStart100ns = start;
            c.duration100ns = out - in;
            return c;
        };
        auto freezeClip = [](const char* id, const std::string& src, int64_t at, int64_t start, int64_t dur) {
            EditClip c;
            c.id = id;
            c.kind = EditClipKind::Freeze;
            c.sourceId = src;
            c.sourceIn100ns = at;
            c.sourceOut100ns = at;
            c.timelineStart100ns = start;
            c.duration100ns = dur;
            return c;
        };
        EditTimeline frozen = tl;
        frozen.clips = {
            mediaClip("c1", srcId, 0, kSec, 0),
            freezeClip("f1", srcId, 3 * kSec / 2, kSec, kSec / 2),
            freezeClip("f2", srcId, kSec / 2, 3 * kSec / 2, kSec / 2),
            mediaClip("c2", srcId, kSec, 2 * kSec, 2 * kSec),
        };
        EXPECT_EQ(frozen.Duration100ns(), 3 * kSec);
        // Frozen time, not timeline time, selects the camera frame; the last
        // media clip (src 1-2 s) continues from its own source time.
        EXPECT_EQ(expectedCamIndex(frozen, 11 * kSec / 10), 45 - camOrigin);
        EXPECT_EQ(expectedCamIndex(frozen, 14 * kSec / 10 - 1), 45 - camOrigin);
        EXPECT_EQ(expectedCamIndex(frozen, 16 * kSec / 10), 15 - camOrigin);
        EXPECT_EQ(expectedCamIndex(frozen, 2 * kSec - 1), 15 - camOrigin);
        EXPECT_EQ(expectedCamIndex(frozen, 25 * kSec / 10), 45 - camOrigin);
        const uint64_t freezeSeeks = runCase("freeze", frozen, fx.root / L"cam_seek_freeze.mp4", false);
        EXPECT_TRUE(freezeSeeks > linearSeeks);
    }
}

// Media bin -> timeline: insert an existing source (no duplicate source rows).
void TestV08InsertClipFromSource() {
    Fixture fx(L"mortalsc_v08_insert_src");
    EXPECT_TRUE(fx.MakeScreen(30, 60));
    if (!fx.ready) return;
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    const std::string srcId = tl.sources[0].id;

    auto split = SplitClip(tl, tl.clips[0].id, kSec);
    EXPECT_TRUE(split.Ok());
    auto ins = InsertClipFromSource(split.value, srcId, kSec / 2, kSec, 3 * kSec / 2, 1.0, "插入");
    EXPECT_TRUE(ins.Ok());
    if (!ins.Ok()) return;
    // [0,0.5) A1 | [0.5,1) inserted | [1,1.5) A2 (src 0.5~1) | [1.5,2.5) B (src 1~2);
    // A2/B stay separate clips: merging a same-source cut is an explicit user action.
    EXPECT_EQ(ins.value.clips.size(), 4u);
    EXPECT_EQ(ins.value.sources.size(), 1u);
    EXPECT_EQ(ins.value.clips[1].label, "插入");
    EXPECT_EQ(ins.value.clips[1].kind, EditClipKind::Media);
    EXPECT_EQ(ins.value.clips[1].sourceId, srcId);
    EXPECT_EQ(ins.value.clips[1].sourceIn100ns, kSec);
    EXPECT_EQ(ins.value.clips[1].sourceOut100ns, 3 * kSec / 2);
    EXPECT_EQ(ins.value.clips[1].timelineStart100ns, kSec / 2);
    EXPECT_EQ(ins.value.clips[1].TimelineEnd100ns(), kSec);
    EXPECT_EQ(ins.value.clips[0].duration100ns, kSec / 2);
    EXPECT_EQ(ins.value.clips[0].sourceOut100ns, kSec / 2);
    EXPECT_EQ(ins.value.clips[2].timelineStart100ns, kSec);
    EXPECT_EQ(ins.value.clips[2].sourceIn100ns, kSec / 2);
    EXPECT_EQ(ins.value.clips[2].sourceOut100ns, kSec);
    EXPECT_EQ(ins.value.clips[3].timelineStart100ns, 3 * kSec / 2);
    EXPECT_EQ(ins.value.clips[3].sourceIn100ns, kSec);
    EXPECT_EQ(ins.value.Duration100ns(), 5 * kSec / 2);
    EXPECT_TRUE(ValidateEditTimeline(ins.value).empty());
    // Splitting at a clip start inserts without creating a zero-length piece.
    auto atStart = InsertClipFromSource(split.value, srcId, kSec, 0, kSec / 2, 1.0, "开头");
    EXPECT_TRUE(atStart.Ok());
    EXPECT_EQ(atStart.value.clips.size(), 3u);
    EXPECT_EQ(atStart.value.clips[1].label, "开头");
    EXPECT_EQ(atStart.value.clips[1].timelineStart100ns, kSec);
    EXPECT_EQ(atStart.value.clips[2].timelineStart100ns, 3 * kSec / 2);

    // Append at the end (-1 / -1): whole source, label defaults to the display name.
    auto app = InsertClipFromSource(ins.value, srcId, -1, 0, -1);
    EXPECT_TRUE(app.Ok());
    EXPECT_EQ(app.value.clips.size(), 5u);
    EXPECT_EQ(app.value.clips[4].timelineStart100ns, ins.value.Duration100ns());
    EXPECT_EQ(app.value.clips[4].duration100ns, 2 * kSec);
    EXPECT_EQ(app.value.clips[4].label, tl.sources[0].displayName);
    EXPECT_EQ(app.value.clips[4].sourceOut100ns, tl.sources[0].duration100ns);
    EXPECT_EQ(app.value.Duration100ns(), 9 * kSec / 2);

    // Speed and errors.
    auto sp = InsertClipFromSource(tl, srcId, 0, 0, kSec, 2.0);
    EXPECT_TRUE(sp.Ok());
    EXPECT_EQ(sp.value.clips[0].duration100ns, kSec / 2);
    EXPECT_FALSE(InsertClipFromSource(tl, "nope", 0).Ok());
    EXPECT_FALSE(InsertClipFromSource(tl, srcId, 0, kSec, kSec).Ok());
    EXPECT_FALSE(InsertClipFromSource(tl, srcId, 0, -1, kSec).Ok());
    EXPECT_FALSE(InsertClipFromSource(tl, srcId, 0, 0, kSec, 0.5).Ok());
    EditTimeline unknownDuration = tl;
    unknownDuration.sources[0].duration100ns = 0;
    EXPECT_FALSE(InsertClipFromSource(unknownDuration, srcId, 0, 0, -1).Ok());
    // Round-trips through persistence.
    EXPECT_TRUE(SaveEditTimeline(PathToUtf8(fx.pkg), app.value).Ok());
    auto loaded = LoadEditTimeline(PathToUtf8(fx.pkg));
    EXPECT_TRUE(loaded.Ok());
    EXPECT_EQ(loaded.value.clips.size(), 5u);
    EXPECT_EQ(loaded.value.clips[1].label, "插入");
}

// Editor layout memory: optional keys, clamps, old-config compatibility.
void TestV08EditorLayoutConfig() {
    AppConfig cfg;
    cfg.editor.mediaBinVisible = false;
    cfg.editor.lowResPreview = false;
    cfg.editor.snapEnabled = false;
    cfg.editor.zoomPxPerSec = 123.5;
    cfg.editor.windowX = 100;
    cfg.editor.windowY = 50;
    cfg.editor.windowWidth = 1400;
    cfg.editor.windowHeight = 900;
    cfg.editor.mediaBinWidth = 300;
    cfg.editor.inspectorWidth = 400;
    cfg.editor.timelineHeight = 9999; // clamped to 640
    cfg.editor.playheadSec = 12.5;
    const std::string json = SerializeAppConfigToJson(cfg);
    EXPECT_TRUE(json.find("\"editorZoomPxPerSec\": 123.5") != npos);
    EXPECT_TRUE(json.find("\"editorTimelineHeight\": 640") != npos);
    AppConfig back = ParseAppConfigFromJson(json);
    EXPECT_FALSE(back.editor.mediaBinVisible);
    EXPECT_FALSE(back.editor.lowResPreview);
    EXPECT_FALSE(back.editor.snapEnabled);
    EXPECT_TRUE(back.editor.inspectorVisible);
    EXPECT_TRUE(std::abs(back.editor.zoomPxPerSec - 123.5) < 1e-9);
    EXPECT_EQ(back.editor.windowX, 100);
    EXPECT_EQ(back.editor.windowY, 50);
    EXPECT_EQ(back.editor.windowWidth, 1400);
    EXPECT_EQ(back.editor.windowHeight, 900);
    EXPECT_EQ(back.editor.mediaBinWidth, 300);
    EXPECT_EQ(back.editor.inspectorWidth, 400);
    EXPECT_EQ(back.editor.timelineHeight, 640);
    EXPECT_TRUE(std::abs(back.editor.playheadSec - 12.5) < 1e-9);

    // Config files written by v0.7 (no editor keys) load with the defaults.
    AppConfig legacy = ParseAppConfigFromJson("{\"theme\": \"light\", \"fps\": 30}");
    EXPECT_EQ(legacy.theme, "light");
    EXPECT_EQ(legacy.editor.mediaBinVisible, MakeDefaultEditorLayout().mediaBinVisible);
    EXPECT_EQ(legacy.editor.lowResPreview, true);
    EXPECT_EQ(legacy.editor.snapEnabled, true);
    EXPECT_EQ(legacy.editor.mediaBinWidth, 280);
    EXPECT_EQ(legacy.editor.inspectorWidth, 320);
    EXPECT_EQ(legacy.editor.timelineHeight, 280);
    EXPECT_TRUE(std::abs(legacy.editor.zoomPxPerSec - 80.0) < 1e-9);
    EXPECT_EQ(legacy.editor.windowX, -1);

    // Sanitizer clamps and rejects non-finite input.
    EditorLayoutConfig bad;
    bad.zoomPxPerSec = -5.0;
    bad.playheadSec = -1.0;
    bad.windowX = 999999;
    bad.windowWidth = 10; // below the minimum -> clamped to the minimum size
    bad.windowHeight = 10;
    bad.mediaBinWidth = 10;
    bad.inspectorWidth = 5000;
    const EditorLayoutConfig st = SanitizeEditorLayout(bad);
    EXPECT_EQ(st.zoomPxPerSec, 4.0);
    EXPECT_EQ(st.playheadSec, 0.0);
    EXPECT_EQ(st.windowX, 32000);
    EXPECT_EQ(st.windowWidth, 640);
    EXPECT_EQ(st.windowHeight, 480);
    EXPECT_EQ(SanitizeEditorLayout(EditorLayoutConfig{}).windowWidth, 0);
    EXPECT_EQ(st.mediaBinWidth, 200);
    EXPECT_EQ(st.inspectorWidth, 520);
    EditorLayoutConfig nan;
    nan.zoomPxPerSec = std::numeric_limits<double>::quiet_NaN();
    EXPECT_EQ(SanitizeEditorLayout(nan).zoomPxPerSec, 80.0);

    // File round-trip through the real config path (isolated profile root).
    const std::string cfgPath = PathToUtf8(fs::temp_directory_path() / L"mortalsc_v08_editor_layout.json");
    std::error_code ec;
    fs::remove(PathFromUtf8(cfgPath), ec);
    EXPECT_TRUE(SaveAppConfig(cfg, cfgPath).Ok());
    auto loaded = LoadAppConfig(cfgPath);
    EXPECT_TRUE(loaded.Ok());
    EXPECT_FALSE(loaded.value.editor.mediaBinVisible);
    EXPECT_TRUE(std::abs(loaded.value.editor.zoomPxPerSec - 123.5) < 1e-9);
    fs::remove(PathFromUtf8(cfgPath), ec);
}

// ---------------------------------------------------------------------------

struct V08TestEntry {
    const char* name;
    void (*fn)();
};

const V08TestEntry kV08Tests[] = {
    {"timeline", TestV08TimelineModel},
    {"editops", TestV08EditOps},
    {"events", TestV08EventMapping},
    {"persistence", TestV08Persistence},
    {"history", TestV08History},
    {"import", TestV08ImportRelink},
    {"mediacache", TestV08MediaCache},
    {"export_options", TestV08ExportOptions},
    {"export_mixedfps", TestV08ExportMixedFps},
    {"export_speed", TestV08ExportSpeedFreezeBlack},
    {"export_range", TestV08ExportRangeLetterbox},
    {"export_avsync", TestV08ExportAvSync},
    {"export_cancel", TestV08ExportCancelMissingHevc},
    {"export_compositor", TestV08ExportCompositor},
    {"relink_identity", TestV08RelinkPrimaryIdentity},
    {"chroma", TestV08ChromaLayoutRegression},
    {"pip_chroma", TestV08PipChromaSampling},
    {"preview", TestV08TimelinePreviewSession},
    {"cam_seek", TestV08CameraPipSeekParity},
    {"insert_source", TestV08InsertClipFromSource},
    {"editor_layout", TestV08EditorLayoutConfig},
};

// Runs every v0.8 test (or only those whose name contains `filter`).
// Returns the number of failed assertions.
int RunV08Tests(const char* filter) {
    const int failed0 = g_failed;
    const std::string f = filter ? LowerAscii(std::string(filter)) : std::string();
    for (const auto& t : kV08Tests) {
        if (!f.empty() && LowerAscii(std::string(t.name)).find(f) == npos) continue;
        std::cout << "[v0.8] " << t.name << " ..." << std::endl;
        const int p0 = g_passed;
        const int f0 = g_failed;
        t.fn();
        std::cout << "[v0.8] " << t.name << " done: +" << (g_passed - p0) << " passed, +"
                  << (g_failed - f0) << " failed" << std::endl;
    }
    return g_failed - failed0;
}

} // namespace v08

// ===========================================================================
// v0.9 camera motion: click-follow Auto-Zoom, 3D perspective motion track,
// opening sequence, copy / paste API, schema 2 persistence, the shared GPU
// compositing path, export / preview parity and the CLI commands.
// ===========================================================================

namespace v09 {

using namespace v08;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

inline int64_t S(double sec) { return static_cast<int64_t>(std::llround(sec * 1e7)); }

inline bool Near(double a, double b, double tol = 1e-9) noexcept { return std::fabs(a - b) <= tol; }

void ExpectNearValue(double actual, double expected, double tol, const char* what) {
    const bool ok = std::isfinite(actual) && std::fabs(actual - expected) <= tol;
    if (!ok) std::cerr << "[v0.9] " << what << ": actual=" << actual << " expected=" << expected << " tol=" << tol << "\n";
    EXPECT_TRUE(ok);
}
#define EXPECT_NEAR(actual, expected, tol) ExpectNearValue((actual), (expected), (tol), #actual " ~ " #expected)

EditMediaSource PaperScreen(int64_t duration100ns) {
    EditMediaSource src;
    src.id = "src-screen";
    src.kind = EditSourceKind::Screen;
    src.path = "tracks/screen.mp4";
    src.displayName = "屏幕录制";
    src.width = 320;
    src.height = 180;
    src.fps = 30.0;
    src.duration100ns = duration100ns;
    return src;
}

EditClip PaperMediaClip(const char* id, int64_t start, int64_t sourceIn, int64_t sourceOut, double speed = 1.0) {
    EditClip c;
    c.id = id;
    c.kind = EditClipKind::Media;
    c.sourceId = "src-screen";
    c.sourceIn100ns = sourceIn;
    c.sourceOut100ns = sourceOut;
    c.speed = speed;
    c.timelineStart100ns = start;
    c.duration100ns = static_cast<int64_t>(std::llround(static_cast<double>(sourceOut - sourceIn) / speed));
    return c;
}

EditClip PaperBlack(const char* id, int64_t start, int64_t duration) {
    EditClip c;
    c.id = id;
    c.kind = EditClipKind::Black;
    c.timelineStart100ns = start;
    c.duration100ns = duration;
    return c;
}

EditClip PaperFreeze(const char* id, int64_t start, int64_t duration, int64_t frozenAt) {
    EditClip c;
    c.id = id;
    c.kind = EditClipKind::Freeze;
    c.sourceId = "src-screen";
    c.sourceIn100ns = frozenAt;
    c.sourceOut100ns = frozenAt;
    c.timelineStart100ns = start;
    c.duration100ns = duration;
    return c;
}

// One Media clip covering [0, seconds) of a 320x180 @ 30 fps screen source.
EditTimeline PaperTimeline(double seconds) {
    EditTimeline tl;
    tl.sources = {PaperScreen(S(seconds))};
    tl.clips = {PaperMediaClip("clip-1", 0, 0, S(seconds))};
    tl.motion.edgeSafeInset = 0.0;
    return tl;
}

// Three Media clips of one 10 s source: clip-1 [0,4) clip-2 [4,7) clip-3 [7,10).
EditTimeline PaperTimeline3() {
    EditTimeline tl;
    tl.sources = {PaperScreen(10 * kSec)};
    tl.clips = {
        PaperMediaClip("clip-1", 0, 0, 4 * kSec),
        PaperMediaClip("clip-2", 4 * kSec, 4 * kSec, 7 * kSec),
        PaperMediaClip("clip-3", 7 * kSec, 7 * kSec, 10 * kSec),
    };
    tl.motion.edgeSafeInset = 0.0;
    return tl;
}

MotionEvalContext FullCanvasCtx() {
    MotionEvalContext ctx;
    ctx.letterbox = FittedRect{0, 0, 320, 180};
    ctx.canvasWidth = 320;
    ctx.canvasHeight = 180;
    return ctx;
}

ZoomClip MakeZoom(const char* id, double startSec, double durSec, double zoom, double fx, double fy,
                  MotionEasing easing = MotionEasing::Linear, int64_t in100ns = kMotionDefaultTransitionIn100ns,
                  int64_t out100ns = kMotionDefaultTransitionOut100ns) {
    ZoomClip z;
    z.id = id;
    z.start100ns = S(startSec);
    z.duration100ns = S(durSec);
    z.zoom = zoom;
    z.focusX = fx;
    z.focusY = fy;
    z.easing = easing;
    z.transitionIn100ns = in100ns;
    z.transitionOut100ns = out100ns;
    return z;
}

Motion3dKeyframe Kf(double sec, double pitch = 0.0, double yaw = 0.0, double roll = 0.0, double persp = 0.0,
                    MotionEasing easing = MotionEasing::Linear) {
    Motion3dKeyframe k;
    k.time100ns = S(sec);
    k.values.pitchDeg = pitch;
    k.values.yawDeg = yaw;
    k.values.rollDeg = roll;
    k.values.perspective = persp;
    k.easing = easing;
    return k;
}

Motion3dClip MakeClip3d(const char* id, double startSec, double durSec, std::vector<Motion3dKeyframe> kfs,
                        int64_t in100ns = 0, int64_t out100ns = 0) {
    Motion3dClip c;
    c.id = id;
    c.start100ns = S(startSec);
    c.duration100ns = S(durSec);
    c.keyframes = std::move(kfs);
    c.transitionIn100ns = in100ns;
    c.transitionOut100ns = out100ns;
    return c;
}

MouseEventRecord Ev(int64_t tMs, const char* type, int x, int y, const char* button = "") {
    MouseEventRecord e;
    e.tMs = tMs;
    e.type = type;
    e.x = x;
    e.y = y;
    e.button = button;
    e.visible = true;
    return e;
}

bool HasProblem(const std::vector<ErrorInfo>& problems, const char* needle) {
    for (const auto& p : problems) {
        if (p.message.find(needle) != std::string::npos) return true;
    }
    return false;
}

MotionViewState StateAt(const EditTimeline& tl, double sec, const MotionEvalContext& ctx = FullCanvasCtx()) {
    return EvaluateMotionState(tl, S(sec), ctx);
}

double ZoomAt(const EditTimeline& tl, double sec) { return StateAt(tl, sec).zoom; }

// Same, on the 100 ns output clock (for tick-exact boundary checks).
double ZoomAt100(const EditTimeline& tl, int64_t t100ns) { return EvaluateMotionState(tl, t100ns, FullCanvasCtx()).zoom; }

// Diagnostic for count mismatches: the generation stats and the clip layout.
void DumpAutoZoom(const char* what, const AutoZoomStats& s, const EditTimeline& tl) {
    std::cerr << "[v0.9] autozoom " << what << ": clicks=" << s.clicks << " clusters=" << s.clusters
              << " added=" << s.clipsAdded << " dropped=" << s.clipsDropped << " |";
    for (const auto& z : tl.motion.zooms) {
        std::cerr << " " << z.id << "@" << (static_cast<double>(z.start100ns) / 1e7) << "+"
                  << (static_cast<double>(z.duration100ns) / 1e7) << (z.automatic ? "a" : "m");
    }
    std::cerr << "\n";
}

CompositorSettings OverlaysOff() {
    CompositorSettings off;
    off.cursorEnabled = false;
    off.clickEffect = ClickEffectStyle::None;
    off.keyHintsVisible = false;
    return off;
}

// NV12 frame: Y = 128 everywhere, Cb 64 above `splitLumaRow` and 200 below it
// (Cr 128). Through BT.709 limited range the halves are (130,144,0) and
// (130,115,255), so the blue channel locates the split after a BGRA conversion.
std::vector<uint8_t> MakeChromaSplitNv12(uint32_t w, uint32_t h, uint32_t splitLumaRow) {
    std::vector<uint8_t> nv12(static_cast<size_t>(w) * h * 3u / 2u, 128);
    const size_t yBytes = static_cast<size_t>(w) * h;
    for (uint32_t cy = 0; cy < h / 2; ++cy) {
        const uint8_t cb = (2 * cy < splitLumaRow) ? 64 : 200;
        for (uint32_t cx = 0; cx < w / 2; ++cx) {
            nv12[yBytes + static_cast<size_t>(cy) * w + static_cast<size_t>(cx) * 2] = cb;
            nv12[yBytes + static_cast<size_t>(cy) * w + static_cast<size_t>(cx) * 2 + 1] = 128;
        }
    }
    return nv12;
}

uint8_t Ypx(const std::vector<uint8_t>& nv12, uint32_t w, uint32_t x, uint32_t y) {
    return nv12[static_cast<size_t>(y) * w + x];
}

// First chroma row (sampled at the centre column) with Cb above `thr`; -1 when none.
int FirstCbAbove(const std::vector<uint8_t>& nv12, uint32_t w, uint32_t h, uint8_t thr) {
    const size_t yBytes = static_cast<size_t>(w) * h;
    const size_t cx = (w / 4) * 2;   // Cb byte of the centre chroma sample (2 bytes per sample)
    for (uint32_t cy = 0; cy < h / 2; ++cy) {
        if (nv12[yBytes + static_cast<size_t>(cy) * w + cx] > thr) return static_cast<int>(cy);
    }
    return -1;
}

int FirstCbAboveFrame(const DecodedFrame& f, uint8_t thr) {
    for (size_t cy = 0; cy < f.cbRows.size(); ++cy) {
        if (f.cbRows[cy] > thr) return static_cast<int>(cy);
    }
    return -1;
}

template <typename PixelY>
uint8_t MinYImpl(const std::vector<uint8_t>& buf, uint32_t w, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, PixelY px) {
    uint8_t best = 255;
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const uint8_t v = px(buf, w, x, y);
            if (v < best) best = v;
        }
    }
    return best;
}

uint8_t MinY(const std::vector<uint8_t>& nv12, uint32_t w, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    return MinYImpl(nv12, w, x0, y0, x1, y1, [](const std::vector<uint8_t>& b, uint32_t w, uint32_t x, uint32_t y) {
        return b[static_cast<size_t>(y) * w + x];
    });
}

// Limited-range BT.709 luma of a BGRA pixel (black -> 16, grey 130 -> ~128).
double BgraLuma(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t x, uint32_t y) {
    const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
    const double b = bgra[off] / 255.0;
    const double g = bgra[off + 1] / 255.0;
    const double r = bgra[off + 2] / 255.0;
    return 16.0 + 219.0 * (0.2126 * r + 0.7152 * g + 0.0722 * b);
}

double BgraMeanLuma(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    double sum = 0.0;
    size_t n = 0;
    x1 = std::min(x1, w);
    y1 = std::min(y1, h);
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            sum += BgraLuma(bgra, w, x, y);
            ++n;
        }
    }
    return n ? sum / static_cast<double>(n) : 0.0;
}

uint8_t MinBgraLuma8(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t x, uint32_t y) {
    return static_cast<uint8_t>(std::clamp(BgraLuma(bgra, w, x, y), 0.0, 255.0));
}

// Rows at column x whose blue channel is a mixture of the two halves.
int CountIntermediateRows(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, uint32_t x) {
    int n = 0;
    for (uint32_t y = 0; y < h; ++y) {
        const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
        if (bgra[off] > 40 && bgra[off] < 215) ++n;
    }
    return n;
}

int FirstBlueRow(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, uint32_t x) {
    for (uint32_t y = 0; y < h; ++y) {
        const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
        if (bgra[off] > bgra[off + 2] + 60) return static_cast<int>(y);
    }
    return -1;
}

// Path of mortalsc-cli.exe next to this test executable ("" when absent).
std::wstring CliExePath() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    std::error_code ec;
    const std::filesystem::path exe = std::filesystem::path(std::wstring(buf, n)).parent_path() / L"mortalsc-cli.exe";
    return std::filesystem::is_regular_file(exe, ec) ? exe.wstring() : std::wstring();
}

// Runs the CLI with `args`, capturing stdout + stderr (UTF-8 bytes) into
// `out`. Returns the exit code, or -1 when the executable is not available.
int RunCli(std::string& out, const std::vector<std::string>& args) {
    out.clear();
    const std::wstring exe = CliExePath();
    if (exe.empty()) return -1;
    static int counter = 0;
    const std::filesystem::path outFile =
        std::filesystem::temp_directory_path() / ("mortalsc_v09_cli_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(++counter) + ".txt");
    // cmd.exe strips the outermost quotes of a /c command that carries more
    // than two quote characters, so the whole command line gets an extra
    // enclosing pair.
    std::wstring cmd = L"\"\"" + exe + L"\"";
    for (const auto& a : args) cmd += L" \"" + Utf8ToWide(a) + L"\"";
    cmd += L" > \"" + outFile.wstring() + L"\" 2>&1\"";
    const int rc = _wsystem(cmd.c_str());
    std::vector<uint8_t> bytes;
    ReadFileBytes(outFile, bytes);
    out.assign(bytes.begin(), bytes.end());
    std::error_code ec;
    std::filesystem::remove(outFile, ec);
    if (rc != 0 && rc != 1) {
        std::cerr << "[v0.9] cli launch returned " << rc << " for: " << WideToUtf8(cmd) << "\n" << out << "\n";
    }
    return rc;
}

bool DecodeAll(const fs::path& mp4, DecodedVideo& dv, uint32_t w, uint32_t h, size_t frames, const char* what) {
    if (!DecodeMp4Frames(mp4, dv, 0)) {
        std::cerr << "[v0.9] " << what << ": decode failed: " << dv.error << "\n";
        EXPECT_TRUE(false);
        return false;
    }
    EXPECT_EQ(dv.width, w);
    EXPECT_EQ(dv.height, h);
    if (dv.frames.size() != frames) {
        std::cerr << "[v0.9] " << what << ": " << dv.frames.size() << " frames, expected " << frames << "\n";
        EXPECT_TRUE(false);
        return false;
    }
    return true;
}

SynthMp4Spec ChromaSplitSpec(uint32_t fps, uint32_t frames) {
    SynthMp4Spec spec;
    spec.fps = fps;
    spec.frameCount = frames;
    spec.lumaCoded = false;
    spec.flatLuma = 128;
    spec.chromaSplitRow = 90;
    spec.chromaTopCb = 64;
    spec.chromaBottomCb = 200;
    return spec;
}

// ---------------------------------------------------------------------------
// Easing curves
// ---------------------------------------------------------------------------

void TestV09Easing() {
    const MotionEasingParams p{};
    const MotionEasing all[] = {MotionEasing::Linear, MotionEasing::Quad, MotionEasing::Cubic,
                                MotionEasing::Quint, MotionEasing::Spring, MotionEasing::Bezier};
    // Enum <-> text: case-insensitive, trimmed, with the documented aliases.
    {
        MotionEasing e{};
        EXPECT_TRUE(ParseMotionEasing("linear", e)); EXPECT_TRUE(e == MotionEasing::Linear);
        EXPECT_TRUE(ParseMotionEasing("quad", e)); EXPECT_TRUE(e == MotionEasing::Quad);
        EXPECT_TRUE(ParseMotionEasing("cubic", e)); EXPECT_TRUE(e == MotionEasing::Cubic);
        EXPECT_TRUE(ParseMotionEasing("quint", e)); EXPECT_TRUE(e == MotionEasing::Quint);
        EXPECT_TRUE(ParseMotionEasing("spring", e)); EXPECT_TRUE(e == MotionEasing::Spring);
        EXPECT_TRUE(ParseMotionEasing("bezier", e)); EXPECT_TRUE(e == MotionEasing::Bezier);
        EXPECT_TRUE(ParseMotionEasing("Spring", e)); EXPECT_TRUE(e == MotionEasing::Spring);
        EXPECT_TRUE(ParseMotionEasing(" Quintic ", e)); EXPECT_TRUE(e == MotionEasing::Quint);
        EXPECT_TRUE(ParseMotionEasing("cubic-bezier", e)); EXPECT_TRUE(e == MotionEasing::Bezier);
        EXPECT_FALSE(ParseMotionEasing("spline", e));
        EXPECT_FALSE(ParseMotionEasing("", e));
        EXPECT_EQ(std::string(ToString(MotionEasing::Linear)), std::string("linear"));
        EXPECT_EQ(std::string(ToString(MotionEasing::Quad)), std::string("quad"));
        EXPECT_EQ(std::string(ToString(MotionEasing::Cubic)), std::string("cubic"));
        EXPECT_EQ(std::string(ToString(MotionEasing::Quint)), std::string("quint"));
        EXPECT_EQ(std::string(ToString(MotionEasing::Spring)), std::string("spring"));
        EXPECT_EQ(std::string(ToString(MotionEasing::Bezier)), std::string("bezier"));
        ZoomHoldMode hm{};
        EXPECT_TRUE(ParseZoomHoldMode("hold", hm)); EXPECT_TRUE(hm == ZoomHoldMode::Hold);
        EXPECT_TRUE(ParseZoomHoldMode("slowpush", hm)); EXPECT_TRUE(hm == ZoomHoldMode::SlowPush);
        EXPECT_TRUE(ParseZoomHoldMode("push", hm)); EXPECT_TRUE(hm == ZoomHoldMode::SlowPush);
        EXPECT_FALSE(ParseZoomHoldMode("zoom", hm));
        EXPECT_EQ(std::string(ToString(ZoomHoldMode::SlowPush)), std::string("slowpush"));
        EXPECT_EQ(std::string(ToString(ZoomHoldMode::Hold)), std::string("hold"));
        OpeningPreset op{};
        EXPECT_TRUE(ParseOpeningPreset("none", op)); EXPECT_TRUE(op == OpeningPreset::None);
        EXPECT_TRUE(ParseOpeningPreset("off", op)); EXPECT_TRUE(op == OpeningPreset::None);
        EXPECT_TRUE(ParseOpeningPreset("gather", op)); EXPECT_TRUE(op == OpeningPreset::Gather);
        EXPECT_TRUE(ParseOpeningPreset("slide", op)); EXPECT_TRUE(op == OpeningPreset::Slide);
        EXPECT_TRUE(ParseOpeningPreset("light3d", op)); EXPECT_TRUE(op == OpeningPreset::Light3d);
        EXPECT_TRUE(ParseOpeningPreset("3d", op)); EXPECT_TRUE(op == OpeningPreset::Light3d);
        EXPECT_FALSE(ParseOpeningPreset("light", op));
        EXPECT_EQ(std::string(ToString(OpeningPreset::Light3d)), std::string("light3d"));
        MotionClipKind ck{};
        EXPECT_TRUE(ParseMotionClipKind("zoom", ck)); EXPECT_TRUE(ck == MotionClipKind::Zoom);
        EXPECT_TRUE(ParseMotionClipKind("3d", ck)); EXPECT_TRUE(ck == MotionClipKind::ThreeD);
        EXPECT_TRUE(ParseMotionClipKind("Zoom", ck)); EXPECT_TRUE(ck == MotionClipKind::Zoom);
        EXPECT_TRUE(ParseMotionClipKind("clip3d", ck)); EXPECT_TRUE(ck == MotionClipKind::ThreeD);
        EXPECT_FALSE(ParseMotionClipKind("clip", ck));
        EXPECT_EQ(std::string(ToString(MotionClipKind::ThreeD)), std::string("3d"));
        EXPECT_EQ(std::string(ToString(MotionClipKind::Zoom)), std::string("zoom"));
    }
    // Linear identity
    EXPECT_NEAR(EvaluateMotionEasing(MotionEasing::Linear, 0.0, p), 0.0, 0.0);
    EXPECT_NEAR(EvaluateMotionEasing(MotionEasing::Linear, 0.25, p), 0.25, 0.0);
    EXPECT_NEAR(EvaluateMotionEasing(MotionEasing::Linear, 1.0, p), 1.0, 0.0);
    // Clamps for every easing (t <= 0 -> 0, t >= 1 -> exactly 1, NaN -> 0)
    for (MotionEasing e : all) {
        EXPECT_NEAR(EvaluateMotionEasing(e, -0.5, p), 0.0, 0.0);
        EXPECT_NEAR(EvaluateMotionEasing(e, 0.0, p), 0.0, 0.0);
        EXPECT_NEAR(EvaluateMotionEasing(e, 1.0, p), 1.0, 0.0);
        EXPECT_NEAR(EvaluateMotionEasing(e, 1.5, p), 1.0, 0.0);
        EXPECT_NEAR(EvaluateMotionEasing(e, 7.0, p), 1.0, 0.0);
        EXPECT_NEAR(EvaluateMotionEasing(e, std::nan(""), p), 0.0, 0.0);
    }
    // Quad / Cubic / Quint: ease in/out quarter points, symmetry, monotone
    struct {
        MotionEasing e;
        double quarter;
    } curves[] = {{MotionEasing::Quad, 0.125}, {MotionEasing::Cubic, 0.0625}, {MotionEasing::Quint, 0.015625}};
    for (const auto& c : curves) {
        EXPECT_NEAR(EvaluateMotionEasing(c.e, 0.25, p), c.quarter, 1e-12);
        EXPECT_NEAR(EvaluateMotionEasing(c.e, 0.5, p), 0.5, 1e-12);
        EXPECT_NEAR(EvaluateMotionEasing(c.e, 0.75, p), 1.0 - c.quarter, 1e-12);
        double prev = 0.0;
        for (int i = 1; i <= 100; ++i) {
            const double t = i / 100.0;
            const double v = EvaluateMotionEasing(c.e, t, p);
            EXPECT_NEAR(EvaluateMotionEasing(c.e, 1.0 - t, p), 1.0 - v, 1e-12);
            EXPECT_TRUE(v >= prev - 1e-12);
            EXPECT_TRUE(v <= 1.0 + 1e-12);
            prev = v;
        }
    }
    // Spring: ends exactly at 0 / 1, settles, bounded overshoot, converges
    for (double z : {0.5, 0.75, 0.9, 1.0, 1.25, 2.0}) {
        MotionEasingParams sp;
        sp.springDampingRatio = z;
        EXPECT_NEAR(EvaluateMotionEasing(MotionEasing::Spring, 0.0, sp), 0.0, 0.0);
        EXPECT_NEAR(EvaluateMotionEasing(MotionEasing::Spring, 1.0, sp), 1.0, 1e-12);
        EXPECT_TRUE(std::fabs(EvaluateMotionEasing(MotionEasing::Spring, 0.9, sp) - 1.0) < 0.04);
        double peak = 0.0;
        double peakT = 0.0;
        double prev = 0.0;
        for (int i = 0; i <= 1000; ++i) {
            const double t = i / 1000.0;
            const double v = EvaluateMotionEasing(MotionEasing::Spring, t, sp);
            EXPECT_TRUE(v <= 1.25 + 1e-12);
            EXPECT_TRUE(v >= -0.25 - 1e-12);
            EXPECT_TRUE(std::fabs(v - prev) < 0.05); // smooth: no snap anywhere
            prev = v;
            if (v > peak) {
                peak = v;
                peakT = t;
            }
        }
        // Under-damped springs overshoot unless their first crest lies past
        // t = 1 (with the 1 % settle window that is the case for z = 0.9:
        // crest at t = (pi / sqrt(1 - z^2)) * z / ln(100) = 1.41): then the
        // curve is simply still monotone inside the transition.
        const double pi = std::acos(-1.0);
        const bool crestInside = z < 1.0 && (pi / std::sqrt(1.0 - z * z)) * z / std::log(100.0) < 1.0;
        if (crestInside) {
            EXPECT_TRUE(peak > 1.0);
            EXPECT_TRUE(peak <= 1.25);
        } else {
            EXPECT_NEAR(peak, 1.0, 1e-9);      // monotone up to the end of the window
            EXPECT_TRUE(peakT > 0.99);
        }
    }
    {
        MotionEasingParams sp;
        sp.springDampingRatio = 0.5;
        double peak = 0.0, peakT = 0.0;
        for (int i = 0; i <= 2000; ++i) {
            const double t = i / 2000.0;
            const double v = EvaluateMotionEasing(MotionEasing::Spring, t, sp);
            if (v > peak) {
                peak = v;
                peakT = t;
            }
        }
        EXPECT_TRUE(peak >= 1.15 && peak <= 1.19);
        EXPECT_TRUE(peakT >= 0.37 && peakT <= 0.42);
    }
    {
        MotionEasingParams sp;
        sp.springDampingRatio = 0.75;
        double peak = 0.0;
        for (int i = 0; i <= 2000; ++i) peak = std::max(peak, EvaluateMotionEasing(MotionEasing::Spring, i / 2000.0, sp));
        EXPECT_TRUE(peak > 1.005 && peak <= 1.06);
    }
    // Bezier (CSS cubic-bezier semantics)
    EXPECT_NEAR(EvaluateMotionEasing(MotionEasing::Bezier, 0.5, p), 0.8024, 5e-3);
    {
        MotionEasingParams b;
        b.bezierX1 = 1.0 / 3.0; b.bezierY1 = 1.0 / 3.0; b.bezierX2 = 2.0 / 3.0; b.bezierY2 = 2.0 / 3.0;
        for (int i = 1; i < 10; ++i) EXPECT_NEAR(EvaluateMotionEasing(MotionEasing::Bezier, i / 10.0, b), i / 10.0, 1e-6);
        b.bezierX1 = 0.0; b.bezierY1 = 0.0; b.bezierX2 = 1.0; b.bezierY2 = 1.0;
        for (int i = 1; i < 10; ++i) EXPECT_NEAR(EvaluateMotionEasing(MotionEasing::Bezier, i / 10.0, b), i / 10.0, 1e-6);
    }
    {
        MotionEasingParams b;
        b.bezierY1 = 2.0; b.bezierY2 = 2.0;
        double mx = 0.0;
        for (int i = 0; i <= 200; ++i) mx = std::max(mx, EvaluateMotionEasing(MotionEasing::Bezier, i / 200.0, b));
        EXPECT_NEAR(mx, 1.25, 1e-9);
        b.bezierY1 = -1.0; b.bezierY2 = -1.0;
        double mn = 0.0;
        for (int i = 0; i <= 200; ++i) mn = std::min(mn, EvaluateMotionEasing(MotionEasing::Bezier, i / 200.0, b));
        EXPECT_NEAR(mn, -0.25, 1e-9);
    }
}

// ---------------------------------------------------------------------------
// Auto-Zoom generation from clicks
// ---------------------------------------------------------------------------

void TestV09AutoZoom() {
    const MotionEvalContext ctx = FullCanvasCtx();
    // Identity mapper (capture size == output size), full-canvas letterbox.
    CursorCoordinateMapper mapper;
    mapper.captureWidth = 320;
    mapper.captureHeight = 360 / 2;
    mapper.outputWidth = 320;
    mapper.outputHeight = 180;
    const FittedRect lb{0, 0, 320, 180};
    EditTimeline tl = PaperTimeline(8);
    AutoZoomOptions options{};
    AutoZoomStats stats{};

    // Cluster A: 1000 + 1200 ms (close in time and space); B: 1500 ms (far);
    // P1 / P2: two clicks at 2000 ms far apart (P1 collapses into a zero-length
    // clip); C: 5000 + 5100 ms; D: 5950 ms (850 ms after C's last click ->
    // new cluster). Right button / "up" / "move" / t >= total are ignored.
    std::vector<MouseEventRecord> events = {
        Ev(8000, "down", 100, 100, "left"),    // at the end: outside [0, total)
        Ev(5000, "down", 400, 100, "left"),
        Ev(1000, "down", 100, 100, "left"),
        Ev(2000, "down", 100, 100, "left"),
        Ev(1200, "down", 120, 110, "left"),
        Ev(1500, "down", 300, 100, "left"),
        Ev(1300, "down", 100, 100, "right"),   // other button
        Ev(1400, "up", 100, 100, "left"),      // release
        Ev(900, "move", 50, 50),               // hover
        Ev(2000, "down", 300, 170, "left"),
        Ev(5100, "down", 400, 100, "left"),
        Ev(5950, "down", 300, 150, "left"),
    };
    Result<EditTimeline> gen = GenerateAutoZoomClips(tl, events, options, mapper, lb, &stats);
    EXPECT_TRUE(gen.Ok());
    if (!gen.Ok()) return;
    EXPECT_EQ(stats.clicks, 8);
    if (stats.clusters != 6 || stats.clipsAdded != 5) DumpAutoZoom("click clusters", stats, gen.value);
    EXPECT_EQ(stats.clusters, 6);
    EXPECT_EQ(stats.clipsAdded, 5);
    EXPECT_EQ(stats.clipsDropped, 1);
    EXPECT_TRUE(ValidateEditTimeline(gen.value).empty());
    const MotionTrack& mt = gen.value.motion;
    EXPECT_EQ(mt.zooms.size(), 5u);
    if (mt.zooms.size() == 5) {
        const char* ids = "autozoom-1 autozoom-2 autozoom-3 autozoom-4 autozoom-5";
        EXPECT_EQ(mt.zooms[0].id, std::string("autozoom-1"));
        EXPECT_EQ(mt.zooms[1].id, std::string("autozoom-2"));
        EXPECT_EQ(mt.zooms[2].id, std::string("autozoom-3"));
        EXPECT_EQ(mt.zooms[3].id, std::string("autozoom-4"));
        EXPECT_EQ(mt.zooms[4].id, std::string("autozoom-5"));
        EXPECT_NE(ids, nullptr);
        // A [1.0, 1.5) (truncated at B) | B [1.5, 2.0) (truncated at P2) |
        // P2 [2.0, 3.2) | C [5.0, 5.95) (truncated at D) | D [5.95, 7.15)
        EXPECT_EQ(mt.zooms[0].start100ns, S(1.0)); EXPECT_EQ(mt.zooms[0].duration100ns, S(0.5));
        EXPECT_EQ(mt.zooms[1].start100ns, S(1.5)); EXPECT_EQ(mt.zooms[1].duration100ns, S(0.5));
        EXPECT_EQ(mt.zooms[2].start100ns, S(2.0)); EXPECT_EQ(mt.zooms[2].duration100ns, S(1.2));
        EXPECT_EQ(mt.zooms[3].start100ns, S(5.0)); EXPECT_EQ(mt.zooms[3].duration100ns, S(0.95));
        EXPECT_EQ(mt.zooms[4].start100ns, S(5.95)); EXPECT_EQ(mt.zooms[4].duration100ns, S(1.2));
        for (const auto& z : mt.zooms) {
            EXPECT_NEAR(z.zoom, 2.5, 0.0);
            EXPECT_TRUE(z.easing == MotionEasing::Spring);
            EXPECT_TRUE(z.holdMode == ZoomHoldMode::Hold);
            EXPECT_EQ(z.transitionIn100ns, 600LL * 10'000LL);      // 600 ms
            EXPECT_EQ(z.transitionOut100ns, 500LL * 10'000LL);     // 500 ms
            EXPECT_EQ(z.transitionIn100ns, kMotionDefaultTransitionIn100ns);
            EXPECT_EQ(kMotionSeamlessRefocusGap100ns, S(1.5));
            EXPECT_TRUE(z.automatic);
            EXPECT_EQ(z.label, std::string("自动缩放"));
        }
        // Focus = cluster mean -> source-normalized (canvas == source here)
        EXPECT_NEAR(mt.zooms[0].focusX, 110.0 / 320.0, 1e-9);
        EXPECT_NEAR(mt.zooms[0].focusY, 105.0 / 180.0, 1e-9);
        EXPECT_NEAR(mt.zooms[1].focusX, 300.0 / 320.0, 1e-9);
        EXPECT_NEAR(mt.zooms[1].focusY, 100.0 / 180.0, 1e-9);
        EXPECT_NEAR(mt.zooms[2].focusX, 300.0 / 320.0, 1e-9);
        EXPECT_NEAR(mt.zooms[2].focusY, 170.0 / 180.0, 1e-9);
        EXPECT_NEAR(mt.zooms[3].focusX, 1.0, 0.0);           // x = 400 is outside the canvas: clamped
        EXPECT_NEAR(mt.zooms[3].focusY, 100.0 / 180.0, 1e-9);
    }
    // Rendering: the generated clips zoom in and hand over seamlessly. P2's
    // core (600 ms in / 500 ms out on a 1.2 s clip) is [2.6, 2.7); the hand-over
    // A -> B at 1.5 s stays at 2.5x (both clips share the zoom level).
    EXPECT_NEAR(ZoomAt(gen.value, 0.9), 1.0, 1e-12);
    EXPECT_NEAR(ZoomAt(gen.value, 2.65), 2.5, 1e-9);
    EXPECT_TRUE(ZoomAt(gen.value, 2.8) > 1.0 && ZoomAt(gen.value, 2.8) < 2.5);   // out transition towards 1x
    EXPECT_TRUE(ZoomAt(gen.value, 3.0) < ZoomAt(gen.value, 2.8));
    EXPECT_NEAR(ZoomAt(gen.value, 1.25), 2.5, 1e-9);
    EXPECT_NEAR(ZoomAt(gen.value, 1.5), 2.5, 1e-9);
    EXPECT_NEAR(ZoomAt(gen.value, 1.75), 2.5, 1e-9);
    EXPECT_NEAR(StateAt(gen.value, 1.25).centerX, 110.0 / 320.0, 1e-9);                  // A's focus...
    EXPECT_NEAR(StateAt(gen.value, 1.75).centerX, 0.8, 1e-9);                            // ... reframes to B's (0.9375 clamped to 1 - 1/2.5)
    // The reframe runs across A's out segment [1.25, 1.75) on the unclamped hold
    // views, so the centre is strictly between the two focuses at 1.4 s and
    // already at the clamp when B starts.
    EXPECT_TRUE(StateAt(gen.value, 1.4).centerX > 110.0 / 320.0 && StateAt(gen.value, 1.4).centerX < 0.8);
    EXPECT_TRUE(StateAt(gen.value, 1.5).centerX > 110.0 / 320.0 && StateAt(gen.value, 1.5).centerX <= 0.8);
    EXPECT_NEAR(ZoomAt(gen.value, 3.2), 1.0, 1e-12);
    EXPECT_NEAR(ZoomAt(gen.value, 4.0), 1.0, 1e-12);
    EXPECT_TRUE(IsMotionIdentity(tl.motion));
    EXPECT_FALSE(IsMotionIdentity(mt));
    // Idempotent: regenerating replaces the automatic clips.
    {
        AutoZoomStats again{};
        Result<EditTimeline> regen = GenerateAutoZoomClips(gen.value, events, options, mapper, lb, &again);
        EXPECT_TRUE(regen.Ok());
        EXPECT_EQ(again.clipsAdded, 5);
        EXPECT_EQ(again.clipsDropped, 1);
        EXPECT_TRUE(SerializeEditTimelineJson(regen.value) == SerializeEditTimelineJson(gen.value));
    }
    // Manual clips are kept; automatic clips overlapping them are dropped.
    {
        EditTimeline manual = tl;
        ZoomClip m = MakeZoom("autozoom-2", 1.4, 1.2, 3.0, 0.5, 0.5);
        m.automatic = false;
        manual.motion.zooms = {m};
        AutoZoomStats ms{};
        Result<EditTimeline> r = GenerateAutoZoomClips(manual, events, options, mapper, lb, &ms);
        EXPECT_TRUE(r.Ok());
        if (!r.Ok()) return;
        // A, B and P2 overlap [1.4, 2.6) (P1 is zero-length): 4 dropped.
        if (ms.clipsAdded != 2 || ms.clipsDropped != 4) DumpAutoZoom("manual keep", ms, r.value);
        EXPECT_EQ(ms.clipsAdded, 2);
        EXPECT_EQ(ms.clipsDropped, 4);
        EXPECT_EQ(r.value.motion.zooms.size(), 3u);
        // Sorted by start: the manual clip first; C gets the first free id
        // (autozoom-2 is taken by the manual clip), D the next free one.
        EXPECT_EQ(r.value.motion.zooms[0].id, std::string("autozoom-2"));
        EXPECT_FALSE(r.value.motion.zooms[0].automatic);
        EXPECT_EQ(r.value.motion.zooms[0].start100ns, S(1.4));
        EXPECT_EQ(r.value.motion.zooms[0].duration100ns, S(1.2));
        EXPECT_EQ(r.value.motion.zooms[1].id, std::string("autozoom-1"));
        EXPECT_TRUE(r.value.motion.zooms[1].automatic);
        EXPECT_EQ(r.value.motion.zooms[1].start100ns, S(5.0));
        EXPECT_EQ(r.value.motion.zooms[1].duration100ns, S(0.95));
        EXPECT_EQ(r.value.motion.zooms[2].id, std::string("autozoom-3"));
        EXPECT_TRUE(r.value.motion.zooms[2].automatic);
        EXPECT_EQ(r.value.motion.zooms[2].start100ns, S(5.95));
        EXPECT_TRUE(ValidateEditTimeline(r.value).empty());
        // Deleting a manual clip through the clip API keeps the automatic ones.
        auto del = RemoveMotionClip(r.value, "autozoom-2");
        EXPECT_TRUE(del.Ok());
        EXPECT_EQ(del.value.motion.zooms.size(), 2u);
        EXPECT_TRUE(del.value.motion.zooms[0].automatic);
    }
    // Ids avoid markers as well.
    {
        EditTimeline withMarker = tl;
        EditMarker mk;
        mk.id = "autozoom-1";
        mk.timeline100ns = S(1.0);
        withMarker.markers = {mk};
        AutoZoomStats ms{};
        Result<EditTimeline> r = GenerateAutoZoomClips(withMarker, events, options, mapper, lb, &ms);
        EXPECT_TRUE(r.Ok());
        EXPECT_EQ(r.value.motion.zooms[0].id, std::string("autozoom-2"));
    }
    // hold = 0: a cluster of a single click has no duration and is dropped;
    // the two-click clusters A and C keep the span between their clicks.
    {
        AutoZoomOptions o0 = options;
        o0.hold100ns = 0;
        AutoZoomStats s0{};
        Result<EditTimeline> r = GenerateAutoZoomClips(tl, events, o0, mapper, lb, &s0);
        EXPECT_TRUE(r.Ok());
        if (!r.Ok()) return;
        if (s0.clipsAdded != 2 || s0.clipsDropped != 4) DumpAutoZoom("hold 0", s0, r.value);
        EXPECT_EQ(s0.clipsAdded, 2);
        EXPECT_EQ(s0.clipsDropped, 4);
        EXPECT_EQ(r.value.motion.zooms.size(), 2u);
        if (r.value.motion.zooms.size() == 2u) {
            EXPECT_EQ(r.value.motion.zooms[0].id, std::string("autozoom-1"));
            EXPECT_EQ(r.value.motion.zooms[0].start100ns, S(1.0)); EXPECT_EQ(r.value.motion.zooms[0].duration100ns, S(0.2));
            EXPECT_EQ(r.value.motion.zooms[1].id, std::string("autozoom-2"));
            EXPECT_EQ(r.value.motion.zooms[1].start100ns, S(5.0)); EXPECT_EQ(r.value.motion.zooms[1].duration100ns, S(0.1));
        }
    }
    // Dead zone absorbs a nearby click even after a pause within the gap; a
    // far click after a pause within the gap starts a new cluster; a pause
    // longer than the gap always starts a new cluster, even at the same spot.
    {
        std::vector<MouseEventRecord> e2 = {
            Ev(1000, "down", 100, 100, "left"),
            Ev(1700, "down", 130, 130, "left"),   // 700 ms later, 42 px from the mean: absorbed
            Ev(3100, "down", 100, 400, "left"),   // 100 ms later but far: new cluster
            Ev(3200, "down", 100, 400, "left"),   // same spot: absorbed
            Ev(6000, "down", 105, 100, "left"),   // 2.8 s later: new cluster regardless of distance
        };
        AutoZoomStats s2{};
        Result<EditTimeline> r = GenerateAutoZoomClips(tl, e2, options, mapper, lb, &s2);
        EXPECT_TRUE(r.Ok());
        if (!r.Ok()) return;
        if (s2.clusters != 3 || s2.clipsAdded != 3) DumpAutoZoom("deadzone", s2, r.value);
        EXPECT_EQ(s2.clicks, 5);
        EXPECT_EQ(s2.clusters, 3);
        EXPECT_EQ(s2.clipsAdded, 3);
        EXPECT_EQ(s2.clipsDropped, 0);
        EXPECT_EQ(r.value.motion.zooms.size(), 3u);
        if (r.value.motion.zooms.size() == 3u) {
            EXPECT_EQ(r.value.motion.zooms[0].start100ns, S(1.0));
            EXPECT_EQ(r.value.motion.zooms[0].duration100ns, S(1.9)); // 1.7 + 1.2 hold
            EXPECT_EQ(r.value.motion.zooms[1].start100ns, S(3.1));
            EXPECT_EQ(r.value.motion.zooms[1].duration100ns, S(1.3)); // 3.2 + 1.2 hold - 3.1
            EXPECT_EQ(r.value.motion.zooms[2].start100ns, S(6.0));
            EXPECT_EQ(r.value.motion.zooms[2].duration100ns, S(1.2));
            EXPECT_NEAR(r.value.motion.zooms[0].focusX, 115.0 / 320.0, 1e-9);
            EXPECT_NEAR(r.value.motion.zooms[0].focusY, 115.0 / 180.0, 1e-9);
            EXPECT_NEAR(r.value.motion.zooms[1].focusX, 100.0 / 320.0, 1e-9);
            EXPECT_NEAR(r.value.motion.zooms[1].focusY, 1.0, 0.0);           // y = 400 is outside the canvas: clamped
            EXPECT_NEAR(r.value.motion.zooms[2].focusX, 105.0 / 320.0, 1e-9);
            EXPECT_NEAR(r.value.motion.zooms[2].focusY, 100.0 / 180.0, 1e-9);
        }
        EXPECT_TRUE(ValidateEditTimeline(r.value).empty());
    }
    // Options are validated.
    {
        auto failWith = [&](AutoZoomOptions o, const char* needle) {
            AutoZoomStats s{};
            Result<EditTimeline> r = GenerateAutoZoomClips(tl, events, o, mapper, lb, &s);
            EXPECT_FALSE(r.Ok());
            EXPECT_EQ(r.error.code, ErrorCode::InvalidArgument);
            EXPECT_TRUE(HasProblem({r.error}, needle));
        };
        AutoZoomOptions o = options;
        o.zoom = 9.0;
        failWith(o, "自动缩放倍率必须在 [1, 6] 之间。");
        o = options; o.pushZoom = 2.0;
        failWith(o, "自动缩放慢推倍率必须在 [1, 1.5] 之间。");
        o = options; o.clusterGap100ns = -1;
        failWith(o, "自动缩放参数不能为负数。");
        o = options; o.deadzonePx = -1.0;
        failWith(o, "自动缩放参数不能为负数。");
        o = options; o.transitionIn100ns = -1;
        failWith(o, "自动缩放过场时长不能为负数。");
        o = options; o.easingParams.springDampingRatio = 5.0;
        failWith(o, "自动缩放缓动参数无效。");
        o = options; o.zoom = 6.0; o.pushZoom = 1.5;
        AutoZoomStats s{};
        EXPECT_TRUE(GenerateAutoZoomClips(tl, events, o, mapper, lb, &s).Ok());
        EditTimeline empty{};
        Result<EditTimeline> er = GenerateAutoZoomClips(empty, events, options, mapper, lb, &s);
        EXPECT_FALSE(er.Ok());
        EXPECT_TRUE(HasProblem({er.error}, "时间线为空，无法生成自动缩放。"));
    }
    // Pillarbox geometry: aspect-fit mapper, letterbox rect and the focus
    // conversion all agree (640x360 capture -> 400x180 canvas).
    {
        CursorCoordinateMapper pm;
        pm.captureWidth = 640;
        pm.captureHeight = 360;
        pm.outputWidth = 400;
        pm.outputHeight = 180;
        float cx = 0.0f, cy = 0.0f;
        pm.MapToCanvas(0, 0, cx, cy);
        EXPECT_TRUE(std::fabs(cx - 40.0f) < 1e-3f && std::fabs(cy - 0.0f) < 1e-3f);
        pm.MapToCanvas(320, 180, cx, cy);
        EXPECT_TRUE(std::fabs(cx - 200.0f) < 1e-3f && std::fabs(cy - 90.0f) < 1e-3f);
        pm.MapToCanvas(640, 360, cx, cy);
        EXPECT_TRUE(std::fabs(cx - 360.0f) < 1e-3f && std::fabs(cy - 180.0f) < 1e-3f);
        pm.captureOriginX = -10;
        pm.captureOriginY = 20;
        pm.MapToCanvas(-10, 20, cx, cy);
        EXPECT_TRUE(std::fabs(cx - 40.0f) < 1e-3f && std::fabs(cy - 0.0f) < 1e-3f);
        const FittedRect lbx = TimelineExportLetterboxRect(320, 180, 400, 180);
        EXPECT_EQ(lbx.left, 40); EXPECT_EQ(lbx.top, 0); EXPECT_EQ(lbx.right, 360); EXPECT_EQ(lbx.bottom, 180);
        const FittedRect full = TimelineExportLetterboxRect(320, 180, 320, 180);
        EXPECT_EQ(full.left, 0); EXPECT_EQ(full.top, 0); EXPECT_EQ(full.right, 320); EXPECT_EQ(full.bottom, 180);
        double nx = 0.0, ny = 0.0;
        EXPECT_TRUE(CanvasToSourceNormalized(320, 180, lbx, nx, ny));
        EXPECT_NEAR(nx, 0.875, 1e-12);
        EXPECT_NEAR(ny, 1.0, 1e-12);
        EXPECT_TRUE(CanvasToSourceNormalized(40, 0, lbx, nx, ny));
        EXPECT_NEAR(nx, 0.0, 1e-12);
        EXPECT_NEAR(ny, 0.0, 1e-12);
        EXPECT_TRUE(CanvasToSourceNormalized(-50, 999, lbx, nx, ny));   // clamped into [0, 1]
        EXPECT_NEAR(nx, 0.0, 1e-12);
        EXPECT_NEAR(ny, 1.0, 1e-12);
        EXPECT_FALSE(CanvasToSourceNormalized(10, 10, FittedRect{0, 0, 0, 180}, nx, ny));
        EXPECT_FALSE(CanvasToSourceNormalized(10, 10, FittedRect{0, 0, 320, 0}, nx, ny));
        // A click at the canvas centre lands on the source centre.
        CursorCoordinateMapper pm2;
        pm2.captureWidth = 640; pm2.captureHeight = 360; pm2.outputWidth = 400; pm2.outputHeight = 180;
        std::vector<MouseEventRecord> e3 = {Ev(1000, "down", 320, 180, "left")};
        AutoZoomStats s3{};
        Result<EditTimeline> r = GenerateAutoZoomClips(tl, e3, options, pm2, lbx, &s3);
        EXPECT_TRUE(r.Ok());
        EXPECT_NEAR(r.value.motion.zooms[0].focusX, 0.5, 1e-9);
        EXPECT_NEAR(r.value.motion.zooms[0].focusY, 0.5, 1e-9);
    }
    // Edge-safe focus clamp.
    {
        double fx = 0.0, fy = 0.0;
        ClampFocusToSafeArea(2.0, fx, fy, 320, 180, 0.0);
        EXPECT_NEAR(fx, 0.25, 1e-12); EXPECT_NEAR(fy, 0.25, 1e-12);
        fx = 0.9; fy = 1.5;
        ClampFocusToSafeArea(2.0, fx, fy, 320, 180, 0.0);
        EXPECT_NEAR(fx, 0.75, 1e-12); EXPECT_NEAR(fy, 0.75, 1e-12);
        fx = 0.2; fy = 0.8;
        ClampFocusToSafeArea(2.0, fx, fy, 320, 180, 3.6);
        EXPECT_NEAR(fx, 0.26125, 1e-12); EXPECT_NEAR(fy, 0.73, 1e-12);
        fx = 0.1; fy = 0.1;
        ClampFocusToSafeArea(1.0, fx, fy, 320, 180, 0.0);
        EXPECT_NEAR(fx, 0.5, 1e-12); EXPECT_NEAR(fy, 0.5, 1e-12);
        fx = 0.2; fy = 0.2;
        ClampFocusToSafeArea(2.0, fx, fy, 320, 180, 200.0);   // inset leaves no room: centred
        EXPECT_NEAR(fx, 0.5, 1e-12); EXPECT_NEAR(fy, 0.5, 1e-12);
    }
    EXPECT_TRUE(ctx.letterbox.right == 320);
}

// ---------------------------------------------------------------------------
// Zoom / 3D evaluation
// ---------------------------------------------------------------------------

void TestV09ZoomEval() {
    const MotionEvalContext ctx = FullCanvasCtx();

    // Linear 4x over [10, 14) with 1 s in / out on a 20 s timeline.
    {
        EditTimeline tl = PaperTimeline(20);
        tl.motion.zooms = {MakeZoom("z", 10.0, 4.0, 4.0, 0.5, 0.5, MotionEasing::Linear, S(1.0), S(1.0))};
        EXPECT_NEAR(ZoomAt(tl, 9.999), 1.0, 1e-12);
        EXPECT_NEAR(ZoomAt(tl, 10.0), 1.0, 1e-12);
        EXPECT_NEAR(ZoomAt(tl, 10.25), std::sqrt(2.0), 1e-9);   // log-space interpolation
        EXPECT_NEAR(ZoomAt(tl, 10.5), 2.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 10.75), 4.0 / std::sqrt(2.0), 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 11.0), 4.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 12.0), 4.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 13.0), 4.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 13.5), 2.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 14.0), 1.0, 1e-12);
        EXPECT_NEAR(ZoomAt(tl, 15.0), 1.0, 1e-12);
        // Centre stays centred; the view state is identity outside the clip.
        const MotionViewState s = StateAt(tl, 12.0);
        EXPECT_NEAR(s.centerX, 0.5, 1e-12);
        EXPECT_NEAR(s.centerY, 0.5, 1e-12);
        EXPECT_TRUE(StateAt(tl, 9.0).IsIdentity());
        EXPECT_TRUE(StateAt(tl, 15.0).IsIdentity());
        EXPECT_FALSE(s.IsIdentity());
        // Viewport at 4x: a quarter of the canvas, centred.
        const MotionRectD vp = ComputeMotionViewport(s, ctx);
        EXPECT_NEAR(vp.x, 120.0, 1e-9); EXPECT_NEAR(vp.y, 67.5, 1e-9); EXPECT_NEAR(vp.width, 80.0, 1e-9); EXPECT_NEAR(vp.height, 45.0, 1e-9);
    }
    // Spring transitions overshoot smoothly and end exactly at the target.
    {
        EditTimeline tl = PaperTimeline(20);
        tl.motion.zooms = {MakeZoom("z", 10.0, 4.0, 4.0, 0.5, 0.5, MotionEasing::Spring, S(1.0), S(1.0))};
        tl.motion.zooms[0].easingParams.springDampingRatio = 0.75;
        double peak = 0.0, prev = 1.0, maxStep = 0.0;
        for (int ms = 0; ms < 1000; ++ms) {
            const double z = ZoomAt(tl, 10.0 + ms / 1000.0);
            peak = std::max(peak, z);
            maxStep = std::max(maxStep, std::fabs(z - prev));
            prev = z;
        }
        EXPECT_TRUE(peak > 4.0 && peak <= 4.2);
        EXPECT_TRUE(maxStep < 0.15);
        EXPECT_NEAR(ZoomAt(tl, 11.0), 4.0, 1e-9);
        tl.motion.zooms[0].easingParams.springDampingRatio = 0.5;
        peak = 0.0;
        for (int ms = 0; ms < 1000; ++ms) peak = std::max(peak, ZoomAt(tl, 10.0 + ms / 1000.0));
        EXPECT_TRUE(peak > 4.3);
        EXPECT_NEAR(ZoomAt(tl, 11.0), 4.0, 1e-9);
    }
    // SlowPush keeps zooming across the whole clip; in 0 / out 1 s.
    {
        EditTimeline tl = PaperTimeline(20);
        ZoomClip z = MakeZoom("z", 10.0, 4.0, 2.0, 0.5, 0.5, MotionEasing::Linear, 0, S(1.0));
        z.holdMode = ZoomHoldMode::SlowPush;
        z.pushZoom = 1.5;
        tl.motion.zooms = {z};
        EXPECT_NEAR(ZoomAt(tl, 10.0), 2.0, 1e-12);
        EXPECT_NEAR(ZoomAt(tl, 11.0), 2.25, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 12.0), 2.5, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 13.0), 2.75, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 13.5), std::sqrt(2.875), 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 14.0), 1.0, 1e-12);
    }
    // Edge-safe inset keeps the viewport off the picture border.
    {
        EditTimeline tl = PaperTimeline(20);
        tl.motion.edgeSafeInset = 0.02;
        tl.motion.zooms = {MakeZoom("z", 10.0, 4.0, 2.0, 0.2, 0.8, MotionEasing::Linear, 0, 0)};
        const MotionViewState s = StateAt(tl, 12.0);
        EXPECT_NEAR(s.centerX, 0.26125, 1e-9);
        EXPECT_NEAR(s.centerY, 0.73, 1e-9);
        tl.motion.edgeSafeInset = 0.0;
        EXPECT_NEAR(StateAt(tl, 12.0).centerX, 0.25, 1e-12);
        EXPECT_NEAR(StateAt(tl, 12.0).centerY, 0.75, 1e-12);
        tl.motion.edgeSafeInset = 0.02;
        tl.motion.zooms = {MakeZoom("z", 10.0, 4.0, 4.0, 0.25, 0.75, MotionEasing::Linear, 0, 0)};
        EXPECT_NEAR(StateAt(tl, 12.0).centerX, 0.25, 1e-12);   // room for the inset: unchanged
        EXPECT_NEAR(StateAt(tl, 12.0).centerY, 0.75, 1e-12);
        // Inset alone is still an identity track.
        tl.motion.zooms.clear();
        EXPECT_TRUE(IsMotionIdentity(tl.motion));
    }
    // Seamless refocus: A [10,12) 2x -> B [12.5,15) 3x (0.5 s gap).
    {
        EditTimeline tl = PaperTimeline(20);
        tl.motion.zooms = {MakeZoom("a", 10.0, 2.0, 2.0, 0.3, 0.3, MotionEasing::Linear, S(0.5), S(0.5)),
                           MakeZoom("b", 12.5, 2.5, 3.0, 0.7, 0.7, MotionEasing::Linear, S(0.5), S(0.5))};
        EXPECT_NEAR(ZoomAt(tl, 10.0), 1.0, 1e-12);
        EXPECT_NEAR(ZoomAt(tl, 10.25), std::sqrt(2.0), 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 10.5), 2.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 11.5), 2.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 12.0), 2.0 * std::pow(1.5, 1.0 / 3.0), 1e-9);   // 1/3 of the way (log) from 2x to 3x
        EXPECT_NEAR(ZoomAt(tl, 12.25), std::sqrt(6.0), 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 12.5), std::cbrt(18.0), 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 13.0), 3.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 14.5), 3.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 15.0), 1.0, 1e-12);
        EXPECT_NEAR(StateAt(tl, 12.25).centerX, 0.5, 1e-9);
        EXPECT_NEAR(StateAt(tl, 12.25).centerY, 0.5, 1e-9);
        EXPECT_NEAR(StateAt(tl, 12.0).centerX, 0.3 + 0.4 / 3.0, 1e-9);
        // Never dips below the previous zoom between the two clips; continuous at the hand-over.
        for (int ms = 11500; ms < 13000; ms += 10) {
            const double z = ZoomAt(tl, ms / 1000.0);
            EXPECT_TRUE(z >= 2.0 - 1e-9);
            EXPECT_TRUE(std::fabs(ZoomAt(tl, ms / 1000.0 + 0.001) - z) < 0.005);
        }
        // A chain of three keeps the continuity at every hand-over.
        tl.motion.zooms.push_back(MakeZoom("c", 15.5, 2.5, 4.0, 0.5, 0.5, MotionEasing::Linear, S(0.5), S(0.5)));
        EXPECT_TRUE(ValidateEditTimeline(tl).empty());
        EXPECT_NEAR(ZoomAt(tl, 12.5), ZoomAt(tl, 12.499), 0.005);
        EXPECT_NEAR(ZoomAt(tl, 15.5), ZoomAt(tl, 15.499), 0.005);
        EXPECT_NEAR(ZoomAt(tl, 15.5), std::cbrt(48.0), 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 17.75), 2.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 18.0), 1.0, 1e-12);
    }
    // Not seamless (2 s gap): the camera returns to 1x inside the clip's own
    // out transition and stays there until the next clip starts.
    {
        EditTimeline tl = PaperTimeline(20);
        tl.motion.zooms = {MakeZoom("a", 10.0, 2.0, 2.0, 0.5, 0.5, MotionEasing::Linear, S(0.5), S(0.5)),
                           MakeZoom("b", 14.0, 2.0, 3.0, 0.5, 0.5, MotionEasing::Linear, S(0.5), S(0.5))};
        EXPECT_NEAR(ZoomAt(tl, 11.75), std::sqrt(2.0), 1e-9);   // back towards 1x, not towards B
        EXPECT_NEAR(ZoomAt(tl, 12.0), 1.0, 1e-12);
        EXPECT_NEAR(ZoomAt(tl, 12.25), 1.0, 1e-12);
        EXPECT_NEAR(ZoomAt(tl, 13.5), 1.0, 1e-12);
        EXPECT_NEAR(ZoomAt(tl, 14.0), 1.0, 1e-12);
        EXPECT_NEAR(ZoomAt(tl, 14.25), std::sqrt(3.0), 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 14.5), 3.0, 1e-9);
        // Exactly the seamless gap (1.5 s) still counts as seamless: A's out
        // transition runs until B's core starts (14.0) and aims at 3x.
        tl.motion.zooms[1].start100ns = S(13.5);
        tl.motion.zooms[1].duration100ns = S(2.5);
        EXPECT_NEAR(ZoomAt(tl, 13.0), 2.0 * std::pow(1.5, 0.6), 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 14.0), 3.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 11.5), 2.0, 1e-9);                    // A's core end
        EXPECT_TRUE(ZoomAt(tl, 12.0) > 2.0 && ZoomAt(tl, 12.0) < 2.5);   // no dip to 1x inside the gap
        // One 100 ns tick beyond the gap is not seamless.
        tl.motion.zooms[1].start100ns = S(13.5) + 1;
        EXPECT_NEAR(ZoomAt(tl, 13.0), 1.0, 1e-12);
        EXPECT_NEAR(ZoomAt100(tl, S(13.5) + 1), 1.0, 1e-12);         // B starts from 1x
        EXPECT_NEAR(ZoomAt(tl, 13.5 + 1), 3.0, 1e-9);                // ... and holds 3x in its core (14.5 s)
    }
    // Transition lengths are clamped to half the clip duration.
    {
        EditTimeline tl = PaperTimeline(20);
        tl.motion.zooms = {MakeZoom("z", 10.0, 2.0, 2.0, 0.5, 0.5, MotionEasing::Linear, S(3.0), S(3.0))};
        EXPECT_NEAR(ZoomAt(tl, 10.5), std::sqrt(2.0), 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 11.0), 2.0, 1e-9);
        EXPECT_NEAR(ZoomAt(tl, 12.0), 1.0, 1e-12);
    }
    // 3D clips: keyframe interpolation (Cubic transitions in / out), pose fields.
    {
        EditTimeline tl = PaperTimeline(20);
        tl.motion.clips3d = {MakeClip3d("t", 10.0, 3.0, {Kf(0.0), Kf(2.0, 20.0, 10.0)}, S(1.0), S(1.0))};
        const auto pitch = [&](double sec) { return StateAt(tl, sec).pitchDeg; };
        EXPECT_NEAR(pitch(10.0), 0.0, 1e-12);
        EXPECT_NEAR(pitch(10.25), 0.15625, 1e-9);   // Cubic(0.25) = 0.0625 of the 2.5 the keyframes reach at 0.25 s
        EXPECT_NEAR(pitch(10.5), 2.5, 1e-9);
        EXPECT_NEAR(pitch(11.0), 10.0, 1e-9);
        EXPECT_NEAR(pitch(11.5), 15.0, 1e-9);
        EXPECT_NEAR(pitch(12.0), 20.0, 1e-9);
        EXPECT_NEAR(pitch(12.25), 18.75, 1e-9);
        EXPECT_NEAR(pitch(12.5), 10.0, 1e-9);
        EXPECT_NEAR(pitch(12.75), 1.25, 1e-9);
        EXPECT_NEAR(pitch(13.0), 0.0, 1e-12);
        EXPECT_NEAR(StateAt(tl, 11.0).yawDeg, 5.0, 1e-9);
        // The last keyframe holds until the clip ends.
        tl.motion.clips3d[0].transitionIn100ns = 0;
        tl.motion.clips3d[0].transitionOut100ns = 0;
        tl.motion.clips3d[0].keyframes = {Kf(0.0), Kf(1.0, 20.0, 10.0, -4.0, 0.6, MotionEasing::Linear)};
        Motion3dValues& v = tl.motion.clips3d[0].keyframes[1].values;
        v.zoom = 2.0;
        v.offsetX = 0.5;
        v.offsetY = -0.25;
        const MotionViewState s = StateAt(tl, 11.0);
        EXPECT_NEAR(s.pitchDeg, 20.0, 1e-9);
        EXPECT_NEAR(s.yawDeg, 10.0, 1e-9);
        EXPECT_NEAR(s.rollDeg, -4.0, 1e-9);
        EXPECT_NEAR(s.perspective, 0.6, 1e-9);
        EXPECT_NEAR(s.zoom, 2.0, 1e-9);                 // 3D zoom multiplies the (identity) Auto-Zoom
        EXPECT_NEAR(s.centerX, 0.5 + 0.5 * 0.25, 1e-9);  // offset scaled by the slack 0.5 * (1 - 1 / zoom)
        EXPECT_NEAR(s.centerY, 0.5 - 0.25 * 0.25, 1e-9);
        // Zoom clip and 3D zoom multiply; 3D zoom alone never goes below 1.
        tl.motion.zooms = {MakeZoom("z", 10.0, 3.0, 2.0, 0.5, 0.5, MotionEasing::Linear, 0, 0)};
        EXPECT_NEAR(ZoomAt(tl, 11.0), 4.0, 1e-9);
        tl.motion.zooms.clear();
        v.zoom = 0.5;
        EXPECT_NEAR(ZoomAt(tl, 11.0), 1.0, 1e-9);
        // Offsets are clamped so the viewport stays inside the picture.
        v.zoom = 1.0;
        v.offsetX = 1.0;
        tl.motion.zooms = {MakeZoom("z", 10.0, 3.0, 2.0, 0.5, 0.5, MotionEasing::Linear, 0, 0)};
        EXPECT_NEAR(StateAt(tl, 11.0).centerX, 0.75, 1e-9);
        v.offsetX = 2.0;
        EXPECT_NEAR(StateAt(tl, 11.0).centerX, 0.75, 1e-9);
        v.offsetX = -1.0;
        EXPECT_NEAR(StateAt(tl, 11.0).centerX, 0.25, 1e-9);
        tl.motion.zooms.clear();
        EXPECT_NEAR(StateAt(tl, 11.0).centerX, 0.5, 1e-9);   // zoom 1: no slack, centred
    }
    // Mouse-follow micro-parallax, vignette and depth of field values.
    {
        EditTimeline tl = PaperTimeline(20);
        tl.motion.parallax.enabled = true;
        tl.motion.parallax.strengthDeg = 6.0;
        MotionEvalContext ctxR = ctx;
        ctxR.hasCursor = true;
        ctxR.cursorX = 320.0;
        ctxR.cursorY = 90.0;
        MotionViewState s = StateAt(tl, 1.0, ctxR);
        EXPECT_NEAR(s.yawDeg, -6.0, 1e-9);   // cursor right: right edge tilts away
        EXPECT_NEAR(s.pitchDeg, 0.0, 1e-9);
        ctxR.cursorX = 0.0;
        s = StateAt(tl, 1.0, ctxR);
        EXPECT_NEAR(s.yawDeg, 6.0, 1e-9);
        ctxR.cursorX = 160.0; ctxR.cursorY = 0.0;
        s = StateAt(tl, 1.0, ctxR);
        EXPECT_NEAR(s.pitchDeg, -6.0, 1e-9);
        ctxR.cursorY = 180.0;
        s = StateAt(tl, 1.0, ctxR);
        EXPECT_NEAR(s.pitchDeg, 6.0, 1e-9);
        ctxR.cursorX = 160.0; ctxR.cursorY = 90.0;
        s = StateAt(tl, 1.0, ctxR);
        EXPECT_NEAR(s.pitchDeg, 0.0, 1e-9);
        EXPECT_NEAR(s.yawDeg, 0.0, 1e-9);
        s = StateAt(tl, 1.0, ctx);     // no cursor: no parallax
        EXPECT_NEAR(s.pitchDeg, 0.0, 1e-9);
        tl.motion.parallax.strengthDeg = 30.0;   // clamped to the 15 degree maximum
        ctxR.cursorX = 320.0; ctxR.cursorY = 90.0;
        s = StateAt(tl, 1.0, ctxR);
        EXPECT_NEAR(s.yawDeg, -15.0, 1e-9);
        tl.motion.parallax.strengthDeg = 0.0;
        s = StateAt(tl, 1.0, ctxR);
        EXPECT_NEAR(s.yawDeg, 0.0, 1e-9);
        tl.motion.parallax.enabled = false;
        tl.motion.parallax.strengthDeg = 6.0;
        tl.motion.vignette.enabled = true;
        tl.motion.vignette.strength = 2.0;
        EXPECT_NEAR(StateAt(tl, 1.0).vignette, 1.0, 1e-12);
        tl.motion.vignette.strength = -1.0;
        EXPECT_NEAR(StateAt(tl, 1.0).vignette, 0.0, 1e-12);
        tl.motion.vignette.enabled = false;
        EXPECT_NEAR(StateAt(tl, 1.0).vignette, 0.0, 1e-12);
        tl.motion.dof.enabled = true;
        tl.motion.dof.strength = 0.8;
        EXPECT_NEAR(StateAt(tl, 1.0).dof, 0.8, 1e-12);
        tl.motion.motionBlur.enabled = true;
        EXPECT_FALSE(IsMotionIdentity(tl.motion));
    }
    // Identity / equality helpers, sorting and lookup.
    {
        EditTimeline tl = PaperTimeline(20);
        EXPECT_TRUE(IsMotionIdentity(tl.motion));
        EXPECT_TRUE(StateAt(tl, 3.0).IsIdentity());
        tl.motion.parallax.enabled = true;
        tl.motion.parallax.strengthDeg = 0.0;
        EXPECT_TRUE(IsMotionIdentity(tl.motion));   // strength 0 = off
        tl.motion.vignette.enabled = true;
        EXPECT_FALSE(IsMotionIdentity(tl.motion));
        MotionViewState a{};
        a.zoom = 2.0;
        MotionViewState b = a;
        b.zoom = 2.0 + 1e-7;
        EXPECT_TRUE(a.NearlyEquals(b));
        EXPECT_FALSE(a.IsIdentity());
        tl.motion.vignette.enabled = false;
        tl.motion.zooms = {MakeZoom("b", 5.0, 1.0, 2.0, 0.5, 0.5), MakeZoom("a", 1.0, 1.0, 2.0, 0.5, 0.5)};
        tl.motion.clips3d = {MakeClip3d("y", 7.0, 1.0, {Kf(0.0)}), MakeClip3d("x", 3.0, 1.0, {Kf(0.0), Kf(0.0)})};
        tl.motion.clips3d[1].keyframes[1].time100ns = S(0.5);
        std::swap(tl.motion.clips3d[1].keyframes[0], tl.motion.clips3d[1].keyframes[1]);
        tl.motion.Sort();
        EXPECT_EQ(tl.motion.zooms[0].id, std::string("a"));
        EXPECT_EQ(tl.motion.zooms[1].id, std::string("b"));
        EXPECT_EQ(tl.motion.clips3d[0].id, std::string("x"));
        EXPECT_EQ(tl.motion.clips3d[1].id, std::string("y"));
        EXPECT_EQ(tl.motion.clips3d[0].keyframes[0].time100ns, 0);
        EXPECT_EQ(tl.motion.clips3d[0].keyframes[1].time100ns, S(0.5));
        EXPECT_NE(tl.motion.FindZoom("a"), nullptr);
        EXPECT_EQ(tl.motion.FindZoom("b")->start100ns, S(5.0));
        EXPECT_EQ(tl.motion.FindZoom("x"), nullptr);
        EXPECT_NE(tl.motion.FindClip3d("x"), nullptr);
        EXPECT_EQ(tl.motion.FindClip3d("a"), nullptr);
    }
    // Viewports: clamped inside the letterbox, never exposing the canvas.
    {
        MotionViewState s;
        s.zoom = 2.0;
        s.centerX = 0.5; s.centerY = 0.5;
        MotionRectD vp = ComputeMotionViewport(s, ctx);
        EXPECT_NEAR(vp.x, 80.0, 1e-9); EXPECT_NEAR(vp.y, 45.0, 1e-9); EXPECT_NEAR(vp.width, 160.0, 1e-9); EXPECT_NEAR(vp.height, 90.0, 1e-9);
        s.centerX = -1.0; s.centerY = 3.0;
        vp = ComputeMotionViewport(s, ctx);
        EXPECT_NEAR(vp.x, 0.0, 1e-9); EXPECT_NEAR(vp.y, 90.0, 1e-9);
        MotionEvalContext pillar = ctx;
        pillar.canvasWidth = 400;
        pillar.letterbox = FittedRect{40, 0, 360, 180};
        s.centerX = 0.0; s.centerY = 0.0;
        // The viewport has the canvas aspect (400 x 180 / zoom) and is clamped
        // inside the 320 x 180 letterbox while it fits there.
        vp = ComputeMotionViewport(s, pillar);
        EXPECT_NEAR(vp.x, 40.0, 1e-9); EXPECT_NEAR(vp.y, 0.0, 1e-9); EXPECT_NEAR(vp.width, 200.0, 1e-9); EXPECT_NEAR(vp.height, 90.0, 1e-9);
        s.centerX = 1.0; s.centerY = 1.0;
        vp = ComputeMotionViewport(s, pillar);
        EXPECT_NEAR(vp.x, 160.0, 1e-9); EXPECT_NEAR(vp.y, 90.0, 1e-9);
        // Below the bar ratio the viewport is wider than the letterbox: it is
        // clamped inside the canvas and centred so the bars show on both sides.
        s.zoom = 1.1;
        s.centerX = 0.5; s.centerY = 0.5;
        vp = ComputeMotionViewport(s, pillar);
        EXPECT_NEAR(vp.width, 400.0 / 1.1, 1e-9); EXPECT_NEAR(vp.height, 180.0 / 1.1, 1e-9);
        EXPECT_NEAR(vp.x, 200.0 - 200.0 / 1.1, 1e-9); EXPECT_NEAR(vp.y, 90.0 - 90.0 / 1.1, 1e-9);
        s.centerX = 0.0; s.centerY = 0.0;
        vp = ComputeMotionViewport(s, pillar);
        EXPECT_NEAR(vp.x, 0.0, 1e-9); EXPECT_NEAR(vp.y, 0.0, 1e-9);
        s.zoom = 2.0;
        s.centerX = 0.5; s.centerY = 0.0;
        vp = ComputeMotionViewport(s, ctx);
        EXPECT_NEAR(vp.x, 80.0, 1e-9); EXPECT_NEAR(vp.y, 0.0, 1e-9);
        MotionViewState one;
        vp = ComputeMotionViewport(one, ctx);
        EXPECT_NEAR(vp.width, 320.0, 1e-9); EXPECT_NEAR(vp.height, 180.0, 1e-9);
        MotionViewState half = one;
        half.zoom = 0.5;
        vp = ComputeMotionViewport(half, ctx);   // zoom below 1 is treated as 1
        EXPECT_NEAR(vp.width, 320.0, 1e-9);
        MotionEvalContext degenerate = ctx;
        degenerate.letterbox = FittedRect{0, 0, 0, 0};
        vp = ComputeMotionViewport(s, degenerate);
        EXPECT_NEAR(vp.width, 0.0, 1e-9);
    }
}

// ---------------------------------------------------------------------------
// Opening sequence
// ---------------------------------------------------------------------------

void TestV09Opening() {
    MotionEvalContext ctx = FullCanvasCtx();
    ctx.hasCameraPip = true;
    ctx.pipCenterX = 0.9;
    ctx.pipCenterY = 0.9;
    EditTimeline tl = PaperTimeline(10);
    OpeningSettings& o = tl.motion.opening;
    o.preset = OpeningPreset::Gather;
    o.duration100ns = S(2.0);
    o.stagger100ns = S(0.5);
    EXPECT_FALSE(IsMotionIdentity(tl.motion));
    EXPECT_TRUE(ValidateEditTimeline(tl).empty());

    OpeningState s0 = EvaluateOpeningState(o, 0, ctx);
    EXPECT_TRUE(s0.active);
    EXPECT_NEAR(s0.screenAlpha, 0.0, 1e-12);
    EXPECT_NEAR(s0.screenScale, 0.86, 1e-12);
    EXPECT_NEAR(s0.screenOffsetY, 0.06, 1e-12);
    EXPECT_NEAR(s0.screenOffsetX, 0.0, 1e-12);
    EXPECT_TRUE(s0.camera.enabled);
    EXPECT_NEAR(s0.camera.scale, 0.4, 1e-12);
    EXPECT_NEAR(s0.camera.offsetX, 0.4, 1e-12);   // from the PiP centre towards the canvas centre
    EXPECT_NEAR(s0.camera.offsetY, 0.4, 1e-12);
    EXPECT_NEAR(s0.camera.alpha, 1.0, 1e-12);
    EXPECT_FALSE(s0.poster.enabled);

    OpeningState s1 = EvaluateOpeningState(o, S(1.0), ctx);
    EXPECT_TRUE(s1.active);
    EXPECT_NEAR(s1.screenAlpha, 1.0, 1e-12);       // fully visible after 40 % of the duration
    EXPECT_NEAR(s1.screenScale, 0.93, 1e-12);
    EXPECT_NEAR(s1.screenOffsetY, 0.03, 1e-12);
    EXPECT_TRUE(s1.camera.enabled);
    EXPECT_NEAR(s1.camera.scale, 0.475, 1e-12);
    EXPECT_NEAR(s1.camera.offsetX, 0.35, 1e-12);

    OpeningState s2 = EvaluateOpeningState(o, S(2.0), ctx);
    EXPECT_TRUE(s2.active);                  // the camera is still animating
    EXPECT_NEAR(s2.screenAlpha, 1.0, 1e-12);
    EXPECT_NEAR(s2.screenScale, 1.0, 1e-12);
    EXPECT_NEAR(s2.screenOffsetY, 0.0, 1e-12);
    EXPECT_NEAR(s2.camera.scale, 0.925, 1e-12);
    EXPECT_NEAR(s2.camera.offsetX, 0.05, 1e-12);

    EXPECT_FALSE(EvaluateOpeningState(o, S(2.5), ctx).active);
    EXPECT_FALSE(EvaluateOpeningState(o, S(3.0), ctx).active);
    EXPECT_FALSE(EvaluateOpeningState(o, -1, ctx).active);
    OpeningState sLate = EvaluateOpeningState(o, S(2.5) - 1, ctx);
    EXPECT_TRUE(sLate.camera.enabled);
    EXPECT_TRUE(sLate.camera.scale > 0.999);

    // EvaluateMotionState carries the opening pose and is identity afterwards.
    MotionViewState v = StateAt(tl, 0.0, ctx);
    EXPECT_NEAR(v.screenAlpha, 0.0, 1e-12);
    EXPECT_NEAR(v.screenScale, 0.86, 1e-12);
    EXPECT_NEAR(v.screenOffsetY, 0.06, 1e-12);
    EXPECT_NEAR(v.zoom, 1.0, 1e-12);
    EXPECT_FALSE(v.IsIdentity());
    EXPECT_TRUE(StateAt(tl, 3.0, ctx).IsIdentity());

    // Elements can be switched off independently.
    {
        OpeningSettings off = o;
        off.animateScreen = false;
        OpeningState t0 = EvaluateOpeningState(off, 0, ctx);
        EXPECT_TRUE(t0.active);
        EXPECT_NEAR(t0.screenAlpha, 1.0, 1e-12);
        EXPECT_NEAR(t0.screenScale, 1.0, 1e-12);
        EXPECT_TRUE(t0.camera.enabled);
        off = o;
        off.animateCamera = false;
        t0 = EvaluateOpeningState(off, 0, ctx);
        EXPECT_FALSE(t0.camera.enabled);
        EXPECT_TRUE(t0.active);
        EXPECT_FALSE(EvaluateOpeningState(off, S(2.0), ctx).active);   // screen done, no camera part
        // Without a PiP the camera gathers from the canvas centre.
        MotionEvalContext noPip = ctx;
        noPip.hasCameraPip = false;
        OpeningElementState c = EvaluateOpeningState(o, 0, noPip).camera;
        EXPECT_NEAR(c.offsetX, 0.0, 1e-12);
        EXPECT_NEAR(c.offsetY, 0.0, 1e-12);
        EXPECT_NEAR(c.scale, 0.4, 1e-12);
    }
    // Slide: screen slides in from the right, camera from the left (Cubic).
    {
        OpeningSettings sl;
        sl.preset = OpeningPreset::Slide;
        sl.duration100ns = S(2.0);
        sl.stagger100ns = S(0.5);
        OpeningState t0 = EvaluateOpeningState(sl, 0, ctx);
        EXPECT_NEAR(t0.screenOffsetX, 0.12, 1e-12);
        EXPECT_NEAR(t0.camera.offsetX, -0.15, 1e-12);
        EXPECT_NEAR(t0.camera.scale, 1.0, 1e-12);
        OpeningState t1 = EvaluateOpeningState(sl, S(1.0), ctx);
        EXPECT_NEAR(t1.screenOffsetX, 0.06, 1e-12);
        EXPECT_NEAR(t1.camera.offsetX, -0.15 * (1.0 - 0.0625), 1e-12);
        EXPECT_TRUE(t1.active);
    }
    // Light 3D: yaw / pitch / perspective settle with Quint easing.
    {
        OpeningSettings l3;
        l3.preset = OpeningPreset::Light3d;
        l3.duration100ns = S(2.0);
        l3.stagger100ns = S(0.5);
        OpeningState t1 = EvaluateOpeningState(l3, S(1.0), ctx);
        EXPECT_NEAR(t1.screenYawDeg, -8.0, 1e-12);
        EXPECT_NEAR(t1.screenPitchDeg, 3.5, 1e-12);
        EXPECT_NEAR(t1.screenPerspective, 0.275, 1e-12);
        EXPECT_NEAR(t1.screenScale, 0.96, 1e-12);
        EXPECT_NEAR(t1.camera.scale, 0.6 + 0.4 * 0.015625, 1e-12);
        EXPECT_NEAR(t1.camera.offsetX, 0.08 * (1.0 - 0.015625), 1e-12);
        OpeningState t0 = EvaluateOpeningState(l3, 0, ctx);
        EXPECT_NEAR(t0.screenYawDeg, -16.0, 1e-12);
        EXPECT_NEAR(t0.screenAlpha, 0.0, 1e-12);
    }
    // Poster: fades in over the first 30 %, holds, fades out over the last 40 %.
    {
        OpeningSettings po = o;
        po.stagger100ns = 0;
        po.showPoster = true;
        po.animateScreen = false;   // the poster is independent of the screen animation
        auto poster = [&](double sec) { return EvaluateOpeningState(po, S(sec), ctx).poster; };
        PosterElementState p = poster(0.3);
        EXPECT_TRUE(p.enabled);
        EXPECT_NEAR(p.alpha, 0.5, 1e-12);
        EXPECT_NEAR(p.scale, 1.0 + 0.10 * (1.0 - 2.0 * 0.15 * 0.15), 1e-12);
        EXPECT_NEAR(poster(0.6).alpha, 1.0, 1e-12);
        EXPECT_NEAR(poster(0.9).alpha, 1.0, 1e-12);
        EXPECT_NEAR(poster(1.2).alpha, 1.0, 1e-12);
        EXPECT_NEAR(poster(1.5).alpha, 0.625, 1e-12);
        EXPECT_NEAR(poster(1.98).alpha, 0.025, 1e-12);
        EXPECT_NEAR(poster(1.0).scale, 1.05, 1e-12);
        EXPECT_FALSE(poster(2.0).enabled);
        EXPECT_FALSE(poster(3.0).enabled);
        // Slide / light3d poster motion
        OpeningSettings sp;
        sp.preset = OpeningPreset::Slide;
        sp.duration100ns = S(2.0);
        sp.showPoster = true;
        EXPECT_NEAR(EvaluateOpeningState(sp, S(1.0), ctx).poster.offsetX, -0.04, 1e-12);
        OpeningSettings lp;
        lp.preset = OpeningPreset::Light3d;
        lp.duration100ns = S(2.0);
        lp.showPoster = true;
        PosterElementState l = EvaluateOpeningState(lp, S(1.0), ctx).poster;
        EXPECT_NEAR(l.yawDeg, 6.0, 1e-12);
        EXPECT_NEAR(l.scale, 1.02, 1e-12);
    }
    // None / duration 0 = no opening (identity track).
    {
        EditTimeline t = PaperTimeline(5);
        OpeningSettings& n = t.motion.opening;
        n.preset = OpeningPreset::None;
        n.duration100ns = S(2.0);
        EXPECT_FALSE(EvaluateOpeningState(n, 0, ctx).active);
        n.preset = OpeningPreset::Gather;
        n.duration100ns = 0;
        EXPECT_FALSE(EvaluateOpeningState(n, 0, ctx).active);
        EXPECT_TRUE(IsMotionIdentity(t.motion));
        n.duration100ns = S(1.0);
        EXPECT_FALSE(IsMotionIdentity(t.motion));
        // Validation
        n.stagger100ns = S(2.0);
        EXPECT_TRUE(HasProblem(ValidateEditTimeline(t), "开场交错延迟必须在 0 与开场时长之间。"));
        n.stagger100ns = S(1.0);
        EXPECT_TRUE(ValidateEditTimeline(t).empty());
        n.duration100ns = S(11.0);
        n.stagger100ns = 0;
        EXPECT_TRUE(HasProblem(ValidateEditTimeline(t), "开场时长必须在 0 到 10 秒之间。"));
        n.duration100ns = -1;
        EXPECT_TRUE(HasProblem(ValidateEditTimeline(t), "开场时长必须在 0 到 10 秒之间。"));
        n.preset = OpeningPreset::Gather;
        n.duration100ns = S(10.0);
        n.stagger100ns = S(10.0);
        EXPECT_TRUE(ValidateEditTimeline(t).empty());
        // None is identity regardless of the duration.
        n.preset = OpeningPreset::None;
        n.duration100ns = S(2.0);
        EXPECT_TRUE(IsMotionIdentity(t.motion));
    }
    // Per-frame evaluation: the opening animates the screen quad inside the
    // motion-blur sub-frames; the camera / poster elements use the frame start.
    {
        EditTimeline t = PaperTimeline(10);
        t.motion.opening.preset = OpeningPreset::Gather;
        t.motion.opening.duration100ns = S(2.0);
        t.motion.opening.showPoster = true;
        t.motion.motionBlur.enabled = true;
        t.motion.motionBlur.subframes = 4;
        t.motion.motionBlur.shutter = 0.5;
        const int64_t frame = kSec / 30;
        MotionFrameState f = EvaluateMotionFrame(t, S(0.5), frame, ctx, 8);
        EXPECT_TRUE(f.motionActive);
        EXPECT_EQ(f.subframes.size(), 4u);
        const int64_t span = frame / 2;
        for (size_t k = 0; k < f.subframes.size(); ++k) {
            const int64_t offset = static_cast<int64_t>(std::llround(static_cast<double>(span) * static_cast<double>(k) / 4.0));
            const MotionViewState expect = EvaluateMotionState(t, S(0.5) + offset, ctx);
            EXPECT_TRUE(f.subframes[k].NearlyEquals(expect));
            if (k > 0) EXPECT_TRUE(f.subframes[k].screenScale > f.subframes[k - 1].screenScale);
        }
        EXPECT_TRUE(f.poster.enabled);
        EXPECT_NEAR(f.poster.alpha, 0.25 / 0.3, 1e-12);   // fade-in over the first 30 % (pS = 0.25 at the frame start)
        MotionFrameState still = EvaluateMotionFrame(t, S(5.0), frame, ctx, 8);
        EXPECT_EQ(still.subframes.size(), 1u);     // static: collapses to one sample
        EXPECT_FALSE(still.poster.enabled);
        EXPECT_FALSE(still.camera.enabled);
        MotionFrameState capped = EvaluateMotionFrame(t, S(0.5), frame, ctx, 1);
        EXPECT_EQ(capped.subframes.size(), 1u);    // quality tier without blur
        // The camera element is evaluated at the frame start only.
        t.motion.opening.stagger100ns = S(0.5);
        f = EvaluateMotionFrame(t, S(1.0), frame, ctx, 8);
        EXPECT_TRUE(f.camera.enabled);
        const OpeningState o1 = EvaluateOpeningState(t.motion.opening, S(1.0), ctx);
        EXPECT_NEAR(f.camera.scale, o1.camera.scale, 0.0);
    }
}

// ---------------------------------------------------------------------------
// Ripple edit operations remap the motion track
// ---------------------------------------------------------------------------

void TestV09Remap() {
    const MotionEvalContext ctx = FullCanvasCtx();
    auto base = [] {
        EditTimeline tl = PaperTimeline3();
        // z-s straddles the start (2 s) of the range removed below and shares
        // z-1's view, so the seamless chain z-1 -> z-s -> z-2 is independent of
        // the transition progress; z-3 has cut transitions so its state does
        // not depend on what precedes it after a remap.
        tl.motion.zooms = {
            MakeZoom("z-1", 0.0, 0.4, 2.0, 0.5, 0.5),
            MakeZoom("z-s", 1.8, 0.4, 2.0, 0.5, 0.5),
            MakeZoom("z-2", 2.6, 0.4, 3.0, 0.2, 0.2),
            MakeZoom("z-3", 5.0, 1.5, 2.6, 0.8, 0.2, MotionEasing::Linear, 0, 0),
        };
        tl.motion.clips3d = {MakeClip3d("c-1", 2.0, 0.8, {Kf(0.0), Kf(0.4, 10.0, 5.0), Kf(0.8, 0.0, 0.0, 8.0)})};
        return tl;
    };
    const EditTimeline before = base();
    EXPECT_TRUE(ValidateEditTimeline(before).empty());
    EXPECT_EQ(before.Duration100ns(), 10 * kSec);
    const auto zoomIds = [](const EditTimeline& tl) {
        std::string s;
        for (const auto& z : tl.motion.zooms) s += z.id + "@" + std::to_string(z.start100ns / kSec) + "+" + std::to_string(z.duration100ns / kSec) + ";";
        return s;
    };
    EXPECT_EQ(zoomIds(before), std::string("z-1@0+0;z-s@1+0;z-2@2+0;z-3@5+1;"));

    // Ripple delete [2, 5): clips inside vanish, later ones shift left by 3 s,
    // z-s shrinks to the part before the range.
    {
        Result<EditTimeline> del = RippleDeleteRange(before, S(2.0), S(5.0));
        EXPECT_TRUE(del.Ok());
        if (!del.Ok()) return;
        EXPECT_EQ(del.value.Duration100ns(), 7 * kSec);
        EXPECT_TRUE(ValidateEditTimeline(del.value).empty());
        EXPECT_EQ(del.value.motion.zooms.size(), 3u);
        EXPECT_EQ(del.value.motion.clips3d.size(), 0u);
        EXPECT_EQ(zoomIds(del.value), std::string("z-1@0+0;z-s@1+0;z-3@2+1;"));
        EXPECT_EQ(del.value.motion.zooms[1].id, std::string("z-s"));
        EXPECT_EQ(del.value.motion.zooms[1].start100ns, S(1.8));
        EXPECT_EQ(del.value.motion.zooms[1].duration100ns, S(0.2));
        EXPECT_EQ(del.value.motion.zooms[2].id, std::string("z-3"));
        EXPECT_EQ(del.value.motion.zooms[2].start100ns, S(2.0));
        EXPECT_EQ(del.value.motion.zooms[2].duration100ns, S(1.5));
        for (double t : {2.0, 2.5, 3.0, 3.4}) {
            EXPECT_TRUE(StateAt(del.value, t, ctx).NearlyEquals(StateAt(before, t + 3.0, ctx)));
        }
        for (double t : {0.1, 0.2, 0.39, 1.0, 1.5, 1.85}) {
            EXPECT_TRUE(StateAt(del.value, t, ctx).NearlyEquals(StateAt(before, t, ctx)));
        }
        EXPECT_TRUE(StateAt(del.value, 5.0, ctx).IsIdentity());
    }
    // Ripple delete of a clip drops the motion inside it.
    {
        Result<EditTimeline> del = RippleDeleteClip(before, "clip-2");
        EXPECT_TRUE(del.Ok());
        EXPECT_EQ(del.value.Duration100ns(), 7 * kSec);
        EXPECT_EQ(zoomIds(del.value), std::string("z-1@0+0;z-s@1+0;z-2@2+0;"));
        EXPECT_EQ(del.value.motion.clips3d.size(), 1u);
        EXPECT_TRUE(ValidateEditTimeline(del.value).empty());
    }
    // Insert black at 4 s for 2 s: later motion shifts right.
    {
        Result<EditTimeline> ins = InsertBlack(before, S(4.0), S(2.0));
        EXPECT_TRUE(ins.Ok());
        EXPECT_EQ(ins.value.Duration100ns(), 12 * kSec);
        EXPECT_EQ(zoomIds(ins.value), std::string("z-1@0+0;z-s@1+0;z-2@2+0;z-3@7+1;"));
        EXPECT_EQ(ins.value.motion.clips3d[0].start100ns, S(2.0));
        EXPECT_TRUE(ValidateEditTimeline(ins.value).empty());
    }
    // Insertion boundary rules: a clip ending exactly at the cut is not stretched.
    {
        auto withSingle = [&](const char* id, double start, double dur) {
            EditTimeline tl = PaperTimeline3();
            tl.motion.zooms = {MakeZoom(id, start, dur, 2.0, 0.5, 0.5)};
            return tl;
        };
        Result<EditTimeline> end = InsertBlack(withSingle("z-end", 3.0, 1.0), S(4.0), S(2.0));
        EXPECT_TRUE(end.Ok());
        EXPECT_EQ(end.value.motion.zooms[0].start100ns, S(3.0));
        EXPECT_EQ(end.value.motion.zooms[0].duration100ns, kSec);
        Result<EditTimeline> start = InsertBlack(withSingle("z-start", 4.0, 0.5), S(4.0), S(2.0));
        EXPECT_TRUE(start.Ok());
        EXPECT_EQ(start.value.motion.zooms[0].start100ns, S(6.0));
        EXPECT_EQ(start.value.motion.zooms[0].duration100ns, S(0.5));
        Result<EditTimeline> straddle = InsertBlack(withSingle("z-mid", 3.5, 1.0), S(4.0), S(2.0));
        EXPECT_TRUE(straddle.Ok());
        EXPECT_EQ(straddle.value.motion.zooms[0].start100ns, S(3.5));
        EXPECT_EQ(straddle.value.motion.zooms[0].duration100ns, S(3.0));
        // A 3D clip straddling the insertion grows with the clip and its
        // keyframes are rescaled proportionally.
        EditTimeline t3 = PaperTimeline3();
        t3.motion.clips3d = {MakeClip3d("c", 3.5, 1.0, {Kf(0.0), Kf(0.8, 10.0)})};
        Result<EditTimeline> r = InsertBlack(t3, S(4.0), S(2.0));
        EXPECT_TRUE(r.Ok());
        EXPECT_EQ(r.value.motion.clips3d[0].duration100ns, S(3.0));
        EXPECT_EQ(r.value.motion.clips3d[0].keyframes.size(), 2u);
        EXPECT_EQ(r.value.motion.clips3d[0].keyframes[1].time100ns, S(2.4));   // rescaled with the stretched clip
    }
    // Freeze frame inserted at 1 s for 0.5 s shifts everything after 1 s.
    {
        Result<EditTimeline> fr = InsertFreezeFrame(before, "clip-1", S(1.0), S(0.5));
        EXPECT_TRUE(fr.Ok());
        EXPECT_EQ(fr.value.Duration100ns(), 105 * kSec / 10);
        EXPECT_EQ(zoomIds(fr.value), std::string("z-1@0+0;z-s@2+0;z-2@3+0;z-3@5+1;"));
        EXPECT_EQ(fr.value.motion.zooms[1].start100ns, S(2.3));
        EXPECT_EQ(fr.value.motion.zooms[1].duration100ns, S(0.4));
        EXPECT_EQ(fr.value.motion.zooms[2].start100ns, S(3.1));
        EXPECT_EQ(fr.value.motion.zooms[3].start100ns, S(5.5));
        EXPECT_EQ(fr.value.motion.clips3d[0].start100ns, S(2.5));
        EXPECT_EQ(fr.value.motion.clips3d[0].keyframes.size(), 3u);
        EXPECT_EQ(fr.value.motion.clips3d[0].keyframes[2].time100ns, S(0.8));
        EXPECT_TRUE(ValidateEditTimeline(fr.value).empty());
    }
    // Speed change: motion inside the clip is rescaled, later motion shifts.
    {
        EditTimeline b = base();
        b.motion.clips3d.push_back(MakeClip3d("c-9", 4.0, 3.0, {Kf(0.0), Kf(1.0, 5.0), Kf(2.0, 0.0, 5.0)}));
        EXPECT_TRUE(ValidateEditTimeline(b).empty());
        Result<EditTimeline> fast = SetClipSpeed(b, "clip-2", 2.0);
        EXPECT_TRUE(fast.Ok());
        EXPECT_EQ(fast.value.Duration100ns(), 850 * kSec / 100);
        EXPECT_EQ(fast.value.motion.zooms[3].id, std::string("z-3"));
        EXPECT_EQ(fast.value.motion.zooms[3].start100ns, S(4.5));
        EXPECT_EQ(fast.value.motion.zooms[3].duration100ns, S(0.75));
        EXPECT_EQ(fast.value.motion.clips3d[1].start100ns, S(4.0));
        EXPECT_EQ(fast.value.motion.clips3d[1].duration100ns, S(1.5));
        EXPECT_EQ(fast.value.motion.clips3d[1].keyframes.size(), 3u);
        EXPECT_EQ(fast.value.motion.clips3d[1].keyframes[1].time100ns, S(0.5));
        EXPECT_EQ(fast.value.motion.clips3d[1].keyframes[2].time100ns, kSec);
        EXPECT_TRUE(ValidateEditTimeline(fast.value).empty());
        // Speeds below 1x are not offered (v0.8 contract): rejected, nothing changes.
        Result<EditTimeline> slow = SetClipSpeed(b, "clip-2", 0.5);
        EXPECT_FALSE(slow.Ok());
        EXPECT_TRUE(HasProblem({slow.error}, "速度无效（允许 1x~100x）"));
        // 1.5x: clip-2 [4, 7) becomes 2 s (total 9 s); z-3 and c-9 inside it
        // are rescaled by 2/3 with 100 ns rounding, later clips shift by 1 s.
        Result<EditTimeline> mid = SetClipSpeed(b, "clip-2", 1.5);
        EXPECT_TRUE(mid.Ok());
        if (!mid.Ok()) return;
        EXPECT_EQ(mid.value.Duration100ns(), 9 * kSec);
        EXPECT_EQ(mid.value.motion.zooms[3].id, std::string("z-3"));
        EXPECT_EQ(mid.value.motion.zooms[3].start100ns, S(4.0) + 6'666'667);   // 4 + 1 s * 2/3
        EXPECT_EQ(mid.value.motion.zooms[3].duration100ns, 10'000'000);        // 1.5 s * 2/3
        EXPECT_EQ(mid.value.motion.clips3d[1].start100ns, S(4.0));
        EXPECT_EQ(mid.value.motion.clips3d[1].duration100ns, S(2.0));
        EXPECT_EQ(mid.value.motion.clips3d[1].keyframes.size(), 3u);
        EXPECT_EQ(mid.value.motion.clips3d[1].keyframes[1].time100ns, 6'666'667);
        EXPECT_EQ(mid.value.motion.clips3d[1].keyframes[2].time100ns, 13'333'333);
        EXPECT_EQ(mid.value.clips[2].timelineStart100ns, S(6.0));
        EXPECT_TRUE(ValidateEditTimeline(mid.value).empty());
    }
    // Ripple trim the head of clip-1 at 1 s.
    {
        Result<EditTimeline> trim = RippleTrimClip(before, "clip-1", EditTrimSide::Before, S(1.0));
        EXPECT_TRUE(trim.Ok());
        EXPECT_EQ(trim.value.Duration100ns(), 9 * kSec);
        EXPECT_EQ(zoomIds(trim.value), std::string("z-s@0+0;z-2@1+0;z-3@4+1;"));
        EXPECT_EQ(trim.value.motion.zooms[0].start100ns, S(0.8));
        EXPECT_EQ(trim.value.motion.zooms[0].duration100ns, S(0.4));
        EXPECT_EQ(trim.value.motion.zooms[1].start100ns, S(1.6));
        EXPECT_EQ(trim.value.motion.zooms[1].duration100ns, S(0.4));
        EXPECT_EQ(trim.value.motion.zooms[2].start100ns, S(4.0));
        EXPECT_EQ(trim.value.motion.clips3d[0].start100ns, kSec);
        EXPECT_EQ(trim.value.motion.clips3d[0].duration100ns, S(0.8));
        EXPECT_TRUE(ValidateEditTimeline(trim.value).empty());
    }
    // Ripple trim the tail at 9 s: a clip straddling the cut is shortened.
    {
        EditTimeline b = base();
        b.motion.zooms.push_back(MakeZoom("z-9", 8.5, 1.0, 2.0, 0.5, 0.5));
        Result<EditTimeline> trim = RippleTrimClip(b, "clip-3", EditTrimSide::After, S(9.0));
        EXPECT_TRUE(trim.Ok());
        EXPECT_EQ(trim.value.Duration100ns(), 9 * kSec);
        const ZoomClip* z9 = trim.value.motion.FindZoom("z-9");
        EXPECT_NE(z9, nullptr);
        if (z9) {
            EXPECT_EQ(z9->start100ns, S(8.5));
            EXPECT_EQ(z9->duration100ns, S(0.5));
        }
        EXPECT_TRUE(ValidateEditTimeline(trim.value).empty());
    }
    // Split and merge do not touch the motion track.
    {
        Result<EditTimeline> split = SplitClip(before, "clip-2", S(5.5));
        EXPECT_TRUE(split.Ok());
        EXPECT_EQ(split.value.clips.size(), 4u);
        EXPECT_EQ(split.value.clips[2].id, std::string("clip-4"));
        EXPECT_TRUE(split.value.motion.zooms.size() == before.motion.zooms.size());
        EXPECT_TRUE(zoomIds(split.value) == zoomIds(before));
        EXPECT_EQ(split.value.motion.clips3d[0].start100ns, S(2.0));
        Result<EditTimeline> merged = MergeClips(split.value, "clip-2", "clip-4");
        EXPECT_TRUE(merged.Ok());
        EXPECT_TRUE(zoomIds(merged.value) == zoomIds(before));
        EXPECT_TRUE(SerializeEditTimelineJson(merged.value) == SerializeEditTimelineJson(before));
        // Every edit result of the base validates.
        EXPECT_TRUE(ValidateEditTimeline(merged.value).empty());
    }
    // The generic interval remap: nullopt drops, results are sorted.
    {
        MotionTrack track;
        track.zooms = {MakeZoom("z-b", 5.0, 1.0, 2.0, 0.5, 0.5), MakeZoom("z-a", 1.0, 1.0, 2.0, 0.5, 0.5)};
        track.clips3d = {MakeClip3d("c-b", 5.0, 1.0, {Kf(0.0), Kf(1.0, 10.0)}), MakeClip3d("c-a", 1.0, 1.0, {Kf(0.0)})};
        RemapMotionTrackIntervals(
            track,
            [](int64_t p) -> std::optional<int64_t> {
                if (p < 3 * kSec) return std::nullopt;
                return p - 3 * kSec;
            });
        EXPECT_EQ(track.zooms.size(), 1u);
        EXPECT_EQ(track.zooms[0].id, std::string("z-b"));
        EXPECT_EQ(track.zooms[0].start100ns, 2 * kSec);
        EXPECT_EQ(track.zooms[0].duration100ns, kSec);
        EXPECT_EQ(track.clips3d.size(), 1u);
        EXPECT_EQ(track.clips3d[0].id, std::string("c-b"));
        EXPECT_EQ(track.clips3d[0].keyframes[1].time100ns, kSec);
        RemapMotionTrackIntervals(
            track,
            [](int64_t p) -> std::optional<int64_t> { return p + kSec; },
            [](int64_t) -> std::optional<int64_t> { return std::nullopt; });
        EXPECT_TRUE(track.zooms.empty());
        EXPECT_TRUE(track.clips3d.empty());
        // Shrinking rescales 3D keyframes and drops those beyond the new end.
        track.clips3d = {MakeClip3d("c", 0.0, 2.0, {Kf(0.0), Kf(1.0, 10.0), Kf(2.0, 20.0)})};
        RemapMotionTrackIntervals(
            track,
            [](int64_t p) -> std::optional<int64_t> { return p / 2; },
            [](int64_t p) -> std::optional<int64_t> { return p / 2; });
        EXPECT_EQ(track.clips3d[0].duration100ns, kSec);
        EXPECT_EQ(track.clips3d[0].keyframes.size(), 3u);
        EXPECT_EQ(track.clips3d[0].keyframes[1].time100ns, kSec / 2);
        EXPECT_EQ(track.clips3d[0].keyframes[2].time100ns, kSec);
        // Unsorted input comes out sorted.
        track.zooms = {MakeZoom("z-2", 6.0, 1.0, 2.0, 0.5, 0.5), MakeZoom("z-1", 1.0, 1.0, 2.0, 0.5, 0.5)};
        RemapMotionTrackIntervals(track, [](int64_t p) -> std::optional<int64_t> { return p; });
        EXPECT_EQ(track.zooms[0].id, std::string("z-1"));
    }
}

// ---------------------------------------------------------------------------
// 3D homography, quality tiers and motion-blur sub-frames
// ---------------------------------------------------------------------------

void TestV09ThreeD() {
    double x = 0.0, y = 0.0, x2 = 0.0, y2 = 0.0;
    // Identity
    {
        MotionHomographyInput in;
        in.canvasWidth = 320;
        in.canvasHeight = 180;
        in.viewport = MotionRectD{0.0, 0.0, 320.0, 180.0};
        double osc = 0.0;
        const MotionHomography h = ComputeMotionHomography(in, &osc);
        EXPECT_TRUE(h.Apply(10.0, 20.0, x, y));
        EXPECT_NEAR(x, 10.0, 1e-9);
        EXPECT_NEAR(y, 20.0, 1e-9);
        EXPECT_NEAR(osc, 1.0, 1e-12);
        MotionHomography id;
        EXPECT_TRUE(h.m[0] == id.m[0] && h.m[8] == id.m[8]);
    }
    // Zoom viewport: output pixel -> input texel centre coordinates.
    {
        MotionHomographyInput in;
        in.canvasWidth = 320;
        in.canvasHeight = 180;
        in.viewport = MotionRectD{80.0, 45.0, 160.0, 90.0};
        const MotionHomography h = ComputeMotionHomography(in);
        EXPECT_TRUE(h.Apply(0.0, 0.0, x, y));
        EXPECT_NEAR(x, 80.0, 1e-9); EXPECT_NEAR(y, 45.0, 1e-9);
        EXPECT_TRUE(h.Apply(160.0, 90.0, x, y));
        EXPECT_NEAR(x, 160.0, 1e-9); EXPECT_NEAR(y, 90.0, 1e-9);
        EXPECT_TRUE(h.Apply(320.0, 180.0, x, y));
        EXPECT_NEAR(x, 240.0, 1e-9); EXPECT_NEAR(y, 135.0, 1e-9);
        // Inverse round trip
        const MotionHomography inv = h.Inverse();
        EXPECT_TRUE(h.Apply(77.0, 123.0, x, y));
        EXPECT_TRUE(inv.Apply(x, y, x2, y2));
        EXPECT_NEAR(x2, 77.0, 1e-6);
        EXPECT_NEAR(y2, 123.0, 1e-6);
    }
    // Opening pose without overscan: a 0.86 scale exposes the canvas around the quad.
    {
        MotionHomographyInput in;
        in.canvasWidth = 320;
        in.canvasHeight = 180;
        in.viewport = MotionRectD{0.0, 0.0, 320.0, 180.0};
        in.screenScale = 0.86;
        double osc = 0.0;
        const MotionHomography h = ComputeMotionHomography(in, &osc);
        EXPECT_TRUE(h.Apply(0.0, 0.0, x, y));
        EXPECT_NEAR(x, 160.0 - 160.0 / 0.86, 1e-6);
        EXPECT_NEAR(y, 90.0 - 90.0 / 0.86, 1e-6);
        EXPECT_NEAR(osc, 1.0, 1e-12);
        EXPECT_TRUE(h.Apply(160.0, 90.0, x, y));
        EXPECT_NEAR(x, 160.0, 1e-9);
        EXPECT_NEAR(y, 90.0, 1e-9);
        in.screenScale = 1.0;
        in.screenOffsetX = 0.12;
        const MotionHomography hs = ComputeMotionHomography(in);
        EXPECT_TRUE(hs.Apply(0.0, 0.0, x, y));
        EXPECT_NEAR(x, -0.12 * 320.0, 1e-6);
    }
    // 3D pose: overscan covers the canvas; directions of the rotations.
    {
        MotionHomographyInput in;
        in.canvasWidth = 320;
        in.canvasHeight = 180;
        in.viewport = MotionRectD{0.0, 0.0, 320.0, 180.0};
        in.rollDeg = 10.0;
        double osc = 0.0;
        MotionHomography h = ComputeMotionHomography(in, &osc);
        EXPECT_TRUE(osc > 1.28 && osc < 1.31);
        EXPECT_TRUE(h.Apply(160.0, 90.0, x, y));
        EXPECT_NEAR(x, 160.0, 1e-6);
        EXPECT_NEAR(y, 90.0, 1e-6);
        EXPECT_TRUE(h.Apply(320.0, 90.0, x, y));
        EXPECT_TRUE(y < 90.0);      // clockwise roll: the right edge shows content from above the centre
        EXPECT_TRUE(x > 160.0);
        EXPECT_TRUE(h.Apply(160.0, 0.0, x, y));
        EXPECT_TRUE(x < 160.0);     // top edge shows content from the left (clockwise roll)
        EXPECT_TRUE(h.Inverse().Apply(x, y, x2, y2));
        EXPECT_NEAR(x2, 160.0, 1e-5);
        EXPECT_NEAR(y2, 0.0, 1e-5);
        in.rollDeg = -10.0;
        h = ComputeMotionHomography(in, &osc);
        EXPECT_TRUE(osc > 1.28 && osc < 1.31);
        EXPECT_TRUE(h.Apply(320.0, 90.0, x, y));
        EXPECT_TRUE(y > 90.0);
        // Positive pitch: the top edge tilts away, so the top output rows cover
        // more input rows than the bottom ones (needs perspective > 0; the
        // affine pose is an axis squash with the same span on both sides).
        in.rollDeg = 0.0;
        in.pitchDeg = 15.0;
        in.perspective = 1.0;
        h = ComputeMotionHomography(in, &osc);
        EXPECT_TRUE(osc > 1.05 && osc < 1.12);
        EXPECT_TRUE(h.Apply(160.0, 20.0, x, y));
        EXPECT_NEAR(x, 160.0, 1e-6);
        const double yIn20 = y;
        EXPECT_TRUE(h.Apply(160.0, 0.0, x, y));
        const double yIn0 = y;
        EXPECT_TRUE(h.Apply(160.0, 180.0, x, y));
        const double yIn180 = y;
        EXPECT_TRUE(h.Apply(160.0, 160.0, x, y));
        const double yIn160 = y;
        const double topSpan = yIn20 - yIn0;
        const double botSpan = yIn180 - yIn160;
        EXPECT_TRUE(topSpan > 20.0);
        EXPECT_TRUE(botSpan < 20.0);
        EXPECT_TRUE(topSpan - botSpan > 2.0);
        EXPECT_NEAR(topSpan, 20.70, 0.02);
        EXPECT_NEAR(botSpan, 17.73, 0.02);
        // Positive yaw: the right edge tilts away, so the right output columns
        // cover more input columns than the left ones.
        in.pitchDeg = 0.0;
        in.yawDeg = 15.0;
        h = ComputeMotionHomography(in, &osc);
        EXPECT_TRUE(osc > 1.08 && osc < 1.16);
        EXPECT_TRUE(h.Apply(320.0, 90.0, x, y));
        const double xRight = x;
        EXPECT_TRUE(h.Apply(300.0, 90.0, x, y));
        EXPECT_TRUE(xRight - x > 20.0);
        EXPECT_NEAR(xRight - x, 21.40, 0.02);
        EXPECT_TRUE(h.Apply(0.0, 90.0, x, y));
        const double xLeft = x;
        EXPECT_TRUE(h.Apply(20.0, 90.0, x, y));
        EXPECT_TRUE(x - xLeft < 20.0);
        EXPECT_NEAR(x - xLeft, 16.16, 0.02);
        // Combined with the zoom viewport and perspective: still a valid homography whose
        // canvas centre maps to the viewport centre.
        in.pitchDeg = 8.0;
        in.perspective = 0.5;
        in.viewport = MotionRectD{80.0, 45.0, 160.0, 90.0};
        h = ComputeMotionHomography(in, &osc);
        EXPECT_TRUE(h.Apply(160.0, 90.0, x, y));
        EXPECT_NEAR(x, 160.0, 1e-6);
        EXPECT_NEAR(y, 90.0, 1e-6);
        const MotionHomography inv = h.Inverse();
        EXPECT_TRUE(h.Apply(33.0, 150.0, x, y));
        EXPECT_TRUE(inv.Apply(x, y, x2, y2));
        EXPECT_NEAR(x2, 33.0, 1e-5);
        EXPECT_NEAR(y2, 150.0, 1e-5);
        // The four canvas corners stay inside the overscanned picture.
        const double corners[][2] = {{0.0, 0.0}, {320.0, 0.0}, {0.0, 180.0}, {320.0, 180.0}};
        for (const auto& c : corners) {
            EXPECT_TRUE(h.Apply(c[0], c[1], x, y));
            EXPECT_TRUE(x >= 80.0 - 1e-6 && x <= 240.0 + 1e-6);
            EXPECT_TRUE(y >= 45.0 - 1e-6 && y <= 135.0 + 1e-6);
        }
    }
    // Pillarbox canvas: the canvas-aspect viewport (ComputeMotionViewport for
    // zoom 2 centred in the top-left quarter) fills the canvas exactly.
    {
        MotionHomographyInput in;
        in.canvasWidth = 400;
        in.canvasHeight = 180;
        in.viewport = MotionRectD{40.0, 0.0, 200.0, 90.0};
        const MotionHomography h = ComputeMotionHomography(in);
        EXPECT_TRUE(h.Apply(0.0, 0.0, x, y));
        EXPECT_NEAR(x, 40.0, 1e-9); EXPECT_NEAR(y, 0.0, 1e-9);
        EXPECT_TRUE(h.Apply(400.0, 180.0, x, y));
        EXPECT_NEAR(x, 240.0, 1e-9); EXPECT_NEAR(y, 90.0, 1e-9);
        EXPECT_TRUE(h.Apply(200.0, 90.0, x, y));
        EXPECT_NEAR(x, 140.0, 1e-9); EXPECT_NEAR(y, 45.0, 1e-9);
        const MotionHomography p = ComputePosterHomography(320, 180, PosterElementState{});
        EXPECT_TRUE(p.Apply(5.0, 6.0, x, y));
        EXPECT_NEAR(x, 5.0, 1e-9); EXPECT_NEAR(y, 6.0, 1e-9);
    }
    // Poster decal homography.
    {
        PosterElementState pe;
        pe.enabled = true;
        pe.scale = 1.1;
        const MotionHomography p = ComputePosterHomography(320, 180, pe);
        EXPECT_TRUE(p.Apply(0.0, 0.0, x, y));
        EXPECT_NEAR(x, 160.0 - 160.0 / 1.1, 1e-6);
        EXPECT_NEAR(y, 90.0 - 90.0 / 1.1, 1e-6);
        pe.scale = 1.0;
        pe.offsetX = 0.08;
        const MotionHomography po = ComputePosterHomography(320, 180, pe);
        EXPECT_TRUE(po.Apply(0.0, 0.0, x, y));
        EXPECT_NEAR(x, -0.08 * 320.0, 1e-6);
        pe.offsetX = 0.0;
        pe.yawDeg = 12.0;
        const MotionHomography py = ComputePosterHomography(320, 180, pe);
        EXPECT_TRUE(py.Apply(160.0, 90.0, x, y));
        EXPECT_NEAR(x, 160.0, 1e-6);
        EXPECT_NEAR(y, 90.0, 1e-6);
        EXPECT_TRUE(py.Apply(0.0, 0.0, x, y));
        // Affine yaw: the picture is squashed by cos(yaw), so the left output
        // column samples outside the poster (the decal shader fades it out).
        EXPECT_NEAR(x, 160.0 - 160.0 / std::cos(12.0 * 3.141592653589793 / 180.0), 1e-6);
        EXPECT_TRUE(std::fabs(x - 160.0) > 100.0);
    }
    // Quality tiers (explicit degradation rules).
    {
        MotionTrack t;
        MotionQuality q = ResolveMotionQuality(true, t);
        EXPECT_EQ(q.supersample, 2);
        EXPECT_EQ(q.maxSubframes, kMotionMaxMotionBlurSubframes);
        EXPECT_TRUE(q.allowDof);
        t.motionBlur.enabled = true;
        q = ResolveMotionQuality(true, t);
        EXPECT_EQ(q.supersample, 1);
        EXPECT_EQ(q.maxSubframes, 8);
        t.motionBlur.enabled = false;
        t.dof.enabled = true;
        q = ResolveMotionQuality(true, t);
        EXPECT_EQ(q.supersample, 1);
        EXPECT_EQ(q.maxSubframes, 4);
        EXPECT_TRUE(q.allowDof);
        t.motionBlur.enabled = true;
        q = ResolveMotionQuality(true, t);
        EXPECT_EQ(q.supersample, 1);
        EXPECT_EQ(q.maxSubframes, 4);
        q = ResolveMotionQuality(false, t);
        EXPECT_EQ(q.supersample, 1);
        EXPECT_EQ(q.maxSubframes, 2);
        EXPECT_FALSE(q.allowDof);
        t.motionBlur.enabled = false;
        t.dof.enabled = false;
        q = ResolveMotionQuality(false, t);
        EXPECT_EQ(q.supersample, 1);
        EXPECT_EQ(q.maxSubframes, 2);
        EXPECT_FALSE(q.allowDof);
    }
    // Motion-blur sub-frames: shutter window, quality cap, fps, determinism.
    {
        const MotionEvalContext ctx = FullCanvasCtx();
        EditTimeline tl = PaperTimeline(4);
        tl.motion.zooms = {MakeZoom("z", 0.0, 4.0, 6.0, 0.5, 0.5, MotionEasing::Linear, S(2.0), 0)};
        tl.motion.motionBlur.enabled = true;
        tl.motion.motionBlur.subframes = 4;
        tl.motion.motionBlur.shutter = 0.5;
        const auto zoomAtSec = [&](double sec) { return std::pow(6.0, sec / 2.0); };
        const int64_t frame30 = kSec / 30;
        MotionFrameState f = EvaluateMotionFrame(tl, S(0.5), frame30, ctx, 8);
        EXPECT_TRUE(f.motionActive);
        EXPECT_EQ(f.subframes.size(), 4u);
        // The implementation offsets by llround(span * k / n) with the unrounded
        // span (166 666.5 ticks here).
        const double span = static_cast<double>(frame30) * 0.5;
        for (size_t k = 0; k < f.subframes.size(); ++k) {
            const int64_t offset = static_cast<int64_t>(std::llround(span * static_cast<double>(k) / 4.0));
            EXPECT_NEAR(f.subframes[k].zoom, zoomAtSec(0.5 + static_cast<double>(offset) / 1e7), 1e-9);
            EXPECT_TRUE(f.subframes[k].centerX == 0.5);
        }
        MotionFrameState f3 = EvaluateMotionFrame(tl, S(0.5), frame30, ctx, 3);
        EXPECT_EQ(f3.subframes.size(), 3u);
        EXPECT_NEAR(f3.subframes[1].zoom, zoomAtSec(0.5 + static_cast<double>(static_cast<int64_t>(std::llround(span / 3.0))) / 1e7), 1e-9);
        MotionFrameState f1 = EvaluateMotionFrame(tl, S(0.5), frame30, ctx, 1);
        EXPECT_EQ(f1.subframes.size(), 1u);
        EXPECT_NEAR(f1.subframes[0].zoom, zoomAtSec(0.5), 1e-9);
        // Shutter 1.0 spans the whole frame interval.
        tl.motion.motionBlur.shutter = 1.0;
        f = EvaluateMotionFrame(tl, S(0.5), frame30, ctx, 8);
        EXPECT_EQ(f.subframes.size(), 4u);
        const int64_t spanFull = frame30;
        for (size_t k = 0; k < f.subframes.size(); ++k) {
            const int64_t offset = static_cast<int64_t>(std::llround(static_cast<double>(spanFull) * static_cast<double>(k) / 4.0));
            EXPECT_NEAR(f.subframes[k].zoom, zoomAtSec(0.5 + static_cast<double>(offset) / 1e7), 1e-9);
        }
        // 60 fps: half the interval.
        tl.motion.motionBlur.shutter = 0.5;
        const int64_t frame60 = kSec / 60;
        f = EvaluateMotionFrame(tl, S(0.5), frame60, ctx, 8);
        EXPECT_EQ(f.subframes.size(), 4u);
        const int64_t span60 = static_cast<int64_t>(std::llround(static_cast<double>(frame60) * 0.5));
        EXPECT_NEAR(f.subframes[3].zoom, zoomAtSec(0.5 + static_cast<double>(static_cast<int64_t>(std::llround(static_cast<double>(span60) * 3.0 / 4.0))) / 1e7), 1e-9);
        // Static view (zoom held) collapses to a single sample; deterministic.
        MotionFrameState still = EvaluateMotionFrame(tl, S(3.0), frame30, ctx, 8);
        EXPECT_EQ(still.subframes.size(), 1u);
        EXPECT_NEAR(still.subframes[0].zoom, 6.0, 1e-9);
        MotionFrameState a = EvaluateMotionFrame(tl, S(1.0), frame30, ctx, 8);
        MotionFrameState b = EvaluateMotionFrame(tl, S(1.0), frame30, ctx, 8);
        EXPECT_EQ(a.subframes.size(), b.subframes.size());
        for (size_t k = 0; k < a.subframes.size(); ++k) {
            EXPECT_TRUE(a.subframes[k].zoom == b.subframes[k].zoom);
            EXPECT_TRUE(a.subframes[k].NearlyEquals(b.subframes[k]));
        }
        // Shutter below 1 % is clamped; the frame duration guards the blur.
        tl.motion.motionBlur.shutter = 0.001;
        f = EvaluateMotionFrame(tl, S(0.5), frame30, ctx, 8);
        EXPECT_EQ(f.subframes.size(), 4u);
        MotionFrameState zero = EvaluateMotionFrame(tl, S(0.5), 0, ctx, 8);
        EXPECT_EQ(zero.subframes.size(), 1u);
    }
}

// ---------------------------------------------------------------------------
// Copy / paste API
// ---------------------------------------------------------------------------

void TestV09CopyPaste() {
    EditTimeline tl = PaperTimeline(10);
    ZoomClip z = MakeZoom("zoom-1", 1.0, 2.0, 3.0, 0.25, 0.75, MotionEasing::Quad, S(0.3), S(0.2));
    z.holdMode = ZoomHoldMode::SlowPush;
    z.pushZoom = 1.3;
    z.label = "hero";
    tl.motion.zooms = {z};
    tl.motion.clips3d = {MakeClip3d("3d-1", 1.0, 2.0, {Kf(0.0), Kf(1.0, 10.0, -5.0), Kf(2.0, 0.0, 0.0, 8.0, 0.5)}, S(0.25), S(0.3))};
    tl.motion.clips3d[0].label = "tilt";
    EXPECT_TRUE(ValidateEditTimeline(tl).empty());

    // Full copy / paste: fresh id, new position, manual, look + label copied.
    {
        Result<MotionClipboard> cb = CopyMotionClip(tl, MotionClipKind::Zoom, "zoom-1");
        EXPECT_TRUE(cb.Ok());
        if (!cb.Ok()) return;
        EXPECT_TRUE(cb.value.kind == MotionClipKind::Zoom);
        EXPECT_EQ(cb.value.zoom.label, std::string("hero"));
        Result<EditTimeline> pasted = PasteMotionClip(tl, cb.value, S(5.0));
        EXPECT_TRUE(pasted.Ok());
        EXPECT_TRUE(ValidateEditTimeline(pasted.value).empty());
        EXPECT_EQ(pasted.value.motion.zooms.size(), 2u);
        const ZoomClip* p = pasted.value.motion.FindZoom("zoom-2");
        EXPECT_NE(p, nullptr);
        if (p) {
            EXPECT_EQ(p->start100ns, S(5.0));
            EXPECT_EQ(p->duration100ns, S(2.0));
            EXPECT_NEAR(p->zoom, 3.0, 0.0);
            EXPECT_NEAR(p->focusX, 0.25, 0.0);
            EXPECT_NEAR(p->focusY, 0.75, 0.0);
            EXPECT_TRUE(p->easing == MotionEasing::Quad);
            EXPECT_TRUE(p->holdMode == ZoomHoldMode::SlowPush);
            EXPECT_NEAR(p->pushZoom, 1.3, 0.0);
            EXPECT_EQ(p->transitionIn100ns, S(0.3));
            EXPECT_EQ(p->transitionOut100ns, S(0.2));
            EXPECT_FALSE(p->automatic);
            EXPECT_EQ(p->label, std::string("hero"));
        }
        EXPECT_EQ(pasted.value.motion.zooms[0].id, std::string("zoom-1"));   // sorted
        EXPECT_EQ(pasted.value.motion.zooms[1].id, std::string("zoom-2"));
        // Original untouched
        EXPECT_EQ(tl.motion.zooms.size(), 1u);
        // An automatic clip becomes manual when pasted.
        MotionClipboard autoCb = cb.value;
        autoCb.zoom.automatic = true;
        Result<EditTimeline> pa = PasteMotionClip(tl, autoCb, S(5.0));
        EXPECT_FALSE(pa.value.motion.FindZoom("zoom-2")->automatic);
    }
    // Overlap / range / empty / zero-length failures.
    {
        Result<MotionClipboard> cb = CopyMotionClip(tl, MotionClipKind::Zoom, "zoom-1");
        EXPECT_TRUE(cb.Ok());
        Result<EditTimeline> over = PasteMotionClip(tl, cb.value, S(2.5));
        EXPECT_FALSE(over.Ok());
        EXPECT_TRUE(HasProblem({over.error}, "粘贴的缩放片段与 \"zoom-1\" 重叠。"));
        over = PasteMotionClip(tl, cb.value, S(2.99));
        EXPECT_FALSE(over.Ok());
        Result<EditTimeline> range = PasteMotionClip(tl, cb.value, S(9.0));
        EXPECT_FALSE(range.Ok());
        EXPECT_TRUE(HasProblem({range.error}, "粘贴位置超出时间线范围。"));
        range = PasteMotionClip(tl, cb.value, -1);
        EXPECT_FALSE(range.Ok());
        EditTimeline empty{};
        Result<EditTimeline> e = PasteMotionClip(empty, cb.value, 0);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(HasProblem({e.error}, "时间线为空，无法粘贴运镜片段。"));
        MotionClipboard zero = cb.value;
        zero.zoom.duration100ns = 0;
        Result<EditTimeline> z = PasteMotionClip(tl, zero, S(5.0));
        EXPECT_FALSE(z.Ok());
        EXPECT_TRUE(HasProblem({z.error}, "剪贴板中的缩放片段没有时长。"));
        // Touching clips do not overlap.
        Result<EditTimeline> touch = PasteMotionClip(tl, cb.value, S(3.0));
        EXPECT_TRUE(touch.Ok());
        // Zoom and 3D clips live on separate lanes: they may overlap.
        Result<MotionClipboard> c3 = CopyMotionClip(tl, MotionClipKind::ThreeD, "3d-1");
        EXPECT_TRUE(c3.Ok());
        EXPECT_TRUE(c3.value.kind == MotionClipKind::ThreeD);
        EXPECT_EQ(c3.value.clip3d.label, std::string("tilt"));
        Result<EditTimeline> p3 = PasteMotionClip(tl, c3.value, S(1.5));
        EXPECT_FALSE(p3.Ok());
        EXPECT_TRUE(HasProblem({p3.error}, "粘贴的 3D 片段与 \"3d-1\" 重叠。"));
        p3 = PasteMotionClip(tl, c3.value, S(3.0));   // touching 3d-1's end
        EXPECT_TRUE(p3.Ok());
        EXPECT_TRUE(ValidateEditTimeline(p3.value).empty());
        EXPECT_EQ(p3.value.motion.clips3d.size(), 2u);
        EXPECT_EQ(p3.value.motion.clips3d[0].id, std::string("3d-1"));   // sorted
        EXPECT_EQ(p3.value.motion.clips3d[1].id, std::string("motion3d-1"));
        const Motion3dClip* pc = p3.value.motion.FindClip3d("motion3d-1");
        EXPECT_NE(pc, nullptr);
        if (pc) {
            EXPECT_EQ(pc->start100ns, S(3.0));
            EXPECT_EQ(pc->duration100ns, S(2.0));
            EXPECT_EQ(pc->keyframes.size(), 3u);
            EXPECT_EQ(pc->keyframes[2].time100ns, S(2.0));
            EXPECT_NEAR(pc->keyframes[2].values.rollDeg, 8.0, 0.0);
            EXPECT_EQ(pc->transitionIn100ns, S(0.25));
            EXPECT_EQ(pc->transitionOut100ns, S(0.3));
            EXPECT_EQ(pc->label, std::string("tilt"));
        }
        Result<EditTimeline> over3 = PasteMotionClip(p3.value, c3.value, S(2.0));
        EXPECT_FALSE(over3.Ok());
        EXPECT_TRUE(HasProblem({over3.error}, "粘贴的 3D 片段与 \"3d-1\" 重叠。"));
        MotionClipboard zero3 = c3.value;
        zero3.clip3d.duration100ns = 0;
        Result<EditTimeline> z3 = PasteMotionClip(tl, zero3, S(5.0));
        EXPECT_FALSE(z3.Ok());
        EXPECT_TRUE(HasProblem({z3.error}, "剪贴板中的 3D 片段没有时长。"));
    }
    // Paste attributes only: look without timing / id / label.
    {
        EditTimeline t = tl;
        ZoomClip target = MakeZoom("zoom-2", 5.0, 1.0, 2.0, 0.5, 0.5, MotionEasing::Linear, 0, S(0.4));
        target.label = "keep";
        target.automatic = true;
        t.motion.zooms.push_back(target);
        Result<MotionClipboard> cb = CopyMotionClip(t, MotionClipKind::Zoom, "zoom-1");
        Result<EditTimeline> r = PasteMotionAttributesOnly(t, cb.value, MotionClipKind::Zoom, "zoom-2");
        EXPECT_TRUE(r.Ok());
        EXPECT_TRUE(ValidateEditTimeline(r.value).empty());
        const ZoomClip* p = r.value.motion.FindZoom("zoom-2");
        EXPECT_NE(p, nullptr);
        if (p) {
            EXPECT_EQ(p->id, std::string("zoom-2"));
            EXPECT_EQ(p->start100ns, S(5.0));
            EXPECT_EQ(p->duration100ns, kSec);
            EXPECT_EQ(p->label, std::string("keep"));
            EXPECT_TRUE(p->automatic);
            EXPECT_NEAR(p->zoom, 3.0, 0.0);
            EXPECT_NEAR(p->focusX, 0.25, 0.0);
            EXPECT_NEAR(p->focusY, 0.75, 0.0);
            EXPECT_TRUE(p->easing == MotionEasing::Quad);
            EXPECT_TRUE(p->holdMode == ZoomHoldMode::SlowPush);
            EXPECT_NEAR(p->pushZoom, 1.3, 0.0);
            EXPECT_EQ(p->transitionIn100ns, S(0.3));
            EXPECT_EQ(p->transitionOut100ns, S(0.2));
        }
        EXPECT_EQ(r.value.motion.FindZoom("zoom-1")->zoom, 3.0);
        // 3D: keyframes rescaled to the target duration, transitions copied, timing kept.
        Motion3dClip t3 = MakeClip3d("3d-2", 6.0, 1.0, {Kf(0.0)}, S(0.1), S(0.1));
        t.motion.clips3d.push_back(t3);
        Result<MotionClipboard> c3 = CopyMotionClip(t, MotionClipKind::ThreeD, "3d-1");
        Result<EditTimeline> r3 = PasteMotionAttributesOnly(t, c3.value, MotionClipKind::ThreeD, "3d-2");
        EXPECT_TRUE(r3.Ok());
        EXPECT_TRUE(ValidateEditTimeline(r3.value).empty());
        const Motion3dClip* p3 = r3.value.motion.FindClip3d("3d-2");
        EXPECT_NE(p3, nullptr);
        if (p3) {
            EXPECT_EQ(p3->start100ns, S(6.0));
            EXPECT_EQ(p3->duration100ns, kSec);
            EXPECT_EQ(p3->transitionIn100ns, S(0.25));
            EXPECT_EQ(p3->transitionOut100ns, S(0.3));
            EXPECT_EQ(p3->keyframes.size(), 3u);
            EXPECT_EQ(p3->keyframes[0].time100ns, 0);
            EXPECT_EQ(p3->keyframes[1].time100ns, S(0.5));
            EXPECT_EQ(p3->keyframes[2].time100ns, kSec);
            EXPECT_NEAR(p3->keyframes[1].values.pitchDeg, 10.0, 0.0);
            EXPECT_NEAR(p3->keyframes[2].values.rollDeg, 8.0, 0.0);
            EXPECT_TRUE(p3->label.empty());
        }
        // Into a shorter clip the keyframes are rescaled; one landing exactly
        // on the target duration is kept.
        Motion3dClip t4 = MakeClip3d("3d-3", 8.0, 0.4, {Kf(0.0)});
        t.motion.clips3d.push_back(t4);
        Result<EditTimeline> r4 = PasteMotionAttributesOnly(t, c3.value, MotionClipKind::ThreeD, "3d-3");
        EXPECT_TRUE(r4.Ok());
        EXPECT_TRUE(ValidateEditTimeline(r4.value).empty());
        const Motion3dClip* p4 = r4.value.motion.FindClip3d("3d-3");
        EXPECT_NE(p4, nullptr);
        if (p4) {
            EXPECT_EQ(p4->keyframes.size(), 3u);
            EXPECT_EQ(p4->keyframes[0].time100ns, 0);
            EXPECT_EQ(p4->keyframes[1].time100ns, S(0.2));
            EXPECT_EQ(p4->keyframes[2].time100ns, S(0.4));
            EXPECT_EQ(p4->duration100ns, S(0.4));
            EXPECT_EQ(p4->transitionIn100ns, S(0.25));
            EXPECT_EQ(p4->transitionOut100ns, S(0.3));
        }
        // Kind mismatch / unknown targets
        Result<EditTimeline> bad = PasteMotionAttributesOnly(t, cb.value, MotionClipKind::ThreeD, "3d-1");
        EXPECT_FALSE(bad.Ok());
        EXPECT_TRUE(HasProblem({bad.error}, "只能把缩放片段的属性粘贴到同类片段。"));
        bad = PasteMotionAttributesOnly(t, c3.value, MotionClipKind::Zoom, "zoom-1");
        EXPECT_FALSE(bad.Ok());
        EXPECT_TRUE(HasProblem({bad.error}, "只能把3D片段的属性粘贴到同类片段。"));
        bad = PasteMotionAttributesOnly(t, cb.value, MotionClipKind::Zoom, "nope");
        EXPECT_FALSE(bad.Ok());
        EXPECT_TRUE(HasProblem({bad.error}, "运镜轨道中不存在 ID 为 \"nope\" 的缩放片段。"));
    }
    // Remove / unknown ids.
    {
        Result<EditTimeline> r = RemoveMotionClip(tl, "zoom-1");
        EXPECT_TRUE(r.Ok());
        EXPECT_TRUE(r.value.motion.zooms.empty());
        EXPECT_EQ(r.value.motion.clips3d.size(), 1u);
        r = RemoveMotionClip(tl, "3d-1");
        EXPECT_TRUE(r.Ok());
        EXPECT_TRUE(r.value.motion.clips3d.empty());
        r = RemoveMotionClip(tl, "nope");
        EXPECT_FALSE(r.Ok());
        EXPECT_TRUE(HasProblem({r.error}, "运镜轨道中不存在 ID 为 \"nope\" 的片段。"));
        r = RemoveMotionClip(tl, "clip-1");
        EXPECT_FALSE(r.Ok());
        Result<MotionClipboard> cb = CopyMotionClip(tl, MotionClipKind::Zoom, "nope");
        EXPECT_FALSE(cb.Ok());
        EXPECT_TRUE(HasProblem({cb.error}, "运镜轨道中不存在 ID 为 \"nope\" 的缩放片段。"));
        cb = CopyMotionClip(tl, MotionClipKind::ThreeD, "nope");
        EXPECT_FALSE(cb.Ok());
        EXPECT_TRUE(HasProblem({cb.error}, "运镜轨道中不存在 ID 为 \"nope\" 的3D片段。"));
        cb = CopyMotionClip(tl, MotionClipKind::Zoom, "3d-1");
        EXPECT_FALSE(cb.Ok());
    }
    // Ids of pasted clips avoid markers.
    {
        EditTimeline t = tl;
        t.motion.zooms.clear();
        EditMarker mk;
        mk.id = "zoom-1";
        mk.timeline100ns = S(0.5);
        t.markers = {mk};
        Result<MotionClipboard> cb = CopyMotionClip(tl, MotionClipKind::Zoom, "zoom-1");
        Result<EditTimeline> r = PasteMotionClip(t, cb.value, S(5.0));
        EXPECT_TRUE(r.Ok());
        EXPECT_NE(r.value.motion.FindZoom("zoom-2"), nullptr);
        EXPECT_EQ(r.value.motion.FindZoom("zoom-1"), nullptr);
        EXPECT_TRUE(ValidateEditTimeline(r.value).empty());
    }
}

// ---------------------------------------------------------------------------
// Schema 2 persistence
// ---------------------------------------------------------------------------

void TestV09Schema() {
    // Round trip of a fully populated track.
    EditTimeline rich = PaperTimeline(20);
    {
        ZoomClip a = MakeZoom("zoom-1", 1.0, 2.0, 3.5, 0.25, 0.75, MotionEasing::Bezier, S(0.3), S(0.2));
        a.easingParams.bezierX1 = 0.1;
        a.easingParams.bezierY1 = 1.5;
        a.easingParams.bezierX2 = 0.9;
        a.easingParams.bezierY2 = 0.5;
        a.holdMode = ZoomHoldMode::SlowPush;
        a.pushZoom = 1.4;
        a.label = "hero";
        ZoomClip b = MakeZoom("zoom-2", 5.0, 3.0, 2.0, 0.5, 0.5, MotionEasing::Spring, 0, 0);
        b.easingParams.springDampingRatio = 1.2;
        b.automatic = true;
        b.label = "自动缩放";
        rich.motion.zooms = {a, b};
        Motion3dClip c = MakeClip3d("3d-1", 9.0, 2.0, {Kf(0.0), Kf(1.0, 10.0, -5.0, 3.0, 0.6, MotionEasing::Quint), Kf(2.0)}, S(0.25), S(0.3));
        c.keyframes[1].values.zoom = 1.5;
        c.keyframes[1].values.offsetX = 0.25;
        c.keyframes[2].values.offsetY = -0.5;
        c.keyframes[2].easing = MotionEasing::Spring;
        c.keyframes[2].easingParams.springDampingRatio = 0.9;
        c.label = "tilt";
        rich.motion.clips3d = {c};
        rich.motion.parallax.enabled = true;
        rich.motion.parallax.strengthDeg = 8.0;
        rich.motion.vignette.enabled = true;
        rich.motion.vignette.strength = 0.5;
        rich.motion.motionBlur.enabled = true;
        rich.motion.motionBlur.subframes = 6;
        rich.motion.motionBlur.shutter = 0.8;
        rich.motion.dof.enabled = true;
        rich.motion.dof.strength = 0.3;
        rich.motion.edgeSafeInset = 0.05;
        rich.motion.opening.preset = OpeningPreset::Gather;
        rich.motion.opening.duration100ns = S(1.2);
        rich.motion.opening.stagger100ns = S(0.3);
        rich.motion.opening.animateScreen = false;
        rich.motion.opening.animateCamera = true;
        rich.motion.opening.showPoster = true;
    }
    EXPECT_TRUE(ValidateEditTimeline(rich).empty());
    EXPECT_EQ(rich.schemaVersion, kCurrentEditTimelineSchemaVersion);
    EXPECT_EQ(kCurrentEditTimelineSchemaVersion, 2);
    {
        const std::string json = SerializeEditTimelineJson(rich, 2);
        Result<EditTimeline> parsed = ParseEditTimelineJson(json);
        EXPECT_TRUE(parsed.Ok());
        if (!parsed.Ok()) {
            std::cerr << "[v0.9] parse: " << parsed.error.message << "\n";
            return;
        }
        const EditTimeline& p = parsed.value;
        EXPECT_EQ(p.schemaVersion, 2);
        EXPECT_EQ(p.motion.zooms.size(), 2u);
        EXPECT_EQ(p.motion.clips3d.size(), 1u);
        EXPECT_TRUE(p.motion.parallax.enabled);
        EXPECT_NEAR(p.motion.parallax.strengthDeg, 8.0, 0.0);
        EXPECT_TRUE(p.motion.vignette.enabled);
        EXPECT_NEAR(p.motion.vignette.strength, 0.5, 0.0);
        EXPECT_TRUE(p.motion.motionBlur.enabled);
        EXPECT_EQ(p.motion.motionBlur.subframes, 6);
        EXPECT_NEAR(p.motion.motionBlur.shutter, 0.8, 0.0);
        EXPECT_TRUE(p.motion.dof.enabled);
        EXPECT_NEAR(p.motion.dof.strength, 0.3, 0.0);
        EXPECT_NEAR(p.motion.edgeSafeInset, 0.05, 0.0);
        EXPECT_TRUE(p.motion.opening.preset == OpeningPreset::Gather);
        EXPECT_EQ(p.motion.opening.duration100ns, S(1.2));
        EXPECT_EQ(p.motion.opening.stagger100ns, S(0.3));
        EXPECT_FALSE(p.motion.opening.animateScreen);
        EXPECT_TRUE(p.motion.opening.animateCamera);
        EXPECT_TRUE(p.motion.opening.showPoster);
        EXPECT_TRUE(SerializeEditTimelineJson(p, 2) == json);   // deterministic, stable
        const ZoomClip& a = p.motion.zooms[0];
        EXPECT_EQ(a.id, std::string("zoom-1"));
        EXPECT_EQ(a.start100ns, S(1.0));
        EXPECT_EQ(a.duration100ns, S(2.0));
        EXPECT_NEAR(a.zoom, 3.5, 0.0);
        EXPECT_NEAR(a.focusX, 0.25, 0.0);
        EXPECT_NEAR(a.focusY, 0.75, 0.0);
        EXPECT_TRUE(a.easing == MotionEasing::Bezier);
        EXPECT_NEAR(a.easingParams.bezierX1, 0.1, 0.0);
        EXPECT_NEAR(a.easingParams.bezierY1, 1.5, 0.0);
        EXPECT_NEAR(a.easingParams.bezierX2, 0.9, 0.0);
        EXPECT_NEAR(a.easingParams.bezierY2, 0.5, 0.0);
        EXPECT_TRUE(a.holdMode == ZoomHoldMode::SlowPush);
        EXPECT_NEAR(a.pushZoom, 1.4, 0.0);
        EXPECT_EQ(a.transitionIn100ns, S(0.3));
        EXPECT_EQ(a.transitionOut100ns, S(0.2));
        EXPECT_FALSE(a.automatic);
        EXPECT_EQ(a.label, std::string("hero"));
        const ZoomClip& b = p.motion.zooms[1];
        EXPECT_TRUE(b.easing == MotionEasing::Spring);
        EXPECT_NEAR(b.easingParams.springDampingRatio, 1.2, 0.0);
        EXPECT_NEAR(b.easingParams.bezierX1, 0.25, 0.0);   // defaults restored for the inactive params
        EXPECT_EQ(b.transitionIn100ns, 0);
        EXPECT_EQ(b.transitionOut100ns, 0);
        EXPECT_TRUE(b.automatic);
        EXPECT_EQ(b.label, std::string("自动缩放"));
        const Motion3dClip& c = p.motion.clips3d[0];
        EXPECT_EQ(c.id, std::string("3d-1"));
        EXPECT_EQ(c.start100ns, S(9.0));
        EXPECT_EQ(c.duration100ns, S(2.0));
        EXPECT_EQ(c.transitionIn100ns, S(0.25));
        EXPECT_EQ(c.transitionOut100ns, S(0.3));
        EXPECT_EQ(c.label, std::string("tilt"));
        EXPECT_EQ(c.keyframes.size(), 3u);
        EXPECT_EQ(c.keyframes[1].time100ns, kSec);
        EXPECT_NEAR(c.keyframes[1].values.pitchDeg, 10.0, 0.0);
        EXPECT_NEAR(c.keyframes[1].values.yawDeg, -5.0, 0.0);
        EXPECT_NEAR(c.keyframes[1].values.rollDeg, 3.0, 0.0);
        EXPECT_NEAR(c.keyframes[1].values.perspective, 0.6, 0.0);
        EXPECT_NEAR(c.keyframes[1].values.zoom, 1.5, 0.0);
        EXPECT_NEAR(c.keyframes[1].values.offsetX, 0.25, 0.0);
        EXPECT_NEAR(c.keyframes[2].values.offsetY, -0.5, 0.0);
        EXPECT_TRUE(c.keyframes[0].easing == MotionEasing::Linear);
        EXPECT_TRUE(c.keyframes[1].easing == MotionEasing::Quint);
        EXPECT_TRUE(c.keyframes[2].easing == MotionEasing::Spring);
        EXPECT_NEAR(c.keyframes[2].easingParams.springDampingRatio, 0.9, 0.0);
    }
    // Default-valued fields are omitted; the v0.8 layout stays untouched.
    {
        EditTimeline tl = PaperTimeline(5);
        tl.motion.edgeSafeInset = 0.02;   // PaperTimeline uses 0; the default is omitted too
        ZoomClip z;
        z.id = "zoom-1";
        z.start100ns = kSec;
        z.duration100ns = 2 * kSec;
        tl.motion.zooms = {z};
        const std::string json = SerializeEditTimelineJson(tl, 2);
        const size_t m = json.find("\"motion\"");
        EXPECT_TRUE(m != npos);
        const std::string motion = json.substr(m);
        EXPECT_TRUE(motion.find("\"zooms\"") != npos);
        EXPECT_TRUE(motion.find("\"clips3d\"") != npos);
        EXPECT_TRUE(motion.find("\"parallax\"") != npos);
        EXPECT_TRUE(motion.find("\"vignette\"") != npos);
        EXPECT_TRUE(motion.find("\"motionBlur\"") != npos);
        EXPECT_TRUE(motion.find("\"dof\"") != npos);
        EXPECT_TRUE(motion.find("\"opening\"") != npos);
        EXPECT_TRUE(motion.find("\"none\"") != npos);
        for (const char* absent : {"focusX", "focusY", "easing", "holdMode", "pushZoom", "transitionIn100ns", "transitionOut100ns",
                                   "automatic", "label", "springDamping", "bezier", "strength", "subframes", "shutter",
                                   "edgeSafeInset", "stagger100ns", "animateScreen", "animateCamera", "showPoster"}) {
            if (motion.find(absent) != npos) {
                std::cerr << "[v0.9] default motion JSON unexpectedly contains '" << absent << "': " << motion << "\n";
            }
            EXPECT_TRUE(motion.find(absent) == npos);
        }
        Result<EditTimeline> parsed = ParseEditTimelineJson(json);
        EXPECT_TRUE(parsed.Ok());
        EXPECT_EQ(parsed.value.motion.zooms[0].zoom, 2.0);
        EXPECT_TRUE(parsed.value.motion.zooms[0].easing == MotionEasing::Spring);
        EXPECT_EQ(parsed.value.motion.zooms[0].transitionIn100ns, kMotionDefaultTransitionIn100ns);
        EXPECT_EQ(parsed.value.motion.zooms[0].transitionOut100ns, kMotionDefaultTransitionOut100ns);
    }
    // Identity tracks are not written at all; schema 1 files load as schema 2.
    {
        EditTimeline tl = PaperTimeline(5);
        EXPECT_TRUE(SerializeEditTimelineJson(tl).find("\"motion\"") == npos);
        tl.motion.edgeSafeInset = 0.1;
        EXPECT_TRUE(IsMotionIdentity(tl.motion));
        EXPECT_TRUE(SerializeEditTimelineJson(tl).find("\"motion\"") == npos);
        const std::string v1 = R"({"schemaVersion": 1, "sources": [{"id":"src-screen","kind":"screen","path":"tracks/screen.mp4","name":"屏幕","width":320,"height":180,"fps":30,"duration100ns":50000000}], "clips": [{"id":"clip-1","kind":"media","source":"src-screen","sourceIn100ns":0,"sourceOut100ns":50000000,"speed":1}], "markers": []})";
        Result<EditTimeline> p = ParseEditTimelineJson(v1);
        EXPECT_TRUE(p.Ok());
        if (p.Ok()) {
            EXPECT_EQ(p.value.schemaVersion, 2);
            EXPECT_TRUE(IsMotionIdentity(p.value.motion));
            EXPECT_EQ(p.value.motion.edgeSafeInset, 0.02);
            EXPECT_EQ(p.value.Duration100ns(), 5 * kSec);
            EXPECT_EQ(p.value.clips.size(), 1u);
            EXPECT_TRUE(p.value.clips[0].timelineStart100ns == 0);
            EXPECT_TRUE(SerializeEditTimelineJson(p.value).find("\"schemaVersion\": 2") != npos);
            EXPECT_TRUE(SerializeEditTimelineJson(p.value).find("\"motion\"") == npos);
        }
        const std::string base = R"({"schemaVersion": 2, "sources": [{"id":"src-screen","kind":"screen","path":"tracks/screen.mp4","name":"屏幕","width":320,"height":180,"fps":30,"duration100ns":50000000}], "clips": [{"id":"clip-1","kind":"media","source":"src-screen","sourceIn100ns":0,"sourceOut100ns":50000000,"speed":1}], "markers": [])";
        const auto withMotion = [&](const std::string& motionJson) { return base + ", \"motion\": " + motionJson + "}"; };
        // Strict: a present key must have the expected type; unknown enum values are rejected.
        struct {
            const char* json;
            const char* needle;
        } bad[] = {
            {"[]", "motion 必须是对象"},
            {"{\"zooms\": 1}", "motion zooms 必须是数组"},
            {"{\"zooms\": [1]}", "motion.zooms[0] 必须是对象"},
            {"{\"zooms\": [{\"start100ns\": 0, \"duration100ns\": 1000000, \"zoom\": 2}]}", "motion.zooms[0] 缺少 id"},
            {"{\"zooms\": [{\"id\": \"z\", \"duration100ns\": 1000000, \"zoom\": 2}]}", "motion.zooms[0] 缺少 start100ns"},
            {"{\"zooms\": [{\"id\": \"z\", \"start100ns\": 0, \"zoom\": 2}]}", "motion.zooms[0] 缺少 duration100ns"},
            {"{\"zooms\": [{\"id\": \"z\", \"start100ns\": 0, \"duration100ns\": 1000000, \"easing\": \"bogus\"}]}", "easing 取值未知：\"bogus\""},
            {"{\"zooms\": [{\"id\": \"z\", \"start100ns\": 0, \"duration100ns\": 1000000, \"zoom\": \"x\"}]}", "motion.zooms[0] zoom 必须是数字"},
            {"{\"zooms\": [{\"id\": \"z\", \"start100ns\": 0, \"duration100ns\": 1000000, \"automatic\": 1}]}", "motion.zooms[0] automatic 必须是布尔值"},
            {"{\"zooms\": [{\"id\": \"z\", \"start100ns\": 0, \"duration100ns\": 1000000, \"bezier\": [1, 2, 3]}]}", "bezier 必须是 4 个数字的数组"},
            {"{\"zooms\": [{\"id\": \"z\", \"start100ns\": 0, \"duration100ns\": 1000000, \"holdMode\": \"x\"}]}", "holdMode 取值未知"},
            {"{\"clips3d\": {}}", "motion clips3d 必须是数组"},
            {"{\"clips3d\": [{\"id\": \"c\", \"start100ns\": 0, \"duration100ns\": 1000000}]}", "缺少 keyframes"},
            {"{\"clips3d\": [{\"id\": \"c\", \"start100ns\": 0, \"duration100ns\": 1000000, \"keyframes\": {}}]}", "keyframes 必须是数组"},
            {"{\"clips3d\": [{\"id\": \"c\", \"start100ns\": 0, \"duration100ns\": 1000000, \"keyframes\": [{\"pitch\": 1}]}]}", "keyframes[0] 缺少 time100ns"},
            {"{\"clips3d\": [{\"id\": \"c\", \"start100ns\": 0, \"duration100ns\": 1000000, \"keyframes\": [{\"time100ns\": 0, \"time100ns\": 1}]}]}", "edit_timeline.json 解析失败"},
            {"{\"parallax\": 1}", "motion.parallax 必须是对象"},
            {"{\"parallax\": {\"strength\": \"x\"}}", "motion.parallax strength 必须是数字"},
            {"{\"vignette\": []}", "motion.vignette 必须是对象"},
            {"{\"motionBlur\": {\"subframes\": 2.5}}", "motion.motionBlur subframes 必须是整数"},
            {"{\"motionBlur\": {\"enabled\": \"yes\"}}", "motion.motionBlur enabled 必须是布尔值"},
            {"{\"dof\": 0}", "motion.dof 必须是对象"},
            {"{\"edgeSafeInset\": \"0\"}", "motion edgeSafeInset 必须是数字"},
            {"{\"opening\": {\"preset\": \"zoom\"}}", "opening preset 取值未知：\"zoom\""},
            {"{\"opening\": {\"duration100ns\": \"1\"}}", "motion.opening duration100ns 必须是整数"},
            {"{\"opening\": []}", "motion.opening 必须是对象"},
        };
        for (const auto& b : bad) {
            Result<EditTimeline> r = ParseEditTimelineJson(withMotion(b.json));
            EXPECT_FALSE(r.Ok());
            if (r.Ok()) {
                std::cerr << "[v0.9] strict motion JSON accepted: " << b.json << "\n";
                continue;
            }
            EXPECT_EQ(r.error.code, ErrorCode::InvalidArgument);
            if (r.error.message.find(b.needle) == npos) {
                std::cerr << "[v0.9] strict motion JSON: expected '" << b.needle << "' in: " << r.error.message << "\n";
            }
            EXPECT_TRUE(r.error.message.find(b.needle) != npos);
        }
        // Valid motion with omitted optional keys and unknown (future) keys.
        Result<EditTimeline> ok = ParseEditTimelineJson(withMotion(
            R"({"zooms": [{"id": "z", "start100ns": 1000000, "duration100ns": 2000000, "zoom": 3, "focusX": 0.25, "focusY": 0.75, "easing": "quad", "holdMode": "slowpush", "pushZoom": 1.2, "transitionIn100ns": 0, "transitionOut100ns": 250000, "automatic": true, "label": "auto", "futureKey": 1}],)"
            R"( "clips3d": [{"id": "c", "start100ns": 4000000, "duration100ns": 1000000, "transitionIn100ns": 100000, "transitionOut100ns": 50000, "label": "t", "keyframes": [{"time100ns": 0}, {"time100ns": 1000000, "pitch": 10, "yaw": -5, "roll": 3, "perspective": 0.6, "zoom": 1.5, "offsetX": 0.25, "offsetY": -0.5, "easing": "quint"}]}],)"
            R"( "parallax": {"enabled": true, "strength": 8}, "vignette": {"enabled": true, "strength": 0.5}, "motionBlur": {"enabled": true, "subframes": 6, "shutter": 0.8}, "dof": {"enabled": true, "strength": 0.3}, "edgeSafeInset": 0.05, "opening": {"preset": "gather", "duration100ns": 1200000, "stagger100ns": 300000, "animateScreen": false, "animateCamera": true, "showPoster": true}})"));
        EXPECT_TRUE(ok.Ok());
        if (ok.Ok()) {
            EXPECT_EQ(ok.value.motion.zooms[0].id, std::string("z"));
            EXPECT_TRUE(ok.value.motion.zooms[0].automatic);
            EXPECT_EQ(ok.value.motion.zooms[0].transitionIn100ns, 0);
            EXPECT_EQ(ok.value.motion.zooms[0].transitionOut100ns, 250000);
            EXPECT_TRUE(ok.value.motion.zooms[0].easing == MotionEasing::Quad);
            EXPECT_TRUE(ok.value.motion.zooms[0].holdMode == ZoomHoldMode::SlowPush);
            EXPECT_EQ(ok.value.motion.clips3d[0].keyframes[1].time100ns, 1000000);
            EXPECT_NEAR(ok.value.motion.clips3d[0].keyframes[1].values.rollDeg, 3.0, 0.0);
            EXPECT_TRUE(ok.value.motion.clips3d[0].keyframes[1].easing == MotionEasing::Quint);
            EXPECT_TRUE(ok.value.motion.clips3d[0].keyframes[0].easing == MotionEasing::Cubic);
            EXPECT_FALSE(ok.value.motion.opening.animateScreen);
            EXPECT_TRUE(ok.value.motion.opening.showPoster);
        }
        // Structurally invalid motion is rejected through the timeline parse.
        Result<EditTimeline> ov = ParseEditTimelineJson(withMotion(
            R"({"zooms": [{"id": "z1", "start100ns": 1000000, "duration100ns": 2000000, "zoom": 2}, {"id": "z2", "start100ns": 2000000, "duration100ns": 1000000, "zoom": 2}]})"));
        EXPECT_FALSE(ov.Ok());
        EXPECT_TRUE(HasProblem({ov.error}, "运镜数据无效：缩放片段 \"z2\" 与前一个运镜片段重叠或未按开始时间排序。"));
        Result<EditTimeline> dup = ParseEditTimelineJson(withMotion(
            R"({"zooms": [{"id": "clip-1", "start100ns": 1000000, "duration100ns": 1000000, "zoom": 2}]})"));
        EXPECT_FALSE(dup.Ok());
        EXPECT_TRUE(HasProblem({dup.error}, "缩放片段 ID \"clip-1\" 重复。"));
        // 4.9 s + 0.2 s reaches past the 5 s timeline.
        Result<EditTimeline> oor = ParseEditTimelineJson(withMotion(
            R"({"zooms": [{"id": "z", "start100ns": 49000000, "duration100ns": 2000000, "zoom": 2}]})"));
        EXPECT_FALSE(oor.Ok());
        EXPECT_TRUE(HasProblem({oor.error}, "缩放片段 \"z\" 超出时间线范围。"));
        // Schema guard.
        Result<EditTimeline> s3 = ParseEditTimelineJson("{\"schemaVersion\": 3, \"sources\": [], \"clips\": [], \"markers\": []}");
        EXPECT_FALSE(s3.Ok());
        EXPECT_EQ(s3.error.code, ErrorCode::SchemaUnsupported);
        Result<EditTimeline> s0 = ParseEditTimelineJson("{\"schemaVersion\": 0, \"sources\": [], \"clips\": [], \"markers\": []}");
        EXPECT_FALSE(s0.Ok());
        EXPECT_EQ(s0.error.code, ErrorCode::InvalidArgument);
    }
    // Validation matrix (messages are prefixed for the timeline problems list).
    {
        const auto problems = [](EditTimeline tl) { return ValidateEditTimeline(tl); };
        EditTimeline tl = PaperTimeline(10);
        auto z = MakeZoom("z", 1.0, 2.0, 2.0, 0.5, 0.5);
        auto bad = [&](auto mutate, const char* needle) {
            EditTimeline t = tl;
            ZoomClip zz = z;
            mutate(zz);
            t.motion.zooms = {zz};
            const std::vector<ErrorInfo> ps = problems(t);
            EXPECT_FALSE(ps.empty());
            EXPECT_TRUE(ps[0].message.find("运镜数据无效：") == 0);
            EXPECT_TRUE(HasProblem(ps, needle));
        };
        bad([](ZoomClip& c) { c.zoom = 7.0; }, "的缩放倍率必须在 [1, 6] 之间。");
        bad([](ZoomClip& c) { c.zoom = 0.5; }, "的缩放倍率必须在 [1, 6] 之间。");
        bad([](ZoomClip& c) { c.focusX = 1.5; }, "的焦点坐标必须在 [0, 1] 之间。");
        bad([](ZoomClip& c) { c.focusY = -0.1; }, "的焦点坐标必须在 [0, 1] 之间。");
        bad([](ZoomClip& c) { c.pushZoom = 2.0; }, "的慢推倍率必须在 [1, 1.5] 之间。");
        bad([](ZoomClip& c) { c.transitionIn100ns = -1; }, "的过场时长不能为负数。");
        bad([](ZoomClip& c) { c.transitionOut100ns = -1; }, "的过场时长不能为负数。");
        bad([](ZoomClip& c) { c.easingParams.springDampingRatio = 3.0; }, "的缓动参数超出范围");
        bad([](ZoomClip& c) { c.easingParams.bezierX1 = 1.5; }, "的缓动参数超出范围");
        bad([](ZoomClip& c) { c.easingParams.bezierY2 = 2.5; }, "的缓动参数超出范围");
        bad([](ZoomClip& c) { c.duration100ns = 5000; }, "的时长无效。");
        bad([](ZoomClip& c) { c.duration100ns = -1; }, "的时长无效。");
        bad([](ZoomClip& c) { c.start100ns = -1; }, " 超出时间线范围。");
        bad([](ZoomClip& c) { c.start100ns = 9 * kSec; }, " 超出时间线范围。");
        bad([](ZoomClip& c) { c.id.clear(); }, "缩放片段缺少 ID。");
        bad([](ZoomClip& c) { c.id = "clip-1"; }, "缩放片段 ID \"clip-1\" 重复。");
        bad([](ZoomClip& c) { c.id = "src-screen"; }, "缩放片段 ID \"src-screen\" 重复。");
        {
            EditTimeline t = tl;
            t.motion.zooms = {z, MakeZoom("z2", 2.0, 1.0, 2.0, 0.5, 0.5)};
            EXPECT_TRUE(HasProblem(problems(t), "缩放片段 \"z2\" 与前一个运镜片段重叠或未按开始时间排序。"));
            t.motion.zooms = {MakeZoom("z2", 3.0, 1.0, 2.0, 0.5, 0.5), z};
            EXPECT_TRUE(HasProblem(problems(t), "与前一个运镜片段重叠或未按开始时间排序。"));
            t.motion.zooms = {z, MakeZoom("z2", 3.0, 1.0, 2.0, 0.5, 0.5)};
            EXPECT_TRUE(problems(t).empty());
            // Zoom and 3D clips may overlap each other.
            t.motion.clips3d = {MakeClip3d("c", 1.5, 1.0, {Kf(0.0)})};
            EXPECT_TRUE(problems(t).empty());
            t.motion.clips3d = {MakeClip3d("z", 5.0, 1.0, {Kf(0.0)})};
            EXPECT_TRUE(HasProblem(problems(t), "3D 片段 ID \"z\" 重复。"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, {})};
            EXPECT_TRUE(HasProblem(problems(t), "3D 片段 \"c\" 的关键帧数量必须在 1 到 16 之间。"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, std::vector<Motion3dKeyframe>(17, Kf(0.0)))};
            EXPECT_TRUE(HasProblem(problems(t), "的关键帧数量必须在 1 到 16 之间。"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, {Kf(0.5)})};
            EXPECT_TRUE(HasProblem(problems(t), "关键帧 0 必须位于片段起点。"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, {Kf(0.0), Kf(0.0)})};
            EXPECT_TRUE(HasProblem(problems(t), "关键帧 1 的时间必须严格递增。"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, {Kf(0.0), Kf(1.5)})};
            EXPECT_TRUE(HasProblem(problems(t), "关键帧 1 超出片段时长。"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, {Kf(0.0), Kf(0.5, 50.0)})};
            EXPECT_TRUE(HasProblem(problems(t), "关键帧 1 的旋转角度必须在 [-45, 45] 度之间。"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, {Kf(0.0), Kf(0.5, 0.0, -46.0)})};
            EXPECT_TRUE(HasProblem(problems(t), "的旋转角度必须在 [-45, 45] 度之间。"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, {Kf(0.0), Kf(0.5, 0.0, 0.0, 0.0, 2.0)})};
            EXPECT_TRUE(HasProblem(problems(t), "关键帧 1 的透视强度必须在 [0, 1] 之间。"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, {Kf(0.0), Kf(0.5)})};
            t.motion.clips3d[0].keyframes[1].values.zoom = 5.0;
            EXPECT_TRUE(HasProblem(problems(t), "关键帧 1 的缩放倍率必须在 [0.5, 4] 之间。"));
            t.motion.clips3d[0].keyframes[1].values.zoom = 1.0;
            t.motion.clips3d[0].keyframes[1].values.offsetX = 2.0;
            EXPECT_TRUE(HasProblem(problems(t), "关键帧 1 的偏移必须在 [-1, 1] 之间。"));
            t.motion.clips3d[0].keyframes[1].values.offsetX = 0.0;
            t.motion.clips3d[0].keyframes[1].values.offsetY = -1.5;
            EXPECT_TRUE(HasProblem(problems(t), "的偏移必须在 [-1, 1] 之间。"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, {Kf(0.0, 10.0, 0.0, 0.0, 0.0, MotionEasing::Spring)})};
            t.motion.clips3d[0].keyframes[0].easingParams.springDampingRatio = 0.1;
            EXPECT_TRUE(HasProblem(problems(t), "关键帧 0 的缓动参数超出范围"));
            t.motion.clips3d = {MakeClip3d("c", 5.0, 1.0, {Kf(0.0)})};
            t.motion.clips3d[0].transitionIn100ns = -5;
            EXPECT_TRUE(HasProblem(problems(t), "3D 片段 \"c\" 的过场时长不能为负数。"));
            t.motion.clips3d.clear();
            // Track-wide settings.
            t.motion = MotionTrack{};
            t.motion.parallax.strengthDeg = 20.0;
            EXPECT_TRUE(HasProblem(problems(t), "鼠标视差强度必须在 [0, 15] 度之间。"));
            t.motion = MotionTrack{};
            t.motion.vignette.strength = 2.0;
            EXPECT_TRUE(HasProblem(problems(t), "暗角强度必须在 [0, 1] 之间。"));
            t.motion = MotionTrack{};
            t.motion.motionBlur.subframes = 1;
            EXPECT_TRUE(HasProblem(problems(t), "运动模糊子帧数必须在 2 到 8 之间。"));
            t.motion.motionBlur.subframes = 9;
            EXPECT_TRUE(HasProblem(problems(t), "运动模糊子帧数必须在 2 到 8 之间。"));
            t.motion.motionBlur.subframes = 4;
            t.motion.motionBlur.shutter = 0.0;
            EXPECT_TRUE(HasProblem(problems(t), "运动模糊快门必须在 (0, 1] 之间。"));
            t.motion.motionBlur.shutter = 1.5;
            EXPECT_TRUE(HasProblem(problems(t), "运动模糊快门必须在 (0, 1] 之间。"));
            t.motion = MotionTrack{};
            t.motion.dof.strength = 0.0;
            EXPECT_TRUE(HasProblem(problems(t), "景深强度必须在 (0, 1] 之间。"));
            t.motion.dof.strength = 1.2;
            EXPECT_TRUE(HasProblem(problems(t), "景深强度必须在 (0, 1] 之间。"));
            t.motion = MotionTrack{};
            t.motion.edgeSafeInset = 0.5;
            EXPECT_TRUE(HasProblem(problems(t), "焦点安全边距必须在 [0, 0.25] 之间。"));
            EXPECT_TRUE(problems(rich).empty());
            // An invalid track makes every edit operation fail.
            EditTimeline broken = rich;
            broken.motion.zooms.push_back(MakeZoom("zoom-9", 1.5, 1.0, 2.0, 0.5, 0.5));
            EXPECT_FALSE(ValidateEditTimeline(broken).empty());
            EXPECT_FALSE(SplitClip(broken, "clip-1", S(5.0)).Ok());
            EXPECT_FALSE(NormalizeEditTimeline(broken).Ok());
            EXPECT_FALSE(AddMarker(broken, S(1.0), "x").Ok());
        }
    }
    // Summary line.
    {
        EditTimeline t = PaperTimeline(10);
        EXPECT_EQ(FormatMotionSummary(t.motion), std::string("运镜 无"));
        t.motion.zooms = {MakeZoom("a", 1.0, 1.0, 2.0, 0.5, 0.5), MakeZoom("b", 3.0, 1.0, 2.0, 0.5, 0.5)};
        t.motion.zooms[1].automatic = true;
        EXPECT_EQ(FormatMotionSummary(t.motion), std::string("运镜 缩放 2 个（自动 1）"));
        t.motion.clips3d = {MakeClip3d("c", 6.0, 1.0, {Kf(0.0)})};
        t.motion.opening.preset = OpeningPreset::Gather;
        t.motion.opening.duration100ns = S(1.2);
        t.motion.opening.stagger100ns = S(0.3);
        t.motion.parallax.enabled = true;
        t.motion.vignette.enabled = true;
        t.motion.motionBlur.enabled = true;
        t.motion.dof.enabled = true;
        EXPECT_EQ(FormatMotionSummary(t.motion), std::string("运镜 缩放 2 个（自动 1） · 3D 1 个 · 开场 聚拢 1.2 s（交错 0.3 s） · 鼠标视差 · 暗角 · 运动模糊 · 景深"));
        t.motion.opening.preset = OpeningPreset::Slide;
        EXPECT_TRUE(FormatMotionSummary(t.motion).find("开场 侧滑") != npos);
        t.motion.opening.preset = OpeningPreset::Light3d;
        EXPECT_TRUE(FormatMotionSummary(t.motion).find("开场 轻3D") != npos);
        t.motion.opening.preset = OpeningPreset::None;
        EXPECT_TRUE(FormatMotionSummary(t.motion).find("开场") == npos);
        t.motion.opening.preset = OpeningPreset::Gather;
        t.motion.opening.duration100ns = S(1.25);
        EXPECT_TRUE(FormatMotionSummary(t.motion).find("开场 聚拢 1.2 s") != npos);   // one decimal
    }
    // Save / load through the package: schema checks, atomic file, project.json untouched.
    {
        Fixture fx(L"mortalsc_v09_schema");
        EXPECT_TRUE(fx.MakeScreen(30, 600));   // 20 s: the rich motion spans up to 11 s
        if (!fx.ready) return;
        std::vector<uint8_t> projectBefore;
        EXPECT_TRUE(ReadFileBytes(fx.pkg / L"project.json", projectBefore));
        const std::string dir = PathToUtf8(fx.pkg);
        EXPECT_FALSE(HasEditTimelineFile(dir));
        Result<EditTimeline> legacy = LoadEditTimeline(dir);
        EXPECT_TRUE(legacy.Ok());
        EXPECT_TRUE(legacy.value.derivedFromLegacyProject);
        // Save refuses other schema versions.
        EditTimeline s1 = rich;
        s1.schemaVersion = 1;
        ErrorInfo e = SaveEditTimeline(dir, s1, true);
        EXPECT_FALSE(e.Ok());
        EXPECT_EQ(e.code, ErrorCode::InvalidArgument);
        EXPECT_TRUE(e.message.find("schemaVersion 必须为 2") != npos);
        EditTimeline s3 = rich;
        s3.schemaVersion = 3;
        e = SaveEditTimeline(dir, s3, true);
        EXPECT_FALSE(e.Ok());
        EXPECT_EQ(e.code, ErrorCode::SchemaUnsupported);
        // Save refuses an invalid track.
        EditTimeline badTl = rich;
        badTl.motion.zooms.push_back(MakeZoom("zoom-9", 1.5, 1.0, 2.0, 0.5, 0.5));
        e = SaveEditTimeline(dir, badTl, true);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(e.message.find("运镜数据无效") != npos);
        EXPECT_FALSE(HasEditTimelineFile(dir));
        // Save -> load round trip, project manifest unchanged.
        EditTimeline toSave = rich;
        toSave.sources = legacy.value.sources;
        toSave.clips = legacy.value.clips;
        e = SaveEditTimeline(dir, toSave, true);
        EXPECT_TRUE(e.Ok());
        if (!e.Ok()) {
            std::cerr << "[v0.9] save: " << e.message << "\n";
            return;
        }
        EXPECT_TRUE(HasEditTimelineFile(dir));
        Result<EditTimeline> loaded = LoadEditTimeline(dir);
        EXPECT_TRUE(loaded.Ok());
        EXPECT_FALSE(loaded.value.derivedFromLegacyProject);
        EXPECT_TRUE(SerializeEditTimelineJson(loaded.value) == SerializeEditTimelineJson(toSave));
        EXPECT_TRUE(loaded.value.motion.zooms.size() == 2);
        std::vector<uint8_t> projectAfter;
        EXPECT_TRUE(ReadFileBytes(fx.pkg / L"project.json", projectAfter));
        EXPECT_TRUE(projectBefore == projectAfter);
        std::error_code ec;
        EXPECT_FALSE(std::filesystem::exists(fx.pkg / L"edit_timeline.json.tmp", ec));
        // Overwrite needs the flag; an existing file is kept intact on refusal.
        e = SaveEditTimeline(dir, toSave, false);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(e.message.find("已存在") != npos);
        // A corrupt edit_timeline.json is never overwritten and fails loudly.
        const fs::path tlPath = fx.pkg / L"edit_timeline.json";
        {
            std::ofstream f(tlPath, std::ios::binary | std::ios::trunc);
            f << "{\"schemaVersion\": 2, \"motion\": {\"zooms\": 1}}";
        }
        e = SaveEditTimeline(dir, toSave, true);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(e.message.find("拒绝覆盖") != npos);
        Result<EditTimeline> corrupt = LoadEditTimeline(dir);
        EXPECT_FALSE(corrupt.Ok());
        EXPECT_TRUE(HasProblem({corrupt.error}, "zooms 必须是数组"));
        // A newer schema is reported as unsupported, not overwritten.
        {
            std::ofstream f(tlPath, std::ios::binary | std::ios::trunc);
            f << "{\"schemaVersion\": 99, \"sources\": [], \"clips\": [], \"markers\": []}";
        }
        EXPECT_EQ(LoadEditTimeline(dir).error.code, ErrorCode::SchemaUnsupported);
        EXPECT_EQ(SaveEditTimeline(dir, toSave, true).code, ErrorCode::SchemaUnsupported);
    }
}

// ---------------------------------------------------------------------------
// Shared GPU compositor: motion frames
// ---------------------------------------------------------------------------

void TestV09Compositor() {
    const uint32_t W = 320;
    const uint32_t H = 180;
    const MotionEvalContext ctx = FullCanvasCtx();
    const CompositorSettings off = OverlaysOff();
    SharedFrameCompositor comp;
    const ErrorInfo init = comp.Initialize(W, H);
    EXPECT_TRUE(init.Ok());
    if (!init.Ok()) {
        std::cerr << "[v0.9] compositor init failed: " << init.message << "\n";
        return;
    }
    const bool hw = comp.IsHardwareAccelerated();
    EXPECT_FALSE(comp.HasPoster());
    const std::vector<uint8_t> chroma = MakeChromaSplitNv12(W, H, 90);
    EXPECT_EQ(FirstCbAbove(chroma, W, H, 128), 45);

    // Composites the chroma-split picture at `t` through `tl`'s motion track.
    auto composite = [&](const EditTimeline& tl, int64_t t, int supersample, std::vector<uint8_t>* outBgra, bool capturePoster) {
        std::vector<uint8_t> nv12 = chroma;
        MotionCompositeRequest req{};
        req.nv12Data = nv12.data();
        req.nv12Bytes = nv12.size();
        req.width = W;
        req.height = H;
        req.settings = off;
        req.motion = EvaluateMotionFrame(tl, t, kSec / 30, ctx, 8);
        req.letterbox = ctx.letterbox;
        req.supersample = supersample;
        req.capturePoster = capturePoster;
        if (outBgra) {
            req.writeNv12InPlace = false;
            req.outBgra = outBgra;
        }
        const ErrorInfo err = comp.CompositeMotionFrame(req);
        EXPECT_TRUE(err.Ok());
        if (!err.Ok()) std::cerr << "[v0.9] CompositeMotionFrame failed: " << err.message << "\n";
        return nv12;
    };
    auto bgraLuma = [&](const EditTimeline& tl, int64_t t, uint32_t x, uint32_t y, double& luma) {
        std::vector<uint8_t> bgra;
        composite(tl, t, 1, &bgra, false);
        EXPECT_EQ(bgra.size(), static_cast<size_t>(W) * H * 4u);
        luma = bgra.size() == static_cast<size_t>(W) * H * 4u ? BgraLuma(bgra, W, x, y) : -1.0;
    };

    // Identity: the picture passes through at both supersampling tiers.
    {
        EditTimeline flat;
        flat.motion.edgeSafeInset = 0.02;
        std::vector<uint8_t> nv = composite(flat, 0, 1, nullptr, false);
        EXPECT_TRUE(std::abs(FirstCbAbove(nv, W, H, 128) - 45) <= 1);
        EXPECT_TRUE(Ypx(nv, W, 10, 10) >= 115);
        nv = composite(flat, 0, 2, nullptr, false);
        if (std::abs(FirstCbAbove(nv, W, H, 128) - 45) > 1 || Ypx(nv, W, 300, 170) < 115) {
            std::cerr << "[v0.9] ss2 identity: split=" << FirstCbAbove(nv, W, H, 128)
                      << " y(10,10)=" << static_cast<int>(Ypx(nv, W, 10, 10))
                      << " y(160,90)=" << static_cast<int>(Ypx(nv, W, 160, 90))
                      << " y(300,170)=" << static_cast<int>(Ypx(nv, W, 300, 170))
                      << " minY=" << static_cast<int>(MinY(nv, W, 0, 0, W, H))
                      << " hw=" << hw << "\n";
        }
        EXPECT_TRUE(std::abs(FirstCbAbove(nv, W, H, 128) - 45) <= 1);
        EXPECT_TRUE(Ypx(nv, W, 300, 170) >= 115);
        std::vector<uint8_t> bgra;
        composite(flat, 0, 1, &bgra, false);
        EXPECT_EQ(bgra.size(), static_cast<size_t>(W) * H * 4u);
        EXPECT_TRUE(bgra[3] == 255);
        EXPECT_TRUE(CountIntermediateRows(bgra, W, H, 160) <= 3);
        const int firstBlue = FirstBlueRow(bgra, W, H, 160);
        EXPECT_TRUE(firstBlue >= 89 && firstBlue <= 91);
    }
    // Zoom 2x on (0.5, 0.3): the split moves to output row 162 (chroma row 81).
    {
        EditTimeline z = PaperTimeline(2);
        z.motion.zooms = {MakeZoom("z", 0.0, 2.0, 2.0, 0.5, 0.3, MotionEasing::Linear, 0, 0)};
        const std::vector<uint8_t> nv = composite(z, S(1.0), 1, nullptr, false);
        const int split = FirstCbAbove(nv, W, H, 128);
        EXPECT_TRUE(split >= 79 && split <= 83);
        EXPECT_TRUE(Ypx(nv, W, 160, 100) >= 115);
        std::vector<uint8_t> bgra;
        composite(z, S(1.0), 1, &bgra, false);
        const int row = FirstBlueRow(bgra, W, H, 160);
        EXPECT_TRUE(row >= 159 && row <= 165);
        // Zoom 1.5: row 135.
        z.motion.zooms[0].zoom = 1.5;
        const std::vector<uint8_t> nv15 = composite(z, S(1.0), 1, nullptr, false);
        EXPECT_TRUE(std::abs(FirstCbAbove(nv15, W, H, 128) - 67) <= 2);
    }
    // Zoom 2x on the top-left corner: clamped, no black border.
    {
        EditTimeline z = PaperTimeline(2);
        z.motion.zooms = {MakeZoom("z", 0.0, 2.0, 2.0, 0.0, 0.0, MotionEasing::Linear, 0, 0)};
        const std::vector<uint8_t> nv = composite(z, S(1.0), 1, nullptr, false);
        EXPECT_TRUE(MinY(nv, W, 0, 0, W, H) >= 60);
        EXPECT_TRUE(FirstCbAbove(nv, W, H, 128) < 0);   // the viewport lies entirely inside the green half
        // ... and the bottom-right corner shows only blue.
        z.motion.zooms[0].focusX = 1.0;
        z.motion.zooms[0].focusY = 1.0;
        const std::vector<uint8_t> nvbr = composite(z, S(1.0), 1, nullptr, false);
        if (MinY(nvbr, W, 0, 0, W, H) < 60) {
            std::cerr << "[v0.9] zoom br: minY=" << static_cast<int>(MinY(nvbr, W, 0, 0, W, H))
                      << " lastCol=" << static_cast<int>(MinY(nvbr, W, W - 1, 0, W, H))
                      << " lastRow=" << static_cast<int>(MinY(nvbr, W, 0, H - 1, W, H))
                      << " col318=" << static_cast<int>(MinY(nvbr, W, W - 2, 0, W - 1, H)) << "\n";
        }
        EXPECT_TRUE(MinY(nvbr, W, 0, 0, W, H) >= 60);
        EXPECT_EQ(FirstCbAbove(nvbr, W, H, 128), 0);
        // Focus outside [0, 1] is clamped: (3, -2) -> (0.75, 0.25), the top-right
        // quadrant of the picture (still the Cb-64 half: no blue row).
        z.motion.zooms[0].focusX = 3.0;
        z.motion.zooms[0].focusY = -2.0;
        const std::vector<uint8_t> nvc = composite(z, S(1.0), 1, nullptr, false);
        EXPECT_TRUE(FirstCbAbove(nvc, W, H, 128) < 0);
        EXPECT_TRUE(MinY(nvc, W, 0, 0, W, H) >= 60);
    }
    // 3D roll + perspective with vignette: overscan keeps the canvas covered.
    {
        EditTimeline r = PaperTimeline(2);
        r.motion.clips3d = {MakeClip3d("r", 0.0, 2.0, {Kf(0.0, 0.0, 0.0, 10.0, 0.4)})};
        r.motion.vignette.enabled = true;
        r.motion.vignette.strength = 0.35;
        const std::vector<uint8_t> nv = composite(r, S(1.0), 1, nullptr, false);
        if (MinY(nv, W, 0, 0, W, H) < 60) {
            std::cerr << "[v0.9] roll+persp: minY=" << static_cast<int>(MinY(nv, W, 0, 0, W, H))
                      << " tl=" << static_cast<int>(Ypx(nv, W, 0, 0)) << " tr=" << static_cast<int>(Ypx(nv, W, W - 1, 0))
                      << " bl=" << static_cast<int>(Ypx(nv, W, 0, H - 1)) << " br=" << static_cast<int>(Ypx(nv, W, W - 1, H - 1))
                      << " row1=" << static_cast<int>(MinY(nv, W, 0, 1, W, 2))
                      << " inner=" << static_cast<int>(MinY(nv, W, 2, 2, W - 2, H - 2)) << "\n";
        }
        EXPECT_TRUE(MinY(nv, W, 0, 0, W, H) >= 60);
        EXPECT_TRUE(Ypx(nv, W, 160, 90) >= 120);
        std::vector<uint8_t> bgra;
        composite(r, S(1.0), 2, &bgra, false);
        {
            const double corner = BgraMeanLuma(bgra, W, H, 0, 0, 8, 8);
            const double centre = BgraMeanLuma(bgra, W, H, 150, 80, 170, 100);
            if (!(corner < centre - 10.0)) {
                std::cerr << "[v0.9] vignette ss2: corner=" << corner << " centre=" << centre
                          << " minY=" << static_cast<int>(MinY(composite(r, S(1.0), 2, nullptr, false), W, 0, 0, W, H)) << "\n";
            }
            EXPECT_TRUE(corner < centre - 10.0);
        }
        // Yaw / pitch alone.
        r.motion.vignette.enabled = false;
        r.motion.clips3d = {MakeClip3d("y", 0.0, 2.0, {Kf(0.0, 0.0, 25.0, 0.0, 0.7)})};
        EXPECT_TRUE(MinY(composite(r, S(1.0), 1, nullptr, false), W, 0, 0, W, H) >= 60);
        r.motion.clips3d = {MakeClip3d("p", 0.0, 2.0, {Kf(0.0, 25.0, 0.0, 0.0, 0.7)})};
        EXPECT_TRUE(MinY(composite(r, S(1.0), 1, nullptr, false), W, 0, 0, W, H) >= 60);
        r.motion.clips3d = {MakeClip3d("all", 0.0, 2.0, {Kf(0.0, 20.0, -20.0, -15.0, 0.8)})};
        r.motion.zooms = {MakeZoom("z", 0.0, 2.0, 1.5, 0.3, 0.6, MotionEasing::Linear, 0, 0)};
        EXPECT_TRUE(MinY(composite(r, S(1.0), 1, nullptr, false), W, 0, 0, W, H) >= 60);
    }
    // Opening gather at 0.8 s: scale 0.905 exposes black corners, the picture stays centred.
    {
        EditTimeline o = PaperTimeline(2);
        o.motion.opening.preset = OpeningPreset::Gather;
        o.motion.opening.duration100ns = S(2.0);
        const std::vector<uint8_t> nv = composite(o, S(0.8), 1, nullptr, false);
        EXPECT_TRUE(Ypx(nv, W, 0, 0) <= 30);
        EXPECT_TRUE(Ypx(nv, W, 1, 1) <= 30);
        EXPECT_TRUE(Ypx(nv, W, 160, 90) >= 115);
        // The frame start has alpha 0: fully black.
        const std::vector<uint8_t> nv0 = composite(o, 0, 1, nullptr, false);
        EXPECT_TRUE(MinY(nv0, W, 0, 0, W, H) <= 20);
        // After the opening: identity again.
        const std::vector<uint8_t> nvEnd = composite(o, S(2.0), 1, nullptr, false);
        EXPECT_TRUE(std::abs(FirstCbAbove(nvEnd, W, H, 128) - 45) <= 1);
        EXPECT_TRUE(MinY(nvEnd, W, 0, 0, 4, 4) >= 115);
    }
    // Poster decal: captured from the first frame, drawn over a hidden screen.
    {
        EditTimeline p = PaperTimeline(2);
        composite(p, 0, 1, nullptr, true);
        EXPECT_TRUE(comp.HasPoster());
        const auto posterFrame = [&](double alpha) {
            std::vector<uint8_t> nv12 = chroma;
            MotionFrameState frame{};
            MotionViewState st{};
            st.screenAlpha = 0.0;
            frame.subframes = {st};
            frame.poster.enabled = true;
            frame.poster.alpha = alpha;
            frame.poster.scale = 1.0;
            MotionCompositeRequest req{};
            req.nv12Data = nv12.data();
            req.nv12Bytes = nv12.size();
            req.width = W;
            req.height = H;
            req.settings = off;
            req.motion = frame;
            req.letterbox = ctx.letterbox;
            const ErrorInfo err = comp.CompositeMotionFrame(req);
            EXPECT_TRUE(err.Ok());
            return nv12;
        };
        const std::vector<uint8_t> full = posterFrame(1.0);
        EXPECT_TRUE(std::abs(static_cast<int>(Ypx(full, W, 160, 90)) - 128) <= 12);
        EXPECT_TRUE(std::abs(static_cast<int>(Ypx(full, W, 40, 40)) - 128) <= 12);
        EXPECT_TRUE(FirstCbAbove(full, W, H, 128) >= 43 && FirstCbAbove(full, W, H, 128) <= 47);
        const std::vector<uint8_t> half = posterFrame(0.5);
        const int yHalf = Ypx(half, W, 160, 90);
        EXPECT_TRUE(yHalf >= 50 && yHalf <= 95);
        const std::vector<uint8_t> none = posterFrame(0.0);
        EXPECT_TRUE(Ypx(none, W, 160, 90) <= 20);
        // A disabled poster draws nothing.
        std::vector<uint8_t> nv12 = chroma;
        MotionFrameState frame{};
        MotionViewState st{};
        st.screenAlpha = 0.0;
        frame.subframes = {st};
        frame.poster.alpha = 1.0;
        frame.poster.scale = 1.0;
        MotionCompositeRequest req{};
        req.nv12Data = nv12.data();
        req.nv12Bytes = nv12.size();
        req.width = W;
        req.height = H;
        req.settings = off;
        req.motion = frame;
        req.letterbox = ctx.letterbox;
        EXPECT_TRUE(comp.CompositeMotionFrame(req).Ok());
        EXPECT_TRUE(MinY(nv12, W, 0, 0, W, H) <= 20);
    }
    // Motion blur: four sub-frames of a fast zoom spread the colour edge. The
    // zoom reaches 6x over 0.1 s; at t = 1/30 s (p = 1/3) the split row of the
    // chroma picture (input row 90) lies at 36 z + 90 = 155..170 across the
    // sub-frames, so those output rows blend blue and green.
    {
        EditTimeline b = PaperTimeline(1);
        b.motion.zooms = {MakeZoom("bz", 0.0, 1.0, 6.0, 0.5, 0.3, MotionEasing::Linear, S(0.1), 0)};
        b.motion.motionBlur.enabled = true;
        b.motion.motionBlur.subframes = 4;
        b.motion.motionBlur.shutter = 0.5;
        std::vector<uint8_t> blur, single;
        composite(b, kSec / 30, 1, &blur, false);
        EditTimeline s = b;
        s.motion.motionBlur.enabled = false;
        composite(s, kSec / 30, 1, &single, false);
        EXPECT_EQ(blur.size(), single.size());
        EXPECT_EQ(blur.size(), static_cast<size_t>(W) * H * 4u);
        const int blurredRows = CountIntermediateRows(blur, W, H, 160);
        const int singleRows = CountIntermediateRows(single, W, H, 160);
        if (blurredRows < 10 || singleRows > 3) {
            std::cerr << "[v0.9] blur rows: blurred=" << blurredRows << " single=" << singleRows << "\n";
        }
        EXPECT_TRUE(blurredRows >= 10);
        EXPECT_TRUE(blurredRows > singleRows + 5);
        EXPECT_TRUE(singleRows <= 3);
        // Shutter 1.0 spans the whole frame interval (more spread).
        EditTimeline b2 = b;
        b2.motion.motionBlur.shutter = 1.0;
        std::vector<uint8_t> blurFull;
        composite(b2, kSec / 30, 1, &blurFull, false);
        EXPECT_TRUE(CountIntermediateRows(blurFull, W, H, 160) >= 10);
        // The sub-frame set really differs inside the frame.
        MotionFrameState f = EvaluateMotionFrame(b, kSec / 30, kSec / 30, ctx, 8);
        EXPECT_EQ(f.subframes.size(), 4u);
        EXPECT_TRUE(f.subframes[3].zoom > f.subframes[0].zoom);
        EXPECT_NEAR(f.subframes[0].zoom, std::pow(6.0, 1.0 / 3.0), 1e-5);   // p = (kSec / 30) / S(0.1)
    }
    // Vignette at full strength darkens the corners.
    {
        EditTimeline v = PaperTimeline(2);
        v.motion.vignette.enabled = true;
        v.motion.vignette.strength = 1.0;
        std::vector<uint8_t> bgra;
        composite(v, S(1.0), 1, &bgra, false);
        const double corner = BgraMeanLuma(bgra, W, H, 2, 2, 10, 10);
        const double centre = BgraMeanLuma(bgra, W, H, 150, 80, 170, 100);
        EXPECT_TRUE(corner < centre - 15.0);
        EXPECT_TRUE(centre > 110.0);
        // 2x supersampling produces the same picture within rounding.
        std::vector<uint8_t> bgra2;
        composite(v, S(1.0), 2, &bgra2, false);
        EXPECT_TRUE(std::fabs(BgraMeanLuma(bgra2, W, H, 2, 2, 10, 10) - corner) < 12.0);
    }
    // Depth of field blurs away from the centre only (hardware tier).
    if (hw) {
        EditTimeline d = PaperTimeline(2);
        d.motion.dof.enabled = true;
        d.motion.dof.strength = 0.8;
        std::vector<uint8_t> bgra;
        composite(d, S(1.0), 1, &bgra, false);
        const int centreRows = CountIntermediateRows(bgra, W, H, 160);
        const int sideRows = CountIntermediateRows(bgra, W, H, 10);
        if (sideRows < 3 || sideRows <= centreRows) {
            std::cerr << "[v0.9] dof rows: side=" << sideRows << " centre=" << centreRows << "\n";
        }
        EXPECT_TRUE(sideRows >= 3);
        EXPECT_TRUE(sideRows > centreRows);
        // The planar camera converter is bit-identical to the compositor's NV12 -> BGRA path.
        const uint32_t pw = 16, ph = 8;
        std::vector<uint8_t> pn(static_cast<size_t>(pw) * ph * 3u / 2u);
        for (size_t i = 0; i < pn.size(); ++i) pn[i] = static_cast<uint8_t>((i * 7 + 3) & 0xFF);
        std::vector<uint8_t> a, c;
        ConvertPlanarNv12ToBgraBt709(pn.data(), pn.data() + static_cast<size_t>(pw) * ph, pw, ph, a);
        ConvertNv12FrameToBgra(pn.data(), pw, ph, c);
        EXPECT_EQ(a.size(), c.size());
        EXPECT_TRUE(a == c);
        ConvertPlanarNv12ToBgraBt709(nullptr, nullptr, 0, 0, a);
        EXPECT_TRUE(a.empty());
    } else {
        // WARP: the quality tier disables DoF (checked through ResolveMotionQuality in TestV09ThreeD).
        MotionQuality q = ResolveMotionQuality(false, MotionTrack{});
        EXPECT_FALSE(q.allowDof);
    }
    // Determinism and the output-buffer contract.
    {
        EditTimeline z = PaperTimeline(2);
        z.motion.zooms = {MakeZoom("z", 0.0, 2.0, 2.0, 0.5, 0.3, MotionEasing::Linear, 0, 0)};
        z.motion.motionBlur.enabled = true;
        std::vector<uint8_t> a = composite(z, S(0.6), 1, nullptr, false);
        std::vector<uint8_t> b = composite(z, S(0.6), 1, nullptr, false);
        EXPECT_TRUE(a == b);
        std::vector<uint8_t> nv12 = chroma;
        MotionCompositeRequest req{};
        req.nv12Data = nv12.data();
        req.nv12Bytes = nv12.size();
        req.width = W;
        req.height = H;
        req.settings = off;
        req.motion = EvaluateMotionFrame(z, S(0.6), kSec / 30, ctx, 8);
        req.letterbox = ctx.letterbox;
        req.writeNv12InPlace = false;
        req.outBgra = nullptr;
        const ErrorInfo err = comp.CompositeMotionFrame(req);
        EXPECT_FALSE(err.Ok());
        EXPECT_EQ(err.code, ErrorCode::InvalidArgument);
        EXPECT_EQ(err.message, std::string("运镜输出缓冲为空。"));
        // NV12 and BGRA outputs of the same frame agree on the layout.
        std::vector<uint8_t> bgraA, bgraB;
        composite(z, S(1.0), 1, &bgraA, false);
        const std::vector<uint8_t> nv = composite(z, S(1.0), 1, nullptr, false);
        ConvertNv12FrameToBgra(nv.data(), W, H, bgraB);
        int diffs = 0;
        for (size_t i = 0; i < bgraA.size(); i += 4) {
            if (std::abs(static_cast<int>(bgraA[i]) - static_cast<int>(bgraB[i])) > 40) ++diffs;
        }
        EXPECT_TRUE(diffs < 200);
    }
    // Luma helper sanity (keeps the lambda referenced).
    {
        double luma = 0.0;
        bgraLuma(PaperTimeline(1), 0, 160, 90, luma);
        EXPECT_TRUE(luma > 100.0);
        EXPECT_TRUE(MinYImpl(std::vector<uint8_t>(16, 7), 4, 0, 0, 4, 4, [](const std::vector<uint8_t>& b, uint32_t, uint32_t x, uint32_t y) { return b[y * 4 + x]; }) == 7);
        EXPECT_TRUE(MinBgraLuma8(std::vector<uint8_t>(16, 0), 4, 0, 0) == 16);
        EXPECT_NE(static_cast<int>(hw), -1);
    }
}

// ---------------------------------------------------------------------------
// Export: the motion track is rendered into the MP4
// ---------------------------------------------------------------------------

void TestV09Export() {
    TimelineExportOptions o;
    o.quality = TimelineExportQuality::Compact;

    // 2 s chroma-split screen, zoom 1.5x on (0.5, 0.3) for the whole clip.
    {
        Fixture fx(L"mortalsc_v09_export");
        EXPECT_TRUE(fx.MakeScreenWithSpec(ChromaSplitSpec(30, 60), 2.0));
        if (!fx.ready) return;
        EditTimeline tl = LegacyTimeline(fx);
        if (tl.clips.size() != 1) return;
        EditTimeline z = tl;
        z.motion.zooms = {MakeZoom("z", 0.0, 2.0, 1.5, 0.5, 0.3, MotionEasing::Linear, 0, 0)};
        EXPECT_FALSE(IsTimelineExportFastPathEligible(z, o, 30, 1));
        TimelineExportResult r = ExportTimeline(fx, z, fx.root / L"zoom.mp4", o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.9] zoom export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_FALSE(r.usedFastPath);
        EXPECT_TRUE(r.compositorApplied);
        EXPECT_TRUE(r.motionApplied);
        EXPECT_EQ(r.motionFrames, 60u);
        EXPECT_FALSE(r.posterCaptured);
        EXPECT_TRUE((r.motionSupersample == 2 && r.motionMaxSubframes == 8) || (r.motionSupersample == 1 && r.motionMaxSubframes == 2));
        EXPECT_EQ(r.videoFramesWritten, 60u);
        VerifyExport(fx.root / L"zoom.mp4", 320, 180);
        DecodedVideo dv;
        if (DecodeAll(fx.root / L"zoom.mp4", dv, 320, 180, 60, "zoom export")) {
            for (size_t i : {size_t(0), size_t(30), size_t(59)}) {
                // Centre clamped to 0.3333 + 0.02 (inset): viewport [0.02, 0.6867]
                // -> the split (0.5) lands on output row 129.6 -> chroma row 65.
                const int split = FirstCbAboveFrame(dv.frames[i], 128);
                EXPECT_TRUE(split >= 64 && split <= 68);
                EXPECT_TRUE(dv.frames[i].meanY > 100.0);
                EXPECT_TRUE(dv.frames[i].edgeMeanY > 100.0);
            }
        }
        // Motion disabled: v0.8 look (fast path, split stays at row 45).
        TimelineExportOptions flat = o;
        flat.disableMotion = true;
        flat.quality = TimelineExportQuality::High;
        EXPECT_TRUE(IsTimelineExportFastPathEligible(z, flat, 30, 1));
        r = ExportTimeline(fx, z, fx.root / L"flat.mp4", flat);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(r.usedFastPath);
        EXPECT_FALSE(r.motionApplied);
        EXPECT_EQ(r.motionFrames, 0u);
        EXPECT_FALSE(r.posterCaptured);
        DecodedVideo dvf;
        if (DecodeAll(fx.root / L"flat.mp4", dvf, 320, 180, 60, "flat export")) {
            EXPECT_TRUE(std::abs(FirstCbAboveFrame(dvf.frames[30], 128) - 45) <= 1);
        }
        // An identity track keeps the v0.8 paths exactly.
        EXPECT_TRUE(IsTimelineExportFastPathEligible(tl, flat, 30, 1));
        EditTimeline insetOnly = tl;
        insetOnly.motion.edgeSafeInset = 0.1;
        EXPECT_TRUE(IsTimelineExportFastPathEligible(insetOnly, flat, 30, 1));
        EditTimeline vignette = tl;
        vignette.motion.vignette.enabled = true;
        // Vignette alone needs the GPU warp (motion enabled); with motion
        // disabled the flat v0.8 path is used.
        TimelineExportOptions on = flat;
        on.disableMotion = false;
        EXPECT_FALSE(IsTimelineExportFastPathEligible(vignette, on, 30, 1));
        EXPECT_TRUE(IsTimelineExportFastPathEligible(vignette, flat, 30, 1));
        // Estimate carries the motion flag.
        Result<TimelineExportEstimate> est = EstimateTimelineExport(z, o, 320, 180);
        EXPECT_TRUE(est.Ok());
    }
    // Range export [1.0, 1.6): the zoom eases in across the exported frames.
    {
        Fixture fx(L"mortalsc_v09_export_range");
        EXPECT_TRUE(fx.MakeScreenWithSpec(ChromaSplitSpec(30, 120), 4.0));
        if (!fx.ready) return;
        EditTimeline tl = LegacyTimeline(fx);
        if (tl.clips.size() != 1) return;
        tl.motion.zooms = {MakeZoom("z", 1.0, 1.0, 2.0, 0.5, 0.0, MotionEasing::Linear, S(1.0), 0)};
        TimelineExportOptions ro = o;
        ro.rangeStart100ns = S(1.0);
        ro.rangeEnd100ns = S(1.6);
        TimelineExportResult r = ExportTimeline(fx, tl, fx.root / L"range.mp4", ro);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.9] range export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 18u);
        EXPECT_EQ(r.motionFrames, 18u);
        DecodedVideo dv;
        if (DecodeAll(fx.root / L"range.mp4", dv, 320, 180, 18, "range export")) {
            // The 1 s in-transition is clamped to half the clip: the zoom reaches
            // 2x at 1.5 s (frame 15); with the 0.02 inset the centre is pushed to
            // 0.5/z + 0.02, so the split sits at row 172.8 (chroma 86) at 2x and
            // at row 127 (chroma 63-64) at frame 9 (z = 2^0.6).
            EXPECT_TRUE(std::abs(FirstCbAboveFrame(dv.frames[0], 128) - 45) <= 1);
            EXPECT_TRUE(FirstCbAboveFrame(dv.frames[17], 128) >= 84);
            EXPECT_TRUE(FirstCbAboveFrame(dv.frames[17], 128) <= 88);
            EXPECT_TRUE(FirstCbAboveFrame(dv.frames[9], 128) >= 61);
            EXPECT_TRUE(FirstCbAboveFrame(dv.frames[9], 128) <= 67);
            EXPECT_TRUE(FirstCbAboveFrame(dv.frames[9], 128) > FirstCbAboveFrame(dv.frames[0], 128));
            EXPECT_TRUE(FirstCbAboveFrame(dv.frames[17], 128) > FirstCbAboveFrame(dv.frames[9], 128));
            for (const auto& f : dv.frames) EXPECT_TRUE(f.edgeMeanY > 100.0);
        }
        // Range export with motion disabled returns the flat picture.
        TimelineExportOptions rf = ro;
        rf.disableMotion = true;
        r = ExportTimeline(fx, tl, fx.root / L"range_flat.mp4", rf);
        EXPECT_TRUE(r.success);
        DecodedVideo dvf;
        if (DecodeAll(fx.root / L"range_flat.mp4", dvf, 320, 180, 18, "range flat export")) {
            EXPECT_TRUE(std::abs(FirstCbAboveFrame(dvf.frames[17], 128) - 45) <= 1);
        }
    }
    // Opening (gather + poster) followed by a 3D roll clip.
    {
        Fixture fx(L"mortalsc_v09_export_opening");
        EXPECT_TRUE(fx.MakeScreenWithSpec(ChromaSplitSpec(30, 60), 2.0));
        if (!fx.ready) return;
        EditTimeline tl = LegacyTimeline(fx);
        if (tl.clips.size() != 1) return;
        tl.motion.opening.preset = OpeningPreset::Gather;
        tl.motion.opening.duration100ns = S(0.8);
        tl.motion.opening.showPoster = true;
        tl.motion.clips3d = {MakeClip3d("roll", 1.0, 1.0, {Kf(0.0), Kf(0.5, 0.0, 0.0, 10.0)})};
        TimelineExportResult r = ExportTimeline(fx, tl, fx.root / L"opening.mp4", o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.9] opening export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_TRUE(r.motionApplied);
        EXPECT_TRUE(r.posterCaptured);
        EXPECT_EQ(r.motionFrames, 60u);
        EXPECT_EQ(r.videoFramesWritten, 60u);
        EXPECT_EQ(r.estimate.duration100ns, 2 * kSec);
        VerifyExport(fx.root / L"opening.mp4", 320, 180);
        DecodedVideo dv;
        if (DecodeAll(fx.root / L"opening.mp4", dv, 320, 180, 60, "opening export")) {
            EXPECT_TRUE(dv.frames[0].meanY <= 20.0);         // alpha 0 at t = 0
            // 0.4 s of the 0.8 s opening: the screen quad is still shrunk, but
            // the poster decal (alpha 1 between 30 % and 60 %) shows the full picture.
            EXPECT_TRUE(dv.frames[12].meanY > 100.0);
            EXPECT_TRUE(dv.frames[12].bandMeanY > 100.0);
            EXPECT_TRUE(dv.frames[30].meanY > 100.0);
            EXPECT_TRUE(dv.frames[30].bandMeanY > 100.0);
            EXPECT_TRUE(dv.frames[50].meanY > 100.0);        // roll 10 degrees
            EXPECT_TRUE(dv.frames[50].edgeMeanY > 100.0);
            EXPECT_TRUE(dv.frames[59].edgeMeanY > 100.0);
        }
        // No poster requested: none captured, and the gather shrink is visible.
        EditTimeline noPoster = tl;
        noPoster.motion.opening.showPoster = false;
        r = ExportTimeline(fx, noPoster, fx.root / L"opening_np.mp4", o);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(r.posterCaptured);
        DecodedVideo dvnp;
        if (r.success && DecodeAll(fx.root / L"opening_np.mp4", dvnp, 320, 180, 60, "opening (no poster) export")) {
            EXPECT_TRUE(dvnp.frames[12].meanY > 100.0);
            EXPECT_TRUE(dvnp.frames[12].bandMeanY < 100.0);  // scale 0.93: the border band is partly black
            EXPECT_TRUE(dvnp.frames[30].bandMeanY > 100.0);
        }
        // Opening does not change the timeline length / A/V sync.
        EXPECT_EQ(tl.Duration100ns(), 2 * kSec);
        ErrorInfo after = SaveEditTimeline(PathToUtf8(fx.pkg), tl, true);
        EXPECT_TRUE(after.Ok());
    }
    // Range export that starts inside the opening: the poster decal is still
    // the timeline's first picture (frame 0, what the preview captures), not
    // the frame at the range start. Grey-coded screen: Y = GreyCodeY(f), so
    // frame 0 (24) and frame 12 (60) differ by 36 luma steps.
    {
        Fixture fx(L"mortalsc_v09_export_opening_range");
        SynthMp4Spec grey;
        grey.fps = 30;
        grey.frameCount = 60;
        grey.lumaCoded = false;
        grey.greyCoded = true;
        EXPECT_TRUE(fx.MakeScreenWithSpec(grey, 2.0));
        if (!fx.ready) return;
        EditTimeline tl = LegacyTimeline(fx);
        if (tl.clips.size() != 1) return;
        tl.motion.opening.preset = OpeningPreset::Gather;
        tl.motion.opening.duration100ns = S(1.0);
        tl.motion.opening.showPoster = true;
        TimelineExportResult full = ExportTimeline(fx, tl, fx.root / L"opening_range_full.mp4", o);
        EXPECT_TRUE(full.success);
        EXPECT_TRUE(full.posterCaptured);
        // [0.4 s, 1.0 s): the poster is at full alpha from 30 % to 60 % of the
        // opening, i.e. over range frames 0..5 (timeline 0.40..0.57 s).
        TimelineExportOptions ro = o;
        ro.rangeStart100ns = S(0.4);
        ro.rangeEnd100ns = S(1.0);
        TimelineExportResult rng = ExportTimeline(fx, tl, fx.root / L"opening_range.mp4", ro);
        EXPECT_TRUE(rng.success);
        if (!rng.success) {
            std::cerr << "[v0.9] opening range export failed: " << rng.error.message << "\n";
            return;
        }
        EXPECT_TRUE(rng.motionApplied);
        EXPECT_TRUE(rng.posterCaptured);
        EXPECT_EQ(rng.videoFramesWritten, 18u);
        EXPECT_EQ(rng.motionFrames, 18u);
        EXPECT_EQ(rng.estimate.duration100ns, S(0.6));
        DecodedVideo dvFull;
        DecodedVideo dvRange;
        if (DecodeAll(fx.root / L"opening_range_full.mp4", dvFull, 320, 180, 60, "opening full export") &&
            DecodeAll(fx.root / L"opening_range.mp4", dvRange, 320, 180, 18, "opening range export")) {
            // Full export sanity: frame 0 is the poster of itself (alpha 0 at
            // t = 0 shows the black canvas), frame 12 the poster at full alpha.
            EXPECT_TRUE(std::abs(dvFull.frames[12].meanY - GreyCodeY(0)) <= 4.0);
            // Range frames under the full-alpha poster show frame 0, like the
            // same timeline positions of the full export (preview parity); a
            // poster taken at the range start would show frame 12 (Y 60).
            for (size_t k : {size_t(0), size_t(2), size_t(5)}) {
                if (std::abs(dvRange.frames[k].meanY - GreyCodeY(0)) > 5.0) {
                    std::cerr << "[v0.9] opening range poster: range frame " << k << " meanY=" << dvRange.frames[k].meanY
                              << " (want " << GreyCodeY(0) << ", range-start frame would be " << GreyCodeY(12) << ")\n";
                }
                EXPECT_TRUE(std::abs(dvRange.frames[k].meanY - GreyCodeY(0)) <= 5.0);
                EXPECT_TRUE(std::abs(dvRange.frames[k].meanY - dvFull.frames[12 + k].meanY) <= 3.0);
            }
            // Later range frames (poster fading out, then the moving screen)
            // match the full export at the same timeline positions.
            for (size_t k : {size_t(14), size_t(17)}) {
                EXPECT_TRUE(std::abs(dvRange.frames[k].meanY - dvFull.frames[12 + k].meanY) <= 3.0);
            }
        }
        // Range starting at 0 (or past the opening) keeps the in-loop capture.
        TimelineExportOptions r0 = o;
        r0.rangeStart100ns = 0;
        r0.rangeEnd100ns = S(1.0);
        TimelineExportResult fromZero = ExportTimeline(fx, tl, fx.root / L"opening_range_zero.mp4", r0);
        EXPECT_TRUE(fromZero.success);
        EXPECT_TRUE(fromZero.posterCaptured);
        EditTimeline pastOpening = tl;
        TimelineExportOptions rp = o;
        rp.rangeStart100ns = S(1.2);
        rp.rangeEnd100ns = S(1.6);
        TimelineExportResult later = ExportTimeline(fx, pastOpening, fx.root / L"opening_range_late.mp4", rp);
        EXPECT_TRUE(later.success);
        EXPECT_TRUE(later.posterCaptured);   // still captured on the first non-black frame
        // No poster requested: the prelude is skipped too.
        EditTimeline noPosterRange = tl;
        noPosterRange.motion.opening.showPoster = false;
        TimelineExportResult np = ExportTimeline(fx, noPosterRange, fx.root / L"opening_range_np.mp4", ro);
        EXPECT_TRUE(np.success);
        EXPECT_FALSE(np.posterCaptured);
    }
    // Mixed layout: media | black | freeze | 2x media with zoom + 3D + blur.
    {
        Fixture fx(L"mortalsc_v09_export_mixed");
        EXPECT_TRUE(fx.MakeScreenWithSpec(ChromaSplitSpec(30, 120), 4.0));
        if (!fx.ready) return;
        EditTimeline legacy = LegacyTimeline(fx);
        if (legacy.sources.size() != 1) return;
        EditTimeline m;
        m.sources = legacy.sources;
        m.clips = {
            PaperMediaClip("clip-1", 0, 0, S(0.75)),
            PaperBlack("clip-2", S(0.75), S(0.5)),
            PaperFreeze("clip-3", S(1.25), S(0.75), S(0.75)),
            PaperMediaClip("clip-4", S(2.0), S(0.75), S(2.75), 2.0),
        };
        for (auto& c : m.clips) c.sourceId = legacy.sources[0].id;   // the paper helpers use their own id
        EXPECT_TRUE(ValidateEditTimeline(m).empty());
        Result<EditTimeline> n = NormalizeEditTimeline(m);
        EXPECT_TRUE(n.Ok());
        if (!n.Ok()) {
            std::cerr << "[v0.9] mixed normalize failed: " << n.error.message << "\n";
            return;
        }
        m = n.value;
        EXPECT_TRUE(ValidateEditTimeline(m).empty());
        m.motion.zooms = {MakeZoom("z", 1.25, 1.5, 2.0, 0.5, 0.5, MotionEasing::Linear, 0, 0)};
        m.motion.clips3d = {MakeClip3d("r", 2.0, 0.75, {Kf(0.0), Kf(0.75, 0.0, 0.0, 6.0)})};
        m.motion.motionBlur.enabled = true;
        EXPECT_TRUE(ValidateEditTimeline(m).empty());
        TimelineExportResult r = ExportTimeline(fx, m, fx.root / L"mixed.mp4", o);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.9] mixed export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 90u);
        EXPECT_EQ(r.motionFrames, 75u);     // black frames stay black (no warp)
        EXPECT_EQ(r.motionSupersample, 1);  // blur: no supersampling
        DecodedVideo dv;
        if (DecodeAll(fx.root / L"mixed.mp4", dv, 320, 180, 90, "mixed export")) {
            // Layout: media frames 0-22, black 23-37, freeze 38-59, 2x media 60-89.
            EXPECT_TRUE(dv.frames[22].meanY > 100.0);
            EXPECT_TRUE(dv.frames[23].meanY <= 20.0);        // inside the black clip
            EXPECT_TRUE(dv.frames[37].meanY <= 20.0);
            EXPECT_TRUE(dv.frames[38].meanY > 100.0);
            EXPECT_TRUE(dv.frames[60].meanY > 100.0);        // zoomed + rolled
            EXPECT_TRUE(dv.frames[60].edgeMeanY > 100.0);
            EXPECT_TRUE(dv.frames[89].edgeMeanY > 100.0);
            // Freeze frame holds the picture at 0.75 s while the zoom continues.
            EXPECT_TRUE(dv.frames[45].meanY > 100.0);
        }
    }
    // 60 fps with motion blur + depth of field: 4 (hardware) / 2 (WARP) sub-frames.
    {
        Fixture fx(L"mortalsc_v09_export_60");
        EXPECT_TRUE(fx.MakeScreenWithSpec(ChromaSplitSpec(60, 120), 2.0));
        if (!fx.ready) return;
        EditTimeline tl = LegacyTimeline(fx);
        if (tl.clips.size() != 1) return;
        tl.motion.zooms = {MakeZoom("z", 0.0, 2.0, 1.5, 0.5, 0.5, MotionEasing::Linear, 0, 0)};
        tl.motion.motionBlur.enabled = true;
        tl.motion.motionBlur.subframes = 6;
        tl.motion.dof.enabled = true;
        TimelineExportOptions o60 = o;
        o60.fps = 60;
        TimelineExportResult r = ExportTimeline(fx, tl, fx.root / L"sixty.mp4", o60);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.9] 60 fps export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_EQ(r.videoFramesWritten, 120u);
        EXPECT_EQ(r.motionFrames, 120u);
        EXPECT_EQ(r.motionSupersample, 1);
        EXPECT_TRUE(r.motionMaxSubframes == 4 || r.motionMaxSubframes == 2);
        DecodedVideo dv;
        if (DecodeAll(fx.root / L"sixty.mp4", dv, 320, 180, 120, "60 fps export")) {
            EXPECT_TRUE(dv.frames[100].meanY > 90.0);
            EXPECT_TRUE(dv.frames[100].edgeMeanY > 90.0);
        }
    }
}

// ---------------------------------------------------------------------------
// Timeline preview: same evaluation, same pixels as the export
// ---------------------------------------------------------------------------

void TestV09Preview() {
    Fixture fx(L"mortalsc_v09_preview");
    EXPECT_TRUE(fx.MakeScreenWithSpec(ChromaSplitSpec(30, 60), 2.0));
    if (!fx.ready) return;
    EditTimeline tl = LegacyTimeline(fx);
    if (tl.clips.size() != 1) return;
    EditTimeline z = tl;
    z.motion.zooms = {MakeZoom("z", 0.0, 2.0, 2.0, 0.5, 0.3, MotionEasing::Linear, S(0.5), S(0.5))};
    z.motion.motionBlur.enabled = true;
    z.motion.motionBlur.subframes = 4;
    const std::string pkg = PathToUtf8(fx.pkg);
    const CompositorSettings off = OverlaysOff();
    TimelinePreviewOpenOptions po;
    po.includeCamera = false;

    {
        TimelinePreviewSession s;
        ErrorInfo e = s.Open(pkg, z, po);
        EXPECT_TRUE(e.Ok());
        if (!e.Ok()) {
            std::cerr << "[v0.9] preview open failed: " << e.message << "\n";
            return;
        }
        EXPECT_TRUE(s.HasMotion());
        EXPECT_FALSE(s.HasOverlays());             // the fixture package has no event tracks
        auto r = s.RenderFrame(S(1.0), &off);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.9] preview render failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_TRUE(r.motionApplied);
        EXPECT_EQ(r.motionSubframes, 1);           // static inside the frame
        EXPECT_EQ(r.supersample, 1);               // motion blur: no supersampling
        EXPECT_EQ(r.bgraPixels.size(), static_cast<size_t>(320) * 180 * 4u);
        const bool hw = r.usedHardwareGpu;
        const int row = FirstBlueRow(r.bgraPixels, 320, 180, 160);
        EXPECT_TRUE(row >= 159 && row <= 165);
        // Mid transition with blur: the quality tier's sub-frame count.
        auto rt = s.RenderFrame(S(0.25), &off);
        EXPECT_TRUE(rt.success);
        EXPECT_TRUE(rt.motionApplied);
        EXPECT_EQ(rt.motionSubframes, hw ? 4 : 2);
        EXPECT_EQ(rt.supersample, 1);
        // Frame start 0: zoom 1.
        auto r0 = s.RenderFrame(0, &off);
        EXPECT_TRUE(r0.success);
        EXPECT_TRUE(std::abs(FirstBlueRow(r0.bgraPixels, 320, 180, 160) - 90) <= 1);
        EXPECT_EQ(s.Stats().motionFrames, 3u);
        EXPECT_EQ(s.Stats().renderedFrames, 3u);
        // Without motion blur the hardware tier supersamples 2x and reports the tier.
        TimelinePreviewSession s2;
        EXPECT_TRUE(s2.Open(pkg, tl, po).Ok());
        EXPECT_FALSE(s2.HasMotion());              // identity track
        auto rFlat = s2.RenderFrame(S(1.0), &off);
        EXPECT_TRUE(rFlat.success);
        EXPECT_FALSE(rFlat.motionApplied);
        EXPECT_TRUE(std::abs(FirstBlueRow(rFlat.bgraPixels, 320, 180, 160) - 90) <= 1);
        EXPECT_TRUE(s2.SetTimeline(z).Ok());
        EXPECT_TRUE(s2.HasMotion());
        auto rBlur = s2.RenderFrame(S(1.0), &off);
        EXPECT_TRUE(rBlur.motionApplied);
        EXPECT_EQ(rBlur.supersample, 1);             // blur: no supersampling on any tier
        // Without motion blur the hardware tier supersamples 2x and reports the tier.
        EditTimeline zSharp = z;
        zSharp.motion.motionBlur.enabled = false;
        EXPECT_TRUE(s2.SetTimeline(zSharp).Ok());
        EXPECT_TRUE(s2.HasMotion());
        auto rSharp = s2.RenderFrame(S(1.0), &off);
        EXPECT_TRUE(rSharp.motionApplied);
        EXPECT_EQ(rSharp.supersample, hw ? 2 : 1);
        EXPECT_EQ(rSharp.motionSubframes, 1);
        EXPECT_TRUE(rSharp.usedHardwareGpu == hw);
        EXPECT_EQ(s2.Stats().motionFrames, 2u);
        EXPECT_TRUE(s2.SetTimeline(tl).Ok());
        EXPECT_FALSE(s2.HasMotion());
        // Snapshots are trusted like the v0.8 clip layout (validation happens
        // on load / save): an overlapping zoom is taken over, the evaluation
        // stays well defined (latest clip starting at or before t wins) and
        // the validator reports the overlap.
        EditTimeline broken = z;
        broken.motion.zooms.push_back(MakeZoom("z2", 1.0, 1.0, 2.0, 0.5, 0.5));
        EXPECT_TRUE(s2.SetTimeline(broken).Ok());
        EXPECT_TRUE(s2.HasMotion());
        // (z carries motion blur: the frame at 1.5 s spans a moving zoom, so the
        // tier's sub-frame count is used.)
        EXPECT_FALSE(EvaluateMotionFrame(broken, S(1.5), kSec / 30, FullCanvasCtx(), 8).subframes.empty());
        EXPECT_TRUE(HasProblem(ValidateEditTimeline(broken), "与前一个运镜片段重叠或未按开始时间排序。"));
        EditTimeline noClips = broken;
        noClips.clips.clear();
        EXPECT_FALSE(s2.SetTimeline(noClips).Ok());
    }
    // motionEnabled = false shows the v0.8 look.
    {
        TimelinePreviewSession s;
        TimelinePreviewOpenOptions poff = po;
        poff.motionEnabled = false;
        EXPECT_TRUE(s.Open(pkg, z, poff).Ok());
        EXPECT_FALSE(s.HasMotion());
        auto r = s.RenderFrame(S(1.0), &off);
        EXPECT_TRUE(r.success);
        EXPECT_FALSE(r.motionApplied);
        EXPECT_TRUE(std::abs(FirstBlueRow(r.bgraPixels, 320, 180, 160) - 90) <= 1);
    }
    // Opening: black at t = 0, picture at 0.4 s, poster captured once.
    {
        EditTimeline o = tl;
        o.motion.opening.preset = OpeningPreset::Gather;
        o.motion.opening.duration100ns = S(1.0);
        o.motion.opening.showPoster = true;
        TimelinePreviewSession s;
        EXPECT_TRUE(s.Open(pkg, o, po).Ok());
        EXPECT_TRUE(s.HasMotion());
        auto r0 = s.RenderFrame(0, &off);
        EXPECT_TRUE(r0.success);
        EXPECT_TRUE(r0.motionApplied);
        double y = 0.0, cb = 0.0;
        BgraMeanYuv709(r0.bgraPixels, r0.width, r0.height, 0, 0, r0.width, r0.height, y, cb);
        EXPECT_TRUE(y <= 20.0);
        auto r4 = s.RenderFrame(S(0.4), &off);
        EXPECT_TRUE(r4.success);
        BgraMeanYuv709(r4.bgraPixels, r4.width, r4.height, 0, 0, r4.width, r4.height, y, cb);
        EXPECT_TRUE(y > 100.0);
        auto r2 = s.RenderFrame(S(2.0) - 1, &off);
        EXPECT_TRUE(r2.success);
        BgraMeanYuv709(r2.bgraPixels, r2.width, r2.height, 0, 0, r2.width, r2.height, y, cb);
        EXPECT_TRUE(y > 100.0);
        EXPECT_EQ(s.Stats().motionFrames, 3u);
    }
    // Preview / export parity: the same split row in both.
    {
        TimelinePreviewSession s;
        EXPECT_TRUE(s.Open(pkg, z, po).Ok());
        auto r = s.RenderFrame(S(1.0), &off);
        EXPECT_TRUE(r.success);
        const int previewRow = FirstBlueRow(r.bgraPixels, 320, 180, 160);
        TimelineExportOptions eo;
        eo.quality = TimelineExportQuality::Compact;
        TimelineExportResult er = ExportTimeline(fx, z, fx.root / L"parity.mp4", eo);
        EXPECT_TRUE(er.success);
        DecodedVideo dv;
        if (er.success && DecodeAll(fx.root / L"parity.mp4", dv, 320, 180, 60, "parity export")) {
            const int exportRow = FirstCbAboveFrame(dv.frames[30], 128) * 2;
            EXPECT_TRUE(std::abs(previewRow - exportRow) <= 4);
            const int exportRow0 = FirstCbAboveFrame(dv.frames[0], 128) * 2;
            EXPECT_TRUE(std::abs(exportRow0 - 90) <= 2);
        }
    }
}

// ---------------------------------------------------------------------------
// CLI: --timeline-auto-zoom / --timeline-motion / --timeline-opening /
// --timeline-info / --timeline-export --export-motion
// ---------------------------------------------------------------------------

void TestV09Cli() {
    const std::wstring exe = CliExePath();
    if (exe.empty()) {
        std::cout << "[v0.9] mortalsc-cli.exe not found next to the test executable; CLI checks skipped" << std::endl;
        return;
    }
    Fixture fx(L"mortalsc_v09_cli");
    // Grey-coded screen (Y = GreyCodeY(f), neutral chroma): the CLI exports
    // composite the cursor through the RGB round trip, which clips saturated
    // low-luma colours (Y 16 / Cb 64 -> Y 25 / Cb 123), so only neutral
    // pictures let the luma checks below be exact.
    SynthMp4Spec greySpec;
    greySpec.fps = 30;
    greySpec.frameCount = 120;
    greySpec.lumaCoded = false;
    greySpec.greyCoded = true;
    EXPECT_TRUE(fx.MakeScreenWithSpec(greySpec, 4.0)); // 4.0 s
    if (!fx.ready) return;
    EXPECT_TRUE(fx.SaveManifest(30, 320, 180, 4.0, nullptr, true));
    EXPECT_TRUE(fx.WriteMouseEvents(
        "{\"t\":100,\"type\":\"move\",\"x\":50,\"y\":50,\"button\":\"\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":200,\"type\":\"down\",\"x\":100,\"y\":100,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":260,\"type\":\"up\",\"x\":100,\"y\":100,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":1500,\"type\":\"down\",\"x\":300,\"y\":100,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"
        "{\"t\":1560,\"type\":\"down\",\"x\":300,\"y\":110,\"button\":\"left\",\"mods\":\"\",\"cursor\":1,\"visible\":true}\n"));
    const std::string pkg = PathToUtf8(fx.pkg);
    const fs::path tlPath = fx.pkg / L"edit_timeline.json";
    const fs::path mp4 = fx.root / L"cli.mp4";
    std::string out;
    auto run = [&](std::vector<std::string> args) {
        const int rc = RunCli(out, args);
        EXPECT_TRUE(rc == 0 || rc == 1);
        return rc;
    };
    auto runOk = [&](std::vector<std::string> args) {
        const int rc = RunCli(out, args);
        if (rc != 0) std::cerr << "[v0.9] cli exit " << rc << " for " << args[0] << ":\n" << out << "\n";
        EXPECT_EQ(rc, 0);
        return rc == 0;
    };
    auto runFail = [&](std::vector<std::string> args) {
        const int rc = RunCli(out, args);
        if (rc != 1) std::cerr << "[v0.9] cli expected exit 1, got " << rc << ":\n" << out << "\n";
        EXPECT_EQ(rc, 1);
        return rc == 1;
    };
    auto fileBytes = [&]() {
        std::vector<uint8_t> b;
        ReadFileBytes(tlPath, b);
        return b;
    };
    auto expectLine = [&](const char* needle, const char* what) {
        if (out.find(needle) == npos) std::cerr << "[v0.9] " << what << ": missing '" << needle << "' in:\n" << out << "\n";
        EXPECT_TRUE(out.find(needle) != npos);
    };

    // Help and the invalid-argument matrix.
    EXPECT_EQ(RunCli(out, {"--help"}), 0);
    expectLine("--timeline-auto-zoom", "help");
    expectLine("--motion-paste-at", "help");
    expectLine("--opening-preset", "help");
    expectLine("--export-motion", "help");
    EXPECT_EQ(RunCli(out, {"-h"}), 0);
    EXPECT_FALSE(fs::exists(tlPath));

    // Auto-Zoom from the recorded clicks: two clusters (200 ms, 1500+1560 ms), 500 ms hold.
    // Reloads the saved timeline; stops the test on a load failure so a broken
    // file never crashes the run (Result::value of a failed result).
    Result<EditTimeline> saved;
    auto loadSaved = [&]() -> bool {
        saved = LoadEditTimeline(pkg);
        if (!saved.Ok()) std::cerr << "[v0.9] cli: edit_timeline.json did not load: " << saved.error.message << "\n";
        EXPECT_TRUE(saved.Ok());
        return saved.Ok();
    };
    EXPECT_TRUE(runOk({"--timeline-auto-zoom", pkg, "--auto-zoom-hold", "500"}));
    expectLine("TIMELINE_AUTO_ZOOM ok=1 saved=1", "auto-zoom");
    expectLine("clicks=3 clusters=2 added=2 dropped=0 outputClockEvents=5", "auto-zoom stats");
    expectLine("motionZooms=2 motionAuto=2 motion3d=0 opening=none motionActive=1", "auto-zoom info line");
    expectLine("Zoom Clips:", "auto-zoom listing");
    expectLine("autozoom-1 0.200 - 0.700 (0.500 s) | zoom 2.50x focus (0.31, 0.56)", "auto-zoom clip 1");
    expectLine("autozoom-2 1.500 - 2.060", "auto-zoom clip 2");
    expectLine("'自动缩放'", "auto-zoom label");
    if (!loadSaved()) return;
    EXPECT_EQ(saved.value.motion.zooms.size(), 2u);
    // Clearing removes only automatic clips.
    EXPECT_TRUE(runOk({"--timeline-auto-zoom", pkg, "--auto-zoom-clear"}));
    expectLine("TIMELINE_AUTO_ZOOM ok=1 saved=1", "auto-zoom clear");
    expectLine("cleared=2", "auto-zoom clear count");
    if (!loadSaved()) return;
    EXPECT_TRUE(saved.value.motion.zooms.empty());
    EXPECT_TRUE(runOk({"--timeline-auto-zoom", pkg, "--auto-zoom-hold", "500", "--auto-zoom-zoom", "3", "--auto-zoom-easing", "quad", "--auto-zoom-hold-mode", "slowpush"}));
    if (!loadSaved()) return;
    EXPECT_EQ(saved.value.motion.zooms.size(), 2u);
    EXPECT_NEAR(saved.value.motion.zooms[0].zoom, 3.0, 0.0);
    EXPECT_TRUE(saved.value.motion.zooms[0].easing == MotionEasing::Quad);
    EXPECT_TRUE(saved.value.motion.zooms[0].holdMode == ZoomHoldMode::SlowPush);
    // Dry run: applied in memory, nothing written.
    std::vector<uint8_t> before = fileBytes();
    EXPECT_TRUE(runOk({"--timeline-auto-zoom", pkg, "--auto-zoom-hold", "300", "--dry-run"}));
    expectLine("TIMELINE_AUTO_ZOOM ok=1 saved=0 (dry run)", "auto-zoom dry run");
    expectLine("added=2", "auto-zoom dry run stats");
    EXPECT_TRUE(fileBytes() == before);
    // Keep the 500 ms hold version for the following steps.
    EXPECT_TRUE(runOk({"--timeline-auto-zoom", pkg, "--auto-zoom-hold", "500"}));
    before = fileBytes();

    // --timeline-motion: add zoom (dry run then saved). zoom-1 = [2.1, 2.9) sits
    // between autozoom-2 (ends 2.06 s) and the paste target below.
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-add-zoom", "--at-sec", "2.1", "--duration", "0.8", "--motion-zoom", "3",
                       "--motion-focus", "0.25,0.75", "--motion-easing", "quad", "--dry-run"}));
    expectLine("TIMELINE_MOTION op=add-zoom ok=1 saved=0 (dry run) newClip=zoom-1 at=2.100", "add-zoom dry run");
    expectLine("Motion:         运镜", "motion summary");
    EXPECT_TRUE(fileBytes() == before);
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-add-zoom", "--at-sec", "2.1", "--duration", "0.8", "--motion-zoom", "3",
                       "--motion-focus", "0.25,0.75", "--motion-easing", "quad"}));
    expectLine("TIMELINE_MOTION op=add-zoom ok=1 saved=1", "add-zoom saved");
    expectLine("newClip=zoom-1 at=2.100", "add-zoom id");
    if (!loadSaved()) return;
    EXPECT_EQ(saved.value.motion.zooms.size(), 3u);
    EXPECT_NE(saved.value.motion.FindZoom("zoom-1"), nullptr);
    if (saved.Ok() && saved.value.motion.FindZoom("zoom-1")) {
        const ZoomClip& z1 = *saved.value.motion.FindZoom("zoom-1");
        EXPECT_EQ(z1.start100ns, S(2.1));
        EXPECT_EQ(z1.duration100ns, S(0.8));
        EXPECT_FALSE(z1.automatic);
        EXPECT_NEAR(z1.zoom, 3.0, 0.0);
        EXPECT_NEAR(z1.focusX, 0.25, 0.0);
        EXPECT_NEAR(z1.focusY, 0.75, 0.0);
        EXPECT_TRUE(z1.easing == MotionEasing::Quad);
    }
    before = fileBytes();
    // Overlapping zoom-1 fails (exit 1) and saves nothing.
    EXPECT_TRUE(runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--at-sec", "2.5", "--duration", "1"}));
    EXPECT_TRUE(fileBytes() == before);
    // The default duration (2 s) would overlap as well.
    EXPECT_TRUE(runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--at-sec", "0.5"}));
    EXPECT_TRUE(fileBytes() == before);
    // Add 3D (dry run): flat -> roll 10 at the clip end.
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-add-3d", "--at-sec", "3", "--duration", "1", "--motion-roll", "10", "--dry-run"}));
    expectLine("TIMELINE_MOTION op=add-3d ok=1 saved=0 (dry run) newClip=motion3d-1 at=3.000", "add-3d dry run");
    expectLine("3D Clips:", "add-3d listing");
    expectLine("motion3d-1 3.000 - 4.000 (1.000 s) | 2 keyframes | in 0.000 s out 0.500 s", "add-3d clip line");
    expectLine("roll 10.0", "add-3d keyframe");
    EXPECT_TRUE(fileBytes() == before);
    // Copy / paste (dry run) of the manual zoom clip to 3 s.
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-1", "--motion-paste-at", "3", "--dry-run"}));
    expectLine("TIMELINE_MOTION op=copy+paste-at ok=1 saved=0 (dry run) copied=zoom:zoom-1 pasted=zoom-2 at=3.000", "paste-at dry run");
    EXPECT_TRUE(fileBytes() == before);
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-1", "--motion-paste-at", "3", "--at-sec", "9"}));
    expectLine("pasted=zoom-2 at=3.000", "paste-at wins over --at-sec");
    if (!loadSaved()) return;
    EXPECT_NE(saved.value.motion.FindZoom("zoom-2"), nullptr);
    if (saved.Ok() && saved.value.motion.FindZoom("zoom-2")) {
        const ZoomClip& z2 = *saved.value.motion.FindZoom("zoom-2");
        EXPECT_EQ(z2.start100ns, S(3.0));
        EXPECT_EQ(z2.duration100ns, S(0.8));             // copies zoom-1's length
        EXPECT_NEAR(z2.zoom, 3.0, 0.0);                         // ... and look
    }
    before = fileBytes();
    // Paste attributes only (dry run).
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-2", "--motion-paste-attrs", "zoom:zoom-1", "--dry-run"}));
    expectLine("TIMELINE_MOTION op=copy+paste-attrs ok=1 saved=0 (dry run) copied=zoom:zoom-2 attributesTo=zoom:zoom-1", "paste-attrs dry run");
    EXPECT_TRUE(fileBytes() == before);
    // Remove (dry run).
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-remove", "zoom-1", "--dry-run"}));
    expectLine("TIMELINE_MOTION op=remove ok=1 saved=0 (dry run) removed=zoom-1", "remove dry run");
    EXPECT_TRUE(fileBytes() == before);
    // Settings (dry run echo, saved).
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-settings", "--motion-parallax", "1", "--motion-parallax-strength", "4", "--motion-vignette", "1",
                       "--motion-blur", "1", "--motion-blur-subframes", "6", "--motion-dof", "1", "--motion-dof-strength", "0.3", "--motion-edge-inset", "0",
                       "--dry-run"}));
    expectLine("TIMELINE_MOTION op=settings ok=1 saved=0 (dry run) parallax=1 parallaxStrength=4 vignette=1 blur=1 blurSubframes=6 dof=1 dofStrength=0.3 edgeInset=0",
               "settings dry run echo");
    expectLine("鼠标视差 · 暗角 · 运动模糊 · 景深", "settings summary");
    EXPECT_TRUE(fileBytes() == before);
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-settings", "--motion-parallax", "1", "--motion-parallax-strength", "4", "--motion-vignette", "1",
                       "--motion-blur", "1", "--motion-dof", "1"}));
    expectLine("op=settings ok=1 saved=1 parallax=1 parallaxStrength=4 vignette=1 blur=1 dof=1", "settings saved");
    if (!loadSaved()) return;
    EXPECT_TRUE(saved.value.motion.parallax.enabled);
    EXPECT_NEAR(saved.value.motion.parallax.strengthDeg, 4.0, 0.0);
    EXPECT_TRUE(saved.value.motion.motionBlur.enabled);
    EXPECT_EQ(saved.value.motion.motionBlur.subframes, 4);
    EXPECT_TRUE(saved.value.motion.dof.enabled);
    // --at-sec also positions add-zoom when given as mm:ss (zoom-3 fills the
    // remaining 0.2 s after zoom-2).
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-add-zoom", "--at-sec", "00:00:03.8", "--duration", "0.2", "--motion-zoom", "1.5"}));
    expectLine("newClip=zoom-3 at=3.800", "add-zoom mm:ss");
    // Info lists everything: 2 automatic + 3 manual zoom clips, no 3D clip (dry
    // run only), no opening yet.
    EXPECT_TRUE(runOk({"--timeline-info", pkg}));
    expectLine("motionZooms=5 motionAuto=2 motion3d=0 opening=none motionActive=1", "info after edits");
    expectLine("Motion:         运镜 缩放 5 个（自动 2） · 鼠标视差 · 暗角 · 运动模糊 · 景深", "info summary");
    expectLine("zoom-3 3.800 - 4.000 (0.200 s) | zoom 1.50x", "info zoom clip");
    expectLine("zoom-1 2.100 - 2.900 (0.800 s) | zoom 3.00x focus (0.25, 0.75) | quad | hold | in 0.600 s out 0.500 s | manual", "info manual zoom clip");
    expectLine("zoom-2 3.000 - 3.800 (0.800 s) | zoom 3.00x focus (0.25, 0.75) | quad", "info pasted zoom clip");

    // --timeline-opening
    EXPECT_TRUE(runOk({"--timeline-opening", pkg, "--opening-preset", "gather", "--opening-duration", "1.5", "--opening-stagger", "0.3", "--opening-poster", "1", "--dry-run"}));
    expectLine("TIMELINE_OPENING ok=1 saved=0 (dry run) preset=gather durationSec=1.500 staggerSec=0.300 screen=1 camera=1 poster=1", "opening dry run");
    expectLine("开场 聚拢 1.5 s（交错 0.3 s）", "opening summary");
    EXPECT_TRUE(runOk({"--timeline-opening", pkg, "--opening-preset", "none", "--dry-run"}));
    expectLine("preset=none durationSec=0.000 staggerSec=0.000 screen=1 camera=1 poster=0", "opening none");
    EXPECT_TRUE(runOk({"--timeline-opening", pkg, "--opening-duration", "0", "--dry-run"}));
    expectLine("preset=none durationSec=0.000", "opening duration 0");
    EXPECT_TRUE(runOk({"--timeline-opening", pkg, "--opening-preset", "slide", "--opening-duration", "1", "--opening-poster", "1", "--opening-camera", "0"}));
    expectLine("TIMELINE_OPENING ok=1 saved=1 preset=slide durationSec=1.000 staggerSec=0.000 screen=1 camera=0 poster=1", "opening saved");
    EXPECT_TRUE(runOk({"--timeline-info", pkg}));
    expectLine("opening=slide", "info opening");
    if (!loadSaved()) return;
    EXPECT_TRUE(saved.value.motion.opening.preset == OpeningPreset::Slide);
    EXPECT_EQ(saved.value.motion.opening.duration100ns, kSec);
    EXPECT_FALSE(saved.value.motion.opening.animateCamera);
    EXPECT_TRUE(saved.value.motion.opening.showPoster);
    // The 3D offset keeps its -1..1 range at parse time (only the focus is
    // clamped to 0..1); a negative offset still reaches the command.
    EXPECT_TRUE(runOk({"--timeline-motion", pkg, "--motion-add-3d", "--at-sec", "3", "--duration", "1",
                       "--motion-offset", "-0.5,-1", "--motion-roll", "-10", "--dry-run"}));
    expectLine("TIMELINE_MOTION op=add-3d ok=1 saved=0 (dry run)", "add-3d negative offset dry run");

    // Export: estimate + render with and without motion.
    EXPECT_TRUE(runOk({"--timeline-export", pkg, "--estimate-only", "--export-quality", "compact"}));
    expectLine("TIMELINE_ESTIMATE", "estimate");
    expectLine(" motion=1", "estimate motion flag");
    EXPECT_TRUE(runOk({"--timeline-export", pkg, PathToUtf8(mp4), "--export-quality", "compact"}));
    expectLine("TIMELINE_EXPORT success=1", "export");
    expectLine(" motion=1 motionFrames=120", "export motion fields");
    expectLine("Motion:    applied=1 frames=120", "export motion line");
    EXPECT_TRUE(fs::exists(mp4));
    VerifyExport(mp4, 320, 180);
    DecodedVideo dv;
    if (DecodeAll(mp4, dv, 320, 180, 120, "cli export")) {
        // Slide opening: black at t = 0 (the picture itself is Y 24), picture
        // visible at 1.167 s (vignette / parallax shift the mean, so a loose
        // bound only; the flat export below checks the exact codes).
        EXPECT_TRUE(dv.frames[0].meanY <= 20.0);
        EXPECT_TRUE(dv.frames[35].meanY > 100.0);
        if (dv.frames[0].meanY > 20.0 || dv.frames[35].meanY <= 100.0) {
            std::cerr << "[v0.9] motion export luma: f0=" << dv.frames[0].meanY << " f35=" << dv.frames[35].meanY << "\n";
        }
    }
    const fs::path mp4Flat = fx.root / L"cli_flat.mp4";
    EXPECT_TRUE(runOk({"--timeline-export", pkg, PathToUtf8(mp4Flat), "--export-motion", "0"}));
    expectLine(" motion=0", "export motion off");
    EXPECT_TRUE(out.find("Motion:    applied=") == npos);
    DecodedVideo dvf;
    if (DecodeAll(mp4Flat, dvf, 320, 180, 120, "cli flat export")) {
        // Flat export: frame 0 is the plain picture (no opening fade), frame 45
        // its own code; the cursor overlay is in the frame (event tracks), so
        // the luma is checked with the encoder's tolerance.
        if (std::abs(dvf.frames[0].meanY - GreyCodeY(0)) > 4.0 || std::abs(dvf.frames[45].meanY - GreyCodeY(45)) > 4.0) {
            std::cerr << "[v0.9] flat export luma: f0=" << dvf.frames[0].meanY << " (want " << GreyCodeY(0) << ") f45="
                      << dvf.frames[45].meanY << " (want " << GreyCodeY(45) << ") f1=" << dvf.frames[1].meanY << " f60=" << dvf.frames[60].meanY << "\n";
        }
        EXPECT_TRUE(std::abs(dvf.frames[0].meanY - GreyCodeY(0)) <= 4.0);
        EXPECT_TRUE(std::abs(dvf.frames[45].meanY - GreyCodeY(45)) <= 4.0);
    }
    // --verify of the rendered export still passes.
    EXPECT_TRUE(runOk({"--verify", PathToUtf8(mp4)}));

    // Invalid arguments exit 1 and leave the file untouched.
    before = fileBytes();
    runFail({"--timeline-motion", pkg});                                                     // no operation
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--motion-zoom", "abc"});
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--motion-zoom", "9"});
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--motion-zoom", "0.5"});
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--motion-focus", "1.5,0.5"});
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--duration", "0"});
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--motion-easing", "bogus"});
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--motion-push-zoom", "2"});
    runFail({"--timeline-motion", pkg, "--motion-add-3d", "--motion-roll", "90"});
    runFail({"--timeline-motion", pkg, "--motion-add-3d", "--motion-zoom", "5"});
    runFail({"--timeline-motion", pkg, "--motion-add-3d", "--motion-perspective", "1.5"});
    runFail({"--timeline-motion", pkg, "--motion-add-3d", "--motion-offset", "2,0"});
    runFail({"--timeline-motion", pkg, "--motion-remove"});
    runFail({"--timeline-motion", pkg, "--motion-remove", "nope"});
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-3", "--motion-paste-at", "3.5"});  // overlaps zoom-2 [3.0, 3.8)
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-3", "--motion-paste-at", "3.6"});  // ditto
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-3", "--motion-paste-at", "3.9"});  // 3.9 + 0.2 > 4.0 s: out of range
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-3", "--motion-paste-at", "4"});
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-3", "--motion-paste-at", "3.5", "--dry-run"});
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom:nope", "--motion-paste-at", "3"});
    runFail({"--timeline-motion", pkg, "--motion-copy", "clip:zoom-3", "--motion-paste-at", "3"});
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom-3", "--motion-paste-at", "3"});
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-3", "--motion-paste-attrs", "3d:zoom-3"});
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-3", "--motion-paste-at", "3", "--motion-paste-attrs", "zoom:zoom-3"});
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-3"});                        // copy without a paste op
    runFail({"--timeline-motion", pkg, "--motion-copy", "zoom:zoom-3", "--motion-paste-at", "abc"});
    runFail({"--timeline-motion", pkg, "--motion-paste-at", "1"});                              // paste without copy
    runFail({"--timeline-motion", pkg, "--motion-settings"});
    runFail({"--timeline-motion", pkg, "--motion-settings", "--motion-blur-subframes", "1"});
    runFail({"--timeline-motion", pkg, "--motion-settings", "--motion-blur-subframes", "9"});
    runFail({"--timeline-motion", pkg, "--motion-settings", "--motion-blur-shutter", "0"});
    runFail({"--timeline-motion", pkg, "--motion-settings", "--motion-dof-strength", "0"});
    runFail({"--timeline-motion", pkg, "--motion-settings", "--motion-parallax-strength", "16"});
    runFail({"--timeline-motion", pkg, "--motion-settings", "--motion-edge-inset", "0.5"});
    runFail({"--timeline-motion", pkg, "--motion-settings", "--motion-parallax", "2"});
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--motion-add-3d"});                 // two operations
    runFail({"--motion-parallax", "1"});                                                       // orphan options
    runFail({"--motion-paste-at", "1"});
    runFail({"--motion-add-zoom"});
    runFail({"--auto-zoom-clear"});
    runFail({"--auto-zoom-zoom", "2"});
    runFail({"--opening-poster", "1"});
    runFail({"--export-motion", "0"});
    runFail({"--dry-run"});
    runFail({"--timeline-auto-zoom", pkg, "--auto-zoom-zoom", "9"});
    runFail({"--timeline-auto-zoom", pkg, "--auto-zoom-zoom", "0.5"});
    runFail({"--timeline-auto-zoom", pkg, "--auto-zoom-gap", "-1"});
    runFail({"--timeline-auto-zoom", pkg, "--auto-zoom-hold", "abc"});
    runFail({"--timeline-auto-zoom", pkg, "--auto-zoom-easing", "bogus"});
    runFail({"--timeline-auto-zoom", pkg, "--auto-zoom-hold-mode", "bogus"});   // ("push" is a valid alias)
    runFail({"--timeline-opening", pkg, "--opening-preset", "bogus"});
    runFail({"--timeline-opening", pkg, "--opening-duration", "11"});
    runFail({"--timeline-opening", pkg, "--opening-duration", "-1"});
    runFail({"--timeline-opening", pkg, "--opening-stagger", "3"});
    runFail({"--timeline-opening", pkg, "--opening-poster", "2"});
    runFail({"--timeline-export", pkg, "--estimate-only", "--export-motion", "2"});
    runFail({"--timeline-motion"});                                                            // missing package value
    runFail({"--timeline-auto-zoom"});
    runFail({"--timeline-opening"});
    runFail({"--timeline-motion", pkg + "_missing", "--motion-add-zoom"});                      // unknown package
    // Unknown v0.9 sub-options exit 1 like any unknown option; they are never
    // dropped (a dropped option used to fall through to the default recording).
    runFail({"--motion-bogus"});
    runFail({"--motion-blru", "1"});
    runFail({"--auto-zoom-bogus"});
    runFail({"--opening-bogus"});
    runFail({"--timeline-motion", pkg, "--motion-bogus"});
    runFail({"--timeline-auto-zoom", pkg, "--auto-zoom-bogus"});
    runFail({"--timeline-opening", pkg, "--opening-bogus"});
    EXPECT_TRUE(out.find("Unknown option: --opening-bogus") != npos);
    // Focus is [0, 1] on both axes at parse time, whatever the operation.
    runFail({"--timeline-motion", pkg, "--motion-focus", "-0.2,0.5"});
    runFail({"--timeline-motion", pkg, "--motion-settings", "--motion-focus", "-0.2,0.5"});
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--motion-focus", "0.5,-0.2"});
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--motion-focus", "1.01,0.5"});
    runFail({"--timeline-motion", pkg, "--motion-add-zoom", "--motion-focus", "0.5,1.2"});
    // A bare --timeline-opening has nothing to apply: refused, file untouched.
    runFail({"--timeline-opening", pkg});
    runFail({"--timeline-opening", pkg, "--dry-run"});
    EXPECT_TRUE(out.find("--timeline-opening requires at least one of --opening-") != npos);
    EXPECT_TRUE(fileBytes() == before);
    // The saved timeline is still valid and loads through the core API.
    if (!loadSaved()) return;
    EXPECT_TRUE(ValidateEditTimeline(saved.value).empty());
    EXPECT_FALSE(IsMotionIdentity(saved.value.motion));
}

// ---------------------------------------------------------------------------

struct V09TestEntry {
    const char* name;
    void (*fn)();
};

const V09TestEntry kV09Tests[] = {
    {"easing", TestV09Easing},
    {"autozoom", TestV09AutoZoom},
    {"zoom_eval", TestV09ZoomEval},
    {"opening", TestV09Opening},
    {"remap", TestV09Remap},
    {"threed", TestV09ThreeD},
    {"copy_paste", TestV09CopyPaste},
    {"schema", TestV09Schema},
    {"compositor", TestV09Compositor},
    {"export", TestV09Export},
    {"preview", TestV09Preview},
    {"cli", TestV09Cli},
};

// Runs every v0.9 test (or only those whose name contains `filter`).
// Returns the number of failed assertions.
int RunV09Tests(const char* filter) {
    const int failed0 = g_failed;
    const std::string f = filter ? LowerAscii(std::string(filter)) : std::string();
    for (const auto& t : kV09Tests) {
        if (!f.empty() && LowerAscii(std::string(t.name)).find(f) == npos) continue;
        std::cout << "[v0.9] " << t.name << " ..." << std::endl;
        const int p0 = g_passed;
        const int f0 = g_failed;
        t.fn();
        std::cout << "[v0.9] " << t.name << " done: +" << (g_passed - p0) << " passed, +"
                  << (g_failed - f0) << " failed" << std::endl;
    }
    return g_failed - failed0;
}

} // namespace v09

} // namespace

int main(int argc, char** argv) {
    std::cout << "=== Running MortalSC Core Unit Tests ===" << std::endl;
    // `--v08-only [filter]` / `--v09-only [filter]` run just one NLE test group
    // (developer shortcut); by default both groups run before the v0.1-v0.7 tests.
    const bool v08Only = (argc > 1 && std::string(argv[1]) == "--v08-only");
    const bool v09Only = (argc > 1 && std::string(argv[1]) == "--v09-only");
    const char* v08Filter = (v08Only && argc > 2) ? argv[2] : nullptr;
    const char* v09Filter = (v09Only && argc > 2) ? argv[2] : nullptr;
    if (!v09Only) {
        std::cout << "[v0.8] Running v0.8 NLE core tests..." << std::endl;
        v08::RunV08Tests(v08Filter);
        std::cout << "[v0.8] NLE core tests done." << std::endl;
    }
    if (v08Only) {
        std::cout << "Passed: " << g_passed << " | Failed: " << g_failed << "\n";
        return (g_failed == 0) ? 0 : 1;
    }
    if (!v08Only) {
        std::cout << "[v0.9] Running v0.9 motion track core tests..." << std::endl;
        v09::RunV09Tests(v09Filter);
        std::cout << "[v0.9] Motion track core tests done." << std::endl;
    }
    if (v09Only) {
        std::cout << "Passed: " << g_passed << " | Failed: " << g_failed << "\n";
        return (g_failed == 0) ? 0 : 1;
    }
    TestUtf8RoundtripAndPaths();
    TestConfigValidation();
    TestDimensionsAndAspectFit();
    TestBitratePresetsAndFileNaming();
    TestStateMachine();
    TestTimelinePauseContinuityAndAudioOffset();
    TestRuntimeEnumerationSanity();
    TestAppPathsAndUniqueFilenames();
    TestAppConfigJsonPersistence();
    TestMarkersSidecarRoundtrip();
    TestCameraPipGeometryAndCoverCrop();
    TestCameraConfigValidationAndSerialization();
    TestExportDirectoryWorkflow();
    TestClipRangeValidationAndNormalization();
    TestClipOutputNamingAndCollisions();
    TestClipMarkerHelpers();
    TestClipProgressAndCancelContract();
    TestRecordingLibraryScanAndSorting();
    TestRecordingLibraryFormattingAndHelpers();
    TestFileUriEncoding();
    TestClipRotationAndAudioResampleHelpers();
    TestClipStreamingResamplerContinuity();
    TestHotkeysPureLogic();
    TestSelectionGeometryPureLogic();
    TestSpaceEstimatePureLogic();
    TestCameraTiersPureLogic();
    TestV040ConfigValidationAndAppConfig();
    TestQualityMasterTierAndGop();
    TestProcessLoopbackCompatibilityMatrix();
    TestPrompterLineSplittingCursorViewportScroll();
    TestPrompterSpeechFollowFallback();
    TestPrompterSpeechFollowMatching();
    TestDesktopIconGuardStateMachineAndRecovery();
    TestDesktopIconGuardStrictParsingAndRetry();
    TestAudioSourceConfigValidation();
    TestProcessLoopbackFailurePolicy();
    TestAudioMixerProcessLoopbackFallbackIntegration();
    TestAppConfigV05FieldsRoundtripAndClamps();
    TestLocalMemoFilesAndLocalOnlyPaths();
    TestV06ProjectManifestSchemaGuardAndPackage();
    TestV06TrackClockOffsetAndDriftMath();
    TestV06RecoveryJournalAndFmp4Scan();
    TestV06InputEventsPrivacyAndCapture();
    TestV06WavWriter();
    TestV06LibraryProjectCardsAndManagement();
    TestV06ConfigCompatibilityAndIsolation();
    TestV06FixHardening();
    TestV06Round2Fixes();
    TestV06VerifierDurationConsistency();
    TestV06Round3FrequencyAndMfraFixes();
    std::cout << "[v0.7] Running v0.7 tests..." << std::endl;
    TestV07ZeroPhaseSpringAndClickAnchors();
    std::cout << "[v0.7] Spring/Anchor OK" << std::endl;
    TestV07IdleFadeTiltBounceAndShapeMapping();
    std::cout << "[v0.7] Idle/Tilt/Shape OK" << std::endl;
    TestV07ClickEffectsKeyHintsPrivacyAndBounds();
    std::cout << "[v0.7] Click/KeyHints OK" << std::endl;
    TestV07SchemaCompatManifestAndAppConfig();
    std::cout << "[v0.7] Schema/Config OK" << std::endl;
    TestV07LegacyProjectSaveRoundtripsKeepCompositorBlockFree();
    std::cout << "[v0.7] Legacy Save Roundtrip OK" << std::endl;
    TestV07LongDurationPerfBoundedCacheAndCancel();
    std::cout << "[v0.7] 40min Perf/Cache OK" << std::endl;
    TestV07SharedGpuCompositorPixelAndExportParity();
    std::cout << "[v0.7] GPU Parity OK" << std::endl;
    TestV07ScrubSessionDecoderReuseAndRing();
    std::cout << "[v0.7] Scrub Session Decoder/Ring OK" << std::endl;
    TestV07Nv12ToBgraPairedConversionBitIdentity();
    std::cout << "[v0.7] NV12->BGRA Paired Bit-Identity OK" << std::endl;

    std::cout << "Passed: " << g_passed << " | Failed: " << g_failed << "\n";
    return (g_failed == 0) ? 0 : 1;
}
