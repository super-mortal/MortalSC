#include "mortalsc/localization.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winnls.h>

namespace mortalsc {

namespace {

template <typename T, size_t N>
constexpr size_t ArrayCount(const T (&)[N]) noexcept { return N; }

#include "localization_dictionary.inc"

constexpr size_t kEntryCount = ArrayCount(kLocalizationEntries);

// Two secondary indexes over the one dictionary: zh source -> row and English
// column -> row. Built once on first use (thread-safe function-local static).
struct DictionaryIndex {
    std::vector<const LocalizationEntry*> byZh;
    std::vector<const LocalizationEntry*> byEn;

    DictionaryIndex() {
        byZh.reserve(kEntryCount);
        byEn.reserve(kEntryCount);
        for (const auto& e : kLocalizationEntries) {
            byZh.push_back(&e);
            byEn.push_back(&e);
        }
        std::sort(byZh.begin(), byZh.end(), [](const LocalizationEntry* a, const LocalizationEntry* b) {
            return std::strcmp(a->zh, b->zh) < 0;
        });
        std::sort(byEn.begin(), byEn.end(), [](const LocalizationEntry* a, const LocalizationEntry* b) {
            return std::strcmp(a->en, b->en) < 0;
        });
    }
};

const DictionaryIndex& Index() {
    static const DictionaryIndex index;
    return index;
}

// -1 until first use so the system language is detected lazily exactly once.
std::atomic<int> g_currentLanguage{ -1 };

// Enum member names mirror the "error.<Name>" dictionary keys.
const char* ErrorCodeEnumName(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "Ok";
        case ErrorCode::InvalidArgument: return "InvalidArgument";
        case ErrorCode::InvalidState: return "InvalidState";
        case ErrorCode::DeviceNotFound: return "DeviceNotFound";
        case ErrorCode::WindowNotFound: return "WindowNotFound";
        case ErrorCode::WindowMinimized: return "WindowMinimized";
        case ErrorCode::CaptureUnsupported: return "CaptureUnsupported";
        case ErrorCode::EncoderUnavailable: return "EncoderUnavailable";
        case ErrorCode::AudioInitFailed: return "AudioInitFailed";
        case ErrorCode::CameraUnavailable: return "CameraUnavailable";
        case ErrorCode::MediaFoundationError: return "MediaFoundationError";
        case ErrorCode::Direct3DError: return "Direct3DError";
        case ErrorCode::IoError: return "IoError";
        case ErrorCode::RuntimeError: return "RuntimeError";
        case ErrorCode::Cancelled: return "Cancelled";
        case ErrorCode::SchemaUnsupported: return "SchemaUnsupported";
        default: return "Unknown";
    }
}

bool IsDigitChar(wchar_t c) noexcept { return c >= L'0' && c <= L'9'; }

} // namespace

// ---------------------------------------------------------------------------
// Language selection
// ---------------------------------------------------------------------------

const char* ToString(AppLanguage lang) noexcept {
    switch (lang) {
        case AppLanguage::System: return "system";
        case AppLanguage::ZhHans: return "zh";
        case AppLanguage::English: return "en";
        default: return "system";
    }
}

AppLanguage AppLanguageFromString(std::string_view text, AppLanguage fallback) noexcept {
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (lower == "system") return AppLanguage::System;
    if (lower == "zh" || lower == "zh-cn" || lower == "zh-hans" || lower == "zh-hans-cn" || lower == "chinese") return AppLanguage::ZhHans;
    if (lower == "en" || lower == "en-us" || lower == "english") return AppLanguage::English;
    return fallback;
}

AppLanguage ResolveEffectiveLanguage(AppLanguage preference, uint32_t systemUiLangId) noexcept {
    switch (preference) {
        case AppLanguage::ZhHans:
            return AppLanguage::ZhHans;
        case AppLanguage::English:
            return AppLanguage::English;
        case AppLanguage::System:
        default:
            break;
    }
    // PRIMARYLANGID == LANG_CHINESE (0x04) in any sublanguage -> Simplified Chinese UI.
    constexpr uint32_t kPrimaryLangMask = 0x3FF;
    if (systemUiLangId != 0 && (systemUiLangId & kPrimaryLangMask) == 0x04) {
        return AppLanguage::ZhHans;
    }
    return AppLanguage::English;
}

uint32_t DetectSystemUiLanguageId() noexcept {
    const LANGID id = GetUserDefaultUILanguage();
    return id == 0 ? 0u : static_cast<uint32_t>(id);
}

void SetCurrentAppLanguage(AppLanguage lang) noexcept {
    // Resolve "system" eagerly so every later read is a cheap atomic load.
    const AppLanguage effective = ResolveEffectiveLanguage(lang, DetectSystemUiLanguageId());
    g_currentLanguage.store(static_cast<int>(effective), std::memory_order_release);
}

AppLanguage GetCurrentAppLanguage() noexcept {
    int value = g_currentLanguage.load(std::memory_order_acquire);
    if (value < 0) {
        value = static_cast<int>(ResolveEffectiveLanguage(AppLanguage::System, DetectSystemUiLanguageId()));
        g_currentLanguage.store(value, std::memory_order_release);
    }
    return static_cast<AppLanguage>(value);
}

// ---------------------------------------------------------------------------
// Dictionary access
// ---------------------------------------------------------------------------

const LocalizationEntry* GetLocalizationDictionary() noexcept { return kLocalizationEntries; }
size_t GetLocalizationEntryCount() noexcept { return kEntryCount; }

const LocalizationEntry* FindLocalizationEntryByKey(std::string_view key) noexcept {
    size_t lo = 0;
    size_t hi = kEntryCount;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const int cmp = key.compare(kLocalizationEntries[mid].key);
        if (cmp == 0) return &kLocalizationEntries[mid];
        if (cmp > 0) lo = mid + 1;
        else hi = mid;
    }
    return nullptr;
}

const LocalizationEntry* FindLocalizationEntryByZh(std::string_view zh) noexcept {
    const auto& rows = Index().byZh;
    const auto it = std::lower_bound(rows.begin(), rows.end(), zh, [](const LocalizationEntry* e, std::string_view value) {
        return std::string_view(e->zh) < value;
    });
    if (it == rows.end() || std::string_view((*it)->zh) != zh) return nullptr;
    return *it;
}

const LocalizationEntry* FindLocalizationEntryByEn(std::string_view en) noexcept {
    const auto& rows = Index().byEn;
    const auto it = std::lower_bound(rows.begin(), rows.end(), en, [](const LocalizationEntry* e, std::string_view value) {
        return std::string_view(e->en) < value;
    });
    if (it == rows.end() || std::string_view((*it)->en) != en) return nullptr;
    return *it;
}

std::string_view LocalizeKey(std::string_view key, AppLanguage lang) noexcept {
    const LocalizationEntry* entry = FindLocalizationEntryByKey(key);
    if (!entry) return {};
    if (lang == AppLanguage::System) lang = GetCurrentAppLanguage();
    const std::string_view zh(entry->zh);
    const std::string_view en(entry->en);
    if (lang == AppLanguage::English) {
        return en.empty() ? zh : en;
    }
    return zh.empty() ? en : zh;
}

std::string_view LocalizeSourceText(std::string_view zh, AppLanguage lang) noexcept {
    if (lang == AppLanguage::System) lang = GetCurrentAppLanguage();
    if (lang != AppLanguage::English) return zh;
    const LocalizationEntry* entry = FindLocalizationEntryByZh(zh);
    if (!entry) return zh;
    const std::string_view en(entry->en);
    return en.empty() ? zh : en;
}

std::wstring Tr(std::string_view key) {
    return Utf8ToWide(LocalizeKey(key, AppLanguage::System));
}

std::wstring TrSource(std::string_view zh) {
    return Utf8ToWide(LocalizeSourceText(zh, AppLanguage::System));
}

std::wstring FormatWithPlaceholders(std::wstring_view format, const std::vector<std::wstring>& args) {
    if (format.empty() || args.empty()) return std::wstring(format);
    std::wstring out;
    out.reserve(format.size() + 32);
    for (size_t i = 0; i < format.size(); ++i) {
        const wchar_t c = format[i];
        if (c == L'{' && i + 2 < format.size() && IsDigitChar(format[i + 1])) {
            size_t j = i + 1;
            size_t index = 0;
            while (j < format.size() && IsDigitChar(format[j])) {
                index = index * 10 + static_cast<size_t>(format[j] - L'0');
                ++j;
            }
            if (j < format.size() && format[j] == L'}' && index < args.size()) {
                out += args[index];
                i = j;
                continue;
            }
        }
        out += c;
    }
    return out;
}

std::string_view LocalizeErrorCodeName(ErrorCode code, AppLanguage lang) noexcept {
    std::string key = "error.";
    key += ErrorCodeEnumName(code);
    const std::string_view localized = LocalizeKey(key, lang);
    if (!localized.empty()) return localized;
    return ToString(code);
}

// ---------------------------------------------------------------------------
// Integrity
// ---------------------------------------------------------------------------

bool CheckLocalizationDictionaryIntegrity(std::string* error) {
    auto fail = [error](std::string message) {
        if (error) *error = std::move(message);
        return false;
    };
    if (kEntryCount == 0) return fail("dictionary is empty");
    for (size_t i = 0; i < kEntryCount; ++i) {
        const LocalizationEntry& e = kLocalizationEntries[i];
        if (!e.key || !*e.key) return fail("empty key at index " + std::to_string(i));
        if (!e.zh || !*e.zh) return fail(std::string("empty zh for key ") + e.key);
        if (!e.en || !*e.en) return fail(std::string("empty en for key ") + e.key);
        if (i > 0 && !(std::strcmp(kLocalizationEntries[i - 1].key, e.key) < 0)) {
            return fail(std::string("keys not strictly increasing at ") + e.key);
        }
    }
    const auto& byZh = Index().byZh;
    for (size_t i = 1; i < byZh.size(); ++i) {
        if (std::strcmp(byZh[i - 1]->zh, byZh[i]->zh) == 0) {
            return fail(std::string("duplicate zh source: ") + byZh[i]->zh);
        }
    }
    // The English column must be unique too: the UI re-walk resolves untagged
    // XAML text (tooltips, placeholders, headers) through the reverse index,
    // so one rendering shared by two zh sources would make a hot switch pick
    // an arbitrary row and swap terms.
    const auto& byEn = Index().byEn;
    for (size_t i = 1; i < byEn.size(); ++i) {
        if (std::strcmp(byEn[i - 1]->en, byEn[i]->en) == 0) {
            return fail(std::string("duplicate en rendering '") + byEn[i]->en + "' shared by '" +
                        byEn[i - 1]->zh + "' and '" + byEn[i]->zh + "'");
        }
    }
    for (int c = 0; c <= static_cast<int>(ErrorCode::SchemaUnsupported); ++c) {
        const auto code = static_cast<ErrorCode>(c);
        std::string key = "error.";
        key += ErrorCodeEnumName(code);
        if (!FindLocalizationEntryByKey(key)) {
            return fail("missing " + key);
        }
    }
    return true;
}

size_t CountDistinctTranslations() noexcept {
    size_t count = 0;
    for (const auto& e : kLocalizationEntries) {
        if (std::strcmp(e.zh, e.en) != 0) ++count;
    }
    return count;
}

} // namespace mortalsc
