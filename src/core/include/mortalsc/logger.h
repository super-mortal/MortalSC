#pragma once

#include <string>

namespace mortalsc {

enum class LogLevel {
    Info = 0,
    Warning = 1,
    Error = 2
};

// Initializes daily log file under <logsDirUtf8> (defaults to ~/.mortalsc/logs).
void InitLogger(const std::string& logsDirUtf8 = {});

// Writes a timestamped UTF-8 log entry to the active log file.
void LogMessage(LogLevel level, const std::string& message);

inline void LogInfo(const std::string& msg) { LogMessage(LogLevel::Info, msg); }
inline void LogWarn(const std::string& msg) { LogMessage(LogLevel::Warning, msg); }
inline void LogError(const std::string& msg) { LogMessage(LogLevel::Error, msg); }

// Returns the active log file path (UTF-8), if initialized.
std::string GetCurrentLogFilePathUtf8();

} // namespace mortalsc
