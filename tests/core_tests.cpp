#include "mortalsc/app_config.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/config.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/logger.h"
#include "mortalsc/markers.h"
#include "mortalsc/state_machine.h"
#include "mortalsc/timeline.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>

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

    std::cout << "Passed: " << g_passed << " | Failed: " << g_failed << "\n";
    return (g_failed == 0) ? 0 : 1;
}
