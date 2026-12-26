#include "mortalsc/app_config.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/audio_mixer.h"
#include "mortalsc/camera_tiers.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/config.h"
#include "mortalsc/desktop_guard.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/feature_support.h"
#include "mortalsc/file_uri.h"
#include "mortalsc/prompter.h"
#include "mortalsc/hotkeys.h"
#include "mortalsc/logger.h"
#include "mortalsc/markers.h"
#include "mortalsc/recording_library.h"
#include "mortalsc/selection_geometry.h"
#include "mortalsc/space_estimate.h"
#include "mortalsc/state_machine.h"
#include "mortalsc/timeline.h"
#include "mortalsc/types.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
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
#define EXPECT_EQ(a, b) Check(((a) == (b)), #a " == " #b, __FILE__, __LINE__)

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
} // namespace

int main() {
    std::cout << "=== Running MortalSC Core Unit Tests ===\n";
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

    std::cout << "Passed: " << g_passed << " | Failed: " << g_failed << "\n";
    return (g_failed == 0) ? 0 : 1;
}
