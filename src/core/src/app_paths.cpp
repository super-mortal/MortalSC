#include "mortalsc/app_paths.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace mortalsc {

namespace {

std::string QueryKnownFolderUtf8(REFKNOWNFOLDERID folderId) {
    PWSTR rawPath = nullptr;
    HRESULT hr = SHGetKnownFolderPath(folderId, KF_FLAG_CREATE, nullptr, &rawPath);
    if (FAILED(hr) || !rawPath) {
        // Retry without KF_FLAG_CREATE in case read-only query succeeds
        hr = SHGetKnownFolderPath(folderId, 0, nullptr, &rawPath);
    }
    if (SUCCEEDED(hr) && rawPath) {
        std::string result = WideToUtf8(rawPath);
        CoTaskMemFree(rawPath);
        return result;
    }
    return {};
}

std::tm GetNowLocalTm() {
    std::time_t now = std::time(nullptr);
    std::tm tmVal{};
    localtime_s(&tmVal, &now);
    return tmVal;
}

// Optional automation/test isolation override: redirects profile-derived config,
// logs and default videos under a temporary directory without touching the real user profile.
std::string GetProfileRootOverrideUtf8() {
    DWORD needed = GetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", nullptr, 0);
    if (needed == 0) {
        return {};
    }
    std::wstring buf(needed, L'\0');
    DWORD len = GetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", buf.data(), needed);
    if (len == 0 || len >= needed) {
        return {};
    }
    buf.resize(len);
    return PathToUtf8(PathFromUtf8(WideToUtf8(buf)));
}

} // namespace

std::string GetUserProfileDirUtf8() {
    const std::string overrideDir = GetProfileRootOverrideUtf8();
    if (!overrideDir.empty()) {
        return overrideDir;
    }
    std::string dir = QueryKnownFolderUtf8(FOLDERID_Profile);
    if (!dir.empty()) {
        return dir;
    }
    wchar_t buf[MAX_PATH]{};
    DWORD len = GetEnvironmentVariableW(L"USERPROFILE", buf, static_cast<DWORD>(std::size(buf)));
    if (len > 0 && len < std::size(buf)) {
        return WideToUtf8(std::wstring_view(buf, len));
    }
    return PathToUtf8(std::filesystem::current_path());
}

std::string GetConfigDirUtf8() {
    std::filesystem::path p = PathFromUtf8(GetUserProfileDirUtf8()) / L".mortalsc";
    return PathToUtf8(p);
}

std::string GetConfigFilePathUtf8() {
    std::filesystem::path p = PathFromUtf8(GetConfigDirUtf8()) / L"config.json";
    return PathToUtf8(p);
}

std::string GetLogsDirUtf8() {
    std::filesystem::path p = PathFromUtf8(GetConfigDirUtf8()) / L"logs";
    return PathToUtf8(p);
}

std::string GetMediaCacheDirUtf8() {
    std::filesystem::path p = PathFromUtf8(GetConfigDirUtf8()) / L"cache";
    return PathToUtf8(p);
}

std::string GetMemoFilePathUtf8() {
    std::filesystem::path p = PathFromUtf8(GetConfigDirUtf8()) / L"memo.txt";
    return PathToUtf8(p);
}

std::string GetPrompterFilePathUtf8() {
    std::filesystem::path p = PathFromUtf8(GetConfigDirUtf8()) / L"prompter.txt";
    return PathToUtf8(p);
}

std::string GetRecoveryDirUtf8() {
    std::filesystem::path p = PathFromUtf8(GetConfigDirUtf8()) / L"recovery";
    return PathToUtf8(p);
}

std::string GetDesktopGuardMarkerPathUtf8() {
    std::filesystem::path p = PathFromUtf8(GetConfigDirUtf8()) / L"desktop_guard.json";
    return PathToUtf8(p);
}

Result<std::string> ReadLocalTextFileUtf8(const std::string& pathUtf8) {
    if (pathUtf8.empty()) {
        return Result<std::string>::Success(std::string());
    }
    std::ifstream ifs(PathFromUtf8(pathUtf8), std::ios::binary);
    if (!ifs.is_open()) {
        return Result<std::string>::Success(std::string());
    }
    std::ostringstream buffer;
    buffer << ifs.rdbuf();
    return Result<std::string>::Success(buffer.str());
}

ErrorInfo WriteLocalTextFileUtf8(const std::string& pathUtf8, const std::string& contentUtf8) {
    if (pathUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Local text file path is empty.");
    }
    const std::filesystem::path filePath = PathFromUtf8(pathUtf8);
    if (filePath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(filePath.parent_path()));
        if (!dirErr.Ok()) {
            return dirErr;
        }
    }
    const std::filesystem::path tmpPath = filePath.wstring() + L".tmp";
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return ErrorInfo::Make(ErrorCode::IoError, "Failed to open local text file for writing.");
        }
        ofs.write(contentUtf8.data(), static_cast<std::streamsize>(contentUtf8.size()));
        ofs.flush();
        if (!ofs.good()) {
            return ErrorInfo::Make(ErrorCode::IoError, "Failed to write local text file.");
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmpPath, filePath, ec);
    if (ec) {
        std::filesystem::copy_file(tmpPath, filePath, std::filesystem::copy_options::overwrite_existing, ec);
        std::error_code rmEc;
        std::filesystem::remove(tmpPath, rmEc);
        if (ec) {
            return ErrorInfo::Make(ErrorCode::IoError, "Failed to replace local text file: " + ec.message());
        }
    }
    return ErrorInfo::Success();
}

std::string GetDefaultVideosDirUtf8() {
    const std::string overrideDir = GetProfileRootOverrideUtf8();
    if (!overrideDir.empty()) {
        return PathToUtf8(PathFromUtf8(overrideDir) / L"Videos" / L"MortalSC");
    }
    std::string videos = QueryKnownFolderUtf8(FOLDERID_Videos);
    if (videos.empty()) {
        std::filesystem::path fallback = PathFromUtf8(GetUserProfileDirUtf8()) / L"Videos";
        videos = PathToUtf8(fallback);
    }
    std::filesystem::path p = PathFromUtf8(videos) / L"MortalSC";
    return PathToUtf8(p);
}

ErrorInfo EnsureDirectoryExists(const std::string& dirUtf8) {
    if (dirUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Directory path is empty.");
    }
    std::error_code ec;
    const std::filesystem::path dirPath = PathFromUtf8(dirUtf8);
    if (std::filesystem::exists(dirPath, ec)) {
        if (std::filesystem::is_directory(dirPath, ec)) {
            return ErrorInfo::Success();
        }
        return ErrorInfo::Make(ErrorCode::IoError, "Target path exists and is not a directory: " + dirUtf8);
    }
    std::filesystem::create_directories(dirPath, ec);
    if (ec) {
        return ErrorInfo::Make(ErrorCode::IoError, "Failed to create directory: " + dirUtf8 + " (" + ec.message() + ")");
    }
    return ErrorInfo::Success();
}

ErrorInfo CheckDirectoryWritable(const std::string& dirUtf8) {
    ErrorInfo err = EnsureDirectoryExists(dirUtf8);
    if (!err.Ok()) {
        return err;
    }

    const std::filesystem::path dirPath = PathFromUtf8(dirUtf8);
    const std::wstring probeName = L".mortalsc_write_probe_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                                   std::to_wstring(GetTickCount64()) + L".tmp";
    const std::filesystem::path probePath = dirPath / probeName;

    {
        std::ofstream ofs(probePath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return ErrorInfo::Make(ErrorCode::IoError, "Directory is not writable: " + dirUtf8);
        }
        ofs.write("ok", 2);
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::error_code ec;
            std::filesystem::remove(probePath, ec);
            return ErrorInfo::Make(ErrorCode::IoError, "Write verification failed in directory: " + dirUtf8);
        }
    }

    std::error_code ec;
    std::filesystem::remove(probePath, ec);
    return ErrorInfo::Success();
}

std::string BuildTimestampedRecordingFilename(const std::tm& localTime) {
    char buf[64];
    std::snprintf(
        buf,
        sizeof(buf),
        "MortalSC_%04d-%02d-%02d_%02d-%02d-%02d.mp4",
        localTime.tm_year + 1900,
        localTime.tm_mon + 1,
        localTime.tm_mday,
        localTime.tm_hour,
        localTime.tm_min,
        localTime.tm_sec);
    return std::string(buf);
}

std::string BuildUniqueRecordingFilePath(
    const std::string& dirUtf8,
    const std::tm* timeOverride)
{
    const std::tm tmVal = timeOverride ? *timeOverride : GetNowLocalTm();
    const std::string baseFilename = BuildTimestampedRecordingFilename(tmVal);
    const std::filesystem::path dirPath = dirUtf8.empty()
        ? PathFromUtf8(GetDefaultVideosDirUtf8())
        : PathFromUtf8(dirUtf8);

    std::filesystem::path candidate = dirPath / PathFromUtf8(baseFilename);
    std::error_code ec;
    if (!std::filesystem::exists(candidate, ec)) {
        return PathToUtf8(candidate);
    }

    const std::wstring stem = candidate.stem().wstring();
    const std::wstring ext = candidate.extension().wstring();
    for (int suffix = 2; suffix <= 9999; ++suffix) {
        std::filesystem::path nextCandidate = dirPath / (stem + L"_" + std::to_wstring(suffix) + ext);
        if (!std::filesystem::exists(nextCandidate, ec)) {
            return PathToUtf8(nextCandidate);
        }
    }
    return PathToUtf8(candidate);
}

ErrorInfo ReplaceFileAtomically(const std::string& tempPathUtf8, const std::string& destPathUtf8) {
    if (tempPathUtf8.empty() || destPathUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Atomic replace path is empty.");
    }
    const std::filesystem::path temp = PathFromUtf8(tempPathUtf8);
    const std::filesystem::path dest = PathFromUtf8(destPathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(temp, ec) || ec) {
        return ErrorInfo::Make(ErrorCode::IoError, "Temporary file does not exist: " + tempPathUtf8);
    }
    if (dest.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(dest.parent_path()));
        if (!dirErr.Ok()) return dirErr;
    }
    const bool destExists = std::filesystem::exists(dest, ec);
    if (destExists) {
        if (ReplaceFileW(dest.c_str(), temp.c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) {
            return ErrorInfo::Success();
        }
    }
    if (MoveFileExW(temp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return ErrorInfo::Success();
    }
    const DWORD lastErr = GetLastError();
    return ErrorInfo::Make(
        ErrorCode::IoError,
        "Failed to replace target file atomically (Win32 error " + std::to_string(lastErr) + ").",
        static_cast<int32_t>(lastErr));
}

bool AreSameDirectory(const std::string& dirAUtf8, const std::string& dirBUtf8) {
    if (dirAUtf8.empty() || dirBUtf8.empty()) {
        return false;
    }
    std::error_code ecA, ecB;
    std::filesystem::path pA = PathFromUtf8(dirAUtf8);
    std::filesystem::path pB = PathFromUtf8(dirBUtf8);

    if (std::filesystem::exists(pA, ecA) && std::filesystem::exists(pB, ecB)) {
        std::error_code eqEc;
        if (std::filesystem::equivalent(pA, pB, eqEc) && !eqEc) {
            return true;
        }
    }

    auto normalize = [](const std::filesystem::path& p) {
        std::error_code ec;
        std::filesystem::path absP = std::filesystem::weakly_canonical(p, ec);
        std::wstring s = (ec ? p.lexically_normal() : absP).wstring();
        for (wchar_t& ch : s) {
            if (ch == L'/') ch = L'\\';
            else if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        while (s.size() > 3 && s.back() == L'\\') {
            s.pop_back();
        }
        return s;
    };
    return normalize(pA) == normalize(pB);
}

bool AreSameFilePath(const std::string& pathAUtf8, const std::string& pathBUtf8) {
    if (pathAUtf8.empty() || pathBUtf8.empty()) {
        return false;
    }
    const std::filesystem::path pA = PathFromUtf8(pathAUtf8);
    const std::filesystem::path pB = PathFromUtf8(pathBUtf8);
    std::error_code ecA, ecB;
    if (std::filesystem::exists(pA, ecA) && std::filesystem::exists(pB, ecB)) {
        std::error_code eqEc;
        if (std::filesystem::equivalent(pA, pB, eqEc) && !eqEc) {
            return true;
        }
    }
    auto normalize = [](const std::filesystem::path& p) {
        std::error_code ec;
        std::filesystem::path absP = std::filesystem::weakly_canonical(p, ec);
        std::wstring s = (ec ? p.lexically_normal() : absP).wstring();
        for (wchar_t& ch : s) {
            if (ch == L'/') ch = L'\\';
            else if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        return s;
    };
    return normalize(pA) == normalize(pB);
}

std::string BuildUniqueExportFilePath(
    const std::string& sourceFilePathUtf8,
    const std::string& exportDirUtf8)
{
    const std::filesystem::path srcPath = PathFromUtf8(sourceFilePathUtf8);
    const std::filesystem::path dirPath = exportDirUtf8.empty()
        ? PathFromUtf8(GetDefaultVideosDirUtf8())
        : PathFromUtf8(exportDirUtf8);

    const std::wstring filename = srcPath.filename().wstring();
    std::filesystem::path candidate = dirPath / (filename.empty() ? L"MortalSC_export.mp4" : filename);
    std::error_code ec;
    if (!std::filesystem::exists(candidate, ec)) {
        return PathToUtf8(candidate);
    }

    const std::wstring stem = candidate.stem().wstring();
    const std::wstring ext = candidate.extension().wstring();
    for (int suffix = 2; suffix <= 9999; ++suffix) {
        std::filesystem::path nextCandidate = dirPath / (stem + L"_" + std::to_wstring(suffix) + ext);
        if (!std::filesystem::exists(nextCandidate, ec)) {
            return PathToUtf8(nextCandidate);
        }
    }
    return PathToUtf8(candidate);
}

Result<ExportRecordingResult> ExportRecordingToDirectory(
    const std::string& sourceMp4Utf8,
    const std::string& exportDirUtf8,
    const std::string& sourceMarkersUtf8)
{
    if (sourceMp4Utf8.empty()) {
        return Result<ExportRecordingResult>::Failure(
            ErrorCode::InvalidArgument, "源视频路径为空，无法导出。");
    }
    if (exportDirUtf8.empty()) {
        return Result<ExportRecordingResult>::Failure(
            ErrorCode::InvalidArgument, "导出目录未配置，请先在设置中选择导出目录。");
    }

    const std::filesystem::path srcPath = PathFromUtf8(sourceMp4Utf8);
    std::error_code ec;
    if (!std::filesystem::exists(srcPath, ec) || !std::filesystem::is_regular_file(srcPath, ec)) {
        return Result<ExportRecordingResult>::Failure(
            ErrorCode::IoError, "源视频文件不存在或已被移除：" + sourceMp4Utf8);
    }

    ErrorInfo dirErr = CheckDirectoryWritable(exportDirUtf8);
    if (!dirErr.Ok()) {
        return Result<ExportRecordingResult>::Failure(
            ErrorCode::IoError, "导出目录不可写或无法创建：" + exportDirUtf8);
    }

    const std::string srcParentUtf8 = PathToUtf8(srcPath.parent_path());
    if (AreSameDirectory(srcParentUtf8, exportDirUtf8)) {
        ExportRecordingResult res{};
        res.exportedPath = sourceMp4Utf8;
        res.exportedMarkersPath = sourceMarkersUtf8;
        res.alreadyInExportDir = true;
        return Result<ExportRecordingResult>::Success(std::move(res));
    }

    const std::string dstMp4Utf8 = BuildUniqueExportFilePath(sourceMp4Utf8, exportDirUtf8);
    const std::filesystem::path dstPath = PathFromUtf8(dstMp4Utf8);

    std::filesystem::copy_file(srcPath, dstPath, std::filesystem::copy_options::none, ec);
    if (ec) {
        return Result<ExportRecordingResult>::Failure(
            ErrorCode::IoError, "导出复制文件失败：" + ec.message());
    }

    ExportRecordingResult res{};
    res.exportedPath = dstMp4Utf8;
    res.alreadyInExportDir = false;

    if (!sourceMarkersUtf8.empty()) {
        const std::filesystem::path srcMk = PathFromUtf8(sourceMarkersUtf8);
        std::error_code mkEc;
        if (std::filesystem::exists(srcMk, mkEc)) {
            std::filesystem::path dstMk = dstPath;
            dstMk.replace_extension(L".markers.json");
            std::filesystem::copy_file(srcMk, dstMk, std::filesystem::copy_options::overwrite_existing, mkEc);
            if (!mkEc) {
                res.exportedMarkersPath = PathToUtf8(dstMk);
            }
        }
    }

    return Result<ExportRecordingResult>::Success(std::move(res));
}

} // namespace mortalsc
