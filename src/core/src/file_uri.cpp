#include "mortalsc/file_uri.h"

#include "mortalsc/types.h"

#include <cstdio>

namespace mortalsc {

namespace {

bool IsUriPathAllowed(unsigned char c) noexcept {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
        return true;
    }
    return c == '-' || c == '.' || c == '_' || c == '~' || c == '/' || c == ':';
}

void AppendPercentEncoded(std::string& out, const std::string& raw) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (unsigned char c : raw) {
        if (IsUriPathAllowed(c)) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
}

} // namespace

std::string BuildFileUriFromUtf8Path(const std::string& pathUtf8) {
    if (pathUtf8.empty()) {
        return {};
    }

    std::string normalized = pathUtf8;
    for (char& ch : normalized) {
        if (ch == '\\') {
            ch = '/';
        }
    }

    // Strip extended-length prefix if present (\\?\C:\... or \\?\UNC\server\share\...).
    if (normalized.rfind("//?/UNC/", 0) == 0) {
        normalized = "//" + normalized.substr(8);
    } else if (normalized.rfind("//?/", 0) == 0) {
        normalized.erase(0, 4);
    }

    const bool isUnc = normalized.size() >= 2 && normalized[0] == '/' && normalized[1] == '/';
    std::string uri;
    if (isUnc) {
        uri = "file:";
    } else if (!normalized.empty() && normalized[0] == '/') {
        uri = "file://";
    } else {
        uri = "file:///";
    }
    AppendPercentEncoded(uri, normalized);
    return uri;
}

std::string BuildFileUriFromWindowsPath(const std::wstring& winPath) {
    if (winPath.empty()) {
        return {};
    }
    return BuildFileUriFromUtf8Path(WideToUtf8(winPath));
}

} // namespace mortalsc
