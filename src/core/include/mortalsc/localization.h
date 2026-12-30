#pragma once

#include "mortalsc/types.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.16 interface localization
//
// One UTF-8 dictionary (src/core/src/localization_dictionary.inc) with two
// lookup indexes: by semantic key and by zh source text. Rows inherited from
// the existing interface use the zh text itself as the natural key; rows for
// new v0.16 surfaces (settings center, onboarding, environment / about, update
// check, error codes) use explicit semantic keys. Lookup falls back
// requested -> zh -> en and never surfaces a key name to the user.
// ---------------------------------------------------------------------------

struct LocalizationEntry {
    const char* key;
    const char* zh;
    const char* en;
};

enum class AppLanguage {
    System = 0, // follow the Windows UI language
    ZhHans,
    English
};

const char* ToString(AppLanguage lang) noexcept;
// Accepts "system" / "zh" / "en" (case-insensitive); anything else returns fallback.
AppLanguage AppLanguageFromString(std::string_view text, AppLanguage fallback = AppLanguage::System) noexcept;

// Pure and testable: combines the stored preference with a Windows LANGID.
// Primary language id 0x04 (Chinese) of any sublanguage resolves to ZhHans;
// every other language resolves to English. An unknown id (0) yields English
// unless the preference is explicitly ZhHans.
AppLanguage ResolveEffectiveLanguage(AppLanguage preference, uint32_t systemUiLangId) noexcept;

// Returns the user UI language LANGID (GetUserDefaultUILanguage) or 0 on failure.
uint32_t DetectSystemUiLanguageId() noexcept;

const LocalizationEntry* GetLocalizationDictionary() noexcept;
size_t GetLocalizationEntryCount() noexcept;

const LocalizationEntry* FindLocalizationEntryByKey(std::string_view key) noexcept;
const LocalizationEntry* FindLocalizationEntryByZh(std::string_view zh) noexcept;
// Reverse index (English column -> row) used by the UI re-walk to decide
// whether a visible string is owned by the dictionary.
const LocalizationEntry* FindLocalizationEntryByEn(std::string_view en) noexcept;

// Semantic-key lookup with fallback requested -> zh -> en. Unknown keys return
// an empty view so callers can supply their own text; a key name is never shown.
std::string_view LocalizeKey(std::string_view key, AppLanguage lang) noexcept;
// zh source lookup. For ZhHans the input is echoed; for English the en column
// is returned when present, otherwise the zh input itself.
std::string_view LocalizeSourceText(std::string_view zh, AppLanguage lang) noexcept;

// Process-wide current language. Defaults to the resolved system language.
void SetCurrentAppLanguage(AppLanguage lang) noexcept;
AppLanguage GetCurrentAppLanguage() noexcept;

// Wide-string helpers for the UI layer (UTF-8 dictionary -> UTF-16).
std::wstring Tr(std::string_view key);
std::wstring TrSource(std::string_view zh);

// Replaces "{0}", "{1}", ... in format with args (already-localized wide text).
std::wstring FormatWithPlaceholders(std::wstring_view format, const std::vector<std::wstring>& args);

// Localized display name for an ErrorCode ("error.<EnumName>" rows).
std::string_view LocalizeErrorCodeName(ErrorCode code, AppLanguage lang) noexcept;

// Asserts dictionary invariants: strictly increasing keys, non-empty zh/en,
// unique zh sources, unique en renderings, every ErrorCode row present.
// Returns false and fills error on the first violation.
bool CheckLocalizationDictionaryIntegrity(std::string* error);

// Number of rows whose en column differs from zh (coverage figure for reports).
size_t CountDistinctTranslations() noexcept;

} // namespace mortalsc
