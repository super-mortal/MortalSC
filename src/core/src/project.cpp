#include "mortalsc/project.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/json_lite.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace mortalsc {

namespace {

std::string ReadAllText(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) {
        return {};
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

bool HasPathTraversal(const std::string& rel) {
    if (rel.empty()) return true;
    const std::filesystem::path p = PathFromUtf8(rel);
    if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) {
        return true;
    }
    for (const auto& part : p) {
        if (part == L"..") {
            return true;
        }
    }
    return false;
}

std::string UtcNowIso8601() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_s(&tm, &now);
    char buf[40];
    std::snprintf(
        buf,
        sizeof(buf),
        "%04d-%02d-%02dT%02d:%02d:%02dZ",
        tm.tm_year + 1900,
        tm.tm_mon + 1,
        tm.tm_mday,
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec);
    return std::string(buf);
}

} // namespace

const char* ToString(ProjectTrackType type) noexcept {
    switch (type) {
        case ProjectTrackType::Screen: return "screen";
        case ProjectTrackType::Camera: return "camera";
        case ProjectTrackType::SystemAudio: return "system_audio";
        case ProjectTrackType::Microphone: return "microphone";
        case ProjectTrackType::MouseEvents: return "mouse_events";
        case ProjectTrackType::KeyEvents: return "key_events";
        case ProjectTrackType::Markers: return "markers";
    }
    return "unknown";
}

bool ParseProjectTrackType(const std::string& text, ProjectTrackType& out) noexcept {
    if (text == "screen" || text == "video") { out = ProjectTrackType::Screen; return true; }
    if (text == "camera") { out = ProjectTrackType::Camera; return true; }
    if (text == "system_audio" || text == "systemAudio" || text == "audio_system") {
        out = ProjectTrackType::SystemAudio;
        return true;
    }
    if (text == "microphone" || text == "mic" || text == "audio_mic") {
        out = ProjectTrackType::Microphone;
        return true;
    }
    if (text == "mouse_events" || text == "mouse" || text == "mouse_trajectory") {
        out = ProjectTrackType::MouseEvents;
        return true;
    }
    if (text == "key_events" || text == "keys" || text == "keyboard") {
        out = ProjectTrackType::KeyEvents;
        return true;
    }
    if (text == "markers") { out = ProjectTrackType::Markers; return true; }
    return false;
}

Result<ProjectManifest> ParseProjectManifestJson(const std::string& jsonText) {
    JsonValue root;
    std::string parseError;
    if (!ParseJson(jsonText, root, &parseError) || !root.IsObject()) {
        return Result<ProjectManifest>::Failure(
            ErrorCode::InvalidArgument,
            "Invalid project.json: " + (parseError.empty() ? std::string("root must be an object") : parseError));
    }

    const JsonValue* schemaVal = root.Find("schemaVersion");
    if (!schemaVal || !schemaVal->IsNumber()) {
        return Result<ProjectManifest>::Failure(
            ErrorCode::InvalidArgument,
            "Invalid project.json: missing numeric schemaVersion.");
    }
    int64_t schema = 0;
    if (!TryNumberToInt64(schemaVal->numberVal, schema)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.17g", schemaVal->numberVal);
        return Result<ProjectManifest>::Failure(
            ErrorCode::InvalidArgument,
            std::string("Invalid project.json: schemaVersion must be an integer, got ") + buf + ".");
    }
    if (schema > kCurrentProjectSchemaVersion) {
        return Result<ProjectManifest>::Failure(
            ErrorCode::SchemaUnsupported,
            "Project was created by a newer MortalSC client (schemaVersion " +
                std::to_string(schema) + " > supported " +
                std::to_string(kCurrentProjectSchemaVersion) + "); overwriting is refused.");
    }
    if (schema < 1) {
        return Result<ProjectManifest>::Failure(
            ErrorCode::InvalidArgument,
            "Invalid project.json: unsupported schemaVersion " + std::to_string(schema) + ".");
    }

    ProjectManifest m{};
    m.schemaVersion = static_cast<int>(schema);
    // Optional fields absent in older v1 manifests get safe defaults.
    m.projectId = root.GetString("projectId", {});
    m.name = root.GetString("name", {});
    m.createdAtUtc = root.GetString("createdAtUtc", {});
    m.createdAtUnixSec = root.GetInt("createdAtUnixSec", 0);
    m.durationSec = root.GetNumber("durationSec", 0.0);
    m.width = static_cast<uint32_t>(std::max<int64_t>(0, root.GetInt("width", 0)));
    m.height = static_cast<uint32_t>(std::max<int64_t>(0, root.GetInt("height", 0)));
    m.fps = static_cast<uint32_t>(std::max<int64_t>(0, root.GetInt("fps", 0)));
    m.videoCodec = root.GetString("videoCodec", "h264");
    m.recovered = root.GetBool("recovered", false);
    m.minimalMode = root.GetBool("minimalMode", false);
    m.keyHintsEnabled = root.GetBool("keyHintsEnabled", false);
    m.recordKeysAndHints = root.GetBool("recordKeysAndHints", m.keyHintsEnabled);
    m.keyHintsEnabled = m.recordKeysAndHints;
    m.mouseTrackEnabled = root.GetBool("mouseTrackEnabled", true);
    m.sourceClientVersion = root.GetString("sourceClientVersion", "0.6.0");

    const JsonValue* compVal = root.Find("compositor");
    if (compVal && compVal->IsObject()) {
        CompositorSettings cs{};
        cs.cursorEnabled = compVal->GetBool("cursorEnabled", cs.cursorEnabled);
        ParseCursorShapeOverride(compVal->GetString("cursorShape", {}), cs.cursorShape);
        cs.cursorScale = static_cast<float>(compVal->GetNumber("cursorScale", cs.cursorScale));
        ParseCursorSmoothPreset(compVal->GetString("smoothPreset", {}), cs.smoothPreset);
        cs.idleHideEnabled = compVal->GetBool("idleHideEnabled", cs.idleHideEnabled);
        cs.idleHideTimeoutSec = static_cast<float>(compVal->GetNumber("idleHideTimeoutSec", cs.idleHideTimeoutSec));
        cs.idleFadeDurationSec = static_cast<float>(compVal->GetNumber("idleFadeDurationSec", cs.idleFadeDurationSec));
        cs.motionTiltEnabled = compVal->GetBool("motionTiltEnabled", cs.motionTiltEnabled);
        cs.clickBounceEnabled = compVal->GetBool("clickBounceEnabled", cs.clickBounceEnabled);
        ParseClickEffectStyle(compVal->GetString("clickEffect", {}), cs.clickEffect);
        ParseRgbHex(compVal->GetString("clickColor", {}), cs.clickColorRgba);
        cs.clickOpacity = static_cast<float>(compVal->GetNumber("clickOpacity", cs.clickOpacity));
        cs.clickRadiusPx = static_cast<float>(compVal->GetNumber("clickRadiusPx", cs.clickRadiusPx));
        cs.keyHintsVisible = compVal->GetBool("keyHintsVisible", cs.keyHintsVisible);
        cs.keyHintFontSize = static_cast<float>(compVal->GetNumber("keyHintFontSize", cs.keyHintFontSize));
        cs.keyHintOpacity = static_cast<float>(compVal->GetNumber("keyHintOpacity", cs.keyHintOpacity));
        ParseKeyHintPosition(compVal->GetString("keyHintPosition", {}), cs.keyHintPosition);
        cs.forceCursorOnBakedTrack = compVal->GetBool("forceCursorOnBakedTrack", cs.forceCursorOnBakedTrack);
        m.compositor = SanitizeCompositorSettings(cs);
        m.hasCompositorSettings = true;
    } else {
        m.compositor = SanitizeCompositorSettings(CompositorSettings{});
        m.hasCompositorSettings = false;
    }

    const JsonValue* tracksVal = root.Find("tracks");
    if (tracksVal && tracksVal->IsArray()) {
        for (const auto& tv : tracksVal->arrayVal) {
            if (!tv.IsObject()) continue;
            ProjectTrack t{};
            t.id = tv.GetString("id", {});
            ProjectTrackType type{};
            if (!ParseProjectTrackType(tv.GetString("type", {}), type)) {
                // Forward-compatible: unknown track types are retained as markers-like
                // non-video tracks only if type string is empty? Reject malformed types.
                return Result<ProjectManifest>::Failure(
                    ErrorCode::InvalidArgument,
                    "Invalid project.json: unknown track type '" + tv.GetString("type", {}) + "'.");
            }
            t.type = type;
            t.path = tv.GetString("path", {});
            if (t.path.empty() || HasPathTraversal(t.path)) {
                return Result<ProjectManifest>::Failure(
                    ErrorCode::InvalidArgument,
                    "Invalid project.json: unsafe or empty track path.");
            }
            t.codec = tv.GetString("codec", {});
            t.width = static_cast<uint32_t>(std::max<int64_t>(0, tv.GetInt("width", 0)));
            t.height = static_cast<uint32_t>(std::max<int64_t>(0, tv.GetInt("height", 0)));
            t.fps = tv.GetNumber("fps", 0.0);
            t.sampleRate = static_cast<uint32_t>(std::max<int64_t>(0, tv.GetInt("sampleRate", 0)));
            t.channels = static_cast<uint32_t>(std::max<int64_t>(0, tv.GetInt("channels", 0)));
            t.sourceTimeScale = tv.GetNumber("sourceTimeScale", 1.0);
            if (!(t.sourceTimeScale > 0.0)) {
                t.sourceTimeScale = 1.0;
            }
            t.offset100ns = tv.GetInt("offset100ns", 0);
            t.cursorMode = tv.GetString("cursorMode", {});
            t.captureOriginX = static_cast<int32_t>(tv.GetInt("captureOriginX", 0));
            t.captureOriginY = static_cast<int32_t>(tv.GetInt("captureOriginY", 0));
            t.captureWidth = static_cast<uint32_t>(std::max<int64_t>(0, tv.GetInt("captureWidth", 0)));
            t.captureHeight = static_cast<uint32_t>(std::max<int64_t>(0, tv.GetInt("captureHeight", 0)));
            const bool hasCapKeys =
                tv.Find("captureOriginX") != nullptr ||
                tv.Find("captureOriginY") != nullptr ||
                tv.Find("captureWidth") != nullptr ||
                tv.Find("captureHeight") != nullptr;
            t.hasCaptureMetadata = hasCapKeys && (t.captureWidth > 0 && t.captureHeight > 0);
            t.pipPosition = tv.GetString("pipPosition", {});
            t.pipSize = tv.GetString("pipSize", {});
            t.pipMirror = tv.GetBool("pipMirror", false);
            t.enabled = tv.GetBool("enabled", true);
            m.tracks.push_back(std::move(t));
        }
    }

    const JsonValue* markersVal = root.Find("markers");
    if (markersVal && markersVal->IsArray()) {
        for (const auto& mv : markersVal->arrayVal) {
            if (!mv.IsObject()) continue;
            ProjectMarker mk{};
            mk.timeMs = mv.GetInt("timeMs", 0);
            mk.label = mv.GetString("label", {});
            m.markers.push_back(std::move(mk));
        }
    }

    return Result<ProjectManifest>::Success(std::move(m));
}

std::string SerializeProjectManifestJson(const ProjectManifest& manifest) {
    JsonValue root = JsonValue::MakeObject();
    root["schemaVersion"] = JsonValue::MakeNumber(manifest.schemaVersion);
    root["projectId"] = JsonValue::MakeString(manifest.projectId);
    root["name"] = JsonValue::MakeString(manifest.name);
    root["createdAtUtc"] = JsonValue::MakeString(manifest.createdAtUtc.empty() ? UtcNowIso8601() : manifest.createdAtUtc);
    root["createdAtUnixSec"] = JsonValue::MakeNumber(static_cast<double>(manifest.createdAtUnixSec));
    root["durationSec"] = JsonValue::MakeNumber(manifest.durationSec);
    root["width"] = JsonValue::MakeNumber(static_cast<double>(manifest.width));
    root["height"] = JsonValue::MakeNumber(static_cast<double>(manifest.height));
    root["fps"] = JsonValue::MakeNumber(static_cast<double>(manifest.fps));
    root["videoCodec"] = JsonValue::MakeString(manifest.videoCodec);
    root["recovered"] = JsonValue::MakeBool(manifest.recovered);
    root["minimalMode"] = JsonValue::MakeBool(manifest.minimalMode);
    root["keyHintsEnabled"] = JsonValue::MakeBool(manifest.keyHintsEnabled || manifest.recordKeysAndHints);
    root["recordKeysAndHints"] = JsonValue::MakeBool(manifest.recordKeysAndHints);
    root["mouseTrackEnabled"] = JsonValue::MakeBool(manifest.mouseTrackEnabled);
    root["sourceClientVersion"] = JsonValue::MakeString(manifest.sourceClientVersion);

    // The compositor block is persisted only when the project explicitly saved
    // v0.7 settings (new v0.7 recordings or an explicit UI/CLI enable). Legacy
    // v0.6 projects parse with hasCompositorSettings == false, and every
    // Read -> Save roundtrip (rename, crash recovery, derived projects) must keep
    // them block-free so ResolveEffectiveProjectCompositor still applies the
    // conservative "cursor/click OFF + notice" default instead of silently
    // persisting the enabled defaults as if the user had saved them.
    if (manifest.hasCompositorSettings) {
        const CompositorSettings cs = SanitizeCompositorSettings(manifest.compositor);
        JsonValue cj = JsonValue::MakeObject();
        cj["cursorEnabled"] = JsonValue::MakeBool(cs.cursorEnabled);
        cj["cursorShape"] = JsonValue::MakeString(ToString(cs.cursorShape));
        cj["cursorScale"] = JsonValue::MakeNumber(cs.cursorScale);
        cj["smoothPreset"] = JsonValue::MakeString(ToString(cs.smoothPreset));
        cj["idleHideEnabled"] = JsonValue::MakeBool(cs.idleHideEnabled);
        cj["idleHideTimeoutSec"] = JsonValue::MakeNumber(cs.idleHideTimeoutSec);
        cj["idleFadeDurationSec"] = JsonValue::MakeNumber(cs.idleFadeDurationSec);
        cj["motionTiltEnabled"] = JsonValue::MakeBool(cs.motionTiltEnabled);
        cj["clickBounceEnabled"] = JsonValue::MakeBool(cs.clickBounceEnabled);
        cj["clickEffect"] = JsonValue::MakeString(ToString(cs.clickEffect));
        cj["clickColor"] = JsonValue::MakeString(FormatRgbHex(cs.clickColorRgba));
        cj["clickOpacity"] = JsonValue::MakeNumber(cs.clickOpacity);
        cj["clickRadiusPx"] = JsonValue::MakeNumber(cs.clickRadiusPx);
        cj["keyHintsVisible"] = JsonValue::MakeBool(cs.keyHintsVisible);
        cj["keyHintFontSize"] = JsonValue::MakeNumber(cs.keyHintFontSize);
        cj["keyHintOpacity"] = JsonValue::MakeNumber(cs.keyHintOpacity);
        cj["keyHintPosition"] = JsonValue::MakeString(ToString(cs.keyHintPosition));
        cj["forceCursorOnBakedTrack"] = JsonValue::MakeBool(cs.forceCursorOnBakedTrack);
        root["compositor"] = std::move(cj);
    }

    JsonValue tracks = JsonValue::MakeArray();
    for (const auto& t : manifest.tracks) {
        JsonValue tj = JsonValue::MakeObject();
        tj["id"] = JsonValue::MakeString(t.id);
        tj["type"] = JsonValue::MakeString(ToString(t.type));
        tj["path"] = JsonValue::MakeString(t.path);
        tj["codec"] = JsonValue::MakeString(t.codec);
        tj["width"] = JsonValue::MakeNumber(static_cast<double>(t.width));
        tj["height"] = JsonValue::MakeNumber(static_cast<double>(t.height));
        tj["fps"] = JsonValue::MakeNumber(t.fps);
        tj["sampleRate"] = JsonValue::MakeNumber(static_cast<double>(t.sampleRate));
        tj["channels"] = JsonValue::MakeNumber(static_cast<double>(t.channels));
        tj["sourceTimeScale"] = JsonValue::MakeNumber(t.sourceTimeScale);
        tj["offset100ns"] = JsonValue::MakeNumber(static_cast<double>(t.offset100ns));
        tj["cursorMode"] = JsonValue::MakeString(t.cursorMode);
        if (t.type == ProjectTrackType::Screen &&
            (t.hasCaptureMetadata || t.captureOriginX != 0 || t.captureOriginY != 0 || t.captureWidth != 0 || t.captureHeight != 0)) {
            tj["captureOriginX"] = JsonValue::MakeNumber(static_cast<double>(t.captureOriginX));
            tj["captureOriginY"] = JsonValue::MakeNumber(static_cast<double>(t.captureOriginY));
            tj["captureWidth"] = JsonValue::MakeNumber(static_cast<double>(t.captureWidth));
            tj["captureHeight"] = JsonValue::MakeNumber(static_cast<double>(t.captureHeight));
        }
        tj["pipPosition"] = JsonValue::MakeString(t.pipPosition);
        tj["pipSize"] = JsonValue::MakeString(t.pipSize);
        tj["pipMirror"] = JsonValue::MakeBool(t.pipMirror);
        tj["enabled"] = JsonValue::MakeBool(t.enabled);
        tracks.Push(std::move(tj));
    }
    root["tracks"] = std::move(tracks);

    JsonValue markers = JsonValue::MakeArray();
    for (const auto& mk : manifest.markers) {
        JsonValue mj = JsonValue::MakeObject();
        mj["timeMs"] = JsonValue::MakeNumber(static_cast<double>(mk.timeMs));
        mj["label"] = JsonValue::MakeString(mk.label);
        markers.Push(std::move(mj));
    }
    root["markers"] = std::move(markers);
    return SerializeJson(root, 2);
}

Result<ProjectManifest> ReadProjectManifest(const std::string& projectDirOrManifestPathUtf8) {
    if (projectDirOrManifestPathUtf8.empty()) {
        return Result<ProjectManifest>::Failure(ErrorCode::InvalidArgument, "Project path is empty.");
    }
    const std::filesystem::path input = PathFromUtf8(projectDirOrManifestPathUtf8);
    std::error_code ec;
    std::filesystem::path manifestPath = input;
    if (std::filesystem::is_directory(input, ec)) {
        manifestPath = input / L"project.json";
    } else if (!std::filesystem::exists(input, ec)) {
        std::filesystem::path asDir = input / L"project.json";
        if (std::filesystem::exists(asDir, ec)) {
            manifestPath = asDir;
        }
    }
    if (!std::filesystem::exists(manifestPath, ec) || !std::filesystem::is_regular_file(manifestPath, ec)) {
        return Result<ProjectManifest>::Failure(
            ErrorCode::IoError,
            "project.json not found: " + PathToUtf8(manifestPath));
    }
    const std::string text = ReadAllText(manifestPath);
    if (text.empty()) {
        return Result<ProjectManifest>::Failure(
            ErrorCode::InvalidArgument,
            "project.json is empty or unreadable.");
    }
    return ParseProjectManifestJson(text);
}

ErrorInfo SaveProjectManifest(
    const std::string& projectDirUtf8,
    const ProjectManifest& manifest,
    bool allowOverwrite)
{
    if (projectDirUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Project directory path is empty.");
    }
    if (manifest.schemaVersion > kCurrentProjectSchemaVersion) {
        return ErrorInfo::Make(
            ErrorCode::SchemaUnsupported,
            "Refusing to write a project.json with a newer schemaVersion than this client supports.");
    }
    if (manifest.schemaVersion != kCurrentProjectSchemaVersion) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "Project manifest schemaVersion must be " + std::to_string(kCurrentProjectSchemaVersion) + ".");
    }

    const std::filesystem::path dir = PathFromUtf8(projectDirUtf8);
    const std::filesystem::path manifestPath = dir / L"project.json";
    std::error_code ec;
    if (std::filesystem::exists(manifestPath, ec)) {
        if (!allowOverwrite) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "project.json already exists.");
        }
        // Critical forward guard: never let an older client overwrite a newer project.
        auto existing = ReadProjectManifest(PathToUtf8(manifestPath));
        if (!existing.Ok()) {
            if (existing.error.code == ErrorCode::SchemaUnsupported) {
                return existing.error;
            }
            return ErrorInfo::Make(
                ErrorCode::InvalidArgument,
                "Existing project.json is invalid; refusing to overwrite: " + existing.error.message);
        }
    }

    ErrorInfo dirErr = EnsureDirectoryExists(projectDirUtf8);
    if (!dirErr.Ok()) {
        return dirErr;
    }
    // Atomic write: write temp file then replace project.json so an interrupted
    // save never leaves a truncated manifest behind.
    const std::filesystem::path tmpPath = dir / L"project.json.tmp";
    ErrorInfo writeErr = WriteLocalTextFileUtf8(PathToUtf8(tmpPath), SerializeProjectManifestJson(manifest));
    if (!writeErr.Ok()) {
        std::error_code rmEc;
        std::filesystem::remove(tmpPath, rmEc);
        return writeErr;
    }
    ErrorInfo repErr = ReplaceFileAtomically(PathToUtf8(tmpPath), PathToUtf8(manifestPath));
    if (!repErr.Ok()) {
        std::error_code rmEc;
        std::filesystem::remove(tmpPath, rmEc);
        return repErr;
    }
    return ErrorInfo::Success();
}

ErrorInfo CreateProjectLayout(const std::string& projectDirUtf8) {
    ErrorInfo err = EnsureDirectoryExists(projectDirUtf8);
    if (!err.Ok()) return err;
    err = EnsureDirectoryExists(PathToUtf8(PathFromUtf8(projectDirUtf8) / L"tracks"));
    if (!err.Ok()) return err;
    return EnsureDirectoryExists(PathToUtf8(PathFromUtf8(projectDirUtf8) / L"events"));
}

Result<ProjectManifest> OpenProjectPackage(const std::string& projectDirUtf8) {
    auto manifestRes = ReadProjectManifest(projectDirUtf8);
    if (!manifestRes.Ok()) {
        return manifestRes;
    }
    const std::filesystem::path dir = PathFromUtf8(projectDirUtf8);
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return Result<ProjectManifest>::Failure(
            ErrorCode::IoError, "Project package directory does not exist: " + projectDirUtf8);
    }
    for (const auto& track : manifestRes.value.tracks) {
        if (!track.enabled) continue;
        const std::filesystem::path tp = dir / PathFromUtf8(track.path);
        if (!std::filesystem::exists(tp, ec)) {
            return Result<ProjectManifest>::Failure(
                ErrorCode::IoError,
                "Project track missing: " + track.path);
        }
    }
    return manifestRes;
}

ErrorInfo PackProjectPackage(const std::string& stagingDirUtf8, const std::string& finalDirUtf8) {
    const std::filesystem::path staging = PathFromUtf8(stagingDirUtf8);
    const std::filesystem::path finalPath = PathFromUtf8(finalDirUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(staging, ec) || !std::filesystem::is_directory(staging, ec)) {
        return ErrorInfo::Make(ErrorCode::IoError, "Project staging directory does not exist: " + stagingDirUtf8);
    }
    if (std::filesystem::exists(finalPath, ec)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Final project path already exists: " + finalDirUtf8);
    }
    if (finalPath.has_parent_path()) {
        std::filesystem::create_directories(finalPath.parent_path(), ec);
        if (ec) {
            return ErrorInfo::Make(ErrorCode::IoError, "Failed to create project parent directory: " + ec.message());
        }
    }
    std::filesystem::rename(staging, finalPath, ec);
    if (ec) {
        return ErrorInfo::Make(ErrorCode::IoError, "Failed to finalize project package: " + ec.message());
    }
    return ErrorInfo::Success();
}

ErrorInfo RenameProjectPackage(const std::string& projectDirUtf8, const std::string& newNameUtf8) {
    if (projectDirUtf8.empty() || newNameUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Project path or new name is empty.");
    }
    const std::filesystem::path oldPath = PathFromUtf8(projectDirUtf8);
    std::filesystem::path target;
    bool targetIsPackagePath = newNameUtf8.find('\\') != std::string::npos ||
                               newNameUtf8.find('/') != std::string::npos ||
                               (newNameUtf8.size() >= 9 &&
                                newNameUtf8.substr(newNameUtf8.size() - 9) == ".mortalsc");
    if (targetIsPackagePath) {
        target = PathFromUtf8(newNameUtf8);
        if (target.extension() != L".mortalsc") {
            target += L".mortalsc";
        }
        // Defensive internal validation: a rename must stay within the current
        // package's parent directory and never accept a bare "."/".." name.
        const std::wstring fileName = target.filename().wstring();
        const std::wstring stem = target.stem().wstring();
        if (fileName.empty() || stem.empty() || stem == L"." || stem == L".." ||
            target.parent_path().lexically_normal() != oldPath.parent_path().lexically_normal()) {
            return ErrorInfo::Make(
                ErrorCode::InvalidArgument,
                "Project rename target must be a file name in the same directory as the source package.");
        }
    } else {
        const std::filesystem::path namePath = PathFromUtf8(newNameUtf8);
        const std::wstring fileName = namePath.filename().wstring();
        const std::wstring stem = namePath.stem().wstring();
        if (fileName.empty() || stem.empty() || stem == L"." || stem == L".." ||
            namePath.has_parent_path() || namePath.has_root_name()) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid project name.");
        }
        target = oldPath.parent_path() / (namePath.wstring() + L".mortalsc");
    }
    std::error_code ec;
    if (!std::filesystem::exists(oldPath, ec) || !std::filesystem::is_directory(oldPath, ec)) {
        return ErrorInfo::Make(ErrorCode::IoError, "Project package not found: " + projectDirUtf8);
    }
    if (std::filesystem::exists(target, ec)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Target project name already exists.");
    }
    std::filesystem::rename(oldPath, target, ec);
    if (ec) {
        return ErrorInfo::Make(ErrorCode::IoError, "Failed to rename project package: " + ec.message());
    }
    auto manifestRes = ReadProjectManifest(PathToUtf8(target));
    if (manifestRes.Ok()) {
        ProjectManifest m = manifestRes.value;
        m.name = PathToUtf8(target.stem());
        SaveProjectManifest(PathToUtf8(target), m, true);
    }
    return ErrorInfo::Success();
}

void UpsertProjectTrack(ProjectManifest& manifest, const ProjectTrack& track) {
    for (auto& existing : manifest.tracks) {
        if (existing.id == track.id) {
            existing = track;
            return;
        }
    }
    manifest.tracks.push_back(track);
}

const ProjectTrack* FindProjectTrack(const ProjectManifest& manifest, ProjectTrackType type) {
    for (const auto& t : manifest.tracks) {
        if (t.type == type) {
            return &t;
        }
    }
    return nullptr;
}

bool ScreenTrackHasCaptureMetadata(const ProjectManifest& manifest) noexcept {
    const ProjectTrack* screen = FindProjectTrack(manifest, ProjectTrackType::Screen);
    if (!screen) return false;
    return screen->hasCaptureMetadata || (screen->captureWidth > 0 && screen->captureHeight > 0);
}

ResolvedProjectCompositor ResolveEffectiveProjectCompositor(
    const ProjectManifest& manifest,
    const CompositorSettings* explicitOverride,
    const CompositorSettings* appDefaults)
{
    ResolvedProjectCompositor out{};
    const bool hasCap = ScreenTrackHasCaptureMetadata(manifest);
    out.legacyCaptureMetadataMissing = !hasCap;

    if (explicitOverride != nullptr) {
        out.settings = SanitizeCompositorSettings(*explicitOverride);
        if (!hasCap && (out.settings.cursorEnabled || out.settings.clickEffect != ClickEffectStyle::None)) {
            out.notice = "旧版工程缺少采集区域元数据，当前已按手动设置启用后期光标/点击，若原录制为区域、窗口、多屏或缩放输出，位置可能存在偏移。";
        }
        return out;
    }

    if (manifest.hasCompositorSettings) {
        out.settings = SanitizeCompositorSettings(manifest.compositor);
        if (!hasCap && (out.settings.cursorEnabled || out.settings.clickEffect != ClickEffectStyle::None)) {
            out.notice = "旧版工程缺少采集区域元数据，当前沿用工程已保存的后期光标/点击设置，若原录制为区域、窗口、多屏或缩放输出，位置可能存在偏移。";
        }
        return out;
    }

    // No explicit override and no saved v0.7 compositor block in manifest.
    out.settings = SanitizeCompositorSettings(appDefaults ? *appDefaults : manifest.compositor);
    if (!hasCap) {
        out.settings.cursorEnabled = false;
        out.settings.clickEffect = ClickEffectStyle::None;
        out.notice = "旧版工程缺少采集区域元数据，已默认关闭后期光标/点击以避免位置偏移；可在合成面板或通过 CLI 参数手动开启。";
    }
    return out;
}

std::string ResolveProjectOutputDirectory(
    const std::string& requestedPathUtf8,
    const std::string& defaultDirUtf8)
{
    std::filesystem::path baseDir = defaultDirUtf8.empty()
        ? std::filesystem::current_path()
        : PathFromUtf8(defaultDirUtf8);
    if (requestedPathUtf8.empty()) {
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &now);
        char buf[64];
        std::snprintf(
            buf,
            sizeof(buf),
            "MortalSC_%04d-%02d-%02d_%02d-%02d-%02d.mortalsc",
            tm.tm_year + 1900,
            tm.tm_mon + 1,
            tm.tm_mday,
            tm.tm_hour,
            tm.tm_min,
            tm.tm_sec);
        baseDir /= buf;
        return PathToUtf8(baseDir);
    }

    const bool trailingSep = requestedPathUtf8.back() == '/' || requestedPathUtf8.back() == '\\';
    std::filesystem::path p = PathFromUtf8(requestedPathUtf8);
    std::error_code ec;
    if (trailingSep || std::filesystem::is_directory(p, ec)) {
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &now);
        char buf[64];
        std::snprintf(
            buf,
            sizeof(buf),
            "MortalSC_%04d-%02d-%02d_%02d-%02d-%02d.mortalsc",
            tm.tm_year + 1900,
            tm.tm_mon + 1,
            tm.tm_mday,
            tm.tm_hour,
            tm.tm_min,
            tm.tm_sec);
        return PathToUtf8(p / buf);
    }

    std::wstring ext = p.extension().wstring();
    std::wstring lower = ext;
    for (auto& ch : lower) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    if (lower != L".mortalsc") {
        p.replace_extension(L".mortalsc");
    }
    return PathToUtf8(p);
}

} // namespace mortalsc
