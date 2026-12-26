#include "mortalsc/logger.h"
#include "mortalsc/app_paths.h"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace mortalsc {

namespace {

std::mutex g_logMutex;
std::string g_logFilePathUtf8;

const char* LevelTag(LogLevel level) {
    switch (level) {
        case LogLevel::Info: return "INFO";
        case LogLevel::Warning: return "WARN";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO";
}

} // namespace

void InitLogger(const std::string& logsDirUtf8) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    const std::string dir = logsDirUtf8.empty() ? GetLogsDirUtf8() : logsDirUtf8;
    EnsureDirectoryExists(dir);

    std::time_t now = std::time(nullptr);
    std::tm tmVal{};
    localtime_s(&tmVal, &now);
    char nameBuf[64];
    std::snprintf(
        nameBuf,
        sizeof(nameBuf),
        "mortalsc_%04d-%02d-%02d.log",
        tmVal.tm_year + 1900,
        tmVal.tm_mon + 1,
        tmVal.tm_mday);

    std::filesystem::path logFile = PathFromUtf8(dir) / PathFromUtf8(nameBuf);
    g_logFilePathUtf8 = PathToUtf8(logFile);
}

void LogMessage(LogLevel level, const std::string& message) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_logFilePathUtf8.empty()) {
        // Lazy init to default logs dir
        const std::string dir = GetLogsDirUtf8();
        EnsureDirectoryExists(dir);
        std::time_t now = std::time(nullptr);
        std::tm tmVal{};
        localtime_s(&tmVal, &now);
        char nameBuf[64];
        std::snprintf(
            nameBuf,
            sizeof(nameBuf),
            "mortalsc_%04d-%02d-%02d.log",
            tmVal.tm_year + 1900,
            tmVal.tm_mon + 1,
            tmVal.tm_mday);
        g_logFilePathUtf8 = PathToUtf8(PathFromUtf8(dir) / PathFromUtf8(nameBuf));
    }

    std::time_t now = std::time(nullptr);
    std::tm tmVal{};
    localtime_s(&tmVal, &now);
    char tsBuf[32];
    std::snprintf(
        tsBuf,
        sizeof(tsBuf),
        "%04d-%02d-%02d %02d:%02d:%02d",
        tmVal.tm_year + 1900,
        tmVal.tm_mon + 1,
        tmVal.tm_mday,
        tmVal.tm_hour,
        tmVal.tm_min,
        tmVal.tm_sec);

    std::ofstream ofs(PathFromUtf8(g_logFilePathUtf8), std::ios::binary | std::ios::app);
    if (ofs.is_open()) {
        ofs << "[" << tsBuf << "] [" << LevelTag(level) << "] " << message << "\n";
        ofs.flush();
    }
}

std::string GetCurrentLogFilePathUtf8() {
    std::lock_guard<std::mutex> lk(g_logMutex);
    return g_logFilePathUtf8;
}

} // namespace mortalsc
