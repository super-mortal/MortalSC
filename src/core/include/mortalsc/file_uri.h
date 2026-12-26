#pragma once

#include <string>

namespace mortalsc {

// Builds a percent-encoded UTF-8 file URI from a Windows filesystem path.
// Local paths become "file:///C:/dir/name%20%231.mp4"; UNC paths become "file://server/share/name.mp4".
// Reserved characters (space, '#', '%', '?', non-ASCII bytes, ...) are percent-encoded so the URI
// can be passed to Windows.Media.Core.MediaSource.CreateFromUri without truncation or parse failures.
std::string BuildFileUriFromUtf8Path(const std::string& pathUtf8);

// Convenience overload accepting a UTF-16 Windows path.
std::string BuildFileUriFromWindowsPath(const std::wstring& winPath);

} // namespace mortalsc
