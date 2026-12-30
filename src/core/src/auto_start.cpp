#include "mortalsc/auto_start.h"

#include <cstdint>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace mortalsc {

namespace {

ErrorInfo RegistryError(const char* what, LSTATUS status) {
    return ErrorInfo::Make(
        ErrorCode::IoError,
        std::string(what) + " (LSTATUS=" + std::to_string(static_cast<uint32_t>(status)) + ")",
        static_cast<int32_t>(status));
}

wchar_t AsciiLower(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c;
}

bool EqualsIgnoreCase(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) return false;
    }
    return true;
}

} // namespace

std::string MakeAutoStartCommand(const std::string& exePathUtf8) {
    std::string trimmed = exePathUtf8;
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) trimmed.pop_back();
    // Strip surrounding quotes so the canonical form is always exactly one pair.
    if (trimmed.size() >= 2 && trimmed.front() == '"' && trimmed.back() == '"') {
        trimmed = trimmed.substr(1, trimmed.size() - 2);
    }
    // A path that cannot be represented as "<path>" must not be written: an
    // empty path, an embedded quote or a control character (C0 range and DEL)
    // would change what the shell executes at sign-in.
    if (trimmed.empty()) return {};
    for (unsigned char c : trimmed) {
        if (c == '"' || c < 0x20 || c == 0x7f) return {};
    }
    return "\"" + trimmed + "\" --minimized";
}

const char* ToString(AutoStartState state) noexcept {
    switch (state) {
        case AutoStartState::NotRegistered: return "not_registered";
        case AutoStartState::RegisteredMatching: return "registered_matching";
        case AutoStartState::RegisteredStale: return "registered_stale";
        case AutoStartState::Unknown: return "unknown";
        default: return "unknown";
    }
}

Result<std::string> ReadAutoStartCommand(const AutoStartSettings& settings) {
    const std::wstring subKey = Utf8ToWide(settings.runKeyPathUtf8);
    const std::wstring value = Utf8ToWide(settings.valueName);
    DWORD sizeBytes = 0;
    LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER, subKey.c_str(), value.c_str(), RRF_RT_REG_SZ, nullptr, nullptr, &sizeBytes);
    if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) {
        return Result<std::string>::Success(std::string{});
    }
    if (st != ERROR_SUCCESS && st != ERROR_MORE_DATA) {
        return Result<std::string>::Failure(RegistryError("ReadAutoStartCommand: RegGetValueW(size) failed", st));
    }
    if (sizeBytes == 0) {
        return Result<std::string>::Success(std::string{});
    }
    std::wstring buffer(sizeBytes / sizeof(wchar_t), L'\0');
    st = RegGetValueW(
        HKEY_CURRENT_USER, subKey.c_str(), value.c_str(), RRF_RT_REG_SZ, nullptr, buffer.data(), &sizeBytes);
    if (st != ERROR_SUCCESS) {
        return Result<std::string>::Failure(RegistryError("ReadAutoStartCommand: RegGetValueW failed", st));
    }
    while (!buffer.empty() && buffer.back() == L'\0') buffer.pop_back();
    return Result<std::string>::Success(WideToUtf8(buffer));
}

AutoStartState QueryAutoStartState(const AutoStartSettings& settings, const std::string& exePathUtf8) {
    Result<std::string> current = ReadAutoStartCommand(settings);
    if (!current.Ok()) {
        // Distinguish "could not read" from "not registered": the UI must not
        // flip a toggle or claim "off" when the hive is merely inaccessible.
        return AutoStartState::Unknown;
    }
    if (current.value.empty()) {
        return AutoStartState::NotRegistered;
    }
    const std::wstring expected = Utf8ToWide(MakeAutoStartCommand(exePathUtf8));
    return EqualsIgnoreCase(Utf8ToWide(current.value), expected)
        ? AutoStartState::RegisteredMatching
        : AutoStartState::RegisteredStale;
}

ErrorInfo EnableAutoStart(const AutoStartSettings& settings, const std::string& exePathUtf8) {
    const std::wstring subKey = Utf8ToWide(settings.runKeyPathUtf8);
    const std::wstring value = Utf8ToWide(settings.valueName);
    const std::string commandUtf8 = MakeAutoStartCommand(exePathUtf8);
    if (commandUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "EnableAutoStart: the executable path cannot be quoted safely",
                               static_cast<int32_t>(E_INVALIDARG));
    }
    const std::wstring command = Utf8ToWide(commandUtf8);

    HKEY key = nullptr;
    LSTATUS st = RegCreateKeyExW(HKEY_CURRENT_USER, subKey.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (st != ERROR_SUCCESS) {
        return RegistryError("EnableAutoStart: RegCreateKeyExW failed", st);
    }
    const DWORD bytes = static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t));
    st = RegSetValueExW(key, value.c_str(), 0, REG_SZ,
                        reinterpret_cast<const BYTE*>(command.c_str()), bytes);
    RegCloseKey(key);
    if (st != ERROR_SUCCESS) {
        return RegistryError("EnableAutoStart: RegSetValueExW failed", st);
    }
    return ErrorInfo::Success();
}

ErrorInfo DisableAutoStart(const AutoStartSettings& settings) {
    const std::wstring subKey = Utf8ToWide(settings.runKeyPathUtf8);
    const std::wstring value = Utf8ToWide(settings.valueName);

    HKEY key = nullptr;
    LSTATUS st = RegOpenKeyExW(HKEY_CURRENT_USER, subKey.c_str(), 0, KEY_SET_VALUE, &key);
    if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) {
        return ErrorInfo::Success(); // nothing to remove
    }
    if (st != ERROR_SUCCESS) {
        return RegistryError("DisableAutoStart: RegOpenKeyExW failed", st);
    }
    st = RegDeleteValueW(key, value.c_str());
    RegCloseKey(key);
    if (st != ERROR_SUCCESS && st != ERROR_FILE_NOT_FOUND) {
        return RegistryError("DisableAutoStart: RegDeleteValueW failed", st);
    }
    return ErrorInfo::Success();
}

} // namespace mortalsc
