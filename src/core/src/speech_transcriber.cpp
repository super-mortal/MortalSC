#include "mortalsc/speech_transcriber.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/json_lite.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <sapi.h>
#include <shellapi.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Media.SpeechRecognition.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr int64_t kHnsPerSec = 10'000'000LL;
constexpr int64_t kHnsPerMs = 10'000LL;

std::string LowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string TrimSpaces(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

bool ContainsAsciiDigit(const std::string& s) noexcept {
    for (unsigned char c : s) {
        if (c >= '0' && c <= '9') return true;
    }
    return false;
}

uint32_t NextCp(const std::string& s, size_t& pos) noexcept {
    if (pos >= s.size()) return 0;
    const unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if (c0 < 0x80) { pos += 1; return c0; }
    if ((c0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        const uint32_t cp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3Fu);
        pos += 2;
        return cp;
    }
    if ((c0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        const uint32_t cp = ((c0 & 0x0Fu) << 12) |
                            ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 6) |
                            (static_cast<unsigned char>(s[pos + 2]) & 0x3Fu);
        pos += 3;
        return cp;
    }
    if ((c0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        const uint32_t cp = ((c0 & 0x07u) << 18) |
                            ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 12) |
                            ((static_cast<unsigned char>(s[pos + 2]) & 0x3Fu) << 6) |
                            (static_cast<unsigned char>(s[pos + 3]) & 0x3Fu);
        pos += 4;
        return cp;
    }
    pos += 1;
    return c0;
}

bool IsEdgePunctCp(uint32_t cp) noexcept {
    switch (cp) {
        case ' ': case '\t': case '\r': case '\n':
        case ',': case '.': case '!': case '?': case ';': case ':': case '~':
        case 0xFF0C: // ，
        case 0x3002: // 。
        case 0xFF01: // ！
        case 0xFF1F: // ？
        case 0xFF1B: // ；
        case 0xFF1A: // ：
        case 0x3001: // 、
        case 0x2026: // …
        case 0xFF5E: // ～
            return true;
        default:
            return false;
    }
}

bool IsCjkWide(uint32_t cp) noexcept {
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x3000 && cp <= 0x303F) ||
           (cp >= 0xFF00 && cp <= 0xFFEF);
}

size_t VisualUnits(const std::string& utf8) noexcept {
    size_t pos = 0;
    size_t u = 0;
    while (pos < utf8.size()) {
        const uint32_t cp = NextCp(utf8, pos);
        if (cp == '\r' || cp == '\n') continue;
        u += IsCjkWide(cp) ? 2u : 1u;
    }
    return u;
}

bool EndsWithSentencePunct(const std::string& utf8) noexcept {
    if (utf8.empty()) return false;
    size_t pos = 0;
    uint32_t last = 0;
    while (pos < utf8.size()) last = NextCp(utf8, pos);
    switch (last) {
        case '.': case '!': case '?': case ';':
        case 0x3002: case 0xFF01: case 0xFF1F: case 0xFF1B:
            return true;
        default:
            return false;
    }
}

std::string StripEdgePunctuation(const std::string& utf8) {
    std::vector<std::pair<size_t, size_t>> spans;
    std::vector<uint32_t> cps;
    size_t pos = 0;
    while (pos < utf8.size()) {
        const size_t b = pos;
        const uint32_t cp = NextCp(utf8, pos);
        spans.push_back({b, pos});
        cps.push_back(cp);
    }
    size_t l = 0;
    while (l < cps.size() && IsEdgePunctCp(cps[l])) ++l;
    size_t r = cps.size();
    while (r > l && IsEdgePunctCp(cps[r - 1])) --r;
    if (l >= r) return {};
    return utf8.substr(spans[l].first, spans[r - 1].second - spans[l].first);
}

bool IsStandaloneChineseFillerCore(const std::string& core) noexcept {
    static const std::set<std::string> kCnFillers = {
        "\xE5\x97\xAF",             // 嗯
        "\xE5\x97\xAF\xE5\x97\xAF", // 嗯嗯
        "\xE5\x95\x8A",             // 啊
        "\xE5\x95\x8A\xE5\x95\x8A", // 啊啊
        "\xE5\x91\x83",             // 呃
        "\xE5\x91\x83\xE5\x91\x83", // 呃呃
        "\xE9\xA2\x9D",             // 额
        "\xE9\xA2\x9D\xE9\xA2\x9D", // 额额
        "\xE5\x93\xA6",             // 哦
        "\xE5\x99\xA2",             // 噢
        "\xE5\x94\x89",             // 唉
        "\xE5\x93\x8E",             // 哎
        "\xE8\xAF\xB6",             // 诶
        "\xE5\x94\x94",             // 唔
        "\xE5\x98\x9B",             // 嘛
        "\xE5\x91\x90"              // 呐
    };
    return kCnFillers.find(core) != kCnFillers.end();
}

bool IsStandaloneEnglishFillerCore(const std::string& core) noexcept {
    // Keep strictly unambiguous vocal fillers; exclude units/abbreviations ("mm", "hm", "er", "err").
    static const std::set<std::string> kEnFillers = {
        "um", "umm", "ummm",
        "uh", "uhh", "uhhh",
        "erm", "ermm",
        "ah", "ahh", "ahhh",
        "hmm", "hmmm",
        "mmm", "mhm",
        "uh-huh", "uh-uh"
    };
    return kEnFillers.find(LowerAscii(core)) != kEnFillers.end();
}

bool IsPureNumberToken(const std::string& s) noexcept {
    if (s.empty()) return false;
    bool hasDigit = false;
    for (unsigned char ch : s) {
        if (ch >= '0' && ch <= '9') {
            hasDigit = true;
        } else if (ch == '.' || ch == '+' || ch == '-') {
            continue;
        } else {
            return false;
        }
    }
    return hasDigit;
}

bool IsChineseSingleCharFiller(uint32_t cp) noexcept {
    switch (cp) {
        case 0x55EF: // 嗯
        case 0x554A: // 啊
        case 0x5443: // 呃
        case 0x989D: // 额
        case 0x54E6: // 哦
        case 0x5662: // 噢
        case 0x5509: // 唉
        case 0x54CE: // 哎
        case 0x8BF6: // 诶
        case 0x5514: // 唔
            return true;
        default:
            return false;
    }
}

bool IsSentenceBoundaryOrSpace(uint32_t cp) noexcept {
    return IsEdgePunctCp(cp);
}

std::string NormalizeLanguagePrefix(const std::string& tag) {
    std::string l = LowerAscii(TrimSpaces(tag));
    for (char& c : l) {
        if (c == '_') c = '-';
    }
    return l;
}

bool LanguageTagsMatch(const std::string& installedTag, const std::string& requestedTag) {
    const std::string a = NormalizeLanguagePrefix(installedTag);
    const std::string b = NormalizeLanguagePrefix(requestedTag);
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    // Match primary language subtag (e.g. zh-CN <-> zh-Hans-CN, en-US <-> en).
    const size_t aDash = a.find('-');
    const size_t bDash = b.find('-');
    const std::string aBase = (aDash == std::string::npos) ? a : a.substr(0, aDash);
    const std::string bBase = (bDash == std::string::npos) ? b : b.substr(0, bDash);
    if (aBase != bBase) return false;
    if (aBase == "zh") {
        const bool aTrad = (a.find("tw") != std::string::npos || a.find("hk") != std::string::npos || a.find("hant") != std::string::npos);
        const bool bTrad = (b.find("tw") != std::string::npos || b.find("hk") != std::string::npos || b.find("hant") != std::string::npos);
        return aTrad == bTrad;
    }
    return true;
}

std::string LcidHexToLanguageTag(const std::wstring& hexAttr) {
    if (hexAttr.empty()) return {};
    // SAPI Language attribute can contain semicolon-separated hex LCIDs like "804;409".
    const size_t semi = hexAttr.find(L';');
    const std::wstring first = (semi == std::wstring::npos) ? hexAttr : hexAttr.substr(0, semi);
    unsigned long lcid = 0;
    try {
        lcid = std::stoul(first, nullptr, 16);
    } catch (...) {
        return {};
    }
    if (lcid == 0) return {};
    wchar_t localeName[LOCALE_NAME_MAX_LENGTH]{};
    if (LCIDToLocaleName(static_cast<LCID>(lcid), localeName, LOCALE_NAME_MAX_LENGTH, 0) > 0) {
        return WideToUtf8(localeName);
    }
    return {};
}

// Joins two adjacent word tokens smartly (no space between CJK chars, space between Latin words).
std::string AppendWordToText(const std::string& base, const std::string& nextWord) {
    const std::string w = TrimSpaces(nextWord);
    if (w.empty()) return base;
    if (base.empty()) return w;

    size_t p1 = 0;
    uint32_t lastBaseCp = 0;
    while (p1 < base.size()) lastBaseCp = NextCp(base, p1);

    size_t p2 = 0;
    const uint32_t firstNextCp = NextCp(w, p2);

    const bool baseCjk = IsCjkWide(lastBaseCp);
    const bool nextCjk = IsCjkWide(firstNextCp);
    const bool nextPunct = IsEdgePunctCp(firstNextCp);
    if (baseCjk || nextCjk || nextPunct) {
        return base + w;
    }
    return base + " " + w;
}

struct ScopedTempFile {
    std::filesystem::path path;
    ~ScopedTempFile() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }
};

struct ScopedCoInit {
    HRESULT hr = E_FAIL;
    bool needUninit = false;
    explicit ScopedCoInit(DWORD coinit = COINIT_MULTITHREADED) {
        hr = CoInitializeEx(nullptr, coinit);
        needUninit = (hr == S_OK || hr == S_FALSE);
    }
    bool Ok() const noexcept {
        return SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE;
    }
    ~ScopedCoInit() {
        if (needUninit) CoUninitialize();
    }
};

constexpr size_t kMaxTranscriptionApiResponseBytes = 16u * 1024u * 1024u; // 16 MiB cap
constexpr size_t kApiUploadChunkBytes = 64u * 1024u;                    // 64 KiB streaming chunks

} // namespace

const char* ToString(SpeechRecognitionChannel channel) noexcept {
    switch (channel) {
        case SpeechRecognitionChannel::WindowsOffline: return "windows";
        case SpeechRecognitionChannel::ExternalCompatibleApi: return "api";
    }
    return "windows";
}

bool ParseSpeechRecognitionChannel(const std::string& text, SpeechRecognitionChannel& out) noexcept {
    const std::string l = LowerAscii(TrimSpaces(text));
    if (l == "windows" || l == "offline" || l == "local" || l == "winrt") {
        out = SpeechRecognitionChannel::WindowsOffline;
        return true;
    }
    if (l == "api" || l == "external" || l == "remote" || l == "compatible") {
        out = SpeechRecognitionChannel::ExternalCompatibleApi;
        return true;
    }
    return false;
}

std::string RedactSecretForLog(const std::string& secret) {
    if (secret.empty()) return "(empty)";
    if (secret.size() <= 8) return "****";
    return secret.substr(0, 3) + "****" + secret.substr(secret.size() - 2);
}

std::string RedactSecretsInText(const std::string& text, const std::string& secret) {
    if (text.empty() || secret.empty()) return text;
    const std::string mask = RedactSecretForLog(secret);
    std::string out = text;
    size_t pos = 0;
    while ((pos = out.find(secret, pos)) != std::string::npos) {
        out.replace(pos, secret.size(), mask);
        pos += mask.size();
    }
    return out;
}

std::string SanitizeEndpointForDisplay(const std::string& endpointUrl) {
    const std::string trimmed = TrimSpaces(endpointUrl);
    if (trimmed.empty()) return "(empty)";
    const std::wstring wUrl = Utf8ToWide(trimmed);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    if (!WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &uc) || uc.dwHostNameLength == 0) {
        return "(invalid-url)";
    }
    std::string scheme = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? "https"
                       : (uc.nScheme == INTERNET_SCHEME_HTTP)  ? "http"
                                                                : "other";
    std::string host = WideToUtf8(std::wstring(hostBuf, uc.dwHostNameLength));
    const bool defaultPort = (uc.nScheme == INTERNET_SCHEME_HTTPS && uc.nPort == 443) ||
                             (uc.nScheme == INTERNET_SCHEME_HTTP && uc.nPort == 80);
    if (defaultPort || uc.nPort == 0) {
        return scheme + "://" + host;
    }
    return scheme + "://" + host + ":" + std::to_string(uc.nPort);
}

ErrorInfo ValidateSpeechApiConfig(const SpeechApiConfig& config) {
    const std::string url = TrimSpaces(config.endpointUrl);
    if (url.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "语音转写 API 地址不能为空。");
    }
    for (unsigned char ch : url) {
        if (ch <= 0x20 || ch == 0x7F) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "语音转写 API 地址包含非法空白或控制字符。");
        }
    }

    const std::wstring wUrl = Utf8ToWide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t schemeBuf[32]{};
    wchar_t hostBuf[256]{};
    wchar_t userBuf[128]{};
    wchar_t passBuf[128]{};
    wchar_t pathBuf[2048]{};
    uc.lpszScheme = schemeBuf;
    uc.dwSchemeLength = static_cast<DWORD>(std::size(schemeBuf));
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUserName = userBuf;
    uc.dwUserNameLength = static_cast<DWORD>(std::size(userBuf));
    uc.lpszPassword = passBuf;
    uc.dwPasswordLength = static_cast<DWORD>(std::size(passBuf));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));

    if (!WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &uc)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "语音转写 API 地址格式无效，无法解析。");
    }
    if (uc.dwUserNameLength > 0 || uc.dwPasswordLength > 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "语音转写 API 地址禁止包含用户名或密码（userinfo）。");
    }
    if (uc.dwHostNameLength == 0 || uc.nPort == 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "语音转写 API 地址缺少有效主机名或端口。");
    }
    const std::string host = LowerAscii(WideToUtf8(std::wstring(hostBuf, uc.dwHostNameLength)));
    if (host.empty() || host.find('@') != std::string::npos || host.find('/') != std::string::npos) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "语音转写 API 主机名非法。");
    }

    const bool isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    const bool isHttpExactLoopback = (uc.nScheme == INTERNET_SCHEME_HTTP) &&
                                     (host == "localhost" || host == "127.0.0.1" || host == "::1" || host == "[::1]");
    if (!isHttps && !isHttpExactLoopback) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "语音转写 API 地址必须使用 https://（仅精确本机环回 localhost / 127.0.0.1 / [::1] 允许 http://）。");
    }
    if (config.timeoutSeconds < 5 || config.timeoutSeconds > 600) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "语音转写 API 超时时间必须在 5~600 秒之间。");
    }
    if (TrimSpaces(config.model).empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "语音转写 API 模型名称不能为空。");
    }
    if (isHttps && TrimSpaces(config.apiKey).empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "使用远程 HTTPS 转写 API 时必须配置本机 API 密钥。");
    }
    return ErrorInfo::Success();
}

bool IsPureFillerToken(const std::string& token) noexcept {
    const std::string core = StripEdgePunctuation(token);
    if (core.empty()) return false;
    // Never treat any token containing digits (versions, counts, resolutions, timestamps) as a filler.
    if (ContainsAsciiDigit(core)) return false;
    if (IsStandaloneChineseFillerCore(core)) return true;
    if (IsStandaloneEnglishFillerCore(core)) return true;
    return false;
}

std::vector<SubtitleWordTiming> FilterSpeechFillerWords(
    const std::vector<SubtitleWordTiming>& words,
    size_t* outRemovedCount)
{
    std::vector<SubtitleWordTiming> out;
    out.reserve(words.size());
    size_t removed = 0;
    for (size_t i = 0; i < words.size(); ++i) {
        const auto& w = words[i];
        const bool afterNumber = (i > 0 && IsPureNumberToken(TrimSpaces(words[i - 1].text)));
        if (!afterNumber && IsPureFillerToken(w.text)) {
            ++removed;
            continue;
        }
        out.push_back(w);
    }
    if (outRemovedCount) *outRemovedCount = removed;
    return out;
}

std::string FilterSpeechFillersInText(
    const std::string& text,
    size_t* outRemovedCount)
{
    size_t removed = 0;
    if (text.empty()) {
        if (outRemovedCount) *outRemovedCount = 0;
        return {};
    }

    // Pass 1: remove isolated Chinese filler characters bounded by start/end or punctuation/whitespace
    // (never touches multi-character real words like "金额", "额度", "阿拉斯加" or numbers/versions).
    struct CpSpan { size_t b; size_t e; uint32_t cp; };
    std::vector<CpSpan> spans;
    {
        size_t pos = 0;
        while (pos < text.size()) {
            const size_t b = pos;
            const uint32_t cp = NextCp(text, pos);
            spans.push_back({b, pos, cp});
        }
    }

    std::vector<bool> drop(spans.size(), false);
    for (size_t i = 0; i < spans.size(); ++i) {
        if (!IsChineseSingleCharFiller(spans[i].cp)) continue;
        // Look for a contiguous run of 1..2 identical filler chars (e.g. "嗯" or "嗯嗯")
        size_t runEnd = i + 1;
        while (runEnd < spans.size() && spans[runEnd].cp == spans[i].cp && (runEnd - i) < 2) {
            ++runEnd;
        }
        const bool leftBound = (i == 0) || IsSentenceBoundaryOrSpace(spans[i - 1].cp);
        const bool rightBound = (runEnd >= spans.size()) || IsSentenceBoundaryOrSpace(spans[runEnd].cp);
        if (leftBound && rightBound) {
            for (size_t k = i; k < runEnd; ++k) drop[k] = true;
            // Also drop a single immediately following separator comma/space so no orphan leading comma remains.
            if (runEnd < spans.size() && (spans[runEnd].cp == ',' || spans[runEnd].cp == 0xFF0C || spans[runEnd].cp == 0x3001)) {
                drop[runEnd] = true;
            }
            ++removed;
            i = runEnd - 1;
        }
    }

    std::string pass1;
    pass1.reserve(text.size());
    for (size_t i = 0; i < spans.size(); ++i) {
        if (!drop[i]) pass1.append(text, spans[i].b, spans[i].e - spans[i].b);
    }

    // Pass 2: split by whitespace and drop pure standalone English/Chinese filler tokens
    // while preserving real words and numeric/version strings (e.g. v0.13.0, 1080p, 4K).
    std::vector<std::string> tokens;
    {
        size_t i = 0;
        while (i < pass1.size()) {
            while (i < pass1.size() && (pass1[i] == ' ' || pass1[i] == '\t')) ++i;
            if (i >= pass1.size()) break;
            size_t j = i;
            while (j < pass1.size() && pass1[j] != ' ' && pass1[j] != '\t') ++j;
            tokens.push_back(pass1.substr(i, j - i));
            i = j;
        }
    }

    std::string out;
    for (size_t idx = 0; idx < tokens.size(); ++idx) {
        const auto& tok = tokens[idx];
        const bool afterNumber = (idx > 0 && IsPureNumberToken(tokens[idx - 1]));
        if (!afterNumber && IsPureFillerToken(tok)) {
            ++removed;
            continue;
        }
        if (!out.empty()) out.push_back(' ');
        out += tok;
    }

    // Clean any leading orphan punctuation left after removing leading fillers.
    std::string cleaned = TrimSpaces(out);
    while (!cleaned.empty()) {
        size_t p = 0;
        const uint32_t first = NextCp(cleaned, p);
        if (first == ',' || first == 0xFF0C || first == 0x3001 || first == ' ') {
            cleaned.erase(0, p);
        } else {
            break;
        }
    }

    if (outRemovedCount) *outRemovedCount = removed;
    return TrimSpaces(cleaned);
}

std::vector<SubtitleCue> BuildSubtitleCuesFromTranscript(
    const std::vector<RawTranscriptSegment>& segments,
    const SpeechTranscribeOptions& options,
    size_t* outRemovedFillerCount)
{
    size_t totalRemoved = 0;
    std::vector<SubtitleCue> cues;
    int cueIndex = 1;

    const size_t maxUnits = std::max<size_t>(12, options.maxVisualUnitsPerCue);
    const int64_t splitGap = std::max<int64_t>(100LL * kHnsPerMs, options.splitPauseGap100ns);

    for (const auto& seg : segments) {
        if (!seg.words.empty()) {
            size_t removed = 0;
            std::vector<SubtitleWordTiming> words = options.filterFillers
                ? FilterSpeechFillerWords(seg.words, &removed)
                : seg.words;
            totalRemoved += removed;

            SubtitleCue cur{};
            for (const auto& w : words) {
                if (w.end100ns <= w.start100ns) continue;
                const std::string wt = TrimSpaces(w.text);
                if (wt.empty()) continue;

                const bool hasCur = !cur.primaryText.empty();
                const int64_t gap = hasCur ? (w.start100ns - cur.end100ns) : 0;
                const std::string candidate = AppendWordToText(cur.primaryText, wt);
                const bool exceedsWidth = hasCur && VisualUnits(candidate) > maxUnits;
                const bool bigGap = hasCur && gap >= splitGap;
                const bool prevSentenceDone = hasCur && EndsWithSentencePunct(cur.primaryText) &&
                    VisualUnits(cur.primaryText) >= (maxUnits / 2);

                if (exceedsWidth || bigGap || prevSentenceDone) {
                    if (cur.Duration100ns() < kSubtitleMinCueDuration100ns) {
                        cur.end100ns = cur.start100ns + kSubtitleMinCueDuration100ns;
                    }
                    cur.id = "sub-" + std::to_string(cueIndex++);
                    cues.push_back(std::move(cur));
                    cur = SubtitleCue{};
                }

                if (cur.primaryText.empty()) {
                    cur.start100ns = w.start100ns;
                    cur.end100ns = w.end100ns;
                    cur.primaryText = wt;
                } else {
                    cur.end100ns = std::max(cur.end100ns, w.end100ns);
                    cur.primaryText = AppendWordToText(cur.primaryText, wt);
                }
                cur.words.push_back(w);
            }
            if (!cur.primaryText.empty()) {
                if (cur.Duration100ns() < kSubtitleMinCueDuration100ns) {
                    cur.end100ns = cur.start100ns + kSubtitleMinCueDuration100ns;
                }
                cur.id = "sub-" + std::to_string(cueIndex++);
                cues.push_back(std::move(cur));
            }
        } else {
            size_t removed = 0;
            const std::string text = options.filterFillers
                ? FilterSpeechFillersInText(seg.text, &removed)
                : TrimSpaces(seg.text);
            totalRemoved += removed;
            if (text.empty() || seg.end100ns <= seg.start100ns) continue;

            SubtitleCue c{};
            c.id = "sub-" + std::to_string(cueIndex++);
            c.start100ns = std::max<int64_t>(0, seg.start100ns);
            c.end100ns = std::max(c.start100ns + kSubtitleMinCueDuration100ns, seg.end100ns);
            c.primaryText = text;
            cues.push_back(std::move(c));
        }
    }

    // Ensure sorted & non-overlapping.
    std::stable_sort(cues.begin(), cues.end(), [](const SubtitleCue& a, const SubtitleCue& b) {
        return a.start100ns < b.start100ns;
    });
    for (size_t i = 1; i < cues.size(); ++i) {
        if (cues[i].start100ns < cues[i - 1].end100ns) {
            cues[i - 1].end100ns = std::max(cues[i - 1].start100ns + kSubtitleMinCueDuration100ns, cues[i].start100ns);
            if (cues[i].start100ns < cues[i - 1].end100ns) {
                cues[i].start100ns = cues[i - 1].end100ns;
                if (cues[i].end100ns < cues[i].start100ns + kSubtitleMinCueDuration100ns) {
                    cues[i].end100ns = cues[i].start100ns + kSubtitleMinCueDuration100ns;
                }
            }
        }
    }

    if (outRemovedFillerCount) *outRemovedFillerCount = totalRemoved;
    return cues;
}

// ---------------------------------------------------------------------------
// Windows Offline Speech Language Pack Probing
// ---------------------------------------------------------------------------

WindowsSpeechPackReport ProbeWindowsSpeechLanguagePacks() {
    WindowsSpeechPackReport report{};
    ScopedCoInit coInit;
    if (!coInit.Ok()) {
        return report;
    }
    std::map<std::string, SpeechLanguagePackInfo> merged;

    // 1. WinRT Windows.Media.SpeechRecognition language pack inspection
    try {
        auto sysLang = winrt::Windows::Media::SpeechRecognition::SpeechRecognizer::SystemSpeechLanguage();
        if (sysLang) {
            report.winRtRuntimeAvailable = true;
            report.systemLanguageTag = WideToUtf8(sysLang.LanguageTag());
        }
        auto topicLangs = winrt::Windows::Media::SpeechRecognition::SpeechRecognizer::SupportedTopicLanguages();
        if (topicLangs) {
            report.winRtRuntimeAvailable = true;
            for (const auto& lang : topicLangs) {
                if (!lang) continue;
                const std::string tag = WideToUtf8(lang.LanguageTag());
                if (tag.empty()) continue;
                auto& entry = merged[LowerAscii(tag)];
                if (entry.languageTag.empty()) entry.languageTag = tag;
                if (entry.displayName.empty()) entry.displayName = WideToUtf8(lang.DisplayName());
                entry.winRtAvailable = true;
            }
        }
        auto gramLangs = winrt::Windows::Media::SpeechRecognition::SpeechRecognizer::SupportedGrammarLanguages();
        if (gramLangs) {
            report.winRtRuntimeAvailable = true;
            for (const auto& lang : gramLangs) {
                if (!lang) continue;
                const std::string tag = WideToUtf8(lang.LanguageTag());
                if (tag.empty()) continue;
                auto& entry = merged[LowerAscii(tag)];
                if (entry.languageTag.empty()) entry.languageTag = tag;
                if (entry.displayName.empty()) entry.displayName = WideToUtf8(lang.DisplayName());
                entry.winRtAvailable = true;
            }
        }
    } catch (...) {
        // WinRT speech runtime may be absent on stripped editions; fall through to SAPI probe.
    }

    // 2. Windows SAPI offline recognizer token category (SPCAT_RECOGNIZERS)
    ComPtr<ISpObjectTokenCategory> category;
    if (SUCCEEDED(CoCreateInstance(CLSID_SpObjectTokenCategory, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&category))) &&
        category &&
        SUCCEEDED(category->SetId(SPCAT_RECOGNIZERS, FALSE)))
    {
        report.sapiRuntimeAvailable = true;
        ComPtr<IEnumSpObjectTokens> enumTokens;
        if (SUCCEEDED(category->EnumTokens(nullptr, nullptr, &enumTokens)) && enumTokens) {
            ULONG count = 0;
            enumTokens->GetCount(&count);
            for (ULONG i = 0; i < count; ++i) {
                ComPtr<ISpObjectToken> token;
                if (FAILED(enumTokens->Item(i, &token)) || !token) continue;

                ComPtr<ISpDataKey> attrs;
                std::string tag;
                if (SUCCEEDED(token->OpenKey(L"Attributes", &attrs)) && attrs) {
                    LPWSTR langVal = nullptr;
                    if (SUCCEEDED(attrs->GetStringValue(L"Language", &langVal)) && langVal) {
                        tag = LcidHexToLanguageTag(langVal);
                        CoTaskMemFree(langVal);
                    }
                }
                if (tag.empty()) continue;

                LPWSTR desc = nullptr;
                std::string name;
                if (SUCCEEDED(token->GetStringValue(nullptr, &desc)) && desc) {
                    name = WideToUtf8(desc);
                    CoTaskMemFree(desc);
                }

                auto& entry = merged[LowerAscii(tag)];
                if (entry.languageTag.empty()) entry.languageTag = tag;
                if (entry.displayName.empty()) entry.displayName = name;
                entry.sapiOfflineAvailable = true;
            }
        }
    }

    for (auto& kv : merged) {
        report.installedPacks.push_back(std::move(kv.second));
    }
    return report;
}

bool HasWindowsSpeechLanguagePack(
    const WindowsSpeechPackReport& report,
    const std::string& requestedLanguageTag,
    bool requireSapiOffline)
{
    for (const auto& pack : report.installedPacks) {
        if (requireSapiOffline && !pack.sapiOfflineAvailable) continue;
        if (LanguageTagsMatch(pack.languageTag, requestedLanguageTag)) return true;
    }
    return false;
}

bool OpenWindowsSpeechLanguageSettings() {
    HINSTANCE res = ShellExecuteW(nullptr, L"open", L"ms-settings:speech", nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(res) > 32;
}

// ---------------------------------------------------------------------------
// Channel 1: Windows Built-in Offline Speech Recognition (WAV File -> Timestamps)
// ---------------------------------------------------------------------------

Result<std::vector<RawTranscriptSegment>> TranscribeWavWithWindowsOfflineSpeech(
    const std::string& wavPathUtf8,
    const std::string& languageTag,
    bool* outMissingLanguagePack,
    const std::atomic<bool>* cancelFlag)
{
    if (outMissingLanguagePack) *outMissingLanguagePack = false;
    if (wavPathUtf8.empty()) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::InvalidArgument, "待识别 WAV 文件路径为空。");
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(PathFromUtf8(wavPathUtf8), ec)) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::IoError, "待识别 WAV 文件不存在：" + wavPathUtf8);
    }

    const WindowsSpeechPackReport packReport = ProbeWindowsSpeechLanguagePacks();
    if (!HasWindowsSpeechLanguagePack(packReport, languageTag, true)) {
        if (outMissingLanguagePack) *outMissingLanguagePack = true;
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError,
            "本机尚未安装 " + languageTag +
            " 的 Windows 离线语音识别语言包。请打开 Windows「设置 → 时间和语言 → 语音」(ms-settings:speech) 安装对应语音包，或配置兼容语音转写 API。");
    }

    ScopedCoInit coInit;
    if (!coInit.Ok()) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "初始化 Windows COM 语音运行环境失败：" + FormatHResult(coInit.hr), coInit.hr);
    }

    // Locate matching SAPI recognizer token for requested languageTag.
    ComPtr<ISpObjectTokenCategory> category;
    HRESULT hr = CoCreateInstance(CLSID_SpObjectTokenCategory, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&category));
    if (FAILED(hr) || !category || FAILED(category->SetId(SPCAT_RECOGNIZERS, FALSE))) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "无法初始化 Windows 系统语音识别引擎类别。", hr);
    }

    ComPtr<ISpObjectToken> matchedToken;
    ComPtr<IEnumSpObjectTokens> enumTokens;
    if (SUCCEEDED(category->EnumTokens(nullptr, nullptr, &enumTokens)) && enumTokens) {
        ULONG count = 0;
        enumTokens->GetCount(&count);
        for (ULONG i = 0; i < count; ++i) {
            ComPtr<ISpObjectToken> token;
            if (FAILED(enumTokens->Item(i, &token)) || !token) continue;
            ComPtr<ISpDataKey> attrs;
            if (SUCCEEDED(token->OpenKey(L"Attributes", &attrs)) && attrs) {
                LPWSTR langVal = nullptr;
                if (SUCCEEDED(attrs->GetStringValue(L"Language", &langVal)) && langVal) {
                    const std::string tag = LcidHexToLanguageTag(langVal);
                    CoTaskMemFree(langVal);
                    if (LanguageTagsMatch(tag, languageTag)) {
                        matchedToken = token;
                        break;
                    }
                }
            }
        }
    }
    if (!matchedToken) {
        if (outMissingLanguagePack) *outMissingLanguagePack = true;
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError,
            "未找到支持 " + languageTag + " 的本机离线语音识别引擎，请在 Windows 语音设置中安装对应语言包。");
    }

    ComPtr<ISpRecognizer> recognizer;
    hr = CoCreateInstance(CLSID_SpInprocRecognizer, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&recognizer));
    if (FAILED(hr) || !recognizer) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "创建 Windows 离线语音识别器失败：" + FormatHResult(hr), hr);
    }
    hr = recognizer->SetRecognizer(matchedToken.Get());
    if (FAILED(hr)) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "切换语音识别语言引擎失败：" + FormatHResult(hr), hr);
    }

    ComPtr<ISpStream> spStream;
    hr = CoCreateInstance(CLSID_SpStream, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&spStream));
    if (FAILED(hr) || !spStream) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "创建语音音频流失败：" + FormatHResult(hr), hr);
    }
    hr = spStream->BindToFile(Utf8ToWide(wavPathUtf8).c_str(), SPFM_OPEN_READONLY, nullptr, nullptr, 0);
    if (FAILED(hr)) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::IoError, "绑定 WAV 音频流失败：" + FormatHResult(hr), hr);
    }

    hr = recognizer->SetInput(spStream.Get(), TRUE);
    if (FAILED(hr)) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "设置离线语音识别输入流失败：" + FormatHResult(hr), hr);
    }

    ComPtr<ISpRecoContext> recoCtx;
    hr = recognizer->CreateRecoContext(&recoCtx);
    if (FAILED(hr) || !recoCtx) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "创建语音识别上下文失败：" + FormatHResult(hr), hr);
    }

    const ULONGLONG interest = SPFEI(SPEI_RECOGNITION) | SPFEI(SPEI_END_SR_STREAM);
    recoCtx->SetInterest(interest, interest);
    recoCtx->SetNotifyWin32Event();

    ComPtr<ISpRecoGrammar> grammar;
    hr = recoCtx->CreateGrammar(1, &grammar);
    if (FAILED(hr) || !grammar) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "创建听写语法失败：" + FormatHResult(hr), hr);
    }
    hr = grammar->LoadDictation(nullptr, SPLO_STATIC);
    if (FAILED(hr)) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "加载本机听写语言模型失败：" + FormatHResult(hr), hr);
    }
    hr = grammar->SetDictationState(SPRS_ACTIVE);
    if (FAILED(hr)) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "激活离线听写会话失败：" + FormatHResult(hr), hr);
    }

    std::vector<RawTranscriptSegment> segments;
    bool streamEnded = false;
    while (!streamEnded) {
        if (cancelFlag && cancelFlag->load()) {
            grammar->SetDictationState(SPRS_INACTIVE);
            spStream->Close();
            return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::Cancelled, "本机离线语音识别已取消。");
        }
        HRESULT waitHr = recoCtx->WaitForNotifyEvent(150);
        if (waitHr == S_FALSE) continue;
        if (FAILED(waitHr)) {
            grammar->SetDictationState(SPRS_INACTIVE);
            spStream->Close();
            return Result<std::vector<RawTranscriptSegment>>::Failure(
                ErrorCode::RuntimeError, "等待 Windows 离线语音识别事件失败：" + FormatHResult(waitHr), waitHr);
        }

        SPEVENT ev{};
        ULONG fetched = 0;
        HRESULT evHr = S_OK;
        while ((evHr = recoCtx->GetEvents(1, &ev, &fetched)) == S_OK && fetched == 1) {
            if (ev.eEventId == SPEI_END_SR_STREAM) {
                streamEnded = true;
            } else if (ev.eEventId == SPEI_RECOGNITION && ev.lParam != 0) {
                ISpRecoResult* recoRes = reinterpret_cast<ISpRecoResult*>(ev.lParam);
                SPPHRASE* phrase = nullptr;
                if (SUCCEEDED(recoRes->GetPhrase(&phrase)) && phrase) {
                    const int64_t phraseStart = static_cast<int64_t>(phrase->ftStartTime);
                    const int64_t phraseDur = static_cast<int64_t>(phrase->ulAudioSizeTime);
                    RawTranscriptSegment seg{};
                    seg.start100ns = std::max<int64_t>(0, phraseStart);
                    seg.end100ns = seg.start100ns + std::max<int64_t>(kSubtitleMinCueDuration100ns, phraseDur);

                    LPWSTR fullText = nullptr;
                    if (SUCCEEDED(recoRes->GetText(SP_GETWHOLEPHRASE, SP_GETWHOLEPHRASE, TRUE, &fullText, nullptr)) && fullText) {
                        seg.text = TrimSpaces(WideToUtf8(fullText));
                        CoTaskMemFree(fullText);
                    }

                    if (phrase->pElements && phrase->Rule.ulCountOfElements > 0) {
                        for (ULONG ei = 0; ei < phrase->Rule.ulCountOfElements; ++ei) {
                            const SPPHRASEELEMENT& el = phrase->pElements[ei];
                            if (!el.pszDisplayText || !*el.pszDisplayText) continue;
                            SubtitleWordTiming wt{};
                            wt.text = WideToUtf8(el.pszDisplayText);
                            wt.start100ns = std::max<int64_t>(0, phraseStart + static_cast<int64_t>(el.ulAudioTimeOffset));
                            wt.end100ns = wt.start100ns + std::max<int64_t>(kHnsPerMs, static_cast<int64_t>(el.ulAudioSizeTime));
                            wt.confidence = std::clamp(el.SREngineConfidence, 0.0f, 1.0f);
                            seg.words.push_back(std::move(wt));
                        }
                    }
                    if (!seg.text.empty() || !seg.words.empty()) {
                        segments.push_back(std::move(seg));
                    }
                    CoTaskMemFree(phrase);
                }
            }
            if (ev.elParamType == SPET_LPARAM_IS_OBJECT && ev.lParam != 0) {
                reinterpret_cast<IUnknown*>(ev.lParam)->Release();
            } else if (ev.elParamType == SPET_LPARAM_IS_POINTER && ev.lParam != 0) {
                CoTaskMemFree(reinterpret_cast<void*>(ev.lParam));
            }
        }
        if (FAILED(evHr)) {
            grammar->SetDictationState(SPRS_INACTIVE);
            spStream->Close();
            return Result<std::vector<RawTranscriptSegment>>::Failure(
                ErrorCode::RuntimeError, "读取 Windows 离线语音识别事件失败：" + FormatHResult(evHr), evHr);
        }
    }

    grammar->SetDictationState(SPRS_INACTIVE);
    spStream->Close();
    return Result<std::vector<RawTranscriptSegment>>::Success(std::move(segments));
}

// ---------------------------------------------------------------------------
// Channel 2: Optional User-Configured Compatible Audio Transcription API
// ---------------------------------------------------------------------------

Result<std::vector<RawTranscriptSegment>> ParseTranscriptionApiResponseJson(const std::string& jsonText) {
    JsonValue root;
    std::string parseErr;
    if (!ParseJson(jsonText, root, &parseErr) || !root.IsObject()) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::InvalidArgument, "语音转写 API 响应不是有效 JSON：" + parseErr);
    }

    std::vector<RawTranscriptSegment> out;

    // 1. Prefer word-level timestamps if returned ("words": [{word, start, end}, ...]).
    if (const JsonValue* wordsVal = root.Find("words"); wordsVal && wordsVal->IsArray() && !wordsVal->arrayVal.empty()) {
        RawTranscriptSegment seg{};
        int64_t minStart = -1;
        int64_t maxEnd = 0;
        for (const auto& wv : wordsVal->arrayVal) {
            if (!wv.IsObject()) continue;
            const std::string wordText = wv.GetString("word", wv.GetString("text"));
            const double sSec = wv.GetNumber("start", -1.0);
            const double eSec = wv.GetNumber("end", -1.0);
            if (wordText.empty() || !(sSec >= 0.0) || !(eSec > sSec)) continue;
            SubtitleWordTiming wt{};
            wt.text = wordText;
            wt.start100ns = static_cast<int64_t>(std::llround(sSec * static_cast<double>(kHnsPerSec)));
            wt.end100ns = static_cast<int64_t>(std::llround(eSec * static_cast<double>(kHnsPerSec)));
            wt.confidence = static_cast<float>(std::clamp(wv.GetNumber("probability", 1.0), 0.0, 1.0));
            if (minStart < 0 || wt.start100ns < minStart) minStart = wt.start100ns;
            if (wt.end100ns > maxEnd) maxEnd = wt.end100ns;
            seg.words.push_back(std::move(wt));
        }
        if (!seg.words.empty()) {
            seg.start100ns = std::max<int64_t>(0, minStart);
            seg.end100ns = std::max(seg.start100ns + kSubtitleMinCueDuration100ns, maxEnd);
            seg.text = root.GetString("text");
            out.push_back(std::move(seg));
            return Result<std::vector<RawTranscriptSegment>>::Success(std::move(out));
        }
    }

    // 2. Fallback to segment-level timestamps ("segments": [{start, end, text, words?}, ...]).
    if (const JsonValue* segsVal = root.Find("segments"); segsVal && segsVal->IsArray() && !segsVal->arrayVal.empty()) {
        for (const auto& sv : segsVal->arrayVal) {
            if (!sv.IsObject()) continue;
            const double sSec = sv.GetNumber("start", -1.0);
            const double eSec = sv.GetNumber("end", -1.0);
            if (!(sSec >= 0.0) || !(eSec > sSec)) continue;
            RawTranscriptSegment seg{};
            seg.start100ns = static_cast<int64_t>(std::llround(sSec * static_cast<double>(kHnsPerSec)));
            seg.end100ns = static_cast<int64_t>(std::llround(eSec * static_cast<double>(kHnsPerSec)));
            seg.text = TrimSpaces(sv.GetString("text"));
            if (const JsonValue* sw = sv.Find("words"); sw && sw->IsArray()) {
                for (const auto& wv : sw->arrayVal) {
                    if (!wv.IsObject()) continue;
                    const std::string wtText = wv.GetString("word", wv.GetString("text"));
                    const double ws = wv.GetNumber("start", -1.0);
                    const double we = wv.GetNumber("end", -1.0);
                    if (wtText.empty() || !(ws >= 0.0) || !(we > ws)) continue;
                    SubtitleWordTiming wt{};
                    wt.text = wtText;
                    wt.start100ns = static_cast<int64_t>(std::llround(ws * static_cast<double>(kHnsPerSec)));
                    wt.end100ns = static_cast<int64_t>(std::llround(we * static_cast<double>(kHnsPerSec)));
                    seg.words.push_back(std::move(wt));
                }
            }
            if (!seg.text.empty() || !seg.words.empty()) {
                out.push_back(std::move(seg));
            }
        }
        return Result<std::vector<RawTranscriptSegment>>::Success(std::move(out));
    }

    // 3. Plain text fallback (duration unknown -> caller can place single cue if needed).
    const std::string plain = TrimSpaces(root.GetString("text"));
    if (!plain.empty()) {
        RawTranscriptSegment seg{};
        seg.start100ns = 0;
        const double dur = root.GetNumber("duration", 3.0);
        seg.end100ns = static_cast<int64_t>(std::llround(std::max(0.5, dur) * static_cast<double>(kHnsPerSec)));
        seg.text = plain;
        out.push_back(std::move(seg));
    }
    return Result<std::vector<RawTranscriptSegment>>::Success(std::move(out));
}

Result<std::vector<RawTranscriptSegment>> TranscribeWavWithCompatibleApi(
    const std::string& wavPathUtf8,
    const SpeechApiConfig& apiConfig,
    const std::string& languageTag,
    const std::atomic<bool>* cancelFlag)
{
    ErrorInfo cfgErr = ValidateSpeechApiConfig(apiConfig);
    if (!cfgErr.Ok()) return Result<std::vector<RawTranscriptSegment>>::Failure(cfgErr);
    if (cancelFlag && cancelFlag->load()) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::Cancelled, "语音转写 API 请求已取消。");
    }

    std::error_code sizeEc;
    const uint64_t wavSize = std::filesystem::file_size(PathFromUtf8(wavPathUtf8), sizeEc);
    if (sizeEc || wavSize == 0) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::InvalidArgument, "音频文件不存在或为空。");
    }
    std::ifstream ifs(PathFromUtf8(wavPathUtf8), std::ios::binary);
    if (!ifs.is_open()) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::IoError, "无法读取待上传音频文件：" + wavPathUtf8);
    }

    const std::wstring wUrl = Utf8ToWide(TrimSpaces(apiConfig.endpointUrl));
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[2048]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
    if (!WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &uc)) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::InvalidArgument, "无法解析语音转写 API 地址。");
    }

    const std::string boundary = "----MortalSCBoundary7MA4YWxkTrZu0gW";
    std::string prefix;
    auto addField = [&](const std::string& name, const std::string& val) {
        prefix += "--" + boundary + "\r\n";
        prefix += "Content-Disposition: form-data; name=\"" + name + "\"\r\n\r\n";
        prefix += val + "\r\n";
    };
    addField("model", TrimSpaces(apiConfig.model));
    addField("response_format", "verbose_json");
    addField("timestamp_granularities[]", "word");
    addField("timestamp_granularities[]", "segment");
    if (!languageTag.empty()) {
        // Most compatible APIs expect ISO-639-1 two-letter language code ("zh", "en").
        const size_t dash = languageTag.find('-');
        addField("language", LowerAscii(dash == std::string::npos ? languageTag : languageTag.substr(0, dash)));
    }
    prefix += "--" + boundary + "\r\n";
    prefix += "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n";
    prefix += "Content-Type: audio/wav\r\n\r\n";
    const std::string suffix = "\r\n--" + boundary + "--\r\n";

    const uint64_t totalBodyLen = prefix.size() + wavSize + suffix.size();
    if (totalBodyLen > 0x7FFFFFFFu) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::InvalidArgument, "待上传音频体积过大，超过单次 HTTP 请求上限。");
    }

    HINTERNET hSession = WinHttpOpen(L"MortalSC/0.13", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::RuntimeError, "无法初始化 WinHTTP 会话。");
    }
    const int timeoutMs = static_cast<int>(apiConfig.timeoutSeconds * 1000u);
    WinHttpSetTimeouts(hSession, 15000, 15000, timeoutMs, timeoutMs);

    HINTERNET hConnect = WinHttpConnect(hSession, hostBuf, uc.nPort, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::RuntimeError, "无法连接语音转写 API 主机。");
    }

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", pathBuf, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::RuntimeError, "无法创建语音转写 API HTTP 请求。");
    }

    auto closeHandles = [&]() {
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
    };

    std::wstring headers = L"Content-Type: multipart/form-data; boundary=" + Utf8ToWide(boundary) + L"\r\n";
    if (!apiConfig.apiKey.empty()) {
        headers += L"Authorization: Bearer " + Utf8ToWide(apiConfig.apiKey) + L"\r\n";
    }
    WinHttpAddRequestHeaders(hRequest, headers.c_str(), static_cast<DWORD>(headers.size()), WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

    // Stream multipart payload in 64 KiB chunks so large WAV files never double in RAM
    // and cancellation is observed during upload.
    BOOL ok = WinHttpSendRequest(
        hRequest,
        WINHTTP_NO_ADDITIONAL_HEADERS,
        0,
        WINHTTP_NO_REQUEST_DATA,
        0,
        static_cast<DWORD>(totalBodyLen),
        0);

    auto writeAll = [&](const char* data, size_t len) -> bool {
        size_t off = 0;
        while (off < len) {
            if (cancelFlag && cancelFlag->load()) return false;
            const DWORD toWrite = static_cast<DWORD>(std::min<size_t>(kApiUploadChunkBytes, len - off));
            DWORD written = 0;
            if (!WinHttpWriteData(hRequest, data + off, toWrite, &written) || written == 0) return false;
            off += written;
        }
        return true;
    };

    if (ok) ok = writeAll(prefix.data(), prefix.size()) ? TRUE : FALSE;
    if (ok) {
        std::vector<char> chunkBuf(kApiUploadChunkBytes);
        uint64_t remaining = wavSize;
        while (remaining > 0 && ok) {
            if (cancelFlag && cancelFlag->load()) {
                closeHandles();
                return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::Cancelled, "语音转写 API 上传已取消。");
            }
            const size_t want = static_cast<size_t>(std::min<uint64_t>(chunkBuf.size(), remaining));
            ifs.read(chunkBuf.data(), static_cast<std::streamsize>(want));
            const size_t got = static_cast<size_t>(ifs.gcount());
            if (got == 0) { ok = FALSE; break; }
            if (!writeAll(chunkBuf.data(), got)) { ok = FALSE; break; }
            remaining -= got;
        }
    }
    if (ok) ok = writeAll(suffix.data(), suffix.size()) ? TRUE : FALSE;
    if (cancelFlag && cancelFlag->load()) {
        closeHandles();
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::Cancelled, "语音转写 API 请求已取消。");
    }
    if (ok) ok = WinHttpReceiveResponse(hRequest, nullptr);

    DWORD statusCode = 0;
    DWORD statusLen = sizeof(statusCode);
    if (ok) {
        if (!WinHttpQueryHeaders(
                hRequest,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                &statusCode,
                &statusLen,
                WINHTTP_NO_HEADER_INDEX)) {
            ok = FALSE;
        }
    }

    std::string responseText;
    bool responseTooLarge = false;
    bool readError = false;
    if (ok) {
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail)) {
                readError = true;
                break;
            }
            if (avail == 0) {
                break; // Clean EOF
            }
            if (cancelFlag && cancelFlag->load()) {
                closeHandles();
                return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::Cancelled, "语音转写 API 请求已取消。");
            }
            if (responseText.size() + avail > kMaxTranscriptionApiResponseBytes) {
                responseTooLarge = true;
                break;
            }
            std::string chunk(avail, '\0');
            DWORD readBytes = 0;
            if (!WinHttpReadData(hRequest, chunk.data(), avail, &readBytes)) {
                readError = true;
                break;
            }
            if (readBytes == 0) break;
            chunk.resize(readBytes);
            responseText += chunk;
        }
    }

    closeHandles();

    if (responseTooLarge) {
        return Result<std::vector<RawTranscriptSegment>>::Failure(
            ErrorCode::RuntimeError, "语音转写 API 响应体积超过 16 MB 安全上限，已中止读取。");
    }
    if (!ok || readError) {
        const std::string msg = RedactSecretsInText(
            std::string(readError ? "读取语音转写 API 响应失败（目标：" : "调用语音转写 API 失败（目标：") +
            SanitizeEndpointForDisplay(apiConfig.endpointUrl) + "，请检查网络与 API 配置）。",
            apiConfig.apiKey);
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::RuntimeError, msg);
    }
    if (statusCode < 200 || statusCode >= 300) {
        const std::string msg = RedactSecretsInText(
            "语音转写 API（" + SanitizeEndpointForDisplay(apiConfig.endpointUrl) +
            "）返回 HTTP 状态码 " + std::to_string(statusCode) + "（密钥已脱敏）。",
            apiConfig.apiKey);
        return Result<std::vector<RawTranscriptSegment>>::Failure(ErrorCode::RuntimeError, msg);
    }
    auto parsedRes = ParseTranscriptionApiResponseJson(responseText);
    if (!parsedRes.Ok()) {
        parsedRes.error.message = RedactSecretsInText(parsedRes.error.message, apiConfig.apiKey);
    }
    return parsedRes;
}

// ---------------------------------------------------------------------------
// End-to-End Timeline Transcription
// ---------------------------------------------------------------------------

SpeechTranscribeResult TranscribeTimelineToSubtitles(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const SpeechTranscribeOptions& options,
    ITranscriptAudioSource* customAudioSource,
    ISpeechTranscriptionBackend* customBackend,
    const std::atomic<bool>* cancelFlag)
{
    SpeechTranscribeResult res{};
    res.channelUsed = options.channel;
    res.languageTag = options.languageTag;

    AudioExtractRequest req{};
    req.packageDirUtf8 = packageDirUtf8;
    req.timeline = &timeline;
    req.targetSampleRate = 16000;
    req.scope = options.audioScope;
    req.cancelFlag = cancelFlag;

    auto audioRes = ExtractTimelineAudioForAnalysis(req, customAudioSource);
    if (!audioRes.Ok()) {
        res.error = audioRes.error;
        return res;
    }
    res.usedV011AudioMix = audioRes.value.usedV011MixOutput;
    res.warnings.insert(res.warnings.end(), audioRes.value.warnings.begin(), audioRes.value.warnings.end());

    // Write temporary 16 kHz mono 16-bit PCM WAV under user temp / cache dir and delete automatically via RAII.
    std::error_code ec;
    const std::filesystem::path tempDir = std::filesystem::temp_directory_path(ec);
    const std::filesystem::path tmpWav = tempDir / ("mortalsc_asr_" + std::to_string(NowQpc100ns()) + ".wav");
    ScopedTempFile guard{tmpWav};

    ErrorInfo wavErr = WriteMonoFloatToPcm16Wav(audioRes.value, PathToUtf8(tmpWav));
    if (!wavErr.Ok()) {
        res.error = wavErr;
        return res;
    }

    Result<std::vector<RawTranscriptSegment>> rawSegs;
    if (customBackend) {
        rawSegs = customBackend->TranscribeWavFile(PathToUtf8(tmpWav), options, cancelFlag);
    } else if (options.channel == SpeechRecognitionChannel::ExternalCompatibleApi) {
        rawSegs = TranscribeWavWithCompatibleApi(PathToUtf8(tmpWav), options.apiConfig, options.languageTag, cancelFlag);
    } else {
        rawSegs = TranscribeWavWithWindowsOfflineSpeech(
            PathToUtf8(tmpWav), options.languageTag, &res.missingLanguagePack, cancelFlag);
    }

    if (!rawSegs.Ok()) {
        res.error = rawSegs.error;
        if (!options.apiConfig.apiKey.empty()) {
            res.error.message = RedactSecretsInText(res.error.message, options.apiConfig.apiKey);
        }
        return res;
    }

    res.cues = BuildSubtitleCuesFromTranscript(rawSegs.value, options, &res.removedFillerCount);
    if (!options.apiConfig.apiKey.empty()) {
        for (auto& w : res.warnings) {
            w = RedactSecretsInText(w, options.apiConfig.apiKey);
        }
    }
    res.success = true;
    return res;
}

} // namespace mortalsc
