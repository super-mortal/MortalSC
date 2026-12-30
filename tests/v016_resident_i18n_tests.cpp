// MortalSC v0.16 resident / i18n unit tests.
//
// Covers the localization dictionary (integrity, source-scan completeness,
// fallback chain, placeholders, error-code names), language resolution,
// HKCU Run autostart (against a throw-away test subkey), the close-behaviour
// decision table, the update-check security gate (semver, manifest validation,
// SHA-256 vectors, Authenticode status classification, https-only transport
// refusal) and config round-trip / legacy compatibility. No network access is
// performed.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "mortalsc/app_config.h"
#include "mortalsc/auto_start.h"
#include "mortalsc/close_policy.h"
#include "mortalsc/config.h"
#include "mortalsc/environment_check.h"
#include "mortalsc/localization.h"
#include "mortalsc/space_estimate.h"
#include "mortalsc/update_check.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

using namespace mortalsc;

namespace {

int g_passed = 0;
int g_failed = 0;
int g_cases = 0;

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

std::string ReadFileBytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) return {};
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

bool HasCjk(const std::string& s) {
    // Decode UTF-8 just enough to spot U+4E00..U+9FFF / U+3000..U+303F / U+FF00..U+FFEF.
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0;
        size_t len = 1;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) { cp = ((c & 0x1Fu) << 6) | (s[i + 1] & 0x3Fu); len = 2; }
        else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) { cp = ((c & 0x0Fu) << 12) | ((s[i + 1] & 0x3Fu) << 6) | (s[i + 2] & 0x3Fu); len = 3; }
        else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) { cp = ((c & 0x07u) << 18) | ((s[i + 1] & 0x3Fu) << 12) | ((s[i + 2] & 0x3Fu) << 6) | (s[i + 3] & 0x3Fu); len = 4; }
        else { ++i; continue; }
        if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3000 && cp <= 0x303F) || (cp >= 0xFF00 && cp <= 0xFFEF)) return true;
        i += len;
    }
    return false;
}

bool IsIdentChar(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// Linear O(N) XML entity decoder (avoids std::regex stack recursion across MSVC toolsets).
std::string XmlUnescape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '&') {
            const size_t semi = s.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 12) {
                const std::string name = s.substr(i + 1, semi - i - 1);
                bool matched = true;
                if (name == "amp") out += '&';
                else if (name == "lt") out += '<';
                else if (name == "gt") out += '>';
                else if (name == "quot") out += '"';
                else if (name == "apos") out += '\'';
                else if (name.size() >= 2 && name[0] == '#') {
                    const bool isHex = (name[1] == 'x' || name[1] == 'X');
                    const char* start = name.c_str() + (isHex ? 2 : 1);
                    char* endPtr = nullptr;
                    const unsigned long cp = std::strtoul(start, &endPtr, isHex ? 16 : 10);
                    if (endPtr && *endPtr == '\0' && endPtr != start) {
                        if (cp < 0x80) out += static_cast<char>(cp);
                        else if (cp < 0x800) {
                            out += static_cast<char>(0xC0 | (cp >> 6));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else {
                            out += static_cast<char>(0xE0 | (cp >> 12));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        }
                    } else {
                        matched = false;
                    }
                } else {
                    matched = false;
                }
                if (matched) {
                    i = semi + 1;
                    continue;
                }
            }
        }
        out += s[i++];
    }
    return out;
}

// Reads a C string literal body starting right after the opening quote; advances
// `pos` past the closing quote. Returns false on unterminated literal.
bool ReadCStringBody(const std::string& text, size_t& pos, std::string& outBody) {
    const size_t start = pos;
    while (pos < text.size()) {
        if (text[pos] == '\\' && pos + 1 < text.size()) {
            pos += 2;
            continue;
        }
        if (text[pos] == '"') {
            outBody = text.substr(start, pos - start);
            ++pos;
            return true;
        }
        ++pos;
    }
    return false;
}

// Decodes the C escape sequences of a wide string literal body (\n, \t, \", \\).
std::wstring CUnescapeWide(const std::string& utf8Body) {
    const std::wstring body = Utf8ToWide(utf8Body);
    std::wstring out;
    for (size_t i = 0; i < body.size(); ++i) {
        if (body[i] == L'\\' && i + 1 < body.size()) {
            const wchar_t n = body[i + 1];
            if (n == L'u' && i + 5 < body.size()) {
                // \uXXXX escape (as written in C++ wide literals)
                unsigned code = 0;
                bool ok = true;
                for (int k = 0; k < 4; ++k) {
                    const wchar_t h = body[i + 2 + k];
                    unsigned v;
                    if (h >= L'0' && h <= L'9') v = static_cast<unsigned>(h - L'0');
                    else if (h >= L'a' && h <= L'f') v = static_cast<unsigned>(h - L'a' + 10);
                    else if (h >= L'A' && h <= L'F') v = static_cast<unsigned>(h - L'A' + 10);
                    else { ok = false; break; }
                    code = code * 16 + v;
                }
                if (ok) {
                    out += static_cast<wchar_t>(code);
                    i += 5;
                    continue;
                }
            }
            switch (n) {
                case L'n': out += L'\n'; ++i; continue;
                case L't': out += L'\t'; ++i; continue;
                case L'r': out += L'\r'; ++i; continue;
                case L'"': out += L'"'; ++i; continue;
                case L'\\': out += L'\\'; ++i; continue;
                default: break;
            }
        }
        out += body[i];
    }
    return out;
}

std::filesystem::path FindRepoRoot() {
    namespace fs = std::filesystem;
    if (const char* env = std::getenv("MORTALSC_REPO_ROOT")) {
        const fs::path p(env);
        if (fs::exists(p / "src" / "app")) return p;
    }
    const fs::path fromFile = fs::path(__FILE__).parent_path().parent_path();
    if (fs::exists(fromFile / "src" / "app")) return fromFile;
    fs::path cur = fs::current_path();
    for (int i = 0; i < 8 && !cur.empty(); ++i) {
        if (fs::exists(cur / "src" / "app")) return cur;
        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    return {};
}

std::filesystem::path MakeTempDir() {
    namespace fs = std::filesystem;
    wchar_t tempBuf[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempBuf);
    const fs::path base = fs::path(tempBuf) / ("mortalsc_v016_tests_" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(base);
    return base;
}

// ---------------------------------------------------------------------------
// Dictionary integrity & completeness
// ---------------------------------------------------------------------------

void TestDictionaryIntegrity() {
    ++g_cases;
    std::string error;
    EXPECT_TRUE(CheckLocalizationDictionaryIntegrity(&error));
    if (!error.empty()) std::cerr << "   integrity error: " << error << "\n";

    const size_t count = GetLocalizationEntryCount();
    EXPECT_TRUE(count >= 1300);
    // Every row carries a real en rendering; only the product/language names that
    // are deliberately identical in both languages ("English") may repeat a zh text.
    EXPECT_TRUE(CountDistinctTranslations() >= count - 5);

    const LocalizationEntry* rows = GetLocalizationDictionary();
    for (size_t i = 0; i < count; ++i) {
        EXPECT_EQ(FindLocalizationEntryByKey(rows[i].key), &rows[i]);
        EXPECT_EQ(FindLocalizationEntryByZh(rows[i].zh), &rows[i]);
    }
    EXPECT_EQ(FindLocalizationEntryByKey("no.such.key"), nullptr);
    EXPECT_EQ(FindLocalizationEntryByZh("绝不存在的文案"), nullptr);
    EXPECT_EQ(FindLocalizationEntryByEn("No such English text"), nullptr);

    // No key name may leak into the UI: unknown keys yield empty, never the key.
    EXPECT_TRUE(LocalizeKey("no.such.key", AppLanguage::English).empty());
    EXPECT_TRUE(LocalizeKey("no.such.key", AppLanguage::ZhHans).empty());
}

void TestDictionarySourceScanCompleteness() {
    ++g_cases;
    namespace fs = std::filesystem;
    const fs::path root = FindRepoRoot();
    EXPECT_FALSE(root.empty());
    if (root.empty()) return;
    const fs::path appDir = root / "src" / "app";
    EXPECT_TRUE(fs::exists(appDir));

    static constexpr std::string_view kXamlAttrs[] = {
        "Text=\"", "Content=\"", "ToolTipService.ToolTip=\"", "Header=\"", "PlaceholderText=\"", "Title=\""
    };

    size_t xamlStrings = 0;
    size_t trStrings = 0;
    size_t tableStrings = 0;
    std::set<std::string> missing;
    for (const auto& entry : fs::directory_iterator(appDir)) {
        const fs::path p = entry.path();
        const std::string ext = p.extension().string();
        if (ext != ".xaml" && ext != ".cpp" && ext != ".h") continue;
        if (p.filename() == "UiLocalization.h") continue; // the helper itself (comment examples)
        const std::string text = ReadFileBytes(p);
        if (ext == ".xaml") {
            for (size_t i = 0; i < text.size(); ++i) {
                for (const std::string_view attr : kXamlAttrs) {
                    if (i + attr.size() <= text.size() && text.compare(i, attr.size(), attr) == 0) {
                        const size_t valStart = i + attr.size();
                        const size_t valEnd = text.find('"', valStart);
                        if (valEnd != std::string::npos) {
                            const std::string raw = text.substr(valStart, valEnd - valStart);
                            i = valEnd;
                            if (!HasCjk(raw) || raw.find('{') != std::string::npos) break;
                            ++xamlStrings;
                            if (!FindLocalizationEntryByZh(raw) && !FindLocalizationEntryByZh(XmlUnescape(raw))) {
                                missing.insert(p.filename().string() + ": " + raw);
                            }
                        }
                        break;
                    }
                }
            }
        } else {
            // Linear scan for \b(Tr|TrSource)(L"...") without recursive regex backtracking.
            for (size_t i = 0; i < text.size(); ++i) {
                if (text[i] != 'T') continue;
                if (i > 0 && IsIdentChar(text[i - 1])) continue;
                std::string_view fn;
                size_t litPos = 0;
                if (text.compare(i, 11, "TrSource(L\"") == 0) {
                    fn = "TrSource";
                    litPos = i + 11;
                } else if (text.compare(i, 5, "Tr(L\"") == 0) {
                    fn = "Tr";
                    litPos = i + 5;
                } else {
                    continue;
                }
                std::string body;
                if (ReadCStringBody(text, litPos, body)) {
                    ++trStrings;
                    if (fn == "Tr") {
                        if (!FindLocalizationEntryByKey(body)) missing.insert(p.filename().string() + ": Tr " + body);
                    } else {
                        if (!FindLocalizationEntryByZh(WideToUtf8(CUnescapeWide(body)))) {
                            missing.insert(p.filename().string() + ": TrSource " + body);
                        }
                    }
                    i = litPos > 0 ? litPos - 1 : i;
                }
            }
            if (p.filename() == "EditorShortcutTable.h") {
                // Shared cheatsheet table: raw zh wide literals localized through
                // LocalizeAtCreation() at use time; key names without CJK stay as-is.
                for (size_t i = 0; i + 1 < text.size(); ++i) {
                    if (text[i] != 'L' || text[i + 1] != '"') continue;
                    if (i > 0 && IsIdentChar(text[i - 1])) continue;
                    size_t litPos = i + 2;
                    std::string body;
                    if (ReadCStringBody(text, litPos, body)) {
                        i = litPos > 0 ? litPos - 1 : i;
                        if (!HasCjk(body)) continue;
                        ++tableStrings;
                        if (!FindLocalizationEntryByZh(WideToUtf8(CUnescapeWide(body)))) {
                            missing.insert(p.filename().string() + ": table " + body);
                        }
                    }
                }
            }
        }
    }
    for (const auto& m : missing) std::cerr << "   missing dictionary row: " << m << "\n";
    EXPECT_TRUE(xamlStrings >= 250);
    EXPECT_TRUE(tableStrings >= 60);
    EXPECT_TRUE(missing.empty());
    std::cout << "   dictionary rows: " << GetLocalizationEntryCount()
              << " | xaml literals scanned: " << xamlStrings
              << " | Tr/TrSource literals scanned: " << trStrings
              << " | cheatsheet table literals scanned: " << tableStrings << "\n";
}

// ---------------------------------------------------------------------------
// Language selection & lookup fallback
// ---------------------------------------------------------------------------

void TestLanguageResolution() {
    ++g_cases;
    EXPECT_EQ(ResolveEffectiveLanguage(AppLanguage::System, 0x0804), AppLanguage::ZhHans); // zh-CN
    EXPECT_EQ(ResolveEffectiveLanguage(AppLanguage::System, 0x0C04), AppLanguage::ZhHans); // zh-HK
    EXPECT_EQ(ResolveEffectiveLanguage(AppLanguage::System, 0x0409), AppLanguage::English); // en-US
    EXPECT_EQ(ResolveEffectiveLanguage(AppLanguage::System, 0x0411), AppLanguage::English); // ja-JP
    EXPECT_EQ(ResolveEffectiveLanguage(AppLanguage::System, 0), AppLanguage::English);
    EXPECT_EQ(ResolveEffectiveLanguage(AppLanguage::ZhHans, 0x0409), AppLanguage::ZhHans);
    EXPECT_EQ(ResolveEffectiveLanguage(AppLanguage::English, 0x0804), AppLanguage::English);

    EXPECT_EQ(AppLanguageFromString("SYSTEM"), AppLanguage::System);
    EXPECT_EQ(AppLanguageFromString("zh"), AppLanguage::ZhHans);
    EXPECT_EQ(AppLanguageFromString("zh-CN"), AppLanguage::ZhHans);
    EXPECT_EQ(AppLanguageFromString("EN"), AppLanguage::English);
    EXPECT_EQ(AppLanguageFromString("en-US"), AppLanguage::English);
    EXPECT_EQ(AppLanguageFromString("klingon", AppLanguage::ZhHans), AppLanguage::ZhHans);
    for (auto lang : {AppLanguage::System, AppLanguage::ZhHans, AppLanguage::English}) {
        EXPECT_EQ(AppLanguageFromString(ToString(lang)), lang);
    }
    EXPECT_EQ(DetectSystemUiLanguageId() == 0 || (DetectSystemUiLanguageId() & 0x3FF) != 0xFFFFu, true);
}

void TestLookupFallbackAndPlaceholders() {
    ++g_cases;
    EXPECT_EQ(LocalizeKey("settings.cat.general", AppLanguage::ZhHans), std::string_view("通用"));
    EXPECT_EQ(LocalizeKey("settings.cat.general", AppLanguage::English), std::string_view("General"));
    EXPECT_EQ(LocalizeSourceText("设置", AppLanguage::English), std::string_view("Settings"));
    EXPECT_EQ(LocalizeSourceText("设置", AppLanguage::ZhHans), std::string_view("设置"));
    EXPECT_EQ(LocalizeSourceText("未收录的动态文本", AppLanguage::English), std::string_view("未收录的动态文本"));
    EXPECT_NE(FindLocalizationEntryByEn("Settings"), nullptr);
    EXPECT_EQ(std::string_view(FindLocalizationEntryByEn("Settings")->zh), std::string_view("设置"));

    // Multi-line source texts round-trip exactly (real newlines, not "\n" text).
    const std::string_view multiline = LocalizeSourceText("点击「编辑」记录备忘内容\n内容仅保存在本机，不会写入日志或上传。", AppLanguage::English);
    EXPECT_TRUE(multiline.find("never logged or uploaded") != std::string_view::npos);
    EXPECT_TRUE(multiline.find('\n') != std::string_view::npos);

    // Current-language switch is process-wide and hot.
    SetCurrentAppLanguage(AppLanguage::English);
    EXPECT_EQ(GetCurrentAppLanguage(), AppLanguage::English);
    EXPECT_EQ(TrSource("设置"), std::wstring(L"Settings"));
    EXPECT_EQ(Tr("settings.cat.general"), std::wstring(L"General"));
    EXPECT_EQ(LocalizeSourceText("设置", AppLanguage::System), std::string_view("Settings"));
    SetCurrentAppLanguage(AppLanguage::ZhHans);
    EXPECT_EQ(TrSource("设置"), std::wstring(L"设置"));
    EXPECT_EQ(Tr("settings.cat.general"), std::wstring(L"通用"));

    // Placeholders: {0}/{1} replaced, out-of-range index and non-numeric left intact.
    EXPECT_EQ(FormatWithPlaceholders(L"第 {0} / {1} 步", {L"1", L"3"}), std::wstring(L"第 1 / 3 步"));
    EXPECT_EQ(FormatWithPlaceholders(L"{9} {x} {}", {L"a"}), std::wstring(L"{9} {x} {}"));
    EXPECT_EQ(FormatWithPlaceholders(L"no args", {}), std::wstring(L"no args"));
    EXPECT_EQ(FormatWithPlaceholders(L"{0}{0}", {L"z"}), std::wstring(L"zz"));

    // Dynamic composite text produced by the core follows the app language: the recording
    // space estimate picks its format from the dictionary, deterministic for both languages
    // regardless of the system UI language ("System" tracks the current app language).
    {
        const SpaceEstimate est = EstimateRecordingSpace(1920, 1080, 60, QualityPreset::High, VideoCodec::H264);
        EXPECT_EQ(FormatSpaceEstimateText(est, AppLanguage::English), std::string("Estimated about 114 MB per minute"));
        EXPECT_EQ(FormatSpaceEstimateText(est, AppLanguage::ZhHans), std::string("预计每分钟约占 114 MB"));
        EXPECT_EQ(FormatSpaceEstimateText(est), std::string("预计每分钟约占 114 MB"));
        SetCurrentAppLanguage(AppLanguage::ZhHans);
        EXPECT_EQ(FormatSpaceEstimateText(est, AppLanguage::System), std::string("预计每分钟约占 114 MB"));
        SetCurrentAppLanguage(AppLanguage::English);
        EXPECT_EQ(FormatSpaceEstimateText(est, AppLanguage::System), std::string("Estimated about 114 MB per minute"));
        SetCurrentAppLanguage(AppLanguage::ZhHans);
        SpaceEstimate tiny{};
        tiny.megabytesPerMinute = 0.01;
        EXPECT_EQ(FormatSpaceEstimateText(tiny, AppLanguage::English), std::string("Estimated about 1 MB per minute"));
        EXPECT_EQ(FormatSpaceEstimateText(tiny, AppLanguage::ZhHans), std::string("预计每分钟约占 1 MB"));
    }

    // Every ErrorCode has a localized name distinct from its snake_case id.
    for (int c = 0; c <= static_cast<int>(ErrorCode::SchemaUnsupported); ++c) {
        const auto code = static_cast<ErrorCode>(c);
        const std::string_view en = LocalizeErrorCodeName(code, AppLanguage::English);
        const std::string_view zh = LocalizeErrorCodeName(code, AppLanguage::ZhHans);
        EXPECT_FALSE(en.empty());
        EXPECT_FALSE(zh.empty());
        EXPECT_NE(en, std::string_view(ToString(code)));
        EXPECT_NE(zh, std::string_view(ToString(code)));
    }
    EXPECT_EQ(LocalizeErrorCodeName(ErrorCode::IoError, AppLanguage::English), std::string_view("File I/O error"));
    EXPECT_EQ(LocalizeErrorCodeName(ErrorCode::WindowMinimized, AppLanguage::ZhHans), std::string_view("目标窗口处于最小化状态"));
}

// ---------------------------------------------------------------------------
// Autostart registry wrapper (isolated under HKCU\Software\MortalSC\Tests)
// ---------------------------------------------------------------------------

void TestAutoStartRegistryRoundTrip() {
    ++g_cases;
    AutoStartSettings settings;
    settings.runKeyPathUtf8 = "Software\\MortalSC\\Tests\\Run_" + std::to_string(GetCurrentProcessId()) + "_"
        + std::to_string(GetTickCount64());
    settings.valueName = "MortalSC";
    const std::wstring subKeyW = Utf8ToWide(settings.runKeyPathUtf8);
    struct Cleanup {
        std::wstring subKey;
        ~Cleanup() {
            // Remove only the throw-away test leaf; the shared Software\MortalSC
            // parents are deleted only when already empty (RegDeleteKeyW fails otherwise).
            RegDeleteTreeW(HKEY_CURRENT_USER, subKey.c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, subKey.c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\MortalSC\\Tests");
            RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\MortalSC");
        }
    } cleanup{subKeyW};

    const std::string exe = "C:\\Users\\tester\\AppData\\Local\\Programs\\MortalSC\\MortalSC.exe";
    Result<std::string> initial = ReadAutoStartCommand(settings);
    EXPECT_TRUE(initial.Ok());
    EXPECT_TRUE(initial.value.empty());
    EXPECT_EQ(QueryAutoStartState(settings, exe), AutoStartState::NotRegistered);
    EXPECT_TRUE(DisableAutoStart(settings).Ok()); // idempotent on a missing value

    EXPECT_TRUE(EnableAutoStart(settings, exe).Ok());
    Result<std::string> stored = ReadAutoStartCommand(settings);
    EXPECT_TRUE(stored.Ok());
    EXPECT_EQ(stored.value, MakeAutoStartCommand(exe));
    EXPECT_EQ(stored.value, std::string("\"" + exe + "\" --minimized"));
    EXPECT_EQ(QueryAutoStartState(settings, exe), AutoStartState::RegisteredMatching);
    // Windows paths are case-insensitive: a differently-cased exe path still matches.
    EXPECT_EQ(QueryAutoStartState(settings, "c:\\users\\TESTER\\appdata\\local\\programs\\mortalsc\\mortalsc.exe"),
              AutoStartState::RegisteredMatching);

    // Value present but pointing at another install location -> stale, not matching.
    EXPECT_TRUE(EnableAutoStart(settings, "D:\\OldInstall\\MortalSC.exe").Ok());
    EXPECT_EQ(QueryAutoStartState(settings, exe), AutoStartState::RegisteredStale);
    // Re-enabling with the current path repairs it.
    EXPECT_TRUE(EnableAutoStart(settings, exe).Ok());
    EXPECT_EQ(QueryAutoStartState(settings, exe), AutoStartState::RegisteredMatching);

    EXPECT_TRUE(DisableAutoStart(settings).Ok());
    EXPECT_TRUE(ReadAutoStartCommand(settings).value.empty());
    EXPECT_EQ(QueryAutoStartState(settings, exe), AutoStartState::NotRegistered);
    EXPECT_TRUE(DisableAutoStart(settings).Ok());

    // Canonical command: one pair of quotes, --minimized appended, trailing spaces trimmed.
    EXPECT_EQ(MakeAutoStartCommand("C:\\Apps\\A B\\x.exe"), std::string("\"C:\\Apps\\A B\\x.exe\" --minimized"));
    EXPECT_EQ(MakeAutoStartCommand("\"C:\\Apps\\A B\\x.exe\""), std::string("\"C:\\Apps\\A B\\x.exe\" --minimized"));
    EXPECT_EQ(MakeAutoStartCommand("C:\\Apps\\x.exe  "), std::string("\"C:\\Apps\\x.exe\" --minimized"));

    // Installer uninstall script cleans up the HKCU Run value on uninstall.
    const std::filesystem::path root = FindRepoRoot();
    EXPECT_FALSE(root.empty());
    if (!root.empty()) {
        const std::string iss = ReadFileBytes(root / "installer" / "MortalSC.iss");
        EXPECT_TRUE(iss.find("CurUninstallStepChanged") != std::string::npos);
        EXPECT_TRUE(iss.find("Software\\Microsoft\\Windows\\CurrentVersion\\Run") != std::string::npos);
        EXPECT_TRUE(iss.find("RegDeleteValue(HKEY_CURRENT_USER") != std::string::npos);
    }
}

// ---------------------------------------------------------------------------
// Semantic version
// ---------------------------------------------------------------------------

void TestSemanticVersion() {
    ++g_cases;
    SemanticVersion v;
    EXPECT_TRUE(ParseSemanticVersion("0.16.0", v));
    EXPECT_EQ(v.major, 0u); EXPECT_EQ(v.minor, 16u); EXPECT_EQ(v.patch, 0u); EXPECT_TRUE(v.prerelease.empty());
    EXPECT_TRUE(ParseSemanticVersion("v1.2.3", v));
    EXPECT_EQ(ToString(v), std::string("1.2.3"));
    EXPECT_TRUE(ParseSemanticVersion("1.2.3-beta.1+build.7", v));
    EXPECT_EQ(v.prerelease, std::string("beta.1"));
    EXPECT_EQ(ToString(v), std::string("1.2.3-beta.1"));
    EXPECT_TRUE(ParseSemanticVersion("0.16.0-rc.1", v));
    EXPECT_EQ(ToString(v), std::string("0.16.0-rc.1"));

    EXPECT_FALSE(ParseSemanticVersion("", v));
    EXPECT_FALSE(ParseSemanticVersion("1", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3.4", v));
    EXPECT_FALSE(ParseSemanticVersion("1.x.3", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.-1", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-01", v)); // numeric identifiers may not have leading zeros
    EXPECT_FALSE(ParseSemanticVersion("16777216.0.0", v)); // exceeds the 24-bit part cap
    EXPECT_FALSE(ParseSemanticVersion("1.2.3 beta", v));

    auto make = [](uint32_t a, uint32_t b, uint32_t c, const char* pre = "") {
        SemanticVersion s; s.major = a; s.minor = b; s.patch = c; s.prerelease = pre; s.valid = true; return s;
    };
    EXPECT_TRUE(IsNewerVersion(make(0, 16, 0), make(0, 15, 9)));
    EXPECT_FALSE(IsNewerVersion(make(0, 16, 0), make(0, 16, 0)));
    EXPECT_FALSE(IsNewerVersion(make(0, 15, 9), make(0, 16, 0)));
    EXPECT_FALSE(IsNewerVersion(SemanticVersion{}, make(0, 16, 0))); // invalid never "newer"

    // semver.org precedence chain.
    const SemanticVersion chain[] = {
        make(1, 0, 0, "alpha"), make(1, 0, 0, "alpha.1"), make(1, 0, 0, "alpha.beta"), make(1, 0, 0, "beta"),
        make(1, 0, 0, "beta.2"), make(1, 0, 0, "beta.11"), make(1, 0, 0, "rc.1"), make(1, 0, 0),
    };
    for (size_t i = 1; i < std::size(chain); ++i) {
        EXPECT_TRUE(CompareSemanticVersions(chain[i - 1], chain[i]) < 0);
        EXPECT_TRUE(CompareSemanticVersions(chain[i], chain[i - 1]) > 0);
    }
    EXPECT_EQ(CompareSemanticVersions(make(1, 0, 0, "alpha"), make(1, 0, 0, "alpha")), 0);
}

// ---------------------------------------------------------------------------
// Update manifest & security gate
// ---------------------------------------------------------------------------

const char* kValidStableManifest = R"json({
  "schema": 1,
  "channel": "stable",
  "version": "0.16.1",
  "publishedAt": "2026-12-30T08:00:00Z",
  "installer": {
    "url": "https://example.invalid/MortalSC-Setup-0.16.1.exe",
    "sha256": "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD",
    "sizeBytes": 52428800
  },
  "notes": "Fixed tray close behavior."
})json";

std::string ReplaceAll(std::string s, const std::string& from, const std::string& to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

void TestUpdateManifestParsing() {
    ++g_cases;
    std::string detail;
    Result<UpdateManifest> ok = ParseUpdateManifest(kValidStableManifest, UpdateChannel::Stable, &detail);
    EXPECT_TRUE(ok.Ok());
    EXPECT_TRUE(detail.empty());
    EXPECT_EQ(ok.value.version, std::string("0.16.1"));
    EXPECT_EQ(ok.value.channel, std::string("stable"));
    EXPECT_EQ(ok.value.sha256, std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    EXPECT_EQ(ok.value.sizeBytes, 52428800ull);
    EXPECT_EQ(ok.value.notes, std::string("Fixed tray close behavior."));
    EXPECT_EQ(ok.value.publishedAt, std::string("2026-12-30T08:00:00Z"));
    EXPECT_EQ(ok.value.installerUrl, std::string("https://example.invalid/MortalSC-Setup-0.16.1.exe"));

    auto expectError = [&](UpdateManifestError expected, const std::string& json, UpdateChannel channel = UpdateChannel::Stable) {
        std::string d;
        Result<UpdateManifest> r = ParseUpdateManifest(json, channel, &d);
        EXPECT_FALSE(r.Ok());
        EXPECT_EQ(r.error.hresult, static_cast<int32_t>(expected));
        EXPECT_FALSE(d.empty());
    };
    // Dev / stable isolation: a dev manifest never satisfies a stable build and vice versa.
    expectError(UpdateManifestError::ChannelMismatch, ReplaceAll(kValidStableManifest, "\"stable\"", "\"dev\""));
    expectError(UpdateManifestError::ChannelMismatch, kValidStableManifest, UpdateChannel::Dev);
    EXPECT_TRUE(ParseUpdateManifest(ReplaceAll(kValidStableManifest, "\"stable\"", "\"dev\""), UpdateChannel::Dev).Ok());

    // Plaintext installer URL is refused.
    expectError(UpdateManifestError::InsecureUrl, ReplaceAll(kValidStableManifest, "https://example.invalid", "http://example.invalid"));
    // Hash must be exactly 64 hex chars.
    expectError(UpdateManifestError::InvalidHash, ReplaceAll(kValidStableManifest, "BA7816BF", "BA7"));
    expectError(UpdateManifestError::InvalidHash, ReplaceAll(kValidStableManifest, "BA7816BF", "ZZ7816BF"));
    // Version must parse.
    expectError(UpdateManifestError::InvalidVersion, ReplaceAll(kValidStableManifest, "\"0.16.1\"", "\"sixteen\""));
    // Structural problems.
    expectError(UpdateManifestError::Malformed, "not json at all");
    expectError(UpdateManifestError::Malformed, "[]");
    expectError(UpdateManifestError::Malformed, ReplaceAll(kValidStableManifest, "\"installer\"", "\"download\""));
    expectError(UpdateManifestError::Malformed, ReplaceAll(kValidStableManifest, "\"schema\": 1", "\"schema\": 2"));
    expectError(UpdateManifestError::Malformed, ReplaceAll(kValidStableManifest, "\"channel\": \"stable\",", ""));

    EXPECT_TRUE(IsValidSha256Hex(std::string(64, 'a')));
    EXPECT_FALSE(IsValidSha256Hex(std::string(63, 'a')));
    EXPECT_FALSE(IsValidSha256Hex(std::string(64, 'g')));
    EXPECT_TRUE(IsHttpsUrl("https://example.invalid/x"));
    EXPECT_TRUE(IsHttpsUrl("HTTPS://example.invalid/x"));
    EXPECT_FALSE(IsHttpsUrl("http://example.invalid/x"));
    EXPECT_FALSE(IsHttpsUrl("ftp://example.invalid/x"));
    EXPECT_FALSE(IsHttpsUrl("https:/example.invalid"));
    EXPECT_EQ(UpdateChannelFromString("stable"), UpdateChannel::Stable);
    EXPECT_EQ(UpdateChannelFromString("DEV"), UpdateChannel::Dev);
    EXPECT_EQ(UpdateChannelFromString("nope", UpdateChannel::Stable), UpdateChannel::Stable);
    EXPECT_EQ(DefaultUpdateManifestUrl(UpdateChannel::Dev),
              std::string("https://raw.githubusercontent.com/super-mortal/MortalSC/updates/dev/manifest.json"));
    EXPECT_NE(DefaultUpdateManifestUrl(UpdateChannel::Stable), DefaultUpdateManifestUrl(UpdateChannel::Dev));
}

void TestSha256AndSignatureGate() {
    ++g_cases;
    EXPECT_EQ(Sha256Hex(nullptr, 0), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    EXPECT_EQ(Sha256Hex(reinterpret_cast<const uint8_t*>("abc"), 3),
              std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    const std::string millionA(1000000, 'a');
    EXPECT_EQ(Sha256Hex(reinterpret_cast<const uint8_t*>(millionA.data()), millionA.size()),
              std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));

    const std::filesystem::path tempDir = MakeTempDir();
    const std::filesystem::path installer = tempDir / "MortalSC-Setup-test.exe";
    {
        std::ofstream out(installer, std::ios::binary | std::ios::trunc);
        out << "abc";
    }
    bool ok = false;
    const std::string fileHex = Sha256HexFile(PathToUtf8(installer), &ok);
    EXPECT_TRUE(ok);
    EXPECT_EQ(fileHex, std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    EXPECT_FALSE(Sha256HexFile(PathToUtf8(tempDir / "missing.exe"), &ok).size() > 0);
    EXPECT_FALSE(ok);

    // A multi-megabyte file exercises the chunked hashing path (> 1 MiB chunk boundary).
    const std::filesystem::path big = tempDir / "big.bin";
    {
        std::ofstream out(big, std::ios::binary | std::ios::trunc);
        const std::string chunk(1024 * 1024, '\0');
        out << chunk << chunk << "abc"; // 2 MiB + 3 bytes; expected computed over the same bytes
    }
    std::string expectedBytes(2 * 1024 * 1024, '\0');
    expectedBytes += "abc";
    EXPECT_EQ(Sha256HexFile(PathToUtf8(big), &ok), Sha256Hex(reinterpret_cast<const uint8_t*>(expectedBytes.data()), expectedBytes.size()));
    EXPECT_TRUE(ok);

    // Matching hash but an unsigned, non-PE payload: hash ok, signature not
    // valid, never safe to install. Short budget: the trust provider must never
    // hold the caller hostage (NotSigned on a normal box, Error/timeout otherwise).
    const auto started = std::chrono::steady_clock::now();
    InstallerVerification good = VerifyDownloadedInstaller(PathToUtf8(installer), fileHex, 2000);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    EXPECT_TRUE(elapsed < 10000);
    EXPECT_TRUE(good.hashMatches);
    EXPECT_TRUE(good.signature.status == SignatureStatus::NotSigned || good.signature.status == SignatureStatus::Error
                || good.signature.status == SignatureStatus::Invalid);
    EXPECT_EQ(good.signature.timedOut, good.signature.hresult == static_cast<int32_t>(HRESULT_FROM_WIN32(WAIT_TIMEOUT)));
    EXPECT_FALSE(good.SafeToInstall());

    // Hash mismatch dominates: the gate closes before any signature work.
    InstallerVerification bad = VerifyDownloadedInstaller(PathToUtf8(installer), std::string(64, '0'));
    EXPECT_FALSE(bad.hashMatches);
    EXPECT_FALSE(bad.SafeToInstall());
    EXPECT_EQ(bad.actualSha256, fileHex);
    EXPECT_NE(bad.signature.status, SignatureStatus::Valid);

    // Non-existent file: hashing fails, no verification is attempted.
    InstallerVerification missing = VerifyDownloadedInstaller(PathToUtf8(tempDir / "missing.exe"), std::string(64, '0'));
    EXPECT_FALSE(missing.hashMatches);
    EXPECT_FALSE(missing.SafeToInstall());
    EXPECT_EQ(missing.signature.status, SignatureStatus::Error);
    EXPECT_FALSE(missing.signature.timedOut);
    EXPECT_EQ(VerifyAuthenticodeSignature("").status, SignatureStatus::Error);
    EXPECT_EQ(VerifyAuthenticodeSignature(PathToUtf8(tempDir / "missing.exe")).hresult,
              static_cast<int32_t>(HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)));
    EXPECT_EQ(ToString(SignatureStatus::Error), std::string("error"));

    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
}

void TestTransportRefusesPlaintext() {
    ++g_cases;
    // No network: non-https URLs are rejected before any socket is opened.
    Result<std::string> text = FetchHttpsText("http://example.invalid/manifest.json");
    EXPECT_FALSE(text.Ok());
    EXPECT_EQ(text.error.code, ErrorCode::InvalidArgument);
    text = FetchHttpsText("ftp://example.invalid/manifest.json");
    EXPECT_FALSE(text.Ok());
    ErrorInfo dl = DownloadHttpsToFile("http://example.invalid/x.exe", PathToUtf8(MakeTempDir() / "x.exe"));
    EXPECT_FALSE(dl.Ok());
    EXPECT_EQ(dl.code, ErrorCode::InvalidArgument);
    // Cancelled before start aborts without touching the destination.
    std::atomic<bool> cancel{ true };
    const std::filesystem::path tempDir = MakeTempDir();
    const std::filesystem::path dest = tempDir / "cancelled.exe";
    dl = DownloadHttpsToFile("https://127.0.0.1:9/never.exe", PathToUtf8(dest), 1024, nullptr, &cancel);
    EXPECT_FALSE(dl.Ok());
    EXPECT_EQ(dl.code, ErrorCode::Cancelled);
    EXPECT_FALSE(std::filesystem::exists(dest));
    EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(dest.string() + ".part")));
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
}

// ---------------------------------------------------------------------------
// Config persistence & legacy compatibility
// ---------------------------------------------------------------------------

void TestConfigRoundTripAndLegacyCompat() {
    ++g_cases;
    AppConfig cfg = MakeDefaultAppConfig();
    EXPECT_EQ(cfg.language, std::string("system"));
    EXPECT_EQ(cfg.closeBehavior, std::string("tray"));
    EXPECT_FALSE(cfg.onboardingCompleted);
    EXPECT_EQ(cfg.updateChannel, std::string("stable"));
    EXPECT_FALSE(cfg.updateCheckEnabled); // default OFF: manual-only
    EXPECT_TRUE(cfg.updateManifestUrl.empty());

    cfg.language = "en";
    cfg.closeBehavior = "exit";
    cfg.onboardingCompleted = true;
    cfg.updateChannel = "dev";
    cfg.updateCheckEnabled = true;
    cfg.updateManifestUrl = "https://updates.example.invalid/dev/manifest.json";
    cfg.updateLastCheckedUtc = "2026-12-30T09:00:00Z";
    cfg.theme = "light";
    cfg.hotkeyStartStop = "Ctrl+Shift+R";
    AppConfig back = ParseAppConfigFromJson(SerializeAppConfigToJson(cfg));
    EXPECT_EQ(back.language, std::string("en"));
    EXPECT_EQ(back.closeBehavior, std::string("exit"));
    EXPECT_TRUE(back.onboardingCompleted);
    EXPECT_EQ(back.updateChannel, std::string("dev"));
    EXPECT_TRUE(back.updateCheckEnabled);
    EXPECT_EQ(back.updateManifestUrl, std::string("https://updates.example.invalid/dev/manifest.json"));
    EXPECT_EQ(back.updateLastCheckedUtc, std::string("2026-12-30T09:00:00Z"));
    EXPECT_EQ(back.theme, std::string("light"));
    EXPECT_EQ(back.hotkeyStartStop, std::string("Ctrl+Shift+R"));

    // A pre-v0.16 config (no new keys) loads every new field with its default.
    AppConfig legacy = ParseAppConfigFromJson(R"json({"version":1,"recordingDir":"C:\\Vids","exportDir":"C:\\Vids","theme":"light","fps":30,"enableMicrophone":true})json");
    EXPECT_EQ(legacy.theme, std::string("light"));
    EXPECT_EQ(legacy.fps, 30u);
    EXPECT_TRUE(legacy.enableMicrophone);
    EXPECT_EQ(legacy.language, std::string("system"));
    EXPECT_EQ(legacy.closeBehavior, std::string("tray"));
    EXPECT_FALSE(legacy.onboardingCompleted);
    EXPECT_EQ(legacy.updateChannel, std::string("stable"));
    EXPECT_FALSE(legacy.updateCheckEnabled);
    EXPECT_TRUE(legacy.updateManifestUrl.empty());
    EXPECT_TRUE(legacy.updateLastCheckedUtc.empty());

    // Invalid values fall back; plaintext manifest URL is dropped, https kept.
    AppConfig invalid = ParseAppConfigFromJson(R"json({"language":"fr","closeBehavior":"kill","updateChannel":"beta","updateManifestUrl":"http://plain.example.invalid/m.json"})json");
    EXPECT_EQ(invalid.language, std::string("system"));
    EXPECT_EQ(invalid.closeBehavior, std::string("tray"));
    EXPECT_EQ(invalid.updateChannel, std::string("stable"));
    EXPECT_TRUE(invalid.updateManifestUrl.empty());
    AppConfig https = ParseAppConfigFromJson(R"json({"updateManifestUrl":"HTTPS://updates.example.invalid/m.json"})json");
    EXPECT_EQ(https.updateManifestUrl, std::string("HTTPS://updates.example.invalid/m.json"));

    // Settings language values map onto the localization enum.
    EXPECT_EQ(AppLanguageFromString(cfg.language), AppLanguage::English);
    EXPECT_EQ(AppLanguageFromString(legacy.language), AppLanguage::System);
    EXPECT_EQ(UpdateChannelFromString(cfg.updateChannel), UpdateChannel::Dev);
}

// ---------------------------------------------------------------------------
// Environment report (smoke; device facts vary per machine)
// ---------------------------------------------------------------------------

void TestEnvironmentReportShape() {
    ++g_cases;
    const EnvironmentReport report = CollectEnvironmentReport("C:\\");
    EXPECT_FALSE(report.windowsVersion.empty());
    EXPECT_TRUE(report.windowsBuild > 0);
    EXPECT_TRUE(report.windowsVersion.find("Windows") != std::string::npos);
    EXPECT_TRUE(report.recordingDirFreeBytes > 0); // C:\ free space is readable on any Windows box
    EXPECT_TRUE(ReadPrivacyConsentStates().camera == PrivacyCapabilityState::Allowed
                || ReadPrivacyConsentStates().camera == PrivacyCapabilityState::Denied
                || ReadPrivacyConsentStates().camera == PrivacyCapabilityState::Unknown);
    EXPECT_EQ(ToString(PrivacyCapabilityState::Allowed), std::string("allowed"));
    EXPECT_EQ(ToString(PrivacyCapabilityState::Denied), std::string("denied"));
    EXPECT_EQ(ToString(PrivacyCapabilityState::Unknown), std::string("unknown"));
    EXPECT_EQ(ToString(SignatureStatus::Valid), std::string("valid"));
    EXPECT_EQ(ToString(UpdateManifestError::ChannelMismatch), std::string("channel_mismatch"));
    EXPECT_TRUE(SystemAnimationsEnabled() || !SystemAnimationsEnabled()); // readable without error
}

// ---------------------------------------------------------------------------
// Close behaviour policy (pure decision table)
// ---------------------------------------------------------------------------

void TestClosePolicyDecisions() {
    ++g_cases;
    // "tray" (default) always hides, even while recording or exporting.
    EXPECT_EQ(DecideCloseAction(false, false, "tray"), CloseAction::HideToTray);
    EXPECT_EQ(DecideCloseAction(true, false, "tray"), CloseAction::HideToTray);
    EXPECT_EQ(DecideCloseAction(false, true, "tray"), CloseAction::HideToTray);
    EXPECT_EQ(DecideCloseAction(true, true, "tray"), CloseAction::HideToTray);
    // Unknown / legacy values fall back to the default (hide), never to a silent exit.
    EXPECT_EQ(DecideCloseAction(false, false, ""), CloseAction::HideToTray);
    EXPECT_EQ(DecideCloseAction(false, false, "Exit"), CloseAction::HideToTray);
    EXPECT_EQ(DecideCloseAction(false, false, "garbage"), CloseAction::HideToTray);
    EXPECT_EQ(DecideCloseAction(true, true, "minimize"), CloseAction::HideToTray);
    // "exit": nothing running -> real exit; a recording or export is never interrupted silently.
    EXPECT_EQ(DecideCloseAction(false, false, "exit"), CloseAction::AllowExit);
    EXPECT_EQ(DecideCloseAction(true, false, "exit"), CloseAction::ConfirmStopRecording);
    EXPECT_EQ(DecideCloseAction(false, true, "exit"), CloseAction::ConfirmCancelExport);
    EXPECT_EQ(DecideCloseAction(true, true, "exit"), CloseAction::ConfirmStopRecording);
    // Explicit exit requests (tray menu, update relaunch) confirm regardless of the policy.
    EXPECT_EQ(DecideExitRequestAction(false, false), CloseAction::AllowExit);
    EXPECT_EQ(DecideExitRequestAction(true, false), CloseAction::ConfirmStopRecording);
    EXPECT_EQ(DecideExitRequestAction(false, true), CloseAction::ConfirmCancelExport);
    EXPECT_EQ(DecideExitRequestAction(true, true), CloseAction::ConfirmStopRecording);
    // Stable names for logs / smoke markers.
    EXPECT_EQ(ToString(CloseAction::HideToTray), std::string("hide-to-tray"));
    EXPECT_EQ(ToString(CloseAction::AllowExit), std::string("allow-exit"));
    EXPECT_EQ(ToString(CloseAction::ConfirmStopRecording), std::string("confirm-stop-recording"));
    EXPECT_EQ(ToString(CloseAction::ConfirmCancelExport), std::string("confirm-cancel-export"));
    // Config defaults: hide to tray, onboarding pending, update check off, stable channel.
    AppConfig defaults;
    EXPECT_EQ(defaults.closeBehavior, std::string("tray"));
    EXPECT_FALSE(defaults.onboardingCompleted);
    EXPECT_FALSE(defaults.updateCheckEnabled);
    EXPECT_EQ(defaults.updateChannel, std::string("stable"));
    EXPECT_EQ(defaults.language, std::string("system"));
}

} // namespace

int main() {
    struct TestCase { const char* name; void (*fn)(); };
    const TestCase cases[] = {
        {"dictionary integrity", TestDictionaryIntegrity},
        {"dictionary source scan", TestDictionarySourceScanCompleteness},
        {"language resolution", TestLanguageResolution},
        {"lookup fallback & placeholders", TestLookupFallbackAndPlaceholders},
        {"autostart registry round-trip", TestAutoStartRegistryRoundTrip},
        {"close policy decisions", TestClosePolicyDecisions},
        {"semantic version", TestSemanticVersion},
        {"update manifest parsing", TestUpdateManifestParsing},
        {"sha256 & signature gate", TestSha256AndSignatureGate},
        {"transport refuses plaintext", TestTransportRefusesPlaintext},
        {"config round-trip & legacy compat", TestConfigRoundTripAndLegacyCompat},
        {"environment report shape", TestEnvironmentReportShape},
    };
    for (const TestCase& test : cases) {
        const int before = g_passed;
        std::cout << "[v0.16] " << test.name << " ..." << std::endl;
        test.fn();
        std::cout << "[v0.16] " << test.name << " done: +" << (g_passed - before) << " passed" << std::endl;
    }

    SetCurrentAppLanguage(AppLanguage::System);
    std::cout << "=== MortalSC v0.16 Resident & i18n Unit Tests ===\n";
    std::cout << "Cases: " << g_cases << " | Passed: " << g_passed << " | Failed: " << g_failed << "\n";
    return g_failed == 0 ? 0 : 1;
}
