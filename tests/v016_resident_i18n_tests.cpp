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

// Reads a file another handle keeps open with DELETE access (the staged
// installer): ifstream opens without FILE_SHARE_DELETE and would be refused.
std::string ReadFileBytesSharedDelete(const std::filesystem::path& path) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string out;
    char buffer[4096];
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(h, buffer, sizeof(buffer), &read, nullptr) || read == 0) break;
        out.append(buffer, read);
    }
    CloseHandle(h);
    return out;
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

// "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX" (the staging directory name format).
bool LooksLikeGuidName(const std::wstring& name) {
    if (name.size() != 36) return false;
    for (size_t i = 0; i < name.size(); ++i) {
        const wchar_t c = name[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != L'-') return false;
        } else if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F'))) {
            return false;
        }
    }
    return true;
}

// Entries of `dir` (all, or directories only); empty when the directory is absent.
std::vector<std::filesystem::path> ListEntries(const std::filesystem::path& dir, bool directoriesOnly) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return out;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (directoriesOnly && !it->is_directory(ec)) continue;
        out.push_back(it->path());
    }
    return out;
}

// Deterministic stand-ins for the two external steps of the installer gate
// (network transfer, trust provider) so the staging flow runs offline and
// without a certificate; only the MortalSC-specific logic is under test.
SignatureVerifyResult MakeTrustResult(SignatureStatus status, const char* thumbprint, const char* spki, const char* cn, int32_t hr = 0) {
    SignatureVerifyResult r;
    r.status = status;
    r.hresult = hr;
    r.signer.valid = (status == SignatureStatus::Valid);
    r.signer.thumbprintSha256Hex = thumbprint ? thumbprint : "";
    r.signer.spkiSha256Hex = spki ? spki : "";
    r.signer.subjectCommonName = cn ? cn : "";
    return r;
}

FetchToSinkFn MakeChunkedFetch(const std::string& bytes, uint32_t chunkSize, std::atomic<bool>* cancelAfterWrite = nullptr,
                               int* progressCalls = nullptr, uint64_t* seenMaxBytes = nullptr) {
    return [bytes, chunkSize, cancelAfterWrite, progressCalls, seenMaxBytes](
               const std::string&, uint64_t maxBytes, const std::atomic<bool>*, const DownloadChunkSinkFn& sink,
               const DownloadProgressFn& progress) -> ErrorInfo {
        if (seenMaxBytes) *seenMaxBytes = maxBytes;
        uint64_t offset = 0;
        while (offset < bytes.size()) {
            const uint64_t n = std::min<uint64_t>(chunkSize, static_cast<uint64_t>(bytes.size()) - offset);
            if (!sink(bytes.data() + offset, static_cast<uint32_t>(n))) {
                return ErrorInfo::Make(ErrorCode::IoError, "sink refused the chunk");
            }
            offset += n;
            if (progress) progress(offset, bytes.size());
        }
        if (progressCalls) ++*progressCalls;
        if (cancelAfterWrite) cancelAfterWrite->store(true);
        return ErrorInfo::Success();
    };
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
            // Linear scan for \b(Tr|TrSource)(L"...") and TrS("...") without recursive regex backtracking.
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
                } else if (text.compare(i, 5, "TrS(\"") == 0) {
                    // v0.16 integration: narrow UTF-8 zh sources of status / history
                    // text (TrS("已保存") -> "Saved") follow the same dictionary rule.
                    fn = "TrS";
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
                            missing.insert(p.filename().string() + ": " + std::string(fn) + " " + body);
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
              << " | Tr/TrSource/TrS literals scanned: " << trStrings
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

    // Installer uninstall script cleans up the HKCU Run value on uninstall and
    // checks the RegDeleteValue result (P3-5); the admin uninstall also walks
    // the other loaded user hives under HKEY_USERS.
    const std::filesystem::path root = FindRepoRoot();
    EXPECT_FALSE(root.empty());
    if (!root.empty()) {
        const std::string iss = ReadFileBytes(root / "installer" / "MortalSC.iss");
        EXPECT_TRUE(iss.find("CurUninstallStepChanged") != std::string::npos);
        EXPECT_TRUE(iss.find("Software\\Microsoft\\Windows\\CurrentVersion\\Run") != std::string::npos);
        EXPECT_TRUE(iss.find("function RemoveAutoStartValue(RootKey: Integer; const KeyPath: string): Boolean") != std::string::npos);
        EXPECT_TRUE(iss.find("RemoveAutoStartValue(HKEY_CURRENT_USER, kRunSubKey)") != std::string::npos);
        EXPECT_TRUE(iss.find("if RegDeleteValue(RootKey, KeyPath, '{#MyAppName}') then") != std::string::npos);
        EXPECT_TRUE(iss.find("RegGetSubkeyNames(HKEY_USERS, '', Sids)") != std::string::npos);
        // Inno Setup parses every line whose first non-blank character is '[' as
        // a section tag ("Invalid section tag" compile error), so a wrapped
        // Format() argument list must never start a line in [Code] (last section).
        size_t pos = iss.find("[Code]");
        pos = (pos == std::string::npos) ? std::string::npos : pos + 6;
        size_t bracketLine = std::string::npos;
        while (pos != std::string::npos && pos < iss.size()) {
            const size_t eol = iss.find('\n', pos);
            const std::string line = iss.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
            const size_t first = line.find_first_not_of(" \t\r");
            if (first != std::string::npos && line[first] == '[') { bracketLine = pos; break; }
            if (eol == std::string::npos) break;
            pos = eol + 1;
        }
        EXPECT_EQ(bracketLine, std::string::npos);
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

// v0.16 integration: the timeline editor (v0.13 speech settings, v0.15 assistant
// settings) saves its fields through a load-modify-save cycle on config.json,
// while the main window caches AppConfig and writes it as a whole. The main
// window must take the editor-owned fields from disk before every save.
void TestEditorOwnedConfigMerge() {
    ++g_cases;
    AppConfig main = MakeDefaultAppConfig();
    main.language = "en";
    main.closeBehavior = "exit";
    main.assistantEnabled = false;
    main.assistantProvider = "api";
    main.assistantTimeoutMs = 600'000u;
    AppConfig disk = MakeDefaultAppConfig();
    disk.language = "zh";          // older than the cached copy: must NOT win
    disk.closeBehavior = "tray";
    disk.assistantEnabled = true;  // saved by the editor: must win
    disk.assistantProvider = "cli";
    disk.assistantCliCommand = "mortalsc-mcp.exe serve --bridge";
    disk.assistantApiBaseUrl = "https://api.example.invalid/v1";
    disk.assistantApiModel = "m";
    disk.assistantApiKey = "k";
    disk.assistantTimeoutMs = 45'000u;
    disk.speechChannel = "api";
    disk.speechLanguage = "en-US";
    disk.speechApiEnabled = true;
    disk.speechApiEndpoint = "https://speech.example.invalid/v1";
    disk.speechApiKey = "sk";
    disk.speechApiModel = "whisper-1";
    MergeEditorOwnedAppConfigFields(main, disk);
    // Main-window-owned fields stay as cached.
    EXPECT_EQ(main.language, std::string("en"));
    EXPECT_EQ(main.closeBehavior, std::string("exit"));
    EXPECT_EQ(main.onboardingCompleted, MakeDefaultAppConfig().onboardingCompleted);
    // Editor-owned fields follow the disk.
    EXPECT_TRUE(main.assistantEnabled);
    EXPECT_EQ(main.assistantProvider, std::string("cli"));
    EXPECT_EQ(main.assistantCliCommand, std::string("mortalsc-mcp.exe serve --bridge"));
    EXPECT_EQ(main.assistantApiBaseUrl, std::string("https://api.example.invalid/v1"));
    EXPECT_EQ(main.assistantApiModel, std::string("m"));
    EXPECT_EQ(main.assistantApiKey, std::string("k"));
    EXPECT_EQ(main.assistantTimeoutMs, 45'000u);
    EXPECT_EQ(main.speechChannel, std::string("api"));
    EXPECT_EQ(main.speechLanguage, std::string("en-US"));
    EXPECT_TRUE(main.speechApiEnabled);
    EXPECT_EQ(main.speechApiEndpoint, std::string("https://speech.example.invalid/v1"));
    EXPECT_EQ(main.speechApiKey, std::string("sk"));
    EXPECT_EQ(main.speechApiModel, std::string("whisper-1"));
    // The merged object survives the real config.json round trip (the DPAPI-protected
    // keys come back as plaintext through ParseAppConfigFromJson).
    const AppConfig back = ParseAppConfigFromJson(SerializeAppConfigToJson(main));
    EXPECT_TRUE(back.assistantEnabled);
    EXPECT_EQ(back.assistantProvider, std::string("cli"));
    EXPECT_EQ(back.assistantCliCommand, std::string("mortalsc-mcp.exe serve --bridge"));
    EXPECT_EQ(back.assistantApiBaseUrl, std::string("https://api.example.invalid/v1"));
    EXPECT_EQ(back.assistantApiKey, std::string("k"));
    EXPECT_EQ(back.assistantTimeoutMs, 45'000u);
    EXPECT_EQ(back.speechChannel, std::string("api"));
    EXPECT_EQ(back.speechApiKey, std::string("sk"));
    EXPECT_EQ(back.language, std::string("en"));
    EXPECT_EQ(back.closeBehavior, std::string("exit"));
}

// ---------------------------------------------------------------------------
// Settings centre XAML event bindings: every handler MainWindow.xaml names is
// declared in MainWindow.xaml.h and defined in MainWindow.xaml.cpp, and every
// input control of the assistant page carries the change event of its kind.
// The "单轮超时" combo once had none, so a change left the page Clean and was
// silently dropped on a page / language switch.
// ---------------------------------------------------------------------------

void TestSettingsXamlEventBindings() {
    ++g_cases;
    namespace fs = std::filesystem;
    const fs::path root = FindRepoRoot();
    EXPECT_FALSE(root.empty());
    if (root.empty()) return;
    const fs::path appDir = root / "src" / "app";
    const std::string xaml = ReadFileBytes(appDir / "MainWindow.xaml");
    const std::string header = ReadFileBytes(appDir / "MainWindow.xaml.h");
    const std::string source = ReadFileBytes(appDir / "MainWindow.xaml.cpp");
    EXPECT_FALSE(xaml.empty());
    EXPECT_FALSE(header.empty());
    EXPECT_FALSE(source.empty());
    if (xaml.empty() || header.empty() || source.empty()) return;

    // (a) Assistant page inputs: the opening tag carries the control's change event.
    struct Input { const char* name; const char* type; const char* attr; };
    static constexpr Input kAssistantInputs[] = {
        {"SettingsAssistantEnabledToggle", "ToggleSwitch", "Toggled"},
        {"SettingsAssistantProviderCombo", "ComboBox", "SelectionChanged"},
        {"SettingsAssistantCliCommandBox", "TextBox", "TextChanged"},
        {"SettingsAssistantApiUrlBox", "TextBox", "TextChanged"},
        {"SettingsAssistantApiModelBox", "TextBox", "TextChanged"},
        {"SettingsAssistantApiKeyBox", "PasswordBox", "PasswordChanged"},
        {"SettingsAssistantTimeoutCombo", "ComboBox", "SelectionChanged"},
    };
    for (const Input& in : kAssistantInputs) {
        const std::string openTag = "<" + std::string(in.type) + " x:Name=\"" + in.name + "\"";
        const size_t at = xaml.find(openTag);
        EXPECT_TRUE(at != std::string::npos);
        if (at == std::string::npos) continue;
        const size_t end = xaml.find('>', at);
        EXPECT_TRUE(end != std::string::npos);
        if (end == std::string::npos) continue;
        const std::string tag = xaml.substr(at, end - at);
        const std::string binding = std::string(in.attr) + "=\"";
        const size_t b = tag.find(binding);
        EXPECT_TRUE(b != std::string::npos);
        if (b == std::string::npos) {
            std::cerr << "   assistant input without " << in.attr << " binding: " << in.name << "\n";
            continue;
        }
        const size_t nameStart = b + binding.size();
        const size_t nameEnd = tag.find('"', nameStart);
        const std::string handler = tag.substr(nameStart, nameEnd == std::string::npos ? std::string::npos : nameEnd - nameStart);
        EXPECT_FALSE(handler.empty());
        EXPECT_TRUE(header.find("void " + handler + "(") != std::string::npos);
        EXPECT_TRUE(source.find("void MainWindow::" + handler + "(") != std::string::npos);
    }

    // (b) Every handler named by an event attribute in MainWindow.xaml is
    //     declared in the header and defined in the source (the XAML compiler
    //     only fails the build for a missing definition; a stale declaration
    //     or a typo in the .h passes silently until the page is opened).
    static constexpr std::string_view kEventAttrs[] = {
        "Click=\"", "SelectionChanged=\"", "Toggled=\"", "TextChanged=\"", "PasswordChanged=\"", "ValueChanged=\""
    };
    std::set<std::string> handlers;
    for (const std::string_view attr : kEventAttrs) {
        size_t pos = 0;
        while ((pos = xaml.find(attr, pos)) != std::string::npos) {
            // A whole attribute (`Click="` must not match inside `ItemClick="`).
            const bool whole = pos > 0 && (xaml[pos - 1] == ' ' || xaml[pos - 1] == '\t' || xaml[pos - 1] == '\n' || xaml[pos - 1] == '\r');
            const size_t start = pos + attr.size();
            const size_t close = xaml.find('"', start);
            if (close == std::string::npos) break;
            if (whole) {
                const std::string name = xaml.substr(start, close - start);
                if (!name.empty() && name.find('{') == std::string::npos && name.find(' ') == std::string::npos) handlers.insert(name);
            }
            pos = close;
        }
    }
    size_t missingDecl = 0;
    size_t missingDef = 0;
    for (const std::string& h : handlers) {
        if (header.find("void " + h + "(") == std::string::npos) {
            ++missingDecl;
            std::cerr << "   XAML handler not declared: " << h << "\n";
        }
        if (source.find("void MainWindow::" + h + "(") == std::string::npos) {
            ++missingDef;
            std::cerr << "   XAML handler not defined: " << h << "\n";
        }
    }
    EXPECT_EQ(missingDecl, size_t(0));
    EXPECT_EQ(missingDef, size_t(0));
    // 166 unique handlers for 181 bindings when this scan was added; the floor
    // only guards against the scan silently matching nothing.
    EXPECT_TRUE(handlers.size() >= 160);
    std::cout << "   MainWindow.xaml event handlers scanned: " << handlers.size() << "\n";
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

// ---------------------------------------------------------------------------
// Review regression: strict SemVer 2.0 grammar (P1-1 / P3-1)
//
// The version string is no longer used to build any path, but it still has to
// be a grammar-valid SemVer so nothing surprising reaches logs, the UI or a
// future file name: leading zeros, path separators, whitespace, control
// characters, device names and empty identifier lists are all rejected.
// ---------------------------------------------------------------------------

void TestSemanticVersionStrictGrammar() {
    ++g_cases;
    SemanticVersion v;
    // Accepted forms (an optional leading v/V, build metadata may keep leading zeros).
    EXPECT_TRUE(ParseSemanticVersion("v0.16.0", v));
    EXPECT_EQ(ToString(v), std::string("0.16.0"));
    EXPECT_TRUE(ParseSemanticVersion("V0.16.0", v));
    EXPECT_TRUE(ParseSemanticVersion("1.2.3+build.7", v));
    EXPECT_TRUE(v.prerelease.empty());
    EXPECT_EQ(v.buildMetadata, std::string("build.7"));
    EXPECT_EQ(ToString(v), std::string("1.2.3"));          // build metadata is not part of the identity
    EXPECT_TRUE(ParseSemanticVersion("1.2.3+build.007", v));
    EXPECT_TRUE(ParseSemanticVersion("1.2.3-0", v));        // a lone "0" is a valid numeric identifier
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-rc.1+build_7.x", v)); // '_' is outside the identifier alphabet
    EXPECT_TRUE(ParseSemanticVersion("1.2.3-rc.1+build-7.x", v));
    EXPECT_EQ(v.prerelease, std::string("rc.1"));
    EXPECT_EQ(v.buildMetadata, std::string("build-7.x"));

    // Leading zeros in the core numeric parts.
    EXPECT_FALSE(ParseSemanticVersion("0.16.01", v));
    EXPECT_FALSE(ParseSemanticVersion("00.16.0", v));
    EXPECT_FALSE(ParseSemanticVersion("0.016.0", v));
    EXPECT_FALSE(ParseSemanticVersion("0.16.0-01", v));
    EXPECT_FALSE(ParseSemanticVersion("0.16.0-beta.01", v));
    // Empty prerelease / build lists and empty identifiers.
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3+", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-+", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-a..b", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3+a..b", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-.a", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3+a.", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-.", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3+build.7+more", v)); // '+' may appear once
    // Path separators, other separators, whitespace, control characters anywhere after the core.
    EXPECT_FALSE(ParseSemanticVersion("1.2.3+build/x", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3+build\\x", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-a/b", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-a_b", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3 a", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-a b", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3\t", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3+build.7 ", v));
    EXPECT_FALSE(ParseSemanticVersion(" 1.2.3", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3+\x01", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3-\x7f", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3+build.7\x01", v));
    // Structural damage and path / device-name tricks.
    EXPECT_FALSE(ParseSemanticVersion("1..3", v));
    EXPECT_FALSE(ParseSemanticVersion(".2.3", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.", v));
    EXPECT_FALSE(ParseSemanticVersion("1.2.3.4", v));
    EXPECT_FALSE(ParseSemanticVersion("..", v));
    EXPECT_FALSE(ParseSemanticVersion("CON", v));
    EXPECT_FALSE(ParseSemanticVersion("NUL.txt", v));
    EXPECT_FALSE(ParseSemanticVersion("\\\\server\\share", v));
    EXPECT_FALSE(ParseSemanticVersion("..\\..\\MortalSC.exe", v));
    EXPECT_FALSE(ParseSemanticVersion("C:\\Temp\\1.2.3", v));
    // Oversized input is refused outright (no buffer surprises), the limit itself is fine.
    EXPECT_FALSE(ParseSemanticVersion(std::string(129, '1'), v));
    EXPECT_TRUE(ParseSemanticVersion("1.2.3-" + std::string(120, 'a'), v)); // 126 characters
    EXPECT_TRUE(v.valid);
    EXPECT_EQ(v.prerelease.size(), 120u);
    // Every rejection resets the output, never leaves it half-filled.
    EXPECT_FALSE(ParseSemanticVersion("1.2.3+build.7/", v));
    EXPECT_FALSE(v.valid);
    EXPECT_EQ(v.major, 0u);
    EXPECT_EQ(v.minor, 0u);
    EXPECT_EQ(v.patch, 0u);
    EXPECT_TRUE(v.prerelease.empty());
    EXPECT_TRUE(v.buildMetadata.empty());

    // Numeric prerelease identifiers compare by decimal length first, so
    // arbitrarily long numbers never overflow an integer type.
    SemanticVersion a, b;
    EXPECT_TRUE(ParseSemanticVersion("1.0.0-" + std::string(30, '9'), a));   // 30 nines
    EXPECT_TRUE(ParseSemanticVersion("1.0.0-1" + std::string(30, '0'), b));  // 10^30 (31 digits)
    EXPECT_TRUE(CompareSemanticVersions(a, b) < 0);
    EXPECT_TRUE(CompareSemanticVersions(b, a) > 0);
    EXPECT_TRUE(IsNewerVersion(b, a));
    EXPECT_FALSE(IsNewerVersion(a, b));
    EXPECT_TRUE(ParseSemanticVersion("1.0.0-" + std::string(30, '9'), b));
    EXPECT_EQ(CompareSemanticVersions(a, b), 0);
    EXPECT_FALSE(IsNewerVersion(a, b));
    // Hand-built identifiers far beyond the parser limit still compare correctly.
    SemanticVersion huge; huge.major = 1; huge.valid = true; huge.prerelease = std::string(300, '9');
    SemanticVersion huger; huger.major = 1; huger.valid = true; huger.prerelease = "1" + std::string(300, '0');
    EXPECT_TRUE(CompareSemanticVersions(huge, huger) < 0);  // 300 digits < 301 digits despite the leading 9
    EXPECT_TRUE(CompareSemanticVersions(huger, huge) > 0);
    huger.prerelease = std::string(300, '9');
    EXPECT_EQ(CompareSemanticVersions(huge, huger), 0);
    huger.prerelease = std::string(299, '9') + "8";
    EXPECT_TRUE(CompareSemanticVersions(huger, huge) < 0); // same length: the digits decide
    // Build metadata never affects precedence.
    EXPECT_TRUE(ParseSemanticVersion("1.2.3-rc.1+build.1", a));
    EXPECT_TRUE(ParseSemanticVersion("1.2.3-rc.1+build.999", b));
    EXPECT_EQ(CompareSemanticVersions(a, b), 0);
    EXPECT_FALSE(IsNewerVersion(a, b));
}

// ---------------------------------------------------------------------------
// Review regression: manifest schema / sizeBytes / version strictness (P3-1, P1-1)
// ---------------------------------------------------------------------------

void TestUpdateManifestStrictness() {
    ++g_cases;
    std::string detail;
    auto expectError = [&](UpdateManifestError expected, const std::string& json) {
        std::string d;
        Result<UpdateManifest> r = ParseUpdateManifest(json, UpdateChannel::Stable, &d);
        const std::string prefix = std::string("manifest:") + ToString(expected) + ":";
        const bool ok = !r.Ok() && r.error.code == ErrorCode::InvalidArgument
            && r.error.hresult == static_cast<int32_t>(expected)
            && r.error.message.rfind(prefix, 0) == 0 && !d.empty();
        if (!ok) {
            std::cerr << "        manifest: " << json << "\n        result: "
                      << (r.Ok() ? "accepted" : r.error.message) << "\n";
        }
        EXPECT_TRUE(ok);
    };

    // sizeBytes absent or null: no size expectation, the download cap stays 1 GiB.
    const char* kNoSize = R"json({
  "schema": 1,
  "channel": "stable",
  "version": "0.16.1",
  "installer": { "url": "https://example.invalid/MortalSC-Setup-0.16.1.exe", "sha256": "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" }
})json";
    Result<UpdateManifest> absent = ParseUpdateManifest(kNoSize, UpdateChannel::Stable, &detail);
    EXPECT_TRUE(absent.Ok());
    EXPECT_FALSE(absent.value.hasSizeBytes);
    EXPECT_EQ(absent.value.sizeBytes, 0ull);
    Result<UpdateManifest> null = ParseUpdateManifest(ReplaceAll(kValidStableManifest, "\"sizeBytes\": 52428800", "\"sizeBytes\": null"),
                                                      UpdateChannel::Stable);
    EXPECT_TRUE(null.Ok());
    EXPECT_FALSE(null.value.hasSizeBytes);
    Result<UpdateManifest> sized = ParseUpdateManifest(kValidStableManifest, UpdateChannel::Stable);
    EXPECT_TRUE(sized.Ok());
    EXPECT_TRUE(sized.value.hasSizeBytes);
    EXPECT_EQ(sized.value.sizeBytes, 52428800ull);
    // Exactly the download cap is still acceptable.
    EXPECT_TRUE(ParseUpdateManifest(ReplaceAll(kValidStableManifest, "\"sizeBytes\": 52428800", "\"sizeBytes\": 1073741824"),
                                    UpdateChannel::Stable).Ok());

    // "schema" must be the number 1: missing, string, boolean, null and other numbers are rejected.
    expectError(UpdateManifestError::Malformed, ReplaceAll(kValidStableManifest, "\"schema\": 1,", ""));
    expectError(UpdateManifestError::Malformed, ReplaceAll(kValidStableManifest, "\"schema\": 1", "\"schema\": \"1\""));
    expectError(UpdateManifestError::Malformed, ReplaceAll(kValidStableManifest, "\"schema\": 1", "\"schema\": 0"));
    expectError(UpdateManifestError::Malformed, ReplaceAll(kValidStableManifest, "\"schema\": 1", "\"schema\": 1.5"));
    expectError(UpdateManifestError::Malformed, ReplaceAll(kValidStableManifest, "\"schema\": 1", "\"schema\": null"));
    expectError(UpdateManifestError::Malformed, ReplaceAll(kValidStableManifest, "\"schema\": 1", "\"schema\": true"));
    expectError(UpdateManifestError::Malformed, ReplaceAll(kValidStableManifest, "\"schema\": 1", "\"schema\": [1]"));
    // sizeBytes: string, zero, negative, fractional and over the 1 GiB cap.
    expectError(UpdateManifestError::InvalidSize, ReplaceAll(kValidStableManifest, "\"sizeBytes\": 52428800", "\"sizeBytes\": \"52428800\""));
    expectError(UpdateManifestError::InvalidSize, ReplaceAll(kValidStableManifest, "\"sizeBytes\": 52428800", "\"sizeBytes\": 0"));
    expectError(UpdateManifestError::InvalidSize, ReplaceAll(kValidStableManifest, "\"sizeBytes\": 52428800", "\"sizeBytes\": -5"));
    expectError(UpdateManifestError::InvalidSize, ReplaceAll(kValidStableManifest, "\"sizeBytes\": 52428800", "\"sizeBytes\": 1.5"));
    expectError(UpdateManifestError::InvalidSize, ReplaceAll(kValidStableManifest, "\"sizeBytes\": 52428800", "\"sizeBytes\": 1073741825"));
    expectError(UpdateManifestError::InvalidSize, ReplaceAll(kValidStableManifest, "\"sizeBytes\": 52428800", "\"sizeBytes\": true"));
    // version: strict SemVer (the string is never used for a path, but it still must be clean).
    expectError(UpdateManifestError::InvalidVersion, ReplaceAll(kValidStableManifest, "\"0.16.1\"", "\"0.16.01\""));
    expectError(UpdateManifestError::InvalidVersion, ReplaceAll(kValidStableManifest, "\"0.16.1\"", "\"0.16.1+build/7\""));
    expectError(UpdateManifestError::InvalidVersion, ReplaceAll(kValidStableManifest, "\"0.16.1\"", "\"0.16.1+\""));
    expectError(UpdateManifestError::InvalidVersion, ReplaceAll(kValidStableManifest, "\"0.16.1\"", "\"..\\\\..\\\\evil\""));
    expectError(UpdateManifestError::InvalidVersion, ReplaceAll(kValidStableManifest, "\"0.16.1\"", "\"CON\""));
    expectError(UpdateManifestError::InvalidVersion, ReplaceAll(kValidStableManifest, "\"0.16.1\"", "\"0.16.1\\u0001\""));
    expectError(UpdateManifestError::InvalidVersion, ReplaceAll(kValidStableManifest, "\"0.16.1\"", "\"0.16.1/1\""));
    expectError(UpdateManifestError::InvalidVersion, ReplaceAll(kValidStableManifest, "\"version\": \"0.16.1\",", ""));
    // A build-metadata version is accepted end to end.
    Result<UpdateManifest> build = ParseUpdateManifest(ReplaceAll(kValidStableManifest, "\"0.16.1\"", "\"0.16.1+build.7\""),
                                                       UpdateChannel::Stable);
    EXPECT_TRUE(build.Ok());
    if (build.Ok()) EXPECT_EQ(build.value.version, std::string("0.16.1+build.7"));
}

// ---------------------------------------------------------------------------
// Review regression: update installer gate sequencing (P2-2, pure decision table)
// ---------------------------------------------------------------------------

void TestUpdateInstallGateSequencing() {
    ++g_cases;
    // No verified installer -> nothing to launch, regardless of activity.
    EXPECT_EQ(DecideInstallGate(false, false, false), InstallGateDecision::AbortNoInstaller);
    EXPECT_EQ(DecideInstallGate(true, false, false), InstallGateDecision::AbortNoInstaller);
    EXPECT_EQ(DecideInstallGate(false, true, false), InstallGateDecision::AbortNoInstaller);
    EXPECT_EQ(DecideInstallGate(true, true, false), InstallGateDecision::AbortNoInstaller);
    // Verified installer: idle -> launch; recording / export -> confirm first.
    EXPECT_EQ(DecideInstallGate(false, false, true), InstallGateDecision::LaunchAndExit);
    EXPECT_EQ(DecideInstallGate(true, false, true), InstallGateDecision::ConfirmRecordingFirst);
    EXPECT_EQ(DecideInstallGate(false, true, true), InstallGateDecision::ConfirmExportFirst);
    EXPECT_EQ(DecideInstallGate(true, true, true), InstallGateDecision::ConfirmRecordingFirst);
    // Only a *confirmed* answer on a launch decision launches; a cancel and
    // "no installer" always abort (the caller then discards the staged file).
    const InstallGateDecision launchDecisions[] = {
        InstallGateDecision::LaunchAndExit, InstallGateDecision::ConfirmRecordingFirst, InstallGateDecision::ConfirmExportFirst };
    for (InstallGateDecision decision : launchDecisions) {
        EXPECT_EQ(ApplyInstallGateAnswer(decision, InstallGateAnswer::Confirmed), InstallGateOutcome::LaunchInstaller);
        EXPECT_EQ(ApplyInstallGateAnswer(decision, InstallGateAnswer::Cancelled), InstallGateOutcome::Abort);
    }
    EXPECT_EQ(ApplyInstallGateAnswer(InstallGateDecision::AbortNoInstaller, InstallGateAnswer::Confirmed), InstallGateOutcome::Abort);
    EXPECT_EQ(ApplyInstallGateAnswer(InstallGateDecision::AbortNoInstaller, InstallGateAnswer::Cancelled), InstallGateOutcome::Abort);
    // Sequencing invariant re-evaluated after the confirmation workflow: the
    // installer only ever launches from an Idle, export-free process.
    EXPECT_TRUE(ShouldLaunchInstaller(false, false, true));
    EXPECT_FALSE(ShouldLaunchInstaller(true, false, true));    // recording still active (user kept recording)
    EXPECT_FALSE(ShouldLaunchInstaller(false, true, true));    // export still running
    EXPECT_FALSE(ShouldLaunchInstaller(false, false, false));  // nothing verified / staged
    EXPECT_FALSE(ShouldLaunchInstaller(true, true, false));
    EXPECT_FALSE(ShouldLaunchInstaller(false, false, false));
    EXPECT_EQ(ToString(InstallGateDecision::LaunchAndExit), std::string("launch-and-exit"));
    EXPECT_EQ(ToString(InstallGateDecision::ConfirmRecordingFirst), std::string("confirm-recording-first"));
    EXPECT_EQ(ToString(InstallGateDecision::ConfirmExportFirst), std::string("confirm-export-first"));
    EXPECT_EQ(ToString(InstallGateDecision::AbortNoInstaller), std::string("abort-no-installer"));
    EXPECT_EQ(ToString(InstallGateOutcome::LaunchInstaller), std::string("launch-installer"));
    EXPECT_EQ(ToString(InstallGateOutcome::Abort), std::string("abort"));
}

// ---------------------------------------------------------------------------
// Review regression: publisher pin matching (P2-1, pure)
// ---------------------------------------------------------------------------

void TestPublisherPinMatching() {
    ++g_cases;
    // The compiled-in pin is intentionally empty: fail closed until a release
    // code-signing certificate exists (an empty pin never accepts anything).
    const PublisherPin def = DefaultPublisherPin();
    EXPECT_FALSE(def.Configured());
    EXPECT_TRUE(def.sha256ThumbprintsHex.empty());
    EXPECT_TRUE(def.spkiSha256Hex.empty());
    EXPECT_TRUE(def.subjectCommonName.empty());
    EXPECT_EQ(ToString(SignatureStatus::PublisherNotConfigured), std::string("publisher_not_configured"));
    EXPECT_EQ(ToString(SignatureStatus::PublisherMismatch), std::string("publisher_mismatch"));
    EXPECT_EQ(ToString(SignatureStatus::NotSigned), std::string("not_signed"));
    EXPECT_EQ(ToString(SignatureStatus::Invalid), std::string("invalid"));

    SignerInfo signer;
    signer.valid = true;
    signer.thumbprintSha256Hex = std::string(64, 'a');
    signer.spkiSha256Hex = std::string(64, 'b');
    signer.subjectCommonName = "MortalSC";

    PublisherPin none;
    EXPECT_FALSE(SignerMatchesPin(signer, none));               // nothing configured: never a match
    PublisherPin cnOnly; cnOnly.subjectCommonName = "mortalsc";
    EXPECT_TRUE(SignerMatchesPin(signer, cnOnly));               // CN compare is case-insensitive
    PublisherPin cnOther; cnOther.subjectCommonName = "Other";
    EXPECT_FALSE(SignerMatchesPin(signer, cnOther));
    PublisherPin tp; tp.sha256ThumbprintsHex.push_back(std::string(64, 'A'));
    EXPECT_TRUE(SignerMatchesPin(signer, tp));                   // hex compare is case-insensitive
    PublisherPin tpOther; tpOther.sha256ThumbprintsHex.push_back(std::string(64, 'c'));
    EXPECT_FALSE(SignerMatchesPin(signer, tpOther));
    PublisherPin spki; spki.spkiSha256Hex.push_back(std::string(64, 'B'));
    EXPECT_TRUE(SignerMatchesPin(signer, spki));
    PublisherPin spkiOther; spkiOther.spkiSha256Hex.push_back(std::string(64, 'c'));
    EXPECT_FALSE(SignerMatchesPin(signer, spkiOther));
    // A configured hash wins over the CN: a matching CN with a differing hash is
    // a mismatch, a matching hash with a different CN is a match (the hash is
    // the stronger identity, CNs are not unique).
    PublisherPin hashPlusCn; hashPlusCn.sha256ThumbprintsHex.push_back(std::string(64, 'c')); hashPlusCn.subjectCommonName = "MortalSC";
    EXPECT_FALSE(SignerMatchesPin(signer, hashPlusCn));
    PublisherPin hashPlusOtherCn; hashPlusOtherCn.spkiSha256Hex.push_back(std::string(64, 'b')); hashPlusOtherCn.subjectCommonName = "Someone Else";
    EXPECT_TRUE(SignerMatchesPin(signer, hashPlusOtherCn));
    // Certificate rotation: several accepted certificates, any one matches.
    PublisherPin rotation; rotation.sha256ThumbprintsHex.push_back(std::string(64, 'c')); rotation.sha256ThumbprintsHex.push_back(std::string(64, 'a'));
    EXPECT_TRUE(SignerMatchesPin(signer, rotation));
    // No certificate extracted -> never a match, whatever the pin says.
    SignerInfo noCert; noCert.subjectCommonName = "MortalSC"; noCert.thumbprintSha256Hex = std::string(64, 'a');
    EXPECT_FALSE(SignerMatchesPin(noCert, cnOnly));
    EXPECT_FALSE(SignerMatchesPin(noCert, tp));
    // Empty hash entries are ignored, never a wildcard.
    PublisherPin emptyHash; emptyHash.sha256ThumbprintsHex.push_back(""); emptyHash.subjectCommonName = "MortalSC";
    EXPECT_FALSE(SignerMatchesPin(signer, emptyHash));
    // Missing fields on the signer side never match a configured hash.
    SignerInfo noThumbprint = signer; noThumbprint.thumbprintSha256Hex.clear();
    EXPECT_FALSE(SignerMatchesPin(noThumbprint, tp));
    SignerInfo noCn = signer; noCn.subjectCommonName.clear();
    EXPECT_FALSE(SignerMatchesPin(noCn, cnOnly));
}

// ---------------------------------------------------------------------------
// Review regression: real WinVerifyTrust chain + signer extraction + tamper (P2-1)
//
// There is no test code-signing certificate in the release trust chain, so the
// pin logic is covered with an injectable trust step (below). This case runs the
// real provider against Microsoft-signed binaries that are embedded-signed: no
// UI, bounded time, correct status mapping and signer extraction -- and a
// tampered copy of the same binary must never validate, even when the manifest
// hash matches the tampered bytes exactly.
//
// Windows 11 24H2+ ships most System32 files catalog-signed only (no embedded
// Authenticode); WinVerifyTrust(WTD_CHOICE_FILE) then correctly answers
// TRUST_E_NOSIGNATURE -- exactly what an unsigned installer would get. The test
// therefore walks a list of commonly embedded-signed samples (OS shell,
// PowerShell 7, .NET host, VS installer, VC++ runtime) and uses the first one
// whose chain verifies with the production flags.
//
// Whether such a sample exists depends on the machine (and on offline chain
// building), so every sample-dependent check is collected into a failure list
// that is asserted as a whole: the assertion count of this case is identical
// with or without a sample, which keeps the CI / gate regression bounds exact.
// ---------------------------------------------------------------------------

void TestRealTrustChainAndTamperRejection() {
    ++g_cases;
    const std::filesystem::path tempDir = MakeTempDir() / ("trust_" + std::to_string(GetTickCount64()));
    std::filesystem::create_directories(tempDir);
    const auto envDir = [](const wchar_t* name) -> std::filesystem::path {
        wchar_t buffer[MAX_PATH] = {};
        const DWORD length = GetEnvironmentVariableW(name, buffer, MAX_PATH);
        if (length == 0 || length >= MAX_PATH) return {};
        return std::filesystem::path(buffer);
    };
    wchar_t windowsDir[MAX_PATH] = {};
    GetWindowsDirectoryW(windowsDir, MAX_PATH);
    const std::filesystem::path winDir(windowsDir);
    const std::filesystem::path programFiles = envDir(L"ProgramFiles");
    const std::filesystem::path programFilesX86 = envDir(L"ProgramFiles(x86)");
    // Embedded-signed samples in order of preference. Each is copied to the
    // temp directory first so the provider sees a regular file, not a System32
    // (catalog) context.
    std::vector<std::filesystem::path> candidates;
    candidates.push_back(winDir / L"explorer.exe");
    if (!programFiles.empty()) {
        candidates.push_back(programFiles / L"PowerShell" / L"7" / L"pwsh.exe"); // present on GitHub runners
        candidates.push_back(programFiles / L"dotnet" / L"dotnet.exe");
    }
    if (!programFilesX86.empty()) candidates.push_back(programFilesX86 / L"Microsoft Visual Studio" / L"Installer" / L"vswhere.exe");
    candidates.push_back(winDir / L"System32" / L"concrt140.dll");
    candidates.push_back(winDir / L"System32" / L"vcruntime140.dll");
    candidates.push_back(winDir / L"System32" / L"msvcp140.dll");
    candidates.push_back(winDir / L"System32" / L"appverif.exe");
    candidates.push_back(winDir / L"System32" / L"d3dref9.dll");
    candidates.push_back(winDir / L"System32" / L"notepad.exe");
    candidates.push_back(winDir / L"System32" / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe");
    candidates.push_back(winDir / L"System32" / L"kernel32.dll");

    const std::filesystem::path genuine = tempDir / L"genuine.bin";
    std::string sampleName;
    std::string bytes;
    SignatureVerifyResult good;
    good.status = SignatureStatus::Error;
    int examined = 0;
    for (const std::filesystem::path& candidate : candidates) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(candidate, ec)) continue;
        std::string content = ReadFileBytes(candidate);
        if (content.size() <= 8192) continue;
        {
            std::ofstream out(genuine, std::ios::binary | std::ios::trunc);
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
        }
        ++examined;
        const SignatureVerifyResult probe = VerifyAuthenticodeSignature(PathToUtf8(genuine), kSignatureVerifyTimeoutMs);
        std::cout << "        sample " << PathToUtf8(candidate.filename()) << ": " << ToString(probe.status)
                  << " hr=0x" << std::hex << static_cast<uint32_t>(probe.hresult) << std::dec << "\n";
        if (probe.status == SignatureStatus::Valid) {
            good = probe;
            bytes = std::move(content);
            sampleName = PathToUtf8(candidate.filename());
            break;
        }
    }
    EXPECT_TRUE(examined > 0);
    EXPECT_FALSE(good.timedOut);
    // The raw chain check never applies the (empty) publisher pin itself.
    EXPECT_NE(good.status, SignatureStatus::PublisherNotConfigured);
    EXPECT_NE(good.status, SignatureStatus::PublisherMismatch);
    // A valid chain always yields a signer; anything else never does.
    EXPECT_EQ(good.signer.valid, good.status == SignatureStatus::Valid);
    std::cout << "        chosen sample: " << (sampleName.empty() ? "<none>" : sampleName) << " -> " << ToString(good.status)
              << " hr=0x" << std::hex << static_cast<uint32_t>(good.hresult) << std::dec
              << " cn='" << good.signer.subjectCommonName << "'\n";

    std::vector<std::string> failures;
    const auto record = [&failures](bool ok, const char* what) {
        if (!ok) failures.push_back(what);
    };
    const auto report = [&failures]() {
        for (const std::string& failure : failures) std::cout << "        [FAIL] " << failure << "\n";
    };
    if (bytes.empty()) {
        std::cout << "        no embedded-signed sample with a verifiable chain on this machine ("
                  << examined << " examined); sample-dependent checks skipped\n";
    } else {
        record(good.signer.thumbprintSha256Hex.size() == 64 && IsValidSha256Hex(good.signer.thumbprintSha256Hex),
               "signer thumbprint is SHA-256 hex");
        record(good.signer.spkiSha256Hex.size() == 64 && IsValidSha256Hex(good.signer.spkiSha256Hex),
               "signer SPKI is SHA-256 hex");
        record(good.signer.subjectCommonName.find("Microsoft") != std::string::npos, "signer subject names Microsoft");
        // The signer identity is stable and deterministic across calls, and a
        // verification finishes well within its budget.
        const auto started = std::chrono::steady_clock::now();
        const SignatureVerifyResult again = VerifyAuthenticodeSignature(PathToUtf8(genuine), kSignatureVerifyTimeoutMs);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        record(elapsed < 30000 && !again.timedOut, "second verification stays within its budget");
        record(again.status == SignatureStatus::Valid, "second verification is valid");
        record(again.signer.thumbprintSha256Hex == good.signer.thumbprintSha256Hex
                   && again.signer.spkiSha256Hex == good.signer.spkiSha256Hex
                   && again.signer.subjectCommonName == good.signer.subjectCommonName,
               "signer extraction is deterministic");
        // Legacy chain-only API: a genuine, correctly-hashed file is "safe" there ...
        bool ok = false;
        const std::string genuineHex = Sha256HexFile(PathToUtf8(genuine), &ok);
        record(ok, "hash of the genuine sample is computed");
        const InstallerVerification legacy = VerifyDownloadedInstaller(PathToUtf8(genuine), genuineHex);
        record(legacy.SafeToInstall(), "legacy chain-only API accepts the genuine, correctly-hashed sample");
    }
    EXPECT_EQ(failures.size(), 0u);
    report();

    // Tampered copy of the same bytes: the digest check must fail; it must never
    // read as Valid (and not as NotSigned either when a signature is embedded).
    std::string flipped = bytes;
    if (!bytes.empty()) {
        flipped[bytes.size() / 2] = static_cast<char>(flipped[bytes.size() / 2] ^ 0x5a); // inside the image, before the certificate table
    }
    const std::filesystem::path tampered = tempDir / L"tampered.bin";
    {
        std::ofstream out(tampered, std::ios::binary | std::ios::trunc);
        out.write(flipped.data(), static_cast<std::streamsize>(flipped.size()));
    }
    const SignatureVerifyResult bad = VerifyAuthenticodeSignature(PathToUtf8(tampered), kSignatureVerifyTimeoutMs);
    std::cout << "        tampered copy: " << ToString(bad.status) << " hr=0x" << std::hex
              << static_cast<uint32_t>(bad.hresult) << std::dec << "\n";
    EXPECT_NE(bad.status, SignatureStatus::Valid);
    EXPECT_FALSE(bad.timedOut);
    EXPECT_FALSE(bad.signer.valid);
    failures.clear();
    if (!bytes.empty()) {
        record(bad.status != SignatureStatus::NotSigned, "tampered copy still carries the signature blob (not NotSigned)");
        // Even with the manifest hash matching the tampered bytes exactly, the gate stays closed.
        bool ok = false;
        const std::string tamperedHex = Sha256HexFile(PathToUtf8(tampered), &ok);
        record(ok, "hash of the tampered copy is computed");
        const InstallerVerification v = VerifyDownloadedInstaller(PathToUtf8(tampered), tamperedHex);
        record(v.hashMatches && v.sizeMatches && v.actualSizeBytes == bytes.size(),
               "legacy API sees the matching hash / size of the tampered bytes");
        record(v.signature.status == bad.status && !v.SafeToInstall(), "legacy API refuses the tampered copy");

        // ... but even a genuine Microsoft-signed binary is NOT the MortalSC
        // publisher: the staged gate (pin applied, default pin empty) refuses it,
        // so no local / unsigned build can ever auto-install a foreign binary.
        const std::filesystem::path root = tempDir / L"staging";
        StagedDownloadOptions options;
        options.expectedSha256Hex = Sha256Hex(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
        options.expectedSizeBytes = bytes.size();
        options.stagingRootUtf8 = PathToUtf8(root);
        options.fetchOverride = MakeChunkedFetch(bytes, 256 * 1024);
        Result<std::shared_ptr<StagedInstaller>> r = DownloadAndVerifyInstaller("https://example.invalid/MortalSC-Setup.exe", options);
        std::cout << "        staged gate on the genuine sample: " << (r.Ok() ? std::string("accepted") : r.error.message) << "\n";
        record(!r.Ok() && !r.value, "staged gate refuses a genuine foreign (non-publisher) binary");
        record(!r.Ok() && r.error.message.rfind("signature:publisher_not_configured:", 0) == 0
                   && r.error.hresult == static_cast<int32_t>(E_FAIL),
               "refusal reason is publisher_not_configured with E_FAIL");
        record(ListEntries(root, false).size() == 0, "staging root is empty after the pin refusal");

        // ... and the tampered bytes never even reach the pin (digest first).
        options.expectedSha256Hex = Sha256Hex(reinterpret_cast<const uint8_t*>(flipped.data()), flipped.size());
        options.fetchOverride = MakeChunkedFetch(flipped, 256 * 1024);
        r = DownloadAndVerifyInstaller("https://example.invalid/MortalSC-Setup.exe", options);
        std::cout << "        staged gate on the tampered copy: " << (r.Ok() ? std::string("accepted") : r.error.message) << "\n";
        record(!r.Ok() && r.error.message.rfind("signature:", 0) == 0 && r.error.hresult == bad.hresult,
               "tampered bytes fail on the trust step with the provider's own HRESULT");
        record(ListEntries(root, false).size() == 0, "staging root is empty after the trust failure");
    }
    EXPECT_EQ(failures.size(), 0u);
    report();

    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
}

// ---------------------------------------------------------------------------
// Review regression: staged installer download gate (P1-1, P2-3)
//
// The network transfer and the trust provider are replaced by deterministic
// stand-ins so the whole staging flow runs offline and without a certificate;
// only the MortalSC-specific logic is under test: random exclusive directory,
// handle lock, size / hash / signature / pin gates, rename only after
// verification, cleanup on every exit path.
// ---------------------------------------------------------------------------

void TestStagedInstallerDownloadGate() {
    ++g_cases;
    const std::string kBytes = "abc";
    const std::string kHash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    const std::filesystem::path root = MakeTempDir() / ("staging_" + std::to_string(GetTickCount64()));
    const std::string rootUtf8 = PathToUtf8(root);
    const std::string kUrl = "https://example.invalid/MortalSC-Setup-0.16.1.exe";

    PublisherPin pin;
    pin.sha256ThumbprintsHex.push_back(std::string(64, 'a'));
    pin.subjectCommonName = "MortalSC Test Publisher";
    const TrustVerifyFn trustValid = [](const std::wstring&) {
        return MakeTrustResult(SignatureStatus::Valid, std::string(64, 'a').c_str(), "", "MortalSC Test Publisher");
    };
    auto makeOptions = [&]() {
        StagedDownloadOptions o;
        o.expectedSha256Hex = kHash;
        o.expectedSizeBytes = kBytes.size();
        o.stagingRootUtf8 = rootUtf8;
        o.verify.publisher = pin;
        o.verify.trustOverride = trustValid;
        o.fetchOverride = MakeChunkedFetch(kBytes, 2); // no network in tests
        return o;
    };

    // 1. Argument gate: nothing is created before the manifest inputs are sound.
    {
        std::atomic<bool> cancelled{ true };
        StagedDownloadOptions o = makeOptions();
        o.cancel = &cancelled;
        o.fetchOverride = MakeChunkedFetch(kBytes, 2);
        Result<std::shared_ptr<StagedInstaller>> r = DownloadAndVerifyInstaller(kUrl, o);
        EXPECT_FALSE(r.Ok());
        EXPECT_EQ(r.error.code, ErrorCode::Cancelled);
        EXPECT_FALSE(static_cast<bool>(r.value));
        EXPECT_FALSE(std::filesystem::exists(root)); // cancelled before anything was touched

        StagedDownloadOptions badUrl = makeOptions();
        badUrl.fetchOverride = MakeChunkedFetch(kBytes, 2);
        r = DownloadAndVerifyInstaller("http://example.invalid/x.exe", badUrl);
        EXPECT_FALSE(r.Ok());
        EXPECT_EQ(r.error.code, ErrorCode::InvalidArgument);
        EXPECT_FALSE(std::filesystem::exists(root));

        StagedDownloadOptions badHash = makeOptions();
        badHash.expectedSha256Hex = "zz";
        badHash.fetchOverride = MakeChunkedFetch(kBytes, 2);
        r = DownloadAndVerifyInstaller(kUrl, badHash);
        EXPECT_FALSE(r.Ok());
        EXPECT_EQ(r.error.hresult, static_cast<int32_t>(UpdateManifestError::InvalidHash));
        EXPECT_TRUE(r.error.message.rfind("manifest:invalid_hash:", 0) == 0);
        EXPECT_FALSE(std::filesystem::exists(root));

        StagedDownloadOptions relative = makeOptions();
        relative.stagingRootUtf8 = "relative\\staging";
        relative.fetchOverride = MakeChunkedFetch(kBytes, 2);
        r = DownloadAndVerifyInstaller(kUrl, relative);
        EXPECT_FALSE(r.Ok());
        EXPECT_EQ(r.error.code, ErrorCode::InvalidArgument);
    }

    // 2. Success: every gate passes; the file is renamed to .exe only now and
    //    stays locked through the held handle.
    {
        std::atomic<bool> cancel{ false };
        int progressCalls = 0;
        uint64_t seenMaxBytes = 0;
        StagedDownloadOptions o = makeOptions();
        o.cancel = &cancel;
        o.fetchOverride = MakeChunkedFetch(kBytes, 2, nullptr, &progressCalls, &seenMaxBytes);
        Result<std::shared_ptr<StagedInstaller>> r = DownloadAndVerifyInstaller(kUrl, o);
        if (!r.Ok()) std::cerr << "        staging failed: " << r.error.message << "\n";
        EXPECT_TRUE(r.Ok());
        EXPECT_EQ(seenMaxBytes, 3ull);           // manifest sizeBytes doubles as the exact transfer cap
        EXPECT_EQ(progressCalls, 1);
        std::shared_ptr<StagedInstaller> staged = r.value;
        EXPECT_TRUE(static_cast<bool>(staged));
        if (staged) {
            EXPECT_TRUE(staged->Valid());
            EXPECT_TRUE(staged->Finalized());
            // Final path: <root>\<random GUID>\MortalSC-Setup.exe -- never derived from the manifest.
            const std::filesystem::path finalPath(staged->Path());
            const std::filesystem::path finalDir(staged->Directory());
            EXPECT_EQ(finalPath.filename().wstring(), std::wstring(L"MortalSC-Setup.exe"));
            EXPECT_EQ(finalPath.parent_path().wstring(), finalDir.wstring());
            EXPECT_EQ(finalDir.parent_path().wstring(), root.wstring());
            EXPECT_TRUE(LooksLikeGuidName(finalDir.filename().wstring()));
            EXPECT_EQ(staged->PathUtf8(), PathToUtf8(finalPath));
            EXPECT_TRUE(std::filesystem::exists(finalPath));
            EXPECT_FALSE(std::filesystem::exists(finalDir / L"MortalSC-Setup.exe.download"));
            EXPECT_EQ(ReadFileBytesSharedDelete(finalPath), kBytes);
            EXPECT_TRUE(staged->Revalidate());
            EXPECT_TRUE(staged->Revalidate());
            // Handle lock semantics: read + delete-share opens succeed (the loader
            // can map the image), writers and delete-unaware opens are refused.
            const HANDLE reader = CreateFileW(staged->Path().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                              OPEN_EXISTING, 0, nullptr);
            EXPECT_NE(reader, INVALID_HANDLE_VALUE);
            if (reader != INVALID_HANDLE_VALUE) CloseHandle(reader);
            const HANDLE writer = CreateFileW(staged->Path().c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            const DWORD writerError = (writer == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
            if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
            EXPECT_EQ(writer, INVALID_HANDLE_VALUE);
            EXPECT_EQ(writerError, ERROR_SHARING_VIOLATION);
            const HANDLE replaceAttempt = CreateFileW(staged->Path().c_str(), DELETE, FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (replaceAttempt != INVALID_HANDLE_VALUE) CloseHandle(replaceAttempt);
            EXPECT_EQ(replaceAttempt, INVALID_HANDLE_VALUE); // no share-delete on our side: no replacement
            const HANDLE noDeleteShare = CreateFileW(staged->Path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (noDeleteShare != INVALID_HANDLE_VALUE) CloseHandle(noDeleteShare);
            EXPECT_EQ(noDeleteShare, INVALID_HANDLE_VALUE);  // our handle holds DELETE access
            // Path-based hashing still works while the handle is held.
            bool ok = false;
            EXPECT_EQ(Sha256HexFile(staged->PathUtf8(), &ok), kHash);
            EXPECT_TRUE(ok);
            InstallerVerification byPath = VerifyDownloadedInstaller(staged->PathUtf8(), kHash);
            EXPECT_TRUE(byPath.hashMatches);
            EXPECT_TRUE(byPath.sizeMatches);
            EXPECT_NE(byPath.signature.status, SignatureStatus::Valid); // "abc" carries no signature in the real provider
            EXPECT_FALSE(byPath.SafeToInstall());

            // A second download gets its own random directory; Discard removes
            // exactly its own directory and nothing else.
            StagedDownloadOptions o2 = makeOptions();
            Result<std::shared_ptr<StagedInstaller>> r2 = DownloadAndVerifyInstaller(kUrl, o2);
            if (!r2.Ok()) std::cerr << "        second staging failed: " << r2.error.message << "\n";
            EXPECT_TRUE(r2.Ok());
            if (r2.Ok()) {
                EXPECT_NE(r2.value->Directory(), staged->Directory());
                EXPECT_EQ(ListEntries(root, true).size(), 2u);
                const std::filesystem::path otherDir = r2.value->Directory();
                r2.value->Discard();
                EXPECT_FALSE(std::filesystem::exists(otherDir));
                EXPECT_FALSE(r2.value->Finalized());
                EXPECT_FALSE(r2.value->Revalidate());
                EXPECT_TRUE(std::filesystem::exists(staged->Directory()));
                r2.value->Discard(); // idempotent
            }
            // Moving the object transfers the lock; the source is empty.
            {
                StagedInstaller moved = std::move(*staged);
                EXPECT_TRUE(moved.Finalized());
                EXPECT_TRUE(moved.Revalidate());
                EXPECT_FALSE(staged->Valid());
                EXPECT_FALSE(staged->Finalized());
                EXPECT_FALSE(staged->Revalidate());
                EXPECT_TRUE(std::filesystem::exists(moved.Path()));
                *staged = std::move(moved); // move back (also exercises move assignment)
                EXPECT_TRUE(staged->Revalidate());
            }
            // Release keeps the file for the running installer; the next start
            // removes the directory (CleanUpStaleUpdateStagingDirectories).
            const std::filesystem::path dir = staged->Directory();
            const std::filesystem::path file = staged->Path();
            staged->Release();
            EXPECT_FALSE(staged->Finalized());
            EXPECT_FALSE(staged->Revalidate());
            EXPECT_TRUE(std::filesystem::exists(file));
            const HANDLE writerAfterRelease = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            EXPECT_NE(writerAfterRelease, INVALID_HANDLE_VALUE); // handle really closed
            if (writerAfterRelease != INVALID_HANDLE_VALUE) CloseHandle(writerAfterRelease);
            EXPECT_EQ(CleanUpStaleUpdateStagingDirectories(rootUtf8), 1u);
            EXPECT_FALSE(std::filesystem::exists(dir));
            EXPECT_FALSE(std::filesystem::exists(file));
            EXPECT_TRUE(std::filesystem::exists(root)); // the staging root itself is kept
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void TestStagedInstallerRejections() {
    ++g_cases;
    const std::string kBytes = "abc";
    const std::string kHash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    const std::filesystem::path root = MakeTempDir() / ("staging_reject_" + std::to_string(GetTickCount64()));
    const std::string rootUtf8 = PathToUtf8(root);
    const std::string kUrl = "https://example.invalid/MortalSC-Setup-0.16.1.exe";

    PublisherPin pin;
    pin.sha256ThumbprintsHex.push_back(std::string(64, 'a'));
    pin.subjectCommonName = "MortalSC Test Publisher";
    auto makeOptions = [&]() {
        StagedDownloadOptions o;
        o.expectedSha256Hex = kHash;
        o.expectedSizeBytes = kBytes.size();
        o.stagingRootUtf8 = rootUtf8;
        o.verify.publisher = pin;
        o.verify.trustOverride = [](const std::wstring&) {
            return MakeTrustResult(SignatureStatus::Valid, std::string(64, 'a').c_str(), "", "MortalSC Test Publisher");
        };
        o.fetchOverride = MakeChunkedFetch(kBytes, 2); // no network in tests
        return o;
    };
    auto expectClean = [&]() {
        // No .exe / .download anywhere, no directory left in the staging root.
        EXPECT_EQ(ListEntries(root, false).size(), 0u);
    };
    auto expectFailure = [&](const Result<std::shared_ptr<StagedInstaller>>& r, ErrorCode code, const char* prefix, const char* what) {
        const bool ok = !r.Ok() && r.error.code == code && r.error.message.rfind(prefix, 0) == 0 && !r.value;
        if (!ok) {
            std::cerr << "        [" << what << "] " << (r.Ok() ? "ACCEPTED" : r.error.message) << "\n";
        }
        EXPECT_TRUE(ok);
        expectClean();
    };

    // Hash mismatch with the declared size met (isolates the hash gate).
    {
        StagedDownloadOptions o = makeOptions();
        o.fetchOverride = MakeChunkedFetch("abd", 2);
        expectFailure(DownloadAndVerifyInstaller(kUrl, o), ErrorCode::RuntimeError, "manifest:hash_mismatch:", "hash mismatch");
    }
    // Size mismatch: manifest declares 4, 3 arrive / declares 3, 4 arrive.
    {
        StagedDownloadOptions o = makeOptions();
        o.expectedSizeBytes = 4;
        o.fetchOverride = MakeChunkedFetch(kBytes, 1);
        expectFailure(DownloadAndVerifyInstaller(kUrl, o), ErrorCode::InvalidArgument, "manifest:invalid_size:", "size too small");
        o.expectedSizeBytes = 3;
        o.fetchOverride = MakeChunkedFetch("abcd", 5);
        expectFailure(DownloadAndVerifyInstaller(kUrl, o), ErrorCode::InvalidArgument, "manifest:invalid_size:", "size too large");
        Result<std::shared_ptr<StagedInstaller>> r = DownloadAndVerifyInstaller(kUrl, o);
        if (!r.Ok()) {
            EXPECT_EQ(r.error.hresult, static_cast<int32_t>(UpdateManifestError::InvalidSize));
            EXPECT_NE(r.error.message.find("downloaded 4 bytes, manifest declares 3"), std::string::npos);
        }
    }
    // Uppercase manifest hash is accepted (compared case-insensitively).
    {
        StagedDownloadOptions o = makeOptions();
        std::string upper = kHash;
        std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return c >= 'a' && c <= 'f' ? static_cast<char>(c - 32) : static_cast<char>(c); });
        o.expectedSha256Hex = upper;
        Result<std::shared_ptr<StagedInstaller>> r = DownloadAndVerifyInstaller(kUrl, o);
        EXPECT_TRUE(r.Ok());
        if (r.Ok()) {
            EXPECT_TRUE(r.value->Revalidate());
            r.value->Discard();
        }
        expectClean();
    }
    // Write failure from the sink side propagates as the fetch error.
    {
        StagedDownloadOptions o = makeOptions();
        o.fetchOverride = [](const std::string&, uint64_t, const std::atomic<bool>*, const DownloadChunkSinkFn&, const DownloadProgressFn&) {
            return ErrorInfo::Make(ErrorCode::IoError, "simulated write failure");
        };
        expectFailure(DownloadAndVerifyInstaller(kUrl, o), ErrorCode::IoError, "simulated write failure", "sink failure");
    }
    // Cancellation after the bytes arrived (before verification): Cancelled, nothing verified.
    {
        std::atomic<bool> lateCancel{ false };
        StagedDownloadOptions o = makeOptions();
        o.cancel = &lateCancel;
        o.fetchOverride = MakeChunkedFetch(kBytes, 2, &lateCancel);
        expectFailure(DownloadAndVerifyInstaller(kUrl, o), ErrorCode::Cancelled, "update download cancelled", "cancel after write");
    }
    // Trust chain failures: never safe, directory removed, hresult carried.
    {
        StagedDownloadOptions o = makeOptions();
        o.verify.trustOverride = [](const std::wstring&) { return MakeTrustResult(SignatureStatus::NotSigned, nullptr, nullptr, nullptr, static_cast<int32_t>(TRUST_E_NOSIGNATURE)); };
        Result<std::shared_ptr<StagedInstaller>> r = DownloadAndVerifyInstaller(kUrl, o);
        expectFailure(r, ErrorCode::RuntimeError, "signature:not_signed:", "not signed");
        if (!r.Ok()) EXPECT_EQ(r.error.hresult, static_cast<int32_t>(TRUST_E_NOSIGNATURE));
        o.verify.trustOverride = [](const std::wstring&) { return MakeTrustResult(SignatureStatus::Error, nullptr, nullptr, nullptr, static_cast<int32_t>(E_FAIL)); };
        expectFailure(DownloadAndVerifyInstaller(kUrl, o), ErrorCode::RuntimeError, "signature:error:", "trust error");
        o.verify.trustOverride = [](const std::wstring&) { return MakeTrustResult(SignatureStatus::Error, nullptr, nullptr, nullptr, static_cast<int32_t>(HRESULT_FROM_WIN32(WAIT_TIMEOUT))); };
        expectFailure(DownloadAndVerifyInstaller(kUrl, o), ErrorCode::RuntimeError, "signature:error:", "trust timeout");
        o.verify.trustOverride = [](const std::wstring&) { return MakeTrustResult(SignatureStatus::Invalid, nullptr, nullptr, nullptr, static_cast<int32_t>(TRUST_E_BAD_DIGEST)); };
        expectFailure(DownloadAndVerifyInstaller(kUrl, o), ErrorCode::RuntimeError, "signature:invalid:", "bad digest");
    }
    // Publisher pin fail-closed: a valid chain with NO pin configured (the
    // compiled-in default) is refused.
    {
        StagedDownloadOptions o = makeOptions();
        o.verify.publisher = DefaultPublisherPin();
        Result<std::shared_ptr<StagedInstaller>> r = DownloadAndVerifyInstaller(kUrl, o);
        expectFailure(r, ErrorCode::RuntimeError, "signature:publisher_not_configured:", "pin not configured");
        if (!r.Ok()) EXPECT_EQ(r.error.hresult, static_cast<int32_t>(E_FAIL));
    }
    // Valid chain, wrong publisher: thumbprint differs although the CN matches.
    {
        StagedDownloadOptions o = makeOptions();
        o.verify.publisher.sha256ThumbprintsHex.assign(1, std::string(64, 'b'));
        Result<std::shared_ptr<StagedInstaller>> r = DownloadAndVerifyInstaller(kUrl, o);
        expectFailure(r, ErrorCode::RuntimeError, "signature:publisher_mismatch:", "wrong thumbprint");
        if (!r.Ok()) EXPECT_EQ(r.error.hresult, static_cast<int32_t>(E_ACCESSDENIED));
        o.verify.publisher = PublisherPin{};
        o.verify.publisher.subjectCommonName = "Someone Else";
        expectFailure(DownloadAndVerifyInstaller(kUrl, o), ErrorCode::RuntimeError, "signature:publisher_mismatch:", "wrong cn");
    }
    // Valid chain, SPKI pin that matches the injected signer: accepted.
    {
        StagedDownloadOptions o = makeOptions();
        o.verify.publisher = PublisherPin{};
        o.verify.publisher.spkiSha256Hex.push_back(std::string(64, 'c'));
        o.verify.trustOverride = [](const std::wstring&) {
            return MakeTrustResult(SignatureStatus::Valid, std::string(64, 'f').c_str(), std::string(64, 'c').c_str(), "Whoever");
        };
        Result<std::shared_ptr<StagedInstaller>> r = DownloadAndVerifyInstaller(kUrl, o);
        EXPECT_TRUE(r.Ok());
        if (r.Ok()) r.value->Discard();
        expectClean();
    }
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// Review regression: stale staging directory cleanup (P3-8)
// ---------------------------------------------------------------------------

void TestStaleStagingCleanup() {
    ++g_cases;
    const std::filesystem::path root = MakeTempDir() / ("cleanup_" + std::to_string(GetTickCount64()));
    EXPECT_EQ(CleanUpStaleUpdateStagingDirectories(PathToUtf8(root)), 0u); // nothing there
    EXPECT_EQ(CleanUpStaleUpdateStagingDirectories(PathToUtf8(root / L"missing")), 0u);
    std::filesystem::create_directories(root);
    const std::filesystem::path stale1 = root / L"0f8fad5b-d9cb-469f-a165-70867728950e";
    const std::filesystem::path stale2 = root / L"FFFFFFFF-FFFF-FFFF-FFFF-FFFFFFFFFFFF";
    const std::filesystem::path foreign = root / L"not-a-guid";
    const std::filesystem::path exeInRoot = root / L"MortalSC-Setup.exe";
    const std::filesystem::path guidNamedFile = root / L"11111111-2222-3333-4444-555555555555";
    const std::filesystem::path locked = root / L"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee";
    std::filesystem::create_directories(stale1);
    std::filesystem::create_directories(stale2);
    std::filesystem::create_directories(foreign);
    std::filesystem::create_directories(locked);
    {
        std::ofstream out(stale1 / L"MortalSC-Setup.exe", std::ios::binary); out << "abc";
    }
    {
        std::ofstream out(stale2 / L"MortalSC-Setup.exe.download", std::ios::binary); out << "ab";
    }
    {
        std::ofstream out(foreign / L"keep.txt", std::ios::binary); out << "keep";
    }
    {
        std::ofstream out(exeInRoot, std::ios::binary); out << "exe";
    }
    {
        std::ofstream out(guidNamedFile, std::ios::binary); out << "file";
    }
    const std::filesystem::path lockedFile = locked / L"MortalSC-Setup.exe";
    {
        std::ofstream out(lockedFile, std::ios::binary); out << "abc";
    }
    // A GUID directory whose installer is still running (file locked) is kept
    // and retried on the next start; only our own GUID directories go.
    const HANDLE lock = CreateFileW(lockedFile.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    EXPECT_NE(lock, INVALID_HANDLE_VALUE);
    EXPECT_EQ(CleanUpStaleUpdateStagingDirectories(PathToUtf8(root)), 2u);
    EXPECT_FALSE(std::filesystem::exists(stale1));
    EXPECT_FALSE(std::filesystem::exists(stale2));
    EXPECT_TRUE(std::filesystem::exists(locked));
    EXPECT_TRUE(std::filesystem::exists(foreign));
    EXPECT_TRUE(std::filesystem::exists(foreign / L"keep.txt"));
    EXPECT_TRUE(std::filesystem::exists(exeInRoot));
    EXPECT_TRUE(std::filesystem::exists(guidNamedFile));
    if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
    EXPECT_EQ(CleanUpStaleUpdateStagingDirectories(PathToUtf8(root)), 1u);
    EXPECT_FALSE(std::filesystem::exists(locked));
    EXPECT_TRUE(std::filesystem::exists(foreign));
    EXPECT_TRUE(std::filesystem::exists(guidNamedFile));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// Review regression: autostart command quoting / unreadable state (P3-4)
// ---------------------------------------------------------------------------

void TestAutoStartCommandValidation() {
    ++g_cases;
    // Paths that cannot be quoted safely never produce a command line: an
    // embedded quote or control character would change what the shell runs.
    EXPECT_EQ(MakeAutoStartCommand(""), std::string());
    EXPECT_EQ(MakeAutoStartCommand("   "), std::string());
    EXPECT_EQ(MakeAutoStartCommand("\"\""), std::string());
    EXPECT_EQ(MakeAutoStartCommand("\""), std::string());
    EXPECT_EQ(MakeAutoStartCommand("C:\\Apps\\x\"y.exe"), std::string());
    EXPECT_EQ(MakeAutoStartCommand("C:\\Apps\\x.exe\" --minimized"), std::string());
    EXPECT_EQ(MakeAutoStartCommand("C:\\Apps\\x\x01y.exe"), std::string());
    EXPECT_EQ(MakeAutoStartCommand("C:\\Apps\\x\ny.exe"), std::string());
    EXPECT_EQ(MakeAutoStartCommand("C:\\Apps\\x\ty.exe"), std::string());
    EXPECT_EQ(MakeAutoStartCommand("C:\\Apps\\x\ty.exe "), std::string());
    EXPECT_EQ(MakeAutoStartCommand("C:\\Apps\\x\x7fy.exe"), std::string());
    EXPECT_EQ(MakeAutoStartCommand("C:\\Apps\\A B\\x.exe"), std::string("\"C:\\Apps\\A B\\x.exe\" --minimized"));
    EXPECT_EQ(MakeAutoStartCommand("D:\\\xe8\xa7\x86\xe9\xa2\x91\\MortalSC.exe"), std::string("\"D:\\\xe8\xa7\x86\xe9\xa2\x91\\MortalSC.exe\" --minimized"));
    EXPECT_EQ(ToString(AutoStartState::Unknown), std::string("unknown"));
    EXPECT_EQ(ToString(AutoStartState::RegisteredStale), std::string("registered_stale"));
    EXPECT_EQ(ToString(AutoStartState::RegisteredMatching), std::string("registered_matching"));
    EXPECT_EQ(ToString(AutoStartState::NotRegistered), std::string("not_registered"));

    AutoStartSettings settings;
    settings.runKeyPathUtf8 = "Software\\MortalSC\\Tests\\Run_" + std::to_string(GetCurrentProcessId()) + "_"
        + std::to_string(GetTickCount64());
    settings.valueName = "MortalSC";
    const std::wstring subKeyW = Utf8ToWide(settings.runKeyPathUtf8);
    struct Cleanup {
        std::wstring subKey;
        ~Cleanup() {
            RegDeleteTreeW(HKEY_CURRENT_USER, subKey.c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, subKey.c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\MortalSC\\Tests");
            RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\MortalSC");
        }
    } cleanup{subKeyW};

    // Enabling with an unsafe path is refused (E_INVALIDARG) and writes nothing.
    const ErrorInfo refused = EnableAutoStart(settings, "C:\\Apps\\x\"y.exe");
    EXPECT_FALSE(refused.Ok());
    EXPECT_EQ(refused.code, ErrorCode::InvalidArgument);
    EXPECT_EQ(refused.hresult, static_cast<int32_t>(E_INVALIDARG));
    EXPECT_EQ(EnableAutoStart(settings, "").code, ErrorCode::InvalidArgument);
    EXPECT_EQ(QueryAutoStartState(settings, "C:\\Apps\\ok.exe"), AutoStartState::NotRegistered);

    // A value that exists but cannot be read as a command line (wrong type) is
    // reported as Unknown -- never as NotRegistered, which would let the UI
    // silently flip the user's toggle off.
    HKEY key = nullptr;
    EXPECT_EQ(RegCreateKeyExW(HKEY_CURRENT_USER, subKeyW.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr), ERROR_SUCCESS);
    if (key) {
        DWORD dword = 1;
        RegSetValueExW(key, L"MortalSC", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&dword), sizeof(dword));
        RegCloseKey(key);
    }
    EXPECT_EQ(QueryAutoStartState(settings, "C:\\Apps\\ok.exe"), AutoStartState::Unknown);
    const Result<std::string> unreadable = ReadAutoStartCommand(settings);
    EXPECT_FALSE(unreadable.Ok());
    EXPECT_EQ(unreadable.error.code, ErrorCode::IoError);
    EXPECT_EQ(unreadable.error.hresult, static_cast<int32_t>(ERROR_UNSUPPORTED_TYPE));
    // Deleting the unreadable value repairs the state.
    EXPECT_TRUE(DisableAutoStart(settings).Ok());
    EXPECT_EQ(QueryAutoStartState(settings, "C:\\Apps\\ok.exe"), AutoStartState::NotRegistered);
    // With a safe path the write goes through; an empty expected path never matches.
    EXPECT_TRUE(EnableAutoStart(settings, "C:\\Apps\\ok.exe").Ok());
    EXPECT_EQ(QueryAutoStartState(settings, "C:\\Apps\\ok.exe"), AutoStartState::RegisteredMatching);
    EXPECT_EQ(QueryAutoStartState(settings, ""), AutoStartState::RegisteredStale);
    EXPECT_EQ(QueryAutoStartState(settings, "C:\\Apps\\x\"y.exe"), AutoStartState::RegisteredStale);
    EXPECT_TRUE(DisableAutoStart(settings).Ok());
}

// ---------------------------------------------------------------------------
// Review regression: NonPackaged per-app privacy consent (P3-9)
// ---------------------------------------------------------------------------

LSTATUS SetRegSz(HKEY root, const std::wstring& subKey, const std::wstring& value) {
    HKEY key = nullptr;
    LSTATUS st = RegCreateKeyExW(root, subKey.c_str(), 0, nullptr, 0, KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &key, nullptr);
    if (st != ERROR_SUCCESS) return st;
    const BYTE* data = reinterpret_cast<const BYTE*>(value.c_str());
    st = RegSetValueExW(key, L"Value", 0, REG_SZ, data, static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return st;
}

void TestConsentStoreResolution() {
    ++g_cases;
    EXPECT_EQ(NonPackagedAppKeyValue("C:\\Program Files\\MortalSC\\MortalSC.exe"), std::wstring(L"C:#Program Files#MortalSC#MortalSC.exe"));
    EXPECT_TRUE(NonPackagedAppKeyValue("").empty());
    EXPECT_EQ(NonPackagedAppKeyValue("relative#name"), std::wstring(L"relative#name"));
    // Pure resolution: a present per-app Allow/Deny wins; unknown values fall
    // back to the global toggle.
    EXPECT_EQ(ResolveConsentState("Allow", "", false), PrivacyCapabilityState::Allowed);
    EXPECT_EQ(ResolveConsentState("Deny", "", false), PrivacyCapabilityState::Denied);
    EXPECT_EQ(ResolveConsentState("", "", false), PrivacyCapabilityState::Unknown);
    EXPECT_EQ(ResolveConsentState("garbage", "", false), PrivacyCapabilityState::Unknown);
    EXPECT_EQ(ResolveConsentState("Allow", "Deny", true), PrivacyCapabilityState::Denied);
    EXPECT_EQ(ResolveConsentState("Deny", "Allow", true), PrivacyCapabilityState::Allowed);
    EXPECT_EQ(ResolveConsentState("Deny", "garbage", true), PrivacyCapabilityState::Denied);
    EXPECT_EQ(ResolveConsentState("Deny", "", true), PrivacyCapabilityState::Denied);
    EXPECT_EQ(ResolveConsentState("ALLOW", "deny", true), PrivacyCapabilityState::Denied);
    EXPECT_EQ(ResolveConsentState("Deny", "Allow", false), PrivacyCapabilityState::Denied);

    // Registry-backed lookup against a throw-away HKCU subtree (never the real
    // ConsentStore, never HKLM).
    const std::wstring base = L"Software\\MortalSC\\Tests\\ConsentStore_" + std::to_wstring(GetCurrentProcessId())
        + L"_" + std::to_wstring(GetTickCount64());
    ConsentStoreRoots roots;
    roots.policyRoot = static_cast<void*>(HKEY_CURRENT_USER);
    roots.policySubKey = base + L"_policy";
    roots.userRoot = static_cast<void*>(HKEY_CURRENT_USER);
    roots.userSubKey = base + L"_user";
    struct Cleanup {
        std::wstring base;
        ~Cleanup() {
            RegDeleteTreeW(HKEY_CURRENT_USER, (base + L"_policy").c_str());
            RegDeleteTreeW(HKEY_CURRENT_USER, (base + L"_user").c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\MortalSC\\Tests");
            RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\MortalSC");
        }
    } cleanup{base};

    const std::string exe = "C:\\Program Files\\MortalSC\\MortalSC.exe";
    const std::wstring appKey = NonPackagedAppKeyValue(exe);
    PrivacyConsentReport none = ReadPrivacyConsentStates(exe, roots);
    EXPECT_EQ(none.camera, PrivacyCapabilityState::Unknown);
    EXPECT_EQ(none.microphone, PrivacyCapabilityState::Unknown);
    EXPECT_FALSE(none.cameraPerAppOverride);
    EXPECT_FALSE(none.microphonePerAppOverride);

    // Global toggles only.
    EXPECT_EQ(SetRegSz(HKEY_CURRENT_USER, roots.userSubKey + L"\\webcam", L"Allow"), ERROR_SUCCESS);
    EXPECT_EQ(SetRegSz(HKEY_CURRENT_USER, roots.userSubKey + L"\\microphone", L"Deny"), ERROR_SUCCESS);
    PrivacyConsentReport global = ReadPrivacyConsentStates(exe, roots);
    EXPECT_EQ(global.camera, PrivacyCapabilityState::Allowed);
    EXPECT_EQ(global.microphone, PrivacyCapabilityState::Denied);
    EXPECT_FALSE(global.cameraPerAppOverride);
    EXPECT_FALSE(global.microphonePerAppOverride);

    // NonPackaged per-app entry for this executable overrides the global toggle.
    EXPECT_EQ(SetRegSz(HKEY_CURRENT_USER, roots.userSubKey + L"\\webcam\\NonPackaged\\" + appKey, L"Deny"), ERROR_SUCCESS);
    PrivacyConsentReport perApp = ReadPrivacyConsentStates(exe, roots);
    EXPECT_EQ(perApp.camera, PrivacyCapabilityState::Denied);
    EXPECT_TRUE(perApp.cameraPerAppOverride);
    EXPECT_EQ(perApp.microphone, PrivacyCapabilityState::Denied);
    EXPECT_FALSE(perApp.microphonePerAppOverride);
    // Another executable (or a lookup without a path) still sees the global toggle.
    EXPECT_EQ(ReadPrivacyConsentStates("D:\\Other\\App.exe", roots).camera, PrivacyCapabilityState::Allowed);
    EXPECT_FALSE(ReadPrivacyConsentStates("D:\\Other\\App.exe", roots).cameraPerAppOverride);
    EXPECT_EQ(ReadPrivacyConsentStates("", roots).camera, PrivacyCapabilityState::Allowed);
    // The raw-path form (backslashes instead of '#') is tolerated as well.
    std::wstring rawKey = appKey;
    for (wchar_t& c : rawKey) {
        if (c == L'#') c = L'\\';
    }
    EXPECT_EQ(RegDeleteKeyValueW(HKEY_CURRENT_USER, (roots.userSubKey + L"\\webcam\\NonPackaged\\" + appKey).c_str(), L"Value"), ERROR_SUCCESS);
    EXPECT_EQ(ReadPrivacyConsentStates(exe, roots).camera, PrivacyCapabilityState::Allowed); // '#' entry gone
    EXPECT_EQ(SetRegSz(HKEY_CURRENT_USER, roots.userSubKey + L"\\webcam\\NonPackaged\\" + rawKey, L"Allow"), ERROR_SUCCESS);
    PrivacyConsentReport raw = ReadPrivacyConsentStates(exe, roots);
    EXPECT_EQ(raw.camera, PrivacyCapabilityState::Allowed);
    EXPECT_TRUE(raw.cameraPerAppOverride);

    // Organization policy (HKLM in production, a test subkey here): Deny wins
    // over every per-app Allow.
    EXPECT_EQ(SetRegSz(HKEY_CURRENT_USER, roots.policySubKey + L"\\webcam", L"Deny"), ERROR_SUCCESS);
    PrivacyConsentReport policy = ReadPrivacyConsentStates(exe, roots);
    EXPECT_EQ(policy.camera, PrivacyCapabilityState::Denied);
    EXPECT_FALSE(policy.cameraPerAppOverride);
    // Policy Allow does not force access: the per-app entry still decides.
    EXPECT_EQ(SetRegSz(HKEY_CURRENT_USER, roots.policySubKey + L"\\webcam", L"Allow"), ERROR_SUCCESS);
    EXPECT_EQ(ReadPrivacyConsentStates(exe, roots).camera, PrivacyCapabilityState::Allowed);
    EXPECT_EQ(SetRegSz(HKEY_CURRENT_USER, roots.userSubKey + L"\\webcam\\NonPackaged\\" + rawKey, L"Deny"), ERROR_SUCCESS);
    PrivacyConsentReport policyAllow = ReadPrivacyConsentStates(exe, roots);
    EXPECT_EQ(policyAllow.camera, PrivacyCapabilityState::Denied);
    EXPECT_TRUE(policyAllow.cameraPerAppOverride);
    // The new CollectEnvironmentReport overload (exe path) runs with the real store.
    EnvironmentReport report = CollectEnvironmentReport("C:\\", exe);
    EXPECT_TRUE(report.windowsBuild > 0);
    EXPECT_TRUE(report.camera == PrivacyCapabilityState::Allowed || report.camera == PrivacyCapabilityState::Denied
                || report.camera == PrivacyCapabilityState::Unknown);
}

// ---------------------------------------------------------------------------
// Review regression: dictionary bijection (P3-2) -- the English column must be
// unique so the UI re-walk (FindLocalizationEntryByEn) resolves every row back
// to itself; 25 duplicated English strings were de-duplicated.
// ---------------------------------------------------------------------------

void TestDictionaryBijection() {
    ++g_cases;
    std::string error;
    const bool integrity = CheckLocalizationDictionaryIntegrity(&error);
    if (!integrity) std::cerr << "        " << error << "\n";
    EXPECT_TRUE(integrity);
    const LocalizationEntry* rows = GetLocalizationDictionary();
    const size_t count = GetLocalizationEntryCount();
    EXPECT_TRUE(count > 1800);
    bool keyBijective = true, zhBijective = true, enBijective = true, nonEmpty = true, sorted = true;
    std::string firstOffender;
    for (size_t i = 0; i < count; ++i) {
        if (FindLocalizationEntryByKey(rows[i].key) != &rows[i]) { keyBijective = false; }
        if (FindLocalizationEntryByZh(rows[i].zh) != &rows[i]) { zhBijective = false; if (firstOffender.empty()) firstOffender = rows[i].key; }
        if (FindLocalizationEntryByEn(rows[i].en) != &rows[i]) { enBijective = false; if (firstOffender.empty()) firstOffender = rows[i].key; }
        if (rows[i].key[0] == '\0' || rows[i].zh[0] == '\0' || rows[i].en[0] == '\0') nonEmpty = false;
        if (i > 0 && !(std::string_view(rows[i - 1].key) < std::string_view(rows[i].key))) sorted = false;
    }
    if (!firstOffender.empty()) std::cerr << "        first non-bijective row: " << firstOffender << "\n";
    EXPECT_TRUE(keyBijective);
    EXPECT_TRUE(zhBijective);
    EXPECT_TRUE(enBijective);
    EXPECT_TRUE(nonEmpty);
    EXPECT_TRUE(sorted);
    EXPECT_TRUE(CountDistinctTranslations() >= count - 5);

    // Keys added by the review fixes exist in both languages.
    struct Required { const char* key; const char* enContains; };
    const Required required[] = {
        {"onboarding.busy", "recording or export is running"},
        {"settings.autostart.status.unknown", "Could not read the autostart state"},
        {"settings.close.hint.exit", "exits the application"},
        {"settings.close.hint.tray", "hides to the tray"},
        {"settings.update.cancelled", "cancelled"},
        {"settings.update.publisher_mismatch", "not signed by the MortalSC publisher"},
        {"settings.update.publisher_unconfigured", "no configured publisher pin"},
        {"settings.update.size_mismatch", "size does not match the update manifest"},
        {"env.privacy.per_app", "(set for this app only)"},
    };
    for (const Required& item : required) {
        const LocalizationEntry* entry = FindLocalizationEntryByKey(item.key);
        EXPECT_TRUE(entry != nullptr);
        if (!entry) continue;
        EXPECT_TRUE(HasCjk(entry->zh));
        EXPECT_FALSE(HasCjk(entry->en));
        EXPECT_NE(std::string(entry->en).find(item.enContains), std::string::npos);
        EXPECT_TRUE(entry == FindLocalizationEntryByEn(entry->en));
    }
    SetCurrentAppLanguage(AppLanguage::English);
    EXPECT_EQ(LocalizeKey("env.privacy.per_app", AppLanguage::English), std::string_view(" (set for this app only)"));
    SetCurrentAppLanguage(AppLanguage::ZhHans);
    EXPECT_EQ(LocalizeKey("env.privacy.per_app", AppLanguage::ZhHans), std::string_view("（本应用单独设置）"));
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
        {"editor-owned config merge", TestEditorOwnedConfigMerge},
        {"settings xaml event bindings", TestSettingsXamlEventBindings},
        {"environment report shape", TestEnvironmentReportShape},
        // Regression coverage added for the independent v0.16.0 review
        {"semantic version strict grammar", TestSemanticVersionStrictGrammar},
        {"update manifest strictness", TestUpdateManifestStrictness},
        {"update install gate sequencing", TestUpdateInstallGateSequencing},
        {"publisher pin matching", TestPublisherPinMatching},
        {"real trust chain & tamper rejection", TestRealTrustChainAndTamperRejection},
        {"staged installer download gate", TestStagedInstallerDownloadGate},
        {"staged installer rejections", TestStagedInstallerRejections},
        {"stale staging cleanup", TestStaleStagingCleanup},
        {"autostart command validation", TestAutoStartCommandValidation},
        {"consent store resolution", TestConsentStoreResolution},
        {"dictionary bijection", TestDictionaryBijection},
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
