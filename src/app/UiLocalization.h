#pragma once

// ---------------------------------------------------------------------------
// v0.16 UI localization helpers (C++/WinRT side; core dictionary in
// mortalsc/localization.h).
//
// * LocalizedText wraps a translated string and converts implicitly to
//   winrt::hstring, winrt::param::hstring and std::wstring, so TrSource(L"中文")
//   / Tr(L"semantic.key") compose with existing Text(...), box_value(...),
//   Content(...), std::wstring and stream call sites without casts.
// * RelocalizeXamlTree() re-walks a loaded visual tree after a language switch
//   and rewrites every dictionary-owned string (ownership recorded in Tag).
// ---------------------------------------------------------------------------
#include "mortalsc/localization.h"

#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Windows.Foundation.h>

#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace mortalsc {

class LocalizedText {
public:
    // Translates a zh source literal through the dictionary (identity for zh).
    LocalizedText(const wchar_t* zh)
        : m_text(Utf8ToWide(LocalizeSourceText(WideToUtf8(std::wstring_view(zh)), AppLanguage::System))) {}

    static LocalizedText FromKey(std::string_view utf8Key) {
        return FromTranslated(Utf8ToWide(LocalizeKey(utf8Key, AppLanguage::System)));
    }
    static LocalizedText FromTranslated(std::wstring text) {
        LocalizedText t;
        t.m_text = std::move(text);
        return t;
    }

    operator winrt::hstring() const { return winrt::hstring(m_text.c_str(), static_cast<uint32_t>(m_text.size())); }
    operator winrt::param::hstring() const noexcept { return winrt::param::hstring(m_text); }
    operator std::wstring() const { return m_text; }

    const std::wstring& str() const noexcept { return m_text; }
    const wchar_t* c_str() const noexcept { return m_text.c_str(); }
    bool empty() const noexcept { return m_text.empty(); }

private:
    LocalizedText() = default;
    std::wstring m_text;
};

// Semantic key lookup: Tr(L"settings.cat.general").
inline LocalizedText Tr(const wchar_t* key) { return LocalizedText::FromKey(WideToUtf8(std::wstring_view(key))); }
// zh source lookup: TrSource(L"设置") -> "Settings" when the UI is English.
inline LocalizedText TrSource(const wchar_t* zh) { return LocalizedText(zh); }
// Same lookup for runtime zh text (template / element names coming from the core library).
inline LocalizedText TrSource(const std::wstring& zh)
{
    return LocalizedText::FromTranslated(Utf8ToWide(LocalizeSourceText(WideToUtf8(zh), GetCurrentAppLanguage())));
}
// Narrow UTF-8 zh source lookup for status / history labels: TrS("已保存") -> "Saved".
inline std::string TrS(const char* zh) { return std::string(LocalizeSourceText(zh, GetCurrentAppLanguage())); }

template <typename T>
struct IsLocalizedText : std::false_type {};
template <>
struct IsLocalizedText<LocalizedText> : std::true_type {};

[[nodiscard]] inline const std::wstring& ToWString(const std::wstring& s) noexcept { return s; }
[[nodiscard]] inline const std::wstring& ToWString(const LocalizedText& s) noexcept { return s.str(); }
[[nodiscard]] inline std::wstring ToWString(const wchar_t* s) { return std::wstring(s); }
[[nodiscard]] inline std::wstring ToWString(std::wstring_view s) { return std::wstring(s); }
[[nodiscard]] inline std::wstring ToWString(const winrt::hstring& s) { return std::wstring(s.data(), s.size()); }

// Mixed concatenation keeps the operand types that already work at call sites:
// std::wstring when either side is std::wstring (stream / banner / dialog
// paths), otherwise LocalizedText (still convertible to hstring / wstring).
template <typename A, typename B,
          std::enable_if_t<IsLocalizedText<std::decay_t<A>>::value || IsLocalizedText<std::decay_t<B>>::value, int> = 0>
auto operator+(A&& a, B&& b) {
    if constexpr (std::is_same_v<std::decay_t<A>, std::wstring> || std::is_same_v<std::decay_t<B>, std::wstring>) {
        return ToWString(std::forward<A>(a)) + ToWString(std::forward<B>(b));
    } else {
        return LocalizedText::FromTranslated(ToWString(std::forward<A>(a)) + ToWString(std::forward<B>(b)));
    }
}

// Non-template overloads with exact parameter matches win over the winrt hstring
// concatenation operators (which would otherwise be picked through the hstring conversion).
[[nodiscard]] inline std::wstring operator+(const LocalizedText& a, const std::wstring& b) { return a.str() + b; }
[[nodiscard]] inline std::wstring operator+(const std::wstring& a, const LocalizedText& b) { return a + b.str(); }
[[nodiscard]] inline std::wstring operator+(const LocalizedText& a, const wchar_t* b) { return a.str() + b; }
[[nodiscard]] inline std::wstring operator+(const wchar_t* a, const LocalizedText& b) { return a + b.str(); }
[[nodiscard]] inline std::wstring operator+(const LocalizedText& a, std::wstring_view b) { return a.str() + std::wstring(b); }
[[nodiscard]] inline std::wstring operator+(std::wstring_view a, const LocalizedText& b) { return std::wstring(a) + b.str(); }
[[nodiscard]] inline LocalizedText operator+(const LocalizedText& a, const LocalizedText& b) { return LocalizedText::FromTranslated(a.str() + b.str()); }
[[nodiscard]] inline winrt::hstring operator+(const winrt::hstring& a, const LocalizedText& b) { return a + b.str(); }
[[nodiscard]] inline winrt::hstring operator+(const LocalizedText& a, const winrt::hstring& b) { return a.str() + b; }

inline std::wostream& operator<<(std::wostream& os, const LocalizedText& v) { return os << v.str(); }

// ---------------------------------------------------------------------------
// XAML re-walk
// ---------------------------------------------------------------------------

namespace ui {

// Returns the zh source (UTF-8) when the visible text belongs to the dictionary
// (matches the zh or the en column), otherwise empty.
inline std::string DictionarySourceOf(const winrt::hstring& text) {
    if (text.empty()) return {};
    const std::string utf8 = WideToUtf8(std::wstring_view(text.data(), text.size()));
    if (FindLocalizationEntryByZh(utf8)) return utf8;
    if (const LocalizationEntry* entry = FindLocalizationEntryByEn(utf8)) return entry->zh;
    return {};
}

inline winrt::hstring LocalizedHstring(const std::string& sourceUtf8, AppLanguage lang) {
    const std::wstring w = Utf8ToWide(LocalizeSourceText(sourceUtf8, lang));
    return winrt::hstring(w.c_str(), static_cast<uint32_t>(w.size()));
}

inline winrt::Windows::Foundation::IInspectable BoxedHstring(const std::string& utf8) {
    return winrt::box_value(LocalizedHstring(utf8, AppLanguage::ZhHans));
}

inline bool TryReadTagSource(const winrt::Windows::Foundation::IInspectable& tag, std::string& sourceUtf8) {
    if (!tag) return false;
    if (auto ref = tag.try_as<winrt::Windows::Foundation::IReference<winrt::hstring>>()) {
        const winrt::hstring value = ref.Value();
        sourceUtf8 = WideToUtf8(std::wstring_view(value.data(), value.size()));
        return true;
    }
    return false;
}

// Core ownership rule for one string property. `current` is the text on screen.
//   - Tag holds a dictionary zh source (ours): rewrite while the on-screen text
//     still equals a rendering of that source; otherwise release the Tag.
//   - Foreign Tag (identifiers like Tag="auto"): never touched; dictionary
//     membership of the visible text decides.
//   - No Tag: adopt the text when it belongs to the dictionary.
// Returns the text to display (unchanged when not owned).
inline winrt::hstring RelocalizeOwnedText(
    const winrt::Microsoft::UI::Xaml::FrameworkElement& owner,
    const winrt::hstring& current,
    AppLanguage lang) {
    namespace mx = winrt::Microsoft::UI::Xaml;
    if (current.empty()) return current;
    std::string tagSource;
    const bool hasStringTag = TryReadTagSource(owner.Tag(), tagSource);
    if (hasStringTag && FindLocalizationEntryByZh(tagSource)) {
        const std::wstring cur(current.data(), current.size());
        if (cur == Utf8ToWide(LocalizeSourceText(tagSource, AppLanguage::ZhHans))
            || cur == Utf8ToWide(LocalizeSourceText(tagSource, AppLanguage::English))) {
            return LocalizedHstring(tagSource, lang);
        }
        owner.Tag(nullptr); // dynamic text replaced the dictionary text
        return current;
    }
    const std::string source = DictionarySourceOf(current);
    if (source.empty()) return current;
    if (!hasStringTag) owner.Tag(BoxedHstring(source));
    return LocalizedHstring(source, lang);
}

// Properties without per-element ownership (tooltip / placeholder): translate
// only while the visible value is a dictionary string.
inline winrt::hstring RelocalizeMemberText(const winrt::hstring& current, AppLanguage lang) {
    const std::string source = DictionarySourceOf(current);
    return source.empty() ? current : LocalizedHstring(source, lang);
}

inline void RelocalizeElement(const winrt::Microsoft::UI::Xaml::DependencyObject& d, AppLanguage lang) {
    using namespace winrt::Microsoft::UI::Xaml;
    using namespace winrt::Microsoft::UI::Xaml::Controls;
    if (!d) return;

    // Tooltips declared as plain strings in markup.
    if (auto fe = d.try_as<FrameworkElement>()) {
        if (auto tip = ToolTipService::GetToolTip(fe).try_as<winrt::hstring>()) {
            const winrt::hstring localized = RelocalizeMemberText(tip.value(), lang);
            if (localized != tip.value()) ToolTipService::SetToolTip(fe, winrt::box_value(localized));
        }
    }

    if (auto tb = d.try_as<TextBlock>()) {
        const winrt::hstring current = tb.Text();
        const winrt::hstring localized = RelocalizeOwnedText(tb, current, lang);
        if (localized != current) tb.Text(localized);
    } else if (auto cc = d.try_as<ContentControl>()) {
        if (auto content = cc.Content().try_as<winrt::Windows::Foundation::IReference<winrt::hstring>>()) {
            const winrt::hstring current = content.Value();
            const winrt::hstring localized = RelocalizeOwnedText(cc, current, lang);
            if (localized != current) cc.Content(winrt::box_value(localized));
        }
        if (auto exp = cc.try_as<Expander>()) {
            if (auto header = exp.Header().try_as<winrt::Windows::Foundation::IReference<winrt::hstring>>()) {
                const winrt::hstring current = header.Value();
                const winrt::hstring localized = RelocalizeMemberText(current, lang);
                if (localized != current) exp.Header(winrt::box_value(localized));
            }
        }
    } else if (auto item = d.try_as<ComboBoxItem>()) {
        if (auto content = item.Content().try_as<winrt::Windows::Foundation::IReference<winrt::hstring>>()) {
            const winrt::hstring current = content.Value();
            const winrt::hstring localized = RelocalizeOwnedText(item, current, lang);
            if (localized != current) item.Content(winrt::box_value(localized));
        }
    }

    if (auto comboBox = d.try_as<ComboBox>()) {
        if (auto header = comboBox.Header().try_as<winrt::Windows::Foundation::IReference<winrt::hstring>>()) {
            const winrt::hstring current = header.Value();
            const winrt::hstring localized = RelocalizeMemberText(current, lang);
            if (localized != current) comboBox.Header(winrt::box_value(localized));
        }
        const winrt::hstring placeholder = comboBox.PlaceholderText();
        const winrt::hstring localized = RelocalizeMemberText(placeholder, lang);
        if (localized != placeholder) comboBox.PlaceholderText(localized);
    }
    if (auto slider = d.try_as<Slider>()) {
        if (auto header = slider.Header().try_as<winrt::Windows::Foundation::IReference<winrt::hstring>>()) {
            const winrt::hstring current = header.Value();
            const winrt::hstring localized = RelocalizeMemberText(current, lang);
            if (localized != current) slider.Header(winrt::box_value(localized));
        }
    }
    if (auto toggle = d.try_as<ToggleSwitch>()) {
        if (auto header = toggle.Header().try_as<winrt::Windows::Foundation::IReference<winrt::hstring>>()) {
            const winrt::hstring current = header.Value();
            const winrt::hstring localized = RelocalizeOwnedText(toggle, current, lang);
            if (localized != current) toggle.Header(winrt::box_value(localized));
        }
        // On/Off labels: explicit dictionary strings are re-translated; a toggle that
        // relied on the template default (resolved once under the app XAML language,
        // so it would keep showing the previous language) gets explicit labels now.
        // "开" / "关" are dictionary rows (On / Off). Custom non-string content is left alone.
        const auto onRef = toggle.OnContent().try_as<winrt::Windows::Foundation::IReference<winrt::hstring>>();
        const auto offRef = toggle.OffContent().try_as<winrt::Windows::Foundation::IReference<winrt::hstring>>();
        if (toggle.OnContent() == nullptr || onRef != nullptr) {
            const winrt::hstring on = onRef ? onRef.Value() : winrt::hstring{};
            const winrt::hstring onLocalized = onRef ? RelocalizeMemberText(on, lang) : LocalizedHstring("\xe5\xbc\x80", lang);
            if (!onRef || onLocalized != on) toggle.OnContent(winrt::box_value(onLocalized));
        }
        if (toggle.OffContent() == nullptr || offRef != nullptr) {
            const winrt::hstring off = offRef ? offRef.Value() : winrt::hstring{};
            const winrt::hstring offLocalized = offRef ? RelocalizeMemberText(off, lang) : LocalizedHstring("\xe5\x85\xb3", lang);
            if (!offRef || offLocalized != off) toggle.OffContent(winrt::box_value(offLocalized));
        }
    }
    if (auto textBox = d.try_as<TextBox>()) {
        const winrt::hstring placeholder = textBox.PlaceholderText();
        const winrt::hstring localized = RelocalizeMemberText(placeholder, lang);
        if (localized != placeholder) textBox.PlaceholderText(localized);
    }
    if (auto suggest = d.try_as<AutoSuggestBox>()) {
        const winrt::hstring placeholder = suggest.PlaceholderText();
        const winrt::hstring localized = RelocalizeMemberText(placeholder, lang);
        if (localized != placeholder) suggest.PlaceholderText(localized);
    }
    // v0.15 API key boxes (editing assistant / speech API) are PasswordBoxes.
    if (auto password = d.try_as<PasswordBox>())
    {
        const winrt::hstring placeholder = password.PlaceholderText();
        const winrt::hstring localized = RelocalizeMemberText(placeholder, lang);
        if (localized != placeholder) password.PlaceholderText(localized);
    }
    // ToolTip is a ContentControl and is handled by the ContentControl branch above.
}

inline void RelocalizeTree(const winrt::Microsoft::UI::Xaml::DependencyObject& root, AppLanguage lang) {
    using namespace winrt::Microsoft::UI::Xaml;
    using namespace winrt::Microsoft::UI::Xaml::Controls;
    if (!root) return;
    RelocalizeElement(root, lang);
    // Logical descendants: templated content that is not in the visual tree
    // yet (a collapsed page whose templates have not been applied) and item
    // containers (ComboBoxItems live in a closed Popup). Visiting an element
    // twice through both paths is harmless: localizing is idempotent.
    if (auto cc = root.try_as<ContentControl>()) {
        if (auto content = cc.Content().try_as<winrt::Microsoft::UI::Xaml::DependencyObject>()) {
            RelocalizeTree(content, lang);
        }
    }
    if (auto items = root.try_as<ItemsControl>()) {
        for (auto const& item : items.Items()) {
            if (auto container = item.try_as<winrt::Microsoft::UI::Xaml::DependencyObject>()) {
                RelocalizeTree(container, lang);
            }
        }
    }
    const int count = winrt::Microsoft::UI::Xaml::Media::VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < count; ++i) {
        RelocalizeTree(winrt::Microsoft::UI::Xaml::Media::VisualTreeHelper::GetChild(root, i), lang);
    }
}

// Re-applies the current language to a whole loaded tree (call on the UI thread
// after SetCurrentAppLanguage()).
inline void RelocalizeXamlTree(const winrt::Microsoft::UI::Xaml::DependencyObject& root) {
    RelocalizeTree(root, GetCurrentAppLanguage());
}

// Convenience for te:: factories and other code-built elements: localizes a
// zh source at creation time and records ownership in Tag when it is a
// dictionary string.
inline std::wstring LocalizeAtCreation(const std::wstring& zh,
                                       const winrt::Microsoft::UI::Xaml::FrameworkElement& owner) {
    const std::string utf8 = WideToUtf8(zh);
    if (FindLocalizationEntryByZh(utf8)) {
        if (owner) owner.Tag(winrt::box_value(LocalizedHstring(utf8, AppLanguage::ZhHans)));
    }
    return Utf8ToWide(LocalizeSourceText(utf8, AppLanguage::System));
}

} // namespace ui
} // namespace mortalsc
