#include "mortalsc/recording_events.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/timeline.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <UIAutomationClient.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

std::string JsonEscapeToken(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c >= 0x20) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

bool IsModifierVk(int vk) {
    return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
           vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
           vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
           vk == VK_LWIN || vk == VK_RWIN;
}

InputModifiers ReadModifiers() {
    InputModifiers m{};
    m.ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    m.alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    m.shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    m.win = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 || (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
    return m;
}

bool HasAnyModifier(const InputModifiers& m) {
    return m.ctrl || m.alt || m.shift || m.win;
}

std::wstring GetInputDesktopName() {
    HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desk) {
        return {};
    }
    wchar_t name[256]{};
    DWORD needed = 0;
    const BOOL ok = GetUserObjectInformationW(
        desk, UOI_NAME, name, sizeof(name), &needed);
    CloseDesktop(desk);
    if (!ok) {
        return {};
    }
    return std::wstring(name);
}

bool IsSecureDesktopActive() {
    const std::wstring name = GetInputDesktopName();
    if (name.empty()) {
        // Cannot query input desktop (locked/UAC secure desktop) => fail closed.
        return true;
    }
    return !IsSecureDesktopName(WideToUtf8(name));
}

PasswordFocusState DetectFocusedChildPasswordState() {
    HWND fg = GetForegroundWindow();
    if (!fg) return PasswordFocusState::Unknown;
    const DWORD tid = GetWindowThreadProcessId(fg, nullptr);
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (tid == 0 || !GetGUIThreadInfo(tid, &gti)) {
        return PasswordFocusState::Unknown;
    }
    // Prefer the actual focused child control (ES_PASSWORD is an edit-control
    // style); fall back to the foreground window when no child has focus.
    HWND target = gti.hwndFocus ? gti.hwndFocus : fg;
    const LONG_PTR style = GetWindowLongPtrW(target, GWL_STYLE);
    PasswordFocusState state =
        ClassifyFocusedWindowStyle(target != nullptr, static_cast<uint32_t>(style & 0xFFFFFFFFu));
    if (state == PasswordFocusState::No && gti.hwndFocus) {
        // Some frameworks wrap the edit in a container with the style inherited
        // from the parent chain; inspect ancestors defensively.
        HWND parent = GetParent(gti.hwndFocus);
        int depth = 0;
        while (parent && depth++ < 8) {
            const LONG_PTR pstyle = GetWindowLongPtrW(parent, GWL_STYLE);
            if (IsPasswordControlStyle(static_cast<uint32_t>(pstyle & 0xFFFFFFFFu))) {
                return PasswordFocusState::Yes;
            }
            parent = GetParent(parent);
        }
    }
    return state;
}

PasswordFocusState IsUiaPasswordFocused(HWND hwnd) {
    if (!hwnd) return PasswordFocusState::Unknown;
    ComPtr<IUIAutomation> uia;
    HRESULT hr = CoCreateInstance(
        __uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia));
    if (FAILED(hr) || !uia) {
        // UIA unavailable: cannot confirm the focus is not a password field.
        return PasswordFocusState::Unknown;
    }
    bool conclusiveNo = false;
    BOOL isPw = FALSE;
    // Check focused element first (authoritative).
    ComPtr<IUIAutomationElement> focused;
    if (SUCCEEDED(uia->GetFocusedElement(&focused)) && focused) {
        if (SUCCEEDED(focused->get_CurrentIsPassword(&isPw))) {
            if (isPw) return PasswordFocusState::Yes;
            conclusiveNo = true;
        }
    }
    // Also inspect the foreground window root in case focus info is unavailable.
    ComPtr<IUIAutomationElement> root;
    if (SUCCEEDED(uia->ElementFromHandle(hwnd, &root)) && root) {
        isPw = FALSE;
        if (SUCCEEDED(root->get_CurrentIsPassword(&isPw))) {
            if (isPw) return PasswordFocusState::Yes;
            conclusiveNo = true;
        }
    }
    return conclusiveNo ? PasswordFocusState::No : PasswordFocusState::Unknown;
}

int MouseButtonDown(int vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0 ? 1 : 0;
}

} // namespace

std::string FormatInputModifiers(const InputModifiers& mods) {
    std::string out;
    auto add = [&](const char* name) {
        if (!out.empty()) out.push_back('+');
        out += name;
    };
    if (mods.ctrl) add("Ctrl");
    if (mods.alt) add("Alt");
    if (mods.shift) add("Shift");
    if (mods.win) add("Win");
    return out;
}

std::string FormatMouseEventJsonLine(const MouseEventRecord& ev) {
    std::ostringstream oss;
    oss << "{\"t\":" << ev.tMs
        << ",\"type\":\"" << JsonEscapeToken(ev.type) << "\""
        << ",\"x\":" << ev.x
        << ",\"y\":" << ev.y
        << ",\"button\":\"" << JsonEscapeToken(ev.button) << "\""
        << ",\"mods\":\"" << JsonEscapeToken(ev.mods) << "\""
        << ",\"cursor\":" << ev.cursorShapeId
        << ",\"visible\":" << (ev.visible ? "true" : "false")
        << "}";
    return oss.str();
}

std::string FormatKeyEventJsonLine(const KeyEventRecord& ev) {
    // Intentionally only timestamp, kind, modifier set and canonical shortcut
    // token. No virtual-key scan code, window text or typed character is stored.
    std::ostringstream oss;
    oss << "{\"t\":" << ev.tMs
        << ",\"kind\":\"" << JsonEscapeToken(ev.kind) << "\""
        << ",\"mods\":\"" << JsonEscapeToken(ev.mods) << "\""
        << ",\"combo\":\"" << JsonEscapeToken(ev.combo) << "\""
        << "}";
    return oss.str();
}

int32_t CursorShapeIdForHandle(void* hCursor) {
    if (!hCursor) return 0;
    struct Entry {
        LPCWSTR id;
        int32_t shapeId;
    };
    static const Entry entries[] = {
        {IDC_ARROW, 1},
        {IDC_IBEAM, 2},
        {IDC_WAIT, 3},
        {IDC_CROSS, 4},
        {IDC_UPARROW, 5},
        {IDC_SIZENWSE, 6},
        {IDC_SIZENESW, 7},
        {IDC_SIZEWE, 8},
        {IDC_SIZENS, 9},
        {IDC_SIZEALL, 10},
        {IDC_NO, 11},
        {IDC_HAND, 12},
        {IDC_APPSTARTING, 13},
        {IDC_HELP, 14},
    };
    for (const auto& e : entries) {
        HCURSOR stdCursor = LoadCursorW(nullptr, e.id);
        if (stdCursor && reinterpret_cast<void*>(stdCursor) == hCursor) {
            return e.shapeId;
        }
    }
    return 99; // custom cursor
}

const char* CursorShapeName(int32_t shapeId) noexcept {
    switch (shapeId) {
        case 1: return "arrow";
        case 2: return "ibeam";
        case 3: return "wait";
        case 4: return "cross";
        case 5: return "uparrow";
        case 6: return "sizenwse";
        case 7: return "sizenesw";
        case 8: return "sizewe";
        case 9: return "sizens";
        case 10: return "sizeall";
        case 11: return "no";
        case 12: return "hand";
        case 13: return "appstarting";
        case 14: return "help";
        case 99: return "custom";
        default: return "unknown";
    }
}

bool ShouldSuppressKeyCapture(bool windowEsPassword, bool uiaIsPassword, bool secureDesktop) noexcept {
    return windowEsPassword || uiaIsPassword || secureDesktop;
}

bool ShouldSuppressKeyCaptureState(
    PasswordFocusState childEsPassword,
    PasswordFocusState uiaIsPassword,
    bool secureDesktop) noexcept
{
    // Fail-closed: only release capture when every signal conclusively says
    // "not a password field" and the normal interactive desktop is active.
    if (secureDesktop) return true;
    return childEsPassword != PasswordFocusState::No ||
           uiaIsPassword != PasswordFocusState::No;
}

PasswordFocusState ClassifyFocusedWindowStyle(bool hasFocusedWindow, uint32_t windowStyle) noexcept {
    if (!hasFocusedWindow) return PasswordFocusState::Unknown;
    return IsPasswordControlStyle(windowStyle) ? PasswordFocusState::Yes : PasswordFocusState::No;
}

bool IsPasswordControlStyle(uint32_t windowStyle) noexcept {
    return (windowStyle & ES_PASSWORD) != 0;
}

bool IsSecureDesktopName(const std::string& desktopNameUtf8) noexcept {
    std::string lower;
    lower.reserve(desktopNameUtf8.size());
    for (unsigned char c : desktopNameUtf8) {
        lower.push_back(static_cast<char>(std::tolower(c)));
    }
    // "Default" is the regular interactive desktop. Winlogon, Winlogon secure
    // desktop, Screen-saver and UAC secure desktops all suppress key capture.
    return lower != "default";
}

std::string VirtualKeyComboToken(uint32_t vk) {
    if (vk >= 'A' && vk <= 'Z') {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= '0' && vk <= '9') {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        return "F" + std::to_string(vk - VK_F1 + 1);
    }
    switch (vk) {
        case VK_RETURN: return "Enter";
        case VK_ESCAPE: return "Esc";
        case VK_SPACE: return "Space";
        case VK_TAB: return "Tab";
        case VK_BACK: return "Backspace";
        case VK_DELETE: return "Delete";
        case VK_INSERT: return "Insert";
        case VK_HOME: return "Home";
        case VK_END: return "End";
        case VK_PRIOR: return "PageUp";
        case VK_NEXT: return "PageDown";
        case VK_LEFT: return "Left";
        case VK_RIGHT: return "Right";
        case VK_UP: return "Up";
        case VK_DOWN: return "Down";
        case VK_OEM_PLUS: return "Plus";
        case VK_OEM_MINUS: return "Minus";
        case VK_OEM_COMMA: return "Comma";
        case VK_OEM_PERIOD: return "Period";
        case VK_OEM_1: return "Semicolon";
        case VK_OEM_2: return "Slash";
        case VK_OEM_3: return "Backtick";
        case VK_OEM_4: return "LBracket";
        case VK_OEM_5: return "Backslash";
        case VK_OEM_6: return "RBracket";
        case VK_OEM_7: return "Quote";
        default: return {};
    }
}

bool IsTypingCadenceKey(uint32_t vk) noexcept {
    // N-R4: explicit set (no reserved VK ranges). OEM keys covered:
    //   VK_OEM_1 `;:`   VK_OEM_PLUS `=+`   VK_OEM_COMMA `,`   VK_OEM_MINUS `-`
    //   VK_OEM_PERIOD `.`   VK_OEM_2 `/?`   VK_OEM_3 `` `~ ``   VK_OEM_4 `[{`
    //   VK_OEM_5 `\|`  VK_OEM_6 `]}`   VK_OEM_7 `'"`   VK_OEM_102 `<>` (ISO)
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        return true;
    }
    switch (vk) {
        case VK_SPACE:
        case VK_BACK:
        case VK_OEM_1:
        case VK_OEM_PLUS:
        case VK_OEM_COMMA:
        case VK_OEM_MINUS:
        case VK_OEM_PERIOD:
        case VK_OEM_2:
        case VK_OEM_3:
        case VK_OEM_4:
        case VK_OEM_5:
        case VK_OEM_6:
        case VK_OEM_7:
        case VK_OEM_102:
            return true;
        default:
            return false;
    }
}

InputEventCapture::InputEventCapture() = default;
InputEventCapture::~InputEventCapture() { Stop(); }

ErrorInfo InputEventCapture::Start(const EventCaptureConfig& config) {
    Stop();
    if (config.eventsDirUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Event output directory is empty.");
    }
    ErrorInfo dirErr = EnsureDirectoryExists(config.eventsDirUtf8);
    if (!dirErr.Ok()) {
        return dirErr;
    }
    config_ = config;
    mouseEventsWritten_.store(0);
    keyEventsWritten_.store(0);
    keyEventsSuppressed_.store(0);
    stopRequested_.store(false);
    running_.store(true);
    thread_ = std::thread(&InputEventCapture::CaptureLoop, this);
    return ErrorInfo::Success();
}

void InputEventCapture::Stop() {
    stopRequested_.store(true);
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false);
}

EventCaptureStats InputEventCapture::GetStats() const {
    EventCaptureStats s{};
    s.mouseEventsWritten = mouseEventsWritten_.load();
    s.keyEventsWritten = keyEventsWritten_.load();
    s.keyEventsSuppressed = keyEventsSuppressed_.load();
    s.keyCaptureEnabled = config_.captureKeys;
    s.mouseCaptureEnabled = config_.captureMouse;
    return s;
}

void InputEventCapture::CaptureLoop() {
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(comHr);

    const std::filesystem::path dir = PathFromUtf8(config_.eventsDirUtf8);
    std::ofstream mouseOut;
    std::ofstream keyOut;
    if (config_.captureMouse) {
        mouseOut.open(dir / L"mouse.jsonl", std::ios::binary | std::ios::trunc);
        mouseOut.flush();
    }
    if (config_.captureKeys) {
        keyOut.open(dir / L"keys.jsonl", std::ios::binary | std::ios::trunc);
        keyOut.flush();
    }

    auto activeMs = [&]() -> int64_t {
        if (!config_.timeline || !config_.timeline->IsStarted() || config_.timeline->IsPaused()) {
            return -1;
        }
        return config_.timeline->ActiveDuration100ns(NowQpc100ns()) / 10'000LL;
    };

    POINT lastPt{-100000, -100000};
    bool lastVisible = false;
    int32_t lastCursor = -1;
    std::string lastMods;
    std::array<bool, 6> lastButtons{false, false, false, false, false, false};
    std::array<bool, 256> prevKeyDown{};
    bool hadMouseSample = false;
    int64_t lastMoveEmitMs = -10000;
    int64_t lastTypingEmitMs = -10000;
    int64_t lastActiveMotionMs = -10000;

    const int buttonVks[6] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2, 0};
    const char* buttonNames[6] = {"left", "right", "middle", "x1", "x2", ""};

    auto checkPasswordContext = [&]() -> bool {
        const bool secureDesktop = IsSecureDesktopActive();
        if (secureDesktop) return true;
        const PasswordFocusState childPw = DetectFocusedChildPasswordState();
        if (childPw == PasswordFocusState::Yes) return true;
        const HWND fg = GetForegroundWindow();
        const PasswordFocusState uiaPw = IsUiaPasswordFocused(fg);
        return ShouldSuppressKeyCaptureState(childPw, uiaPw, secureDesktop);
    };

    while (!stopRequested_.load()) {
        const int64_t tMs = activeMs();
        if (tMs < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        const InputModifiers mods = ReadModifiers();
        const std::string modsStr = FormatInputModifiers(mods);

        if (config_.captureMouse && mouseOut.is_open()) {
            CURSORINFO ci{};
            ci.cbSize = sizeof(ci);
            const bool hasCursor = GetCursorInfo(&ci) != FALSE;
            const bool visible = hasCursor && ((ci.flags & CURSOR_SHOWING) != 0);
            const int32_t shape = hasCursor ? CursorShapeIdForHandle(ci.hCursor) : 0;
            const POINT pt = hasCursor ? ci.ptScreenPos : POINT{0, 0};

            bool emitted = false;
            // Button transitions first.
            for (int b = 0; b < 5; ++b) {
                const bool down = MouseButtonDown(buttonVks[b]) != 0;
                if (!hadMouseSample) {
                    lastButtons[static_cast<size_t>(b)] = down;
                    continue;
                }
                if (down != lastButtons[static_cast<size_t>(b)]) {
                    MouseEventRecord ev{};
                    ev.tMs = tMs;
                    ev.type = down ? "down" : "up";
                    ev.x = pt.x;
                    ev.y = pt.y;
                    ev.button = buttonNames[b];
                    ev.mods = modsStr;
                    ev.cursorShapeId = shape;
                    ev.visible = visible;
                    mouseOut << FormatMouseEventJsonLine(ev) << "\n";
                    ++mouseEventsWritten_;
                    emitted = true;
                    lastButtons[static_cast<size_t>(b)] = down;
                }
            }

            const bool changed = !hadMouseSample || pt.x != lastPt.x || pt.y != lastPt.y ||
                                 visible != lastVisible || shape != lastCursor || modsStr != lastMods;
            const bool enoughTime = (tMs - lastMoveEmitMs) >= 4;
            if (!emitted && changed && enoughTime) {
                MouseEventRecord ev{};
                ev.tMs = tMs;
                ev.type = "move";
                ev.x = pt.x;
                ev.y = pt.y;
                ev.mods = modsStr;
                ev.cursorShapeId = shape;
                ev.visible = visible;
                mouseOut << FormatMouseEventJsonLine(ev) << "\n";
                ++mouseEventsWritten_;
                emitted = true;
                lastMoveEmitMs = tMs;
            }
            if (emitted) {
                lastActiveMotionMs = tMs;
                mouseOut.flush();
            }
            lastPt = pt;
            lastVisible = visible;
            lastCursor = shape;
            lastMods = modsStr;
            hadMouseSample = true;
        }

        if (config_.captureKeys && keyOut.is_open()) {
            bool anyKeyDown = false;
            for (int vk = 1; vk < 256; ++vk) {
                if (IsModifierVk(vk) || vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON ||
                    vk == VK_XBUTTON1 || vk == VK_XBUTTON2) {
                    continue;
                }
                const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
                if (down) anyKeyDown = true;
                if (down && !prevKeyDown[static_cast<size_t>(vk)]) {
                    const bool hasMod = HasAnyModifier(mods);
                    if (!hasMod) {
                        // Optional privacy-safe typing cadence pulse (no character/VK/scancode stored).
                        const bool isTypingKey = IsTypingCadenceKey(static_cast<uint32_t>(vk));
                        if (isTypingKey && (tMs - lastTypingEmitMs) >= 220) {
                            if (checkPasswordContext()) {
                                ++keyEventsSuppressed_;
                            } else {
                                KeyEventRecord ev{};
                                ev.tMs = tMs;
                                ev.kind = "typing";
                                keyOut << FormatKeyEventJsonLine(ev) << "\n";
                                ++keyEventsWritten_;
                                keyOut.flush();
                                lastTypingEmitMs = tMs;
                            }
                        }
                        prevKeyDown[static_cast<size_t>(vk)] = down;
                        continue;
                    }
                    const std::string token = VirtualKeyComboToken(static_cast<uint32_t>(vk));
                    if (token.empty()) {
                        prevKeyDown[static_cast<size_t>(vk)] = down;
                        continue;
                    }
                    if (checkPasswordContext()) {
                        ++keyEventsSuppressed_;
                        prevKeyDown[static_cast<size_t>(vk)] = down;
                        continue;
                    }
                    KeyEventRecord ev{};
                    ev.tMs = tMs;
                    ev.kind = "combo";
                    ev.mods = modsStr;
                    ev.combo = modsStr.empty() ? token : (modsStr + "+" + token);
                    keyOut << FormatKeyEventJsonLine(ev) << "\n";
                    ++keyEventsWritten_;
                    keyOut.flush();
                }
                prevKeyDown[static_cast<size_t>(vk)] = down;
            }
            (void)anyKeyDown;
        }

        // Adaptive polling: 4 ms (~250 Hz) during active pointer motion/clicks for
        // smooth spring capture, relaxing to 8 ms (~125 Hz) when idle to minimize CPU.
        const int sleepMs = (tMs - lastActiveMotionMs <= 250) ? 4 : 8;
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    }

    if (mouseOut.is_open()) {
        mouseOut.flush();
        mouseOut.close();
    }
    if (keyOut.is_open()) {
        keyOut.flush();
        keyOut.close();
    }
    if (comInit) {
        CoUninitialize();
    }
}

} // namespace mortalsc
