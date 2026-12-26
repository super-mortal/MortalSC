#pragma once

#include <windows.h>
#include <string>

namespace mortalsc::ui {

enum class IconVisualState {
    Idle = 0,
    Recording = 1,
    Paused = 2
};

// Generates a crisp anti-aliased 32-bit ARGB geometric MortalSC icon (caller owns DestroyIcon).
HICON CreateMortalSCIcon(int sizePx, IconVisualState state = IconVisualState::Idle);

// Sets WDA_EXCLUDEFROMCAPTURE on a top-level HWND so WGC capture excludes our own UI.
bool ExcludeWindowFromCapture(HWND hwnd, const char* windowTag = nullptr);

// Opens a modern Windows folder picker dialog (IFileOpenDialog + FOS_PICKFOLDERS) parented to ownerHwnd.
// Returns true if user picked a folder and writes the selected path to outFolderPath.
bool PickFolderDialog(HWND ownerHwnd, const std::wstring& title, const std::wstring& initialDir, std::wstring& outFolderPath);

// Opens a file or folder with ShellExecuteW ("open").
bool ShellOpenPath(const std::wstring& path);

// Opens Windows Explorer and highlights the specified file (/select,"<path>").
bool RevealFileInExplorer(const std::wstring& filePath);

// Moves a file to the Windows Recycle Bin (FO_DELETE + FOF_ALLOWUNDO).
bool MoveFileToRecycleBin(HWND ownerHwnd, const std::wstring& filePath);

} // namespace mortalsc::ui
